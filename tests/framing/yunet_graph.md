# YuNet (face_detection_yunet_2023mar) - graph for the C++ port

Source: `face_detection_yunet_2023mar.onnx`, OpenCV Zoo (see `data/models/NOTICE.md`),
ONNX IR 6, opset 11, exported by PyTorch 1.7. 53,121 float32 parameters, BatchNorm
already folded into the convolutions. Weights for the port: `data/models/yunet.bin`
(`tools/convert_yunet.py`, format in its docstring and in the contract below).

Op counts: Conv 53, Relu 15, Transpose 12, Reshape 12, Sigmoid 6, MaxPool 4,
Resize 2, Add 2. Nothing else (no BatchNorm, no Concat, no Softmax).

The file declares a fixed input `input` float32 `[1, 3, 640, 640]`, but every op is
size-agnostic (the Reshapes use `[1, -1, C]`), so the port runs any H, W that are
multiples of 32 (the golden data runs 160x160 up to 480x384). Recommended runtime size:
the frame scaled to 320 px wide, height = round(320*h/w), padded to a multiple of 32
(1280x720 -> 320x180 -> 320x192: ~52 M multiply-adds; 640x640 is ~344 M).

## Input

`[1, 3, H, W]` float32, **B, G, R planes** (trained on OpenCV BGR images), values
0..255, no mean subtraction, no scaling. The picture is placed top-left and the
remaining right/bottom rows/columns (up to the next multiple of 32) are **zero**.

## Notation

`C x H x W` per tensor (batch 1). `/n` means the input H and W divided by n.
- **conv1x1 a->b**: pointwise convolution, weight `[b, a, 1, 1]`, bias `[b]`, no padding.
- **dw3x3 c**: depthwise 3x3 convolution, group = c, weight `[c, 1, 3, 3]`, bias `[c]`,
  stride 1, zero padding 1 on all sides.
- **conv3x3**: dense 3x3 convolution (only c00, and the 1-channel head convs).
- `+ReLU`: max(x, 0) applied to that conv's output.
- Every block below is "conv1x1 (no activation) then dw3x3 + ReLU" unless stated.
- All convs have a bias; dilation 1 everywhere.

## Backbone

| step | op | in -> out | shape out | ONNX tensor |
|---|---|---|---|---|
| c00 | conv3x3 3->16, **stride 2**, pad 1, +ReLU | input -> 184 | 16 x /2 | 184 |
| c01, c02 | conv1x1 16->16; dw3x3 16 +ReLU | 184 -> 188 | 16 x /2 | 188 |
| pool | MaxPool 2x2 stride 2, no pad, floor | 188 -> 189 | 16 x /4 | 189 |
| c03, c04 | conv1x1 16->16; dw3x3 16 +ReLU | 189 -> 193 | 16 x /4 | 193 |
| c05, c06 | conv1x1 16->32; dw3x3 32 +ReLU | 193 -> 197 | 32 x /4 | 197 |
| c07, c08 | conv1x1 32->32; dw3x3 32 +ReLU | 197 -> 201 | 32 x /4 | 201 |
| c09, c10 | conv1x1 32->64; dw3x3 64 +ReLU | 201 -> 205 | 64 x /4 | 205 |
| pool | MaxPool 2x2 s2 | 205 -> 206 | 64 x /8 | 206 |
| c11, c12 | conv1x1 64->64; dw3x3 64 +ReLU | 206 -> 210 | 64 x /8 | 210 |
| c13, c14 | conv1x1 64->64; dw3x3 64 +ReLU | 210 -> 214 | 64 x /8 | **214 (P3)** |
| pool | MaxPool 2x2 s2 | 214 -> 215 | 64 x /16 | 215 |
| c15, c16 | conv1x1 64->64; dw3x3 64 +ReLU | 215 -> 219 | 64 x /16 | 219 |
| c17, c18 | conv1x1 64->64; dw3x3 64 +ReLU | 219 -> 223 | 64 x /16 | **223 (P4)** |
| pool | MaxPool 2x2 s2 | 223 -> 224 | 64 x /32 | 224 |
| c19, c20 | conv1x1 64->64; dw3x3 64 +ReLU | 224 -> 228 | 64 x /32 | 228 |
| c21, c22 | conv1x1 64->64; dw3x3 64 +ReLU | 228 -> 232 | 64 x /32 | **232 (P5)** |

## Neck (top-down)

| step | op | in -> out | shape out |
|---|---|---|---|
| c23, c24 | conv1x1 64->64; dw3x3 64 +ReLU | 232 -> **236 (N5, stride 32)** | 64 x /32 |
| up | Resize nearest x2 (asymmetric, floor): `out[y][x] = in[y/2][x/2]` | 236 -> 241 | 64 x /16 |
| add | 223 + 241 (element-wise) | -> 242 | 64 x /16 |
| c25, c26 | conv1x1 64->64; dw3x3 64 +ReLU | 242 -> **246 (N4, stride 16)** | 64 x /16 |
| up | Resize nearest x2 | 246 -> 251 | 64 x /8 |
| add | 214 + 251 | -> 252 | 64 x /8 |
| c27, c28 | conv1x1 64->64; dw3x3 64 +ReLU | 252 -> **256 (N3, stride 8)** | 64 x /8 |

(The Resize "scales" input is `[1, 1, 2, 2]`; "roi" is empty. Because H, W are
multiples of 32 the upsampled size always equals the skip tensor's size.)

## Heads (no ReLU anywhere in the heads)

Each head = conv1x1 64->C, then a 3x3 conv with group = C (C = 1: a plain 1-channel
3x3 conv; same thing as depthwise), stride 1, pad 1. Then NCHW -> NHWC transpose and
reshape to `[1, (H/s)*(W/s), C]` (row-major over cells: idx = r*cols + c, channel last).
Sigmoid only on cls and obj.

| level | feature | cls (C=1, sigmoid) | bbox (C=4) | obj (C=1, sigmoid) | kps (C=10) |
|---|---|---|---|---|---|
| stride 8 | 256 | c29 -> c30 -> `cls_8` | c35 -> c36 -> `bbox_8` | c41 -> c42 -> `obj_8` | c47 -> c48 -> `kps_8` |
| stride 16 | 246 | c31 -> c32 -> `cls_16` | c37 -> c38 -> `bbox_16` | c43 -> c44 -> `obj_16` | c49 -> c50 -> `kps_16` |
| stride 32 | 236 | c33 -> c34 -> `cls_32` | c39 -> c40 -> `bbox_32` | c45 -> c46 -> `obj_32` | c51 -> c52 -> `kps_32` |

Graph outputs (order used by OpenCV and by the golden `.out.bin` files):
`cls_8 cls_16 cls_32 obj_8 obj_16 obj_32 bbox_8 bbox_16 bbox_32 kps_8 kps_16 kps_32`.
At 640x640: 6400 / 1600 / 400 cells.

## Decoding (OpenCV FaceDetectorYN::postProcess, 2023mar)

For each stride s in (8, 16, 32), cols = padW/s, rows = padH/s, cell (r, c),
idx = r*cols + c:

    score = sqrt(clamp(cls[idx], 0, 1) * clamp(obj[idx], 0, 1));  skip if < threshold
    cx = (c + bbox[idx*4+0]) * s        cy = (r + bbox[idx*4+1]) * s
    w  = exp(bbox[idx*4+2]) * s         h  = exp(bbox[idx*4+3]) * s
    x  = cx - w/2                       y  = cy - h/2
    landmark n (0..4) = ((kps[idx*10+2n] + c) * s, (kps[idx*10+2n+1] + r) * s)

Landmark order: right eye, left eye, nose tip, right mouth corner, left mouth corner
(from the subject's point of view; i.e. landmark 0 is on the image left).
Then: stable sort by score descending (stride 8 cells first, then 16, then 32, row-major),
keep the best top_k = 5000, greedy NMS with IoU threshold 0.3 (keep a box unless its
IoU with an already kept box is > 0.3), float IoU on (x, y, w, h). Coordinates are
pixels of the padded network input = pixels of the scaled picture (padding is only
right/bottom); divide by the *unpadded* scaled width/height for frame fractions.
Boxes are not clamped and may extend slightly outside the picture.

Default thresholds: score 0.6 for `FaceDetector::detect()` (OpenCV's own default is
0.9), NMS 0.3, top_k 5000.

## Conv layer table (from `tools/convert_yunet.py --describe`)

`cNN` = Nth Conv node in graph order = tensors `cNN.w` / `cNN.b` in yunet.bin.

| conv | ONNX node | input | output | weight (O,I/g,kh,kw) | stride | pad | group | ReLU |
|---|---|---|---|---|---|---|---|---|
| c00 | Conv_0 | input | 419 | [16, 3, 3, 3] | 2 | 1 | 1 | yes |
| c01 | Conv_2 | 184 | 185 | [16, 16, 1, 1] | 1 | 0 | 1 | no |
| c02 | Conv_3 | 185 | 422 | [16, 1, 3, 3] | 1 | 1 | 16 | yes |
| c03 | Conv_6 | 189 | 190 | [16, 16, 1, 1] | 1 | 0 | 1 | no |
| c04 | Conv_7 | 190 | 425 | [16, 1, 3, 3] | 1 | 1 | 16 | yes |
| c05 | Conv_9 | 193 | 194 | [32, 16, 1, 1] | 1 | 0 | 1 | no |
| c06 | Conv_10 | 194 | 428 | [32, 1, 3, 3] | 1 | 1 | 32 | yes |
| c07 | Conv_12 | 197 | 198 | [32, 32, 1, 1] | 1 | 0 | 1 | no |
| c08 | Conv_13 | 198 | 431 | [32, 1, 3, 3] | 1 | 1 | 32 | yes |
| c09 | Conv_15 | 201 | 202 | [64, 32, 1, 1] | 1 | 0 | 1 | no |
| c10 | Conv_16 | 202 | 434 | [64, 1, 3, 3] | 1 | 1 | 64 | yes |
| c11 | Conv_19 | 206 | 207 | [64, 64, 1, 1] | 1 | 0 | 1 | no |
| c12 | Conv_20 | 207 | 437 | [64, 1, 3, 3] | 1 | 1 | 64 | yes |
| c13 | Conv_22 | 210 | 211 | [64, 64, 1, 1] | 1 | 0 | 1 | no |
| c14 | Conv_23 | 211 | 440 | [64, 1, 3, 3] | 1 | 1 | 64 | yes |
| c15 | Conv_26 | 215 | 216 | [64, 64, 1, 1] | 1 | 0 | 1 | no |
| c16 | Conv_27 | 216 | 443 | [64, 1, 3, 3] | 1 | 1 | 64 | yes |
| c17 | Conv_29 | 219 | 220 | [64, 64, 1, 1] | 1 | 0 | 1 | no |
| c18 | Conv_30 | 220 | 446 | [64, 1, 3, 3] | 1 | 1 | 64 | yes |
| c19 | Conv_33 | 224 | 225 | [64, 64, 1, 1] | 1 | 0 | 1 | no |
| c20 | Conv_34 | 225 | 449 | [64, 1, 3, 3] | 1 | 1 | 64 | yes |
| c21 | Conv_36 | 228 | 229 | [64, 64, 1, 1] | 1 | 0 | 1 | no |
| c22 | Conv_37 | 229 | 452 | [64, 1, 3, 3] | 1 | 1 | 64 | yes |
| c23 | Conv_39 | 232 | 233 | [64, 64, 1, 1] | 1 | 0 | 1 | no |
| c24 | Conv_40 | 233 | 455 | [64, 1, 3, 3] | 1 | 1 | 64 | yes |
| c25 | Conv_45 | 242 | 243 | [64, 64, 1, 1] | 1 | 0 | 1 | no |
| c26 | Conv_46 | 243 | 458 | [64, 1, 3, 3] | 1 | 1 | 64 | yes |
| c27 | Conv_51 | 252 | 253 | [64, 64, 1, 1] | 1 | 0 | 1 | no |
| c28 | Conv_52 | 253 | 461 | [64, 1, 3, 3] | 1 | 1 | 64 | yes |
| c29 | Conv_54 | 256 | 257 | [1, 64, 1, 1] | 1 | 0 | 1 | no |
| c30 | Conv_55 | 257 | 258 | [1, 1, 3, 3] | 1 | 1 | 1 | no |
| c31 | Conv_56 | 246 | 259 | [1, 64, 1, 1] | 1 | 0 | 1 | no |
| c32 | Conv_57 | 259 | 260 | [1, 1, 3, 3] | 1 | 1 | 1 | no |
| c33 | Conv_58 | 236 | 261 | [1, 64, 1, 1] | 1 | 0 | 1 | no |
| c34 | Conv_59 | 261 | 262 | [1, 1, 3, 3] | 1 | 1 | 1 | no |
| c35 | Conv_60 | 256 | 263 | [4, 64, 1, 1] | 1 | 0 | 1 | no |
| c36 | Conv_61 | 263 | 264 | [4, 1, 3, 3] | 1 | 1 | 4 | no |
| c37 | Conv_62 | 246 | 265 | [4, 64, 1, 1] | 1 | 0 | 1 | no |
| c38 | Conv_63 | 265 | 266 | [4, 1, 3, 3] | 1 | 1 | 4 | no |
| c39 | Conv_64 | 236 | 267 | [4, 64, 1, 1] | 1 | 0 | 1 | no |
| c40 | Conv_65 | 267 | 268 | [4, 1, 3, 3] | 1 | 1 | 4 | no |
| c41 | Conv_66 | 256 | 269 | [1, 64, 1, 1] | 1 | 0 | 1 | no |
| c42 | Conv_67 | 269 | 270 | [1, 1, 3, 3] | 1 | 1 | 1 | no |
| c43 | Conv_68 | 246 | 271 | [1, 64, 1, 1] | 1 | 0 | 1 | no |
| c44 | Conv_69 | 271 | 272 | [1, 1, 3, 3] | 1 | 1 | 1 | no |
| c45 | Conv_70 | 236 | 273 | [1, 64, 1, 1] | 1 | 0 | 1 | no |
| c46 | Conv_71 | 273 | 274 | [1, 1, 3, 3] | 1 | 1 | 1 | no |
| c47 | Conv_72 | 256 | 275 | [10, 64, 1, 1] | 1 | 0 | 1 | no |
| c48 | Conv_73 | 275 | 276 | [10, 1, 3, 3] | 1 | 1 | 10 | no |
| c49 | Conv_74 | 246 | 277 | [10, 64, 1, 1] | 1 | 0 | 1 | no |
| c50 | Conv_75 | 277 | 278 | [10, 1, 3, 3] | 1 | 1 | 10 | no |
| c51 | Conv_76 | 236 | 279 | [10, 64, 1, 1] | 1 | 0 | 1 | no |
| c52 | Conv_77 | 279 | 280 | [10, 1, 3, 3] | 1 | 1 | 10 | no |

## Golden data

`tests/framing/gen_golden.py` (onnxruntime, graph optimisations off, 1 thread) writes
`tests/framing/golden/`: per case a `.ppm` (exact network-size RGB input) and a
`.out.bin` (the 12 raw outputs, float32 LE, concatenated in the order above), plus
`manifest.json` with shapes, byte offsets and the decoded faces (pixel boxes, `frac`
boxes, score, landmarks, stride, cell). Suggested tolerances (in the manifest):
raw outputs |a-b| <= 2e-3 + 2e-3*|b|, boxes 0.5 px, scores 2e-3.

`manifest.txt` repeats what the C++ test needs as plain text (format in the
docstring of `gen_golden.py`): a `case` line, a `counts` line (float count of each
of the 12 tensors in output order, so byte offsets are running sums x 4) and one
`face` line per decoded face (x y w h score + 10 landmark coords, pixels of the
unpadded network input). The `.ppm` files are already at network size: feed them
to `FaceDetector::preprocess()` + `runNetwork()` + `decode()` directly (or to
`detect(img, 0.6f, width)`, which then does not rescale).

Re-generate (dev time only; Python never ships):

    python3 -m venv venv && venv/bin/pip install onnx numpy onnxruntime pillow
    venv/bin/python -I tests/framing/gen_golden.py face_detection_yunet_2023mar.onnx [--photos DIR]

(generated with onnxruntime 1.32.0, onnx 1.23.2, numpy 2.5.5; without `--photos` the
photo `.ppm` files already in `golden/` are reused, so the output is byte-identical.)

| case | size (pad) | faces at 0.6 |
|---|---|---|
| gradient_320x240 | 320x240 (320x256) | 0 |
| noise_160x160 | 160x160 | 0 |
| checker_200x150 | 200x150 (224x160) - tests padding | 0 |
| ochoa_256x320 | 256x320 - one portrait | 1 |
| exp64_320x256 | 320x256 - group of 7 | 7 |
| exp64_480x384 | 480x384 - same group, larger | 7 |
