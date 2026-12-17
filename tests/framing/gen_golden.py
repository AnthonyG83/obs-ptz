#!/usr/bin/env python3
"""Golden data for the YuNet C++ port (tests/framing/test_face_detect.cpp).

DEV-TIME ONLY: needs onnx, numpy, onnxruntime (and pillow only with --photos).

    venv/bin/python -I tests/framing/gen_golden.py path/to/face_detection_yunet_2023mar.onnx \
        [--photos DIR]

Writes tests/framing/golden/:
  <case>.ppm      the exact network input picture: binary PPM (P6, maxval 255, RGB)
  <case>.out.bin  the 12 raw ONNX outputs concatenated, float32 little-endian, in the
                  order of manifest.json "outputs" (cls_8 cls_16 cls_32 obj_8 obj_16
                  obj_32 bbox_8 bbox_16 bbox_32 kps_8 kps_16 kps_32)
  manifest.json   per case: size, padded size, output shapes and byte offsets, and the
                  decoded faces (see decode() below)
  manifest.txt    the same facts as plain text for the C++ test (no JSON parser needed):
                    line 1: "yunet-golden 1 <score_threshold> <nms_threshold> <top_k>"
                    "tol <raw_abs> <raw_rel> <box_px> <score>"
                    per case:
                    "case <name> <width> <height> <pad_width> <pad_height> <n_faces>"
                    "counts <12 float counts, in output order>"
                    n_faces x "face <x> <y> <w> <h> <score> <10 landmark coords x0 y0 .. x4 y4>"
                  face values are PIXELS of the unpadded network-input picture (divide
                  by width/height for the fractions FaceDetector::detect() returns),
                  score-sorted after NMS, exactly as in manifest.json

Pre-processing (what the C++ port must do with a picture already at network size):
  1. channels B, G, R (the network was trained on OpenCV BGR images), float 0..255,
     no mean / no scale, planar NCHW;
  2. zero-pad on the right and bottom to pad_w = ceil(w/32)*32, pad_h = ceil(h/32)*32.

The synthetic cases are generated here from fixed formulas / a fixed seed. The photo
cases are NASA portraits (public domain, see golden/PHOTOS.md); with --photos DIR they
are re-made from DIR/ochoa.jpg and DIR/exp64.jpg (Pillow, BILINEAR resize), otherwise
the .ppm files already in golden/ are used as they are.
"""
import json
import math
import os
import sys

import numpy as np
import onnx
import onnxruntime as ort

HERE = os.path.dirname(os.path.abspath(__file__))
GOLDEN = os.path.join(HERE, "golden")
OUTPUTS = [f"{k}_{s}" for k in ("cls", "obj", "bbox", "kps") for s in (8, 16, 32)]
STRIDES = (8, 16, 32)
SCORE_THRESHOLD = 0.6  # FaceDetector::detect() default min_score
NMS_THRESHOLD = 0.3  # OpenCV FaceDetectorYN default
TOP_K = 5000  # OpenCV FaceDetectorYN default (best TOP_K candidates go into NMS)


def write_ppm(path, rgb):
    h, w, _ = rgb.shape
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (w, h))
        f.write(np.ascontiguousarray(rgb, dtype=np.uint8).tobytes())


def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    parts = data.split(maxsplit=4)
    assert parts[0] == b"P6" and parts[3] == b"255", path
    w, h = int(parts[1]), int(parts[2])
    pix = np.frombuffer(parts[4][: w * h * 3], np.uint8)
    return pix.reshape(h, w, 3)


def synth_cases():
    cases = {}
    # Smooth gradients: exercises every layer with non-trivial, non-random values
    w, h = 320, 240
    x = np.arange(w)[None, :].repeat(h, 0)
    y = np.arange(h)[:, None].repeat(w, 1)
    r = (x * 255) // (w - 1)
    g = (y * 255) // (h - 1)
    b = (x + 2 * y) % 256
    cases["gradient_320x240"] = np.stack([r, g, b], -1).astype(np.uint8)
    # Seeded noise
    rng = np.random.default_rng(20261216)
    cases["noise_160x160"] = rng.integers(0, 256, (160, 160, 3), dtype=np.uint8)
    # Size that is not a multiple of 32 (pads to 224x160), hard edges
    w, h = 200, 150
    x = np.arange(w)[None, :].repeat(h, 0)
    y = np.arange(h)[:, None].repeat(w, 1)
    chk = (((x // 13) + (y // 11)) % 2) * 200 + 25
    cases["checker_200x150"] = np.stack([chk, 255 - chk, (chk // 2) + 64], -1).astype(np.uint8)
    return cases


def photo_cases(photos_dir):
    names = {
        "ochoa_256x320": ("ochoa.jpg", (256, 320)),
        "exp64_320x256": ("exp64.jpg", (320, 256)),
        "exp64_480x384": ("exp64.jpg", (480, 384)),
    }
    cases = {}
    if photos_dir:
        from PIL import Image

        for case, (fn, size) in names.items():
            img = Image.open(os.path.join(photos_dir, fn)).convert("RGB").resize(size, Image.BILINEAR)
            cases[case] = np.asarray(img, dtype=np.uint8)
    else:
        for case in names:
            p = os.path.join(GOLDEN, case + ".ppm")
            if os.path.exists(p):
                cases[case] = read_ppm(p)
    return cases


def session(onnx_path):
    m = onnx.load(onnx_path)
    # The file declares a fixed 1x3x640x640 input; every op is size-agnostic (the
    # Reshapes use -1), so let the height and width float
    dims = m.graph.input[0].type.tensor_type.shape.dim
    dims[2].dim_param = "H"
    dims[3].dim_param = "W"
    for o in m.graph.output:
        o.type.tensor_type.shape.dim[1].dim_param = "N"
    del m.graph.value_info[:]
    so = ort.SessionOptions()
    so.log_severity_level = 3
    so.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    so.intra_op_num_threads = 1
    return ort.InferenceSession(m.SerializeToString(), so, providers=["CPUExecutionProvider"])


def preprocess(rgb):
    h, w, _ = rgb.shape
    pw, ph = int(math.ceil(w / 32) * 32), int(math.ceil(h / 32) * 32)
    blob = np.zeros((1, 3, ph, pw), np.float32)
    blob[0, :, :h, :w] = rgb[:, :, ::-1].transpose(2, 0, 1).astype(np.float32)  # BGR planes
    return blob, pw, ph


def iou(a, b):
    ax2, ay2, bx2, by2 = a[0] + a[2], a[1] + a[3], b[0] + b[2], b[1] + b[3]
    iw = max(0.0, min(ax2, bx2) - max(a[0], b[0]))
    ih = max(0.0, min(ay2, by2) - max(a[1], b[1]))
    inter = iw * ih
    union = a[2] * a[3] + b[2] * b[3] - inter
    return inter / union if union > 0 else 0.0


def decode(outs, pw, ph):
    """OpenCV FaceDetectorYN::postProcess (2023mar model), float boxes:
    per stride s, cell (r, c), idx = r*cols + c with cols = pad_w/s:
      score = sqrt(clamp(cls,0,1) * clamp(obj,0,1)); skip if < SCORE_THRESHOLD
      cx = (c + bbox[0]) * s, cy = (r + bbox[1]) * s, w = exp(bbox[2]) * s, h = exp(bbox[3]) * s
      x = cx - w/2, y = cy - h/2
      landmark n: ((kps[2n] + c) * s, (kps[2n+1] + r) * s)
    then sort by score (descending, stable, stride 8 cells first then 16 then 32), keep the
    first TOP_K, greedy NMS: keep a box unless its IoU with an already kept box is
    > NMS_THRESHOLD. Pixels of the padded input (= pixels of the unpadded picture: the
    padding is only on the right/bottom). Not clamped to the picture."""
    cands = []
    for si, s in enumerate(STRIDES):
        cols, rows = pw // s, ph // s
        cls = outs[f"cls_{s}"].reshape(-1)
        obj = outs[f"obj_{s}"].reshape(-1)
        bb = outs[f"bbox_{s}"].reshape(-1, 4)
        kp = outs[f"kps_{s}"].reshape(-1, 10)
        assert cls.size == rows * cols
        for r in range(rows):
            for c in range(cols):
                i = r * cols + c
                score = math.sqrt(min(max(float(cls[i]), 0.0), 1.0) * min(max(float(obj[i]), 0.0), 1.0))
                if score < SCORE_THRESHOLD:
                    continue
                cx = (c + float(bb[i, 0])) * s
                cy = (r + float(bb[i, 1])) * s
                w = math.exp(float(bb[i, 2])) * s
                h = math.exp(float(bb[i, 3])) * s
                lm = []
                for n in range(5):
                    lm += [(float(kp[i, 2 * n]) + c) * s, (float(kp[i, 2 * n + 1]) + r) * s]
                cands.append(dict(box=[cx - w / 2, cy - h / 2, w, h], score=score, landmarks=lm, stride=s, cell=[r, c]))
    cands.sort(key=lambda f: -f["score"])  # Python sort is stable
    cands = cands[:TOP_K]
    kept = []
    for f in cands:
        if all(iou(f["box"], k["box"]) <= NMS_THRESHOLD for k in kept):
            kept.append(f)
    return kept


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    if not args:
        print(__doc__)
        return 2
    photos = None
    if "--photos" in argv:
        photos = argv[argv.index("--photos") + 1]
        args = [a for a in args if a != photos]
    sess = session(args[0])
    os.makedirs(GOLDEN, exist_ok=True)
    cases = synth_cases()
    cases.update(photo_cases(photos))
    manifest = dict(
        model="face_detection_yunet_2023mar.onnx",
        model_sha256="8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4",
        preprocess="BGR planes, float 0..255, NCHW, zero pad right/bottom to multiples of 32",
        outputs=OUTPUTS,
        score_threshold=SCORE_THRESHOLD,
        nms_threshold=NMS_THRESHOLD,
        top_k=TOP_K,
        tolerance=dict(raw_abs=2e-3, raw_rel=2e-3, box_px=0.5, score=2e-3),
        cases=[],
    )
    for name, rgb in cases.items():
        write_ppm(os.path.join(GOLDEN, name + ".ppm"), rgb)
        blob, pw, ph = preprocess(rgb)
        res = sess.run(OUTPUTS, {"input": blob})
        outs = dict(zip(OUTPUTS, res))
        off = 0
        table = []
        with open(os.path.join(GOLDEN, name + ".out.bin"), "wb") as f:
            for k in OUTPUTS:
                a = np.ascontiguousarray(outs[k], dtype="<f4")
                f.write(a.tobytes())
                table.append(dict(name=k, shape=list(a.shape), offset=off, count=int(a.size)))
                off += a.nbytes
        faces = decode(outs, pw, ph)
        h, w, _ = rgb.shape
        for fc in faces:
            x, y, bw, bh = fc["box"]
            fc["frac"] = [x / w, y / h, bw / w, bh / h]
        manifest["cases"].append(
            dict(
                name=name,
                width=w,
                height=h,
                pad_width=pw,
                pad_height=ph,
                ppm=name + ".ppm",
                out=name + ".out.bin",
                out_bytes=off,
                tensors=table,
                faces=faces,
            )
        )
        print(f"{name}: {w}x{h} pad {pw}x{ph}, {len(faces)} faces", file=sys.stderr)
    with open(os.path.join(GOLDEN, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=1)
        f.write("\n")
    with open(os.path.join(GOLDEN, "manifest.txt"), "w") as f:
        f.write(f"yunet-golden 1 {SCORE_THRESHOLD} {NMS_THRESHOLD} {TOP_K}\n")
        t = manifest["tolerance"]
        f.write(f"tol {t['raw_abs']} {t['raw_rel']} {t['box_px']} {t['score']}\n")
        for c in manifest["cases"]:
            f.write(f"case {c['name']} {c['width']} {c['height']} {c['pad_width']} {c['pad_height']} {len(c['faces'])}\n")
            f.write("counts " + " ".join(str(x["count"]) for x in c["tensors"]) + "\n")
            for fc in c["faces"]:
                vals = list(fc["box"]) + [fc["score"]] + list(fc["landmarks"])
                f.write("face " + " ".join(f"{v:.6f}" for v in vals) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
