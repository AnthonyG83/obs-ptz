#!/usr/bin/env python3
"""Convert the YuNet face detector (OpenCV Zoo face_detection_yunet_2023mar.onnx)
into data/models/yunet.bin for the plain C++ port in src/framing/face-detect.cpp.

DEV-TIME ONLY. Nothing Python ships with the plugin; the plugin reads yunet.bin.

    python3 -m venv venv && venv/bin/pip install onnx numpy
    venv/bin/python -I tools/convert_yunet.py path/to/face_detection_yunet_2023mar.onnx \
        [data/models/yunet.bin] [--describe]

--describe prints the conv layer table used in tests/framing/yunet_graph.md.

yunet.bin format, version 1 (all integers uint32 little-endian, floats IEEE-754
float32 little-endian):

  offset size  field
  0      8     magic "PTZYUNET"
  8      4     version = 1
  12     4     tensor_count (N = 106: 53 convs x {weight, bias})
  16     4     table_offset = 64
  20     4     data_offset (first tensor's offset; multiple of 16)
  24     4     data_bytes (file size - data_offset)
  28     4     data_crc32 (zlib/IEEE CRC-32 of the data_bytes bytes at data_offset)
  32     32    sha256 of the source .onnx file (raw bytes)
  64     80*N  tensor table, one entry per tensor, in file order:
                 0  char name[48]  NUL-padded ASCII, e.g. "c00.w", "c00.b"
                 48 u32  ndim      4 for weights, 1 for biases
                 52 u32  dims[4]   weights: out_ch, in_ch/group, kh, kw; biases: out_ch,1,1,1
                 68 u32  offset    absolute byte offset of the data, multiple of 16
                 72 u32  count     number of floats (= product of dims[0..ndim))
                 76 u32  flags     bit0: ReLU follows this conv; bits 8..15: stride;
                                   bits 16..23: pad (same on all sides);
                                   bits 24..31: 1 if depthwise (group == out_ch == in_ch)
                                   (flags are set on the weight entry; 0 on biases)
  data   ...   float32 values, each tensor starting at its offset (zero padding between)

Weights are row-major exactly as in ONNX (OIHW). "cNN" numbers the Conv nodes in
graph order (Conv_0 ... Conv_77 -> c00 ... c52); tests/framing/yunet_graph.md maps each
one to its place in the network. BatchNorm is already folded into the convs in the
ONNX file, so there is nothing else to convert.
"""
import hashlib
import struct
import sys
import zlib

import numpy as np
import onnx
from onnx import numpy_helper

MAGIC = b"PTZYUNET"
VERSION = 1
ENTRY = 80
HEADER = 64


def conv_layers(model):
    g = model.graph
    inits = {t.name: numpy_helper.to_array(t).astype("<f4") for t in g.initializer}
    consumers = {}
    for n in g.node:
        for i in n.input:
            consumers.setdefault(i, []).append(n)
    layers = []
    for n in g.node:
        if n.op_type != "Conv":
            continue
        a = {x.name: onnx.helper.get_attribute_value(x) for x in n.attribute}
        w = inits[n.input[1]]
        b = inits[n.input[2]] if len(n.input) > 2 else np.zeros(w.shape[0], "<f4")
        group = a.get("group", 1)
        strides = a.get("strides", [1, 1])
        pads = a.get("pads", [0, 0, 0, 0])
        dil = a.get("dilations", [1, 1])
        assert strides[0] == strides[1] and len(set(pads)) == 1 and dil == [1, 1], n.name
        relu = any(c.op_type == "Relu" for c in consumers.get(n.output[0], []))
        depthwise = group > 1
        if depthwise:
            assert group == w.shape[0] and w.shape[1] == 1, n.name
        layers.append(
            dict(
                node=n.name,
                inp=n.input[0],
                out=n.output[0],
                w=w,
                b=b,
                group=group,
                stride=strides[0],
                pad=pads[0],
                relu=relu,
                depthwise=depthwise,
            )
        )
    return layers


def write_bin(layers, onnx_sha, path):
    tensors = []
    for i, L in enumerate(layers):
        flags = (1 if L["relu"] else 0) | (L["stride"] << 8) | (L["pad"] << 16) | ((1 if L["depthwise"] else 0) << 24)
        tensors.append((f"c{i:02d}.w", L["w"], flags))
        tensors.append((f"c{i:02d}.b", L["b"], 0))
    n = len(tensors)
    off = HEADER + ENTRY * n
    off = (off + 15) & ~15
    data_offset = off
    table = b""
    blobs = []
    for name, arr, flags in tensors:
        dims = list(arr.shape) + [1] * (4 - arr.ndim)
        table += struct.pack("<48sI4IIII", name.encode(), arr.ndim, *dims, off, arr.size, flags)
        raw = arr.astype("<f4").tobytes()
        pad = (-len(raw)) & 15
        blobs.append(raw + b"\0" * pad)
        off += len(raw) + pad
    data = b"".join(blobs)
    header = struct.pack("<8sIIIIII32s", MAGIC, VERSION, n, HEADER, data_offset, len(data), zlib.crc32(data), onnx_sha)
    assert len(header) == HEADER
    gap = b"\0" * (data_offset - HEADER - len(table))
    with open(path, "wb") as f:
        f.write(header + table + gap + data)
    return n, data_offset + len(data)


def describe(layers):
    print("| conv | ONNX node | input | output | weight (O,I/g,kh,kw) | stride | pad | group | ReLU |")
    print("|---|---|---|---|---|---|---|---|---|")
    for i, L in enumerate(layers):
        print(
            f"| c{i:02d} | {L['node']} | {L['inp']} | {L['out']} | {list(L['w'].shape)} | {L['stride']} | "
            f"{L['pad']} | {L['group']} | {'yes' if L['relu'] else 'no'} |"
        )


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    if not args:
        print(__doc__)
        return 2
    src = args[0]
    dst = args[1] if len(args) > 1 else "data/models/yunet.bin"
    with open(src, "rb") as f:
        raw = f.read()
    sha = hashlib.sha256(raw).digest()
    model = onnx.load_from_string(raw)
    layers = conv_layers(model)
    assert len(layers) == 53, len(layers)
    if "--describe" in argv:
        describe(layers)
    n, size = write_bin(layers, sha, dst)
    print(f"wrote {dst}: {n} tensors, {size} bytes, onnx sha256 {sha.hex()}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
