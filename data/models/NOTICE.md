# Third-party model: YuNet face detector

`yunet.bin` holds the weights of the YuNet face detector, converted from the ONNX
file published in the OpenCV Zoo. It is used by the PTZ Controls automatic framing
feature (`src/framing/face-detect.cpp`, a plain C++ port; no ONNX Runtime or OpenCV
ships with the plugin).

- Model: `face_detection_yunet_2023mar.onnx` (YuNet v2, 2023 March)
- Source: https://github.com/opencv/opencv_zoo/tree/main/models/face_detection_yunet
  (file URL: https://github.com/opencv/opencv_zoo/raw/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx)
- Last commit touching the file: `f12e12798e8314f7c074a6656816c048dcc95b7a`
  (2023-06-06, "update yunet to v2 (#151)"); fetched 2026-12-16 from `main` at
  `48b10fa505aeb51fbd127fc60a5c660040e823b7`
- SHA-256 of the ONNX file: `8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4`
  (232,589 bytes)
- SHA-256 of `yunet.bin` (format version 1, written by `tools/convert_yunet.py`):
  `a3d16be639002f764fb90104261887feb39c9dcb2b93d261ca9b6e5c09619590`
- Licence: MIT, Copyright (c) 2020 Shiqi Yu - full text in `LICENSE-yunet.txt`
  (copied from `models/face_detection_yunet/LICENSE` in the OpenCV Zoo repository)
- Paper: W. Wu, H. Peng, S. Yu, "YuNet: A Tiny Millisecond-level Face Detector",
  Machine Intelligence Research, 2023.

The conversion only re-packs the float32 weights (BatchNorm was already folded into
the convolutions in the ONNX file); no values are changed. To re-create it:

    python3 -m venv venv && venv/bin/pip install onnx numpy
    venv/bin/python -I tools/convert_yunet.py face_detection_yunet_2023mar.onnx data/models/yunet.bin
