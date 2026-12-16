#!/usr/bin/env python3
"""Generate golden data for tests/color/test_color_math.cpp from the Python reference.

    python3 -I tests/color/gen_golden.py [path/to/obs-color] [path/to/video-color/app.py]

The reference is obs-color's calibrate.py, loaded from source with the two deliberate
fixes the C++ port makes (doc/hall-camera-colour-plan.md, "Target architecture"):
  - gray patches are each chart's declared grays (B3 "10% Blue Tint" is not gray), and
  - fit() takes an optional target override (encoded rgb per patch id).
Everything else runs unmodified. is_close() and shot_compare() are taken verbatim from
video-color's app.py. All inputs are synthetic and seeded, so the output is reproducible.

The fixtures are this script's own, not video-color's tests/make_chart.py or
tests/fake_obs.py: draw_chart() rasterises the chart page (6% patch border, 0.08 grey
gutters) and camera()/wb_gains() model a badly set camera after fake_obs's knobs. Every
number in the JSON is still the Python reference's output on those fixtures.

Writes tests/color/golden/*.json. Re-run it whenever calibrate.py changes.
"""
import ast
import base64
import json
import math
import os
import random
import sys
import tempfile
import types

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "golden")
OBS_COLOR = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/Projects/obs-color")
APP_PY = sys.argv[2] if len(sys.argv) > 2 else None

# ------------------------------------------------------------------ load the reference

GRAYS = ["E1", "E2", "E3", "E4", "E5", "E6", "D1", "D2", "D3", "D4", "D5", "D6", "C6"]
NEUTRAL_TEST = "abs(REF[i][2]) < 3 and abs(REF[i][3]) < 3"


def load_calibrate():
    path = os.path.join(OBS_COLOR, "calibrate.py")
    src = open(path).read()
    n = src.count(NEUTRAL_TEST)
    assert n == 3, f"expected 3 neutral tests in calibrate.py, found {n}"
    src = src.replace(NEUTRAL_TEST, "i in _GRAYS")
    patches = [
        ('def fit(measured, mode="full"):', 'def fit(measured, mode="full", target=None):'),
        ("    ids = [i for i in measured if i in REF]\n    m_lin",
         "    ids = [i for i in measured if i in REF and (target is None or i in target)]\n    m_lin"),
        ("        t = lab_to_linear(*REF[i][1:])\n        if mode == \"color\":",
         "        t = lab_to_linear(*REF[i][1:]) if target is None else [decode(c) for c in target[i]]\n"
         "        if mode == \"color\":"),
    ]
    for old, new in patches:
        assert src.count(old) == 1, f"calibrate.py changed, cannot patch: {old!r}"
        src = src.replace(old, new)
    mod = types.ModuleType("calibrate_fixed")
    mod.__file__ = path
    mod._GRAYS = set(GRAYS)
    exec(compile(src, path, "exec"), mod.__dict__)
    return mod


C = load_calibrate()


def find_app_py():
    cands = [APP_PY] if APP_PY else []
    cands += [os.path.join(os.path.dirname(OBS_COLOR), "video-color", "app.py"),
              "/private/tmp/claude-501/s/572179026873/scratchpad/vc/video-color/app.py"]
    for c in cands:
        if c and os.path.exists(c):
            return c
    raise SystemExit("video-color app.py not found; pass it as the second argument")


def load_app_functions():
    path = find_app_py()
    src = open(path).read()
    tree = ast.parse(src)
    ns = {"calibrate": C}
    for node in tree.body:
        if isinstance(node, ast.FunctionDef) and node.name in ("is_close", "shot_compare"):
            exec(compile(ast.get_source_segment(src, node), path, "exec"), ns)
    assert "is_close" in ns and "shot_compare" in ns
    return ns["is_close"], ns["shot_compare"]


is_close, shot_compare = load_app_functions()
TH = {"de": 3.0, "stops": 0.33, "mired": 10.0, "tint": 3.0}

# ------------------------------------------------------------------ synthetic cameras


def ref_enc(pid):
    return [C.encode(c) for c in C.lab_to_linear(*C.REF[pid][1:])]


def camera(gains=(1.0, 1.0, 1.0), expo=1.0, sat=1.0, gamma=1.0, lift=0.0, noise=0.0, rng=None):
    """A badly set camera (tests/fake_obs.py bad_camera, plus gamma and noise), encoded -> encoded."""
    def f(enc):
        lin = [C.decode(c) * g * expo for c, g in zip(enc, gains)]
        y = 0.2126 * lin[0] + 0.7152 * lin[1] + 0.0722 * lin[2]
        lin = [y + (c - y) * sat for c in lin]
        out = []
        for c in lin:
            e = C.encode(c)
            e = e ** gamma if e > 0 else 0.0
            e = lift + (1 - lift) * e
            if noise and rng:
                e += rng.gauss(0, noise)
            out.append(min(1.0, max(0.0, e)))
        return out
    return f


def wb_gains(mired, tint=0.0):
    """Light colour like fake_obs.apply_knobs: + mired = warmer (orange), + tint = greener."""
    k = math.exp(mired / 160)
    return (k, 1 + tint / 100, 1 / k)


CAMERAS = {
    "neutral": camera(),
    "warm_dark_flat": camera(wb_gains(40), 0.7, 0.75, 1.0, 0.04),
    "cool_bright": camera(wb_gains(-35), 1.4, 1.0),
    "green_tint": camera(wb_gains(0, 6), 1.0, 1.0),
    "magenta_strong": camera(wb_gains(5, -5), 0.9, 1.3),
    "clipped": camera(wb_gains(10), 2.2, 1.0),
    "crushed_gamma": camera(wb_gains(-12), 0.8, 1.1, 1.35),
    "lifted_noisy": camera(wb_gains(20, 2), 1.1, 0.9, 0.9, 0.12, 0.01, random.Random(7)),
    "noisy": camera(wb_gains(-8, -3), 0.95, 0.95, 1.0, 0.0, 0.006, random.Random(11)),
    "lifted": camera(wb_gains(0), 0.75, 1.0, 1.0, 0.15),
    "crushed": camera(wb_gains(0), 0.5, 1.0, 2.6),
}


def measured_for(cols, cam, rng=None):
    out = {}
    for col in cols:
        for r in range(C.ROWS):
            pid = f"{col}{r + 1}"
            v = cam(ref_enc(pid))
            if rng:
                v = [min(1.0, max(0.0, round(255 * c) / 255)) for c in v]  # 8-bit like a frame
            out[pid] = v
    return out


def kind_of_tip(t):
    table = [("No gray patches", "NoGrays"), ("white patch is clipping", "WhiteClipped"),
             ("stops too dark", "TooDark"), ("stops too bright", "TooBright"),
             ("come out orange", "TooWarm"), ("come out blue", "TooCool"),
             ("lean green", "TintGreen"), ("lean magenta", "TintMagenta"),
             ("Blacks are lifted", "BlacksLifted"), ("crushed to pure black", "BlacksCrushed"),
             ("Colors are muted", "ColoursMuted"), ("oversaturated", "ColoursStrong"),
             ("already close", "AlreadyClose"), ("After changing settings", None)]
    for key, kind in table:
        if key in t:
            return kind
    raise ValueError("unknown tip: " + t)


def advice_golden(measured, current_k, fps):
    a = C.camera_advice(measured, "", current_k, fps)
    items = []
    for t in a["tips"]:
        kind = kind_of_tip(t)
        if not kind:
            continue
        item = {"kind": kind}
        if kind in ("TooWarm", "TooCool"):
            if " instead of " in t:
                seg = t.split("white balance to about ")[1]
                item["suggested_k"] = float(seg.split(" K")[0])
                item["from_k"] = float(seg.split("instead of ")[1].split(" K")[0])
            else:
                seg = t.split("for example 5600 K to ")[1]
                item["suggested_k"] = float(seg.split(" K")[0])
                item["from_k"] = 5600.0
        items.append(item)
    facts = dict(a["facts"])
    return {"current_k": current_k, "fps": fps, "facts": facts, "items": items,
            "flicker": "fps" in a.get("general", "")}


SAMPLE_INPUTS = [[0.0, 0.0, 0.0], [1.0, 1.0, 1.0], [0.5, 0.5, 0.5], [0.2, 0.4, 0.6], [0.9, 0.1, 0.3],
                 [0.03, 0.02, 0.01], [0.7, 0.75, 0.8], [0.33, 0.66, 0.99]]


def model_case(measured, mode, target=None):
    model = C.fit(measured, mode, target)
    rows = C.evaluate(measured, model)
    f = C.model_fn(model)
    n = len(rows) or 1
    return {
        "mode": mode,
        "model": model,
        "rows": [{"id": r["id"], "de_before": r["de_before"], "de_after": r["de_after"],
                  "measured": r["measured"], "target": r["target"], "corrected": r["corrected"]} for r in rows],
        "de_before": round(sum(r["de_before"] for r in rows) / n, 2),
        "de_after": round(sum(r["de_after"] for r in rows) / n, 2),
        "de_after_max": max((r["de_after"] for r in rows), default=0),
        "apply": [{"in": v, "out": f(v)} for v in SAMPLE_INPUTS],
    }


def cube_values(model, size):
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "t.cube")
        C.write_cube(model, p, "Golden test", size)
        lines = open(p).read().split("\n")
    assert lines[0] == 'TITLE "Golden test"' and lines[1] == f"LUT_3D_SIZE {size}"
    vals = [[float(x) for x in ln.split()] for ln in lines[3:] if ln.strip()]
    assert len(vals) == size ** 3
    return vals


# ------------------------------------------------------------------ images


def homography_coeffs(quad):
    (x0, y0), (x1, y1), (x2, y2), (x3, y3) = quad
    dx1, dx2, dy1, dy2 = x1 - x2, x3 - x2, y1 - y2, y3 - y2
    sx, sy = x0 - x1 + x2 - x3, y0 - y1 + y2 - y3
    if abs(sx) < 1e-12 and abs(sy) < 1e-12:
        g = h = 0.0
    else:
        den = dx1 * dy2 - dx2 * dy1
        g = (sx * dy2 - dx2 * sy) / den
        h = (dx1 * sy - sx * dy1) / den
    return [[x1 - x0 + g * x1, x3 - x0 + h * x3, x0], [y1 - y0 + g * y1, y3 - y0 + h * y3, y0], [g, h, 1.0]]


def draw_chart(w, h, quad, cols, cam, bg=(0.35, 0.33, 0.30), rng=None, noise=0.0):
    """rgb24 frame with the chart page drawn through the projective map of quad (TL,TR,BR,BL)."""
    inv = C._inv(homography_coeffs(quad))
    ncol = len(cols)
    px = bytearray()
    cache = {}
    for y in range(h):
        for x in range(w):
            X, Y, W = C._mv(inv, [x, y, 1.0])
            u, v = X / W, Y / W
            col = bg
            if 0 <= u < 1 and 0 <= v < 1:
                ci, ri = int(u * ncol), int(v * C.ROWS)
                fu, fv = u * ncol - ci, v * C.ROWS - ri
                if 0.06 < fu < 0.94 and 0.06 < fv < 0.94:
                    pid = f"{cols[ci]}{ri + 1}"
                    if pid not in cache:
                        cache[pid] = ref_enc(pid)
                    col = cache[pid]
                else:
                    col = (0.08, 0.08, 0.08)
            col = cam(col)
            if noise and rng:
                col = [c + rng.gauss(0, noise) for c in col]
            px += bytes(round(255 * min(1, max(0, c))) for c in col)
    return bytes(px)


def orientation_search(img, quad, chart):
    """calibrate.read_region's loop, also returning the winning order index and score."""
    cols = C.CHARTS[chart]["cols"]
    best = None
    for k, order in enumerate(C._orders(quad)):
        meas, spots = C.sample_patches(img, order, cols)
        if len(meas) < len(cols) * C.ROWS:
            continue
        grays = [i for i in meas if i in C._GRAYS]
        pairs = sorted((C.REF[i][1], C._lum([C.decode(c) for c in meas[i]])) for i in grays)
        bad = sum(1 for (l1, y1), (l2, y2) in zip(pairs, pairs[1:]) if y2 < y1 - 0.005)
        spread = sum(max(meas[i]) - min(meas[i]) for i in grays) / max(1, len(grays))
        model = C.fit(meas, "color")
        err = sum(r["de_after"] for r in C.evaluate(meas, model)) / len(meas)
        score = err + 25 * bad + 30 * spread
        if best is None or score < best[0]:
            best = (score, meas, spots, k, order)
    try:
        ref_meas, ref_spots = C.read_region(img, quad, chart)
    except ValueError:
        assert best is None
        return {"ok": False}
    assert best is not None and ref_meas == best[1] and ref_spots == best[2]
    return {"ok": True, "order": best[3], "score": best[0], "quad": [list(p) for p in best[4]],
            "measured": best[1], "spots": {k: list(v) for k, v in best[2].items()}}


def image_case(name, w, h, quad, chart, cam, input_quads, seed=1, noise=0.0):
    cols = C.CHARTS[chart]["cols"]
    data = draw_chart(w, h, quad, cols, cam, rng=random.Random(seed), noise=noise)
    img = (w, h, data)
    samp, spots = C.sample_patches(img, quad, cols)
    reads = []
    for q in input_quads:
        r = orientation_search(img, q, chart)
        r["input"] = [list(p) for p in q]
        reads.append(r)
    return {"name": name, "width": w, "height": h, "chart": chart, "rgb_b64": base64.b64encode(data).decode(),
            "quad": [list(p) for p in quad], "sample": samp, "spots": {k: list(v) for k, v in spots.items()},
            "reads": reads}


# ------------------------------------------------------------------ cases


def write(name, obj):
    os.makedirs(OUT, exist_ok=True)
    with open(os.path.join(OUT, name + ".json"), "w") as f:
        json.dump(obj, f, indent=None, separators=(",", ":"))
        f.write("\n")
    print("wrote", name)


def basics():
    rng = random.Random(3)
    vals = [i / 20 for i in range(21)] + [0.04045, 0.0031308, -0.1, 1.2] + [rng.random() for _ in range(10)]
    out = {"decode": [[v, C.decode(v)] for v in vals if v >= 0],
           "encode": [[v, C.encode(v)] for v in vals]}
    labs = [list(C.REF[k][1:]) for k in sorted(C.REF)] + [[5.0, 2.0, -3.0], [0.0, 0.0, 0.0], [100.0, 0.0, 0.0]]
    out["lab_to_linear"] = [[lab, C.lab_to_linear(*lab)] for lab in labs]
    rgbs = [[rng.random() for _ in range(3)] for _ in range(12)] + [[0.0, 0.0, 0.0], [1.0, 1.0, 1.0], [0.001, 0.002, 0.0005]]
    out["linear_to_lab"] = [[v, list(C.linear_to_lab(v))] for v in rgbs]
    # Sharma, Wu & Dalal (2005) CIEDE2000 test pairs (a selection incl. the hue-wrap cases), plus random pairs
    sharma = [[[50, 2.6772, -79.7751], [50, 0, -82.7485]], [[50, 3.1571, -77.2803], [50, 0, -82.7485]],
              [[50, 2.8361, -74.0200], [50, 0, -82.7485]], [[50, -1.3802, -84.2814], [50, 0, -82.7485]],
              [[50, 0, 0], [50, -1, 2]], [[50, -1, 2], [50, 0, 0]], [[50, 2.49, -0.001], [50, -2.49, 0.0009]],
              [[50, 2.49, -0.001], [50, -2.49, 0.0011]], [[50, 2.5, 0], [50, 0, -2.5]],
              [[50, 2.5, 0], [73, 25, -18]], [[50, 2.5, 0], [61, -5, 29]], [[60.2574, -34.0099, 36.2677],
                                                                            [60.4626, -34.1751, 39.4387]],
              [[63.0109, -31.0961, -5.8663], [62.8187, -29.7946, -4.0864]], [[22.7233, 20.0904, -46.6940],
                                                                             [23.0331, 14.9730, -42.5619]],
              [[90.8027, -2.0831, 1.4410], [91.1528, -1.6435, 0.0447]], [[2.0776, 0.0795, -1.1350],
                                                                         [0.9033, -0.0636, -0.5514]]]
    rand = [[[rng.uniform(0, 100), rng.uniform(-80, 80), rng.uniform(-80, 80)],
             [rng.uniform(0, 100), rng.uniform(-80, 80), rng.uniform(-80, 80)]] for _ in range(20)]
    out["delta_e"] = [[p[0], p[1], C.delta_e2000(p[0], p[1])] for p in sharma + rand]
    out["hex"] = [[v, C.hexcol(v)] for v in rgbs + [[0.5 / 255, 1.5 / 255, 2.5 / 255], [-1, 2, 0.5]]]
    out["neutral_cast"] = [[v, list(C.neutral_cast(v))] for v in rgbs[:12] + [[0.2, 0.2, 0.2], [0.3, 0.2, 0.1]]]
    out["cct"] = [[x, y, C._cct(x, y)] for x, y in [(0.3127, 0.3290), (0.4476, 0.4074), (0.28, 0.29)]]
    quads = [[[10, 20], [300, 25], [310, 220], [5, 210]], [[100.5, 50.25], [400, 80], [380, 300], [90, 280]],
             [[0, 0], [100, 0], [100, 100], [0, 100]]]
    out["homography"] = []
    for q in quads:
        H = C.homography(q)
        uv = [[0, 0], [1, 0], [1, 1], [0, 1], [0.5, 0.5], [0.13, 0.77], [0.9, 0.2]]
        out["homography"].append({"quad": q, "map": [[u, v, list(H(u, v))] for u, v in uv]})
    q = [[1, 2], [3, 4], [5, 6], [7, 8]]
    out["orders"] = {"quad": q, "orders": [o for o in C._orders(q)]}
    curves = []
    for _ in range(8):
        pts = [(round(rng.random(), 3), round(rng.random(), 3)) for _ in range(rng.randint(1, 7))]
        if rng.random() < 0.5:
            pts.append((0.0, 0.0))
        if rng.random() < 0.5:
            pts.append((pts[0][0] + 1e-7, 0.9))  # near-duplicate x
        f, kept = C._pwl(pts)
        xs = [-0.1, 0.0, 0.05, 0.25, 0.5, 0.75, 0.99, 1.0, 1.3] + [p[0] for p in pts]
        curves.append({"points": [list(p) for p in pts], "kept": [list(p) for p in kept],
                       "eval": [[x, f(x)] for x in xs]})
    out["curves"] = curves
    return out


def model_cases():
    cases = []
    s24, s48 = C.CHARTS["spyder24"]["cols"], C.CHARTS["spyder48_left"]["cols"]
    for cam_name, cam in CAMERAS.items():
        for chart, cols in (("spyder24", s24), ("spyder48_left", s48), ("both", s48 + s24)):
            if chart == "both" and cam_name not in ("warm_dark_flat", "noisy", "neutral"):
                continue
            meas = measured_for(cols, cam, rng=True)
            case = {"name": f"{cam_name}_{chart}", "measured": meas, "fits": [model_case(meas, m) for m in ("full", "color")]}
            ks = [(None, None), (5600.0, 25.0), (3200.0, 59.94)]
            case["advice"] = [advice_golden(meas, k, fps) for k, fps in ks]
            cmp = C.compare(case["fits"][0]["model"], meas)
            case["compare_self"] = cmp
            case["is_close"] = is_close(case["advice"][0]["facts"], TH)
            cases.append(case)
    return cases


def partial_cases():
    """Fewer patches: subsets, no grays, single gray, a target override."""
    out = []
    cam = CAMERAS["warm_dark_flat"]
    full = measured_for(C.CHARTS["spyder24"]["cols"], cam, rng=True)
    no_grays = {k: v for k, v in full.items() if not k.startswith("E")}
    one_gray = {k: v for k, v in full.items() if k in ("E3", "F1", "G3", "H5")}
    for name, meas in (("no_grays", no_grays), ("one_gray", one_gray), ("empty", {})):
        out.append({"name": name, "measured": meas,
                    "fits": [model_case(meas, m) for m in ("full", "color")] if meas else [],
                    "advice": [advice_golden(meas, None, None)],
                    "compare_self": C.compare(C.fit(meas, "full"), meas) if meas else
                    {"de": None, "exposure_stops": None, "mired_shift": None, "tint_percent": None}})
    # target override: match this camera to another camera's output
    other = measured_for(C.CHARTS["spyder24"]["cols"], CAMERAS["cool_bright"], rng=True)
    target = {k: v for k, v in other.items() if k not in ("H6", "G2")}
    out.append({"name": "target_override", "measured": full, "target": target,
                "fits": [model_case(full, m, target) for m in ("full", "color")]})
    return out


def lut_case():
    meas = measured_for(C.CHARTS["spyder24"]["cols"], CAMERAS["warm_dark_flat"], rng=True)
    model = C.fit(meas, "full")
    ident = {"mode": "full", "curves": [[(0.0, 0.0), (1.0, 1.0)]] * 3, "matrix": [[1, 0, 0], [0, 1, 0], [0, 0, 1]]}
    return {"model": model, "size": 5, "cube": cube_values(model, 5), "identity_cube": cube_values(ident, 3)}


def shot_cases():
    th = TH
    cols = C.CHARTS["spyder24"]["cols"]
    main_meas = measured_for(cols, CAMERAS["warm_dark_flat"], rng=True)
    main_model = C.fit(main_meas, "full")
    main = {"model": main_model, "measured": main_meas}
    out = []
    shots = {
        "same": CAMERAS["warm_dark_flat"],
        "brighter": camera(wb_gains(40), 1.0, 0.75, 1.0, 0.04),
        "warmer": camera(wb_gains(80), 0.7, 0.75, 1.0, 0.04),
        "greener_darker": camera(wb_gains(40, 8), 0.45, 0.75, 1.0, 0.04),
        "cooler": camera(wb_gains(0), 0.7, 0.75, 1.0, 0.04),
    }
    for name, cam in shots.items():
        meas = measured_for(cols, cam, rng=True)
        v = shot_compare(main, {"measured": meas}, th)
        kinds = []
        for r in v["reasons"]:
            if "Delta E" in r:
                kinds.append(["ColoursOff", v["de"]])
            elif "stops" in r:
                kinds.append(["Brighter" if "brighter" in r else "Darker", abs(v["stops"])])
            elif "mired" in r:
                kinds.append(["Warmer" if "warmer" in r else "Cooler", abs(v["mired"])])
            elif "light is more" in r:
                kinds.append(["MoreGreen" if "green" in r else "MoreMagenta", abs(v["tint"])])
        v["reason_kinds"] = kinds
        out.append({"name": name, "measured": meas, "verdict": v})
    empty = shot_compare(main, {"measured": {}}, th)
    out.append({"name": "empty", "measured": {}, "verdict": empty})
    return {"main_model": main_model, "main_measured": main_meas, "shots": out}


def is_close_cases():
    facts = [
        {}, {"exposure_stops": 0.2, "mired_shift": -5.0, "tint_percent": 1.0, "saturation_ratio": 1.0},
        {"exposure_stops": 0.34}, {"exposure_stops": -0.33}, {"mired_shift": 10.1}, {"tint_percent": -3.0},
        {"saturation_ratio": 0.84}, {"saturation_ratio": 1.15}, {"saturation_ratio": 0.0},
        {"white_patch": [250, 250, 250]}, {"white_patch": [251, 240, 230]}, {"white_patch": None},
    ]
    return [[f, is_close(f, TH)] for f in facts]


def image_cases():
    s24 = "spyder24"
    q1 = [(40.0, 22.0), (122.0, 30.0), (118.0, 141.0), (36.0, 133.0)]
    rot = [q1[(2 + k) % 4] for k in range(4)]          # clicked starting at BR
    rev = [q1[(1 - k) % 4] for k in range(4)]          # clicked TR first, going CCW
    # a wrong corner that still leaves every sample spot inside the frame: reads, but scores badly
    wrong_corner = [(-30.0, 22.0), (122.0, 30.0), (118.0, 141.0), (36.0, 133.0)]
    # the card partly outside the picture: whole patch centres fall off the right edge, so the read fails
    off_frame = [(90.0, 22.0), (240.0, 30.0), (236.0, 141.0), (86.0, 133.0)]
    a = image_case("perspective_warm", 160, 160, q1, s24, CAMERAS["warm_dark_flat"],
                   [q1, rot, rev, wrong_corner, off_frame], seed=5, noise=0.01)
    # chart upside down in the frame: TL of the chart is at the bottom right of the image
    q2 = [(130.0, 128.0), (40.0, 132.0), (44.0, 10.0), (126.0, 14.0)]
    b = image_case("upside_down", 170, 150, q2, s24, CAMERAS["noisy"], [q2, [q2[(k + 2) % 4] for k in range(4)]],
                   seed=9, noise=0.0)
    q3 = [(20.0, 15.0), (110.0, 12.0), (115.0, 140.0), (18.0, 146.0)]
    c = image_case("spyder48_left", 140, 160, q3, "spyder48_left", CAMERAS["cool_bright"],
                   [q3, [q3[(3 - k) % 4] for k in range(4)]], seed=13, noise=0.004)
    return [a, b, c]


def main():
    write("basics", basics())
    write("models", {"cases": model_cases() + partial_cases()})
    write("lut", lut_case())
    write("shots", shot_cases())
    write("is_close", {"thresholds": TH, "cases": is_close_cases()})
    write("images", {"cases": image_cases()})


if __name__ == "__main__":
    main()
