#!/usr/bin/env python3
"""Reference forward pass of the upscaler model: the golden output to check the NPU and GPU paths against.

The model is small enough to run in numpy, and doing so catches the mistakes that are expensive to find on the device:
a wrong [out][in] weight order, a forgotten ReLU, the zero point applied on the wrong side, or a channel layout that
only looks right. The reference reproduces the quantisation of the graph (uint8 activations at scale 1/255, weights at
2/255 with offset 128, output offset 128), so its numbers are comparable with what the NPU or the GPU writes.

Usage:
  uv run --with numpy python tools/npu_ref.py --weights /tmp/weights.bin --input in.ppm --out /tmp/ref
  uv run --with numpy python tools/npu_ref.py --weights /tmp/weights.bin --size 64 --step --out /tmp/ref
"""

import argparse
import json
import struct

import numpy as np


def load_weights(path: str):
    with open(path, "rb") as f:
        blob = f.read()
    with open(path + ".json", encoding="utf-8") as f:
        meta = json.load(f)
    layers = []
    off = 0
    for layer in meta["layers"]:
        n = layer["bytes"] // 2
        half = np.frombuffer(blob[off:off + layer["bytes"]], dtype="<f2").astype(np.float32)
        off += layer["bytes"]
        w = half.reshape(layer["out_channels"], layer["in_channels"], 3, 3)
        layers.append({"name": layer["name"], "w": w, "relu": layer["name"] != "conv_last"})
    return layers, meta


def read_ppm(path: str) -> np.ndarray:
    with open(path, "rb") as f:
        data = f.read()
    # P6 binary PPM, the only format the helper writes.
    assert data[:2] == b"P6", "expected a binary PPM (P6)"
    parts = data.split(b"\n", 3)
    width, height = map(int, parts[1].split())
    pixels = np.frombuffer(parts[3], dtype=np.uint8).reshape(height, width, 3).astype(np.float32) / 255.0
    rgba = np.ones((height, width, 4), dtype=np.float32)
    rgba[..., :3] = pixels
    return rgba


def write_ppm(path: str, image: np.ndarray) -> None:
    h, w, _ = image.shape
    rgb = np.clip(image[..., :3] * 255.0, 0, 255).astype(np.uint8)
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (w, h))
        f.write(rgb.tobytes())


def synthetic(size: int, step: bool) -> np.ndarray:
    """A test frame with flat areas, a sharp edge and a gradient: a correct sharpen residual is zero in the flat areas
    and a ring at the edge, which is easy to read in the stats."""
    y, x = np.mgrid[0:size, 0:size].astype(np.float32)
    img = np.zeros((size, size, 4), dtype=np.float32)
    img[..., 3] = 1.0
    if step:
        step_value = np.where(x < size // 2, 0.25, 0.75)[..., None]  # [h][w][1]
        img[..., :3] = np.repeat(step_value, 3, axis=2)
    else:
        img[..., 0] = x / max(size - 1, 1)
        img[..., 1] = y / max(size - 1, 1)
        img[..., 2] = 0.5
    return img


def conv3x3(x: np.ndarray, w: np.ndarray) -> np.ndarray:
    """x: [h][w][in], w: [out][in][3][3] -> [h][w][out], zero padding, as the graph's pad_amount 1."""
    h, wd, cin = x.shape
    cout = w.shape[0]
    padded = np.zeros((h + 2, wd + 2, cin), dtype=np.float32)
    padded[1:-1, 1:-1, :] = x
    out = np.zeros((h, wd, cout), dtype=np.float32)
    for ky in range(3):
        for kx in range(3):
            patch = padded[ky:ky + h, kx:kx + wd, :]  # [h][w][in]
            out += np.einsum("hwi,oi->hwo", patch, w[:, :, ky, kx])
    return out


def quantize_act(a: np.ndarray) -> np.ndarray:
    q = np.clip(np.rint(a * 255.0), 0, 255)
    return q / 255.0


def main() -> int:
    ap = argparse.ArgumentParser(description="Reference forward pass of the upscaler model")
    ap.add_argument("--weights", required=True, help="the .bin written by tools/npu_weights.py --export-fp16")
    ap.add_argument("--input", help="binary PPM (P6) frame; omitted = a synthetic test frame")
    ap.add_argument("--size", type=int, default=64, help="size of the synthetic frame")
    ap.add_argument("--step", action="store_true", help="synthetic frame is a step edge instead of a gradient")
    ap.add_argument("--out", help="prefix for the outputs: <prefix>_input.ppm, <prefix>_residual.ppm, <prefix>_residual.npy")
    ap.add_argument("--quantize", action="store_true", default=True, help="emulate the graph's uint8 quantisation")
    args = ap.parse_args()

    layers, meta = load_weights(args.weights)
    frame = read_ppm(args.input) if args.input else synthetic(args.size, args.step)
    print(f"input {frame.shape[1]}x{frame.shape[0]}, layers: " + ", ".join(
        f"{l['name']} {l['w'].shape[0]}x{l['w'].shape[1]}" for l in layers))

    x = frame
    for i, layer in enumerate(layers):
        x = conv3x3(x, layer["w"])
        last = i == len(layers) - 1
        # Intermediate activations are unsigned (scale 1/255, offset 0) and clipped by the ReLU that follows; the last
        # layer is the residual, signed around the zero point 128, so it must not go through the unsigned encoding.
        if args.quantize and not last:
            x = quantize_act(x)
        if layer["relu"] and not last:
            x = np.maximum(x, 0.0)

    # The residual is the last layer's 16 channels, quantised around the zero point 128 exactly as the graph's output.
    q = np.clip(np.rint(x * 255.0) + 128, 0, 255)
    residual = (q - 128.0) / 255.0

    h, w, c = residual.shape
    print(f"output {w}x{h}x{c}")
    print(f"residual: min {residual.min():+.4f} max {residual.max():+.4f} mean {residual.mean():+.5f} "
          f"nonzero {np.count_nonzero(np.abs(residual) > 1e-4) / residual.size * 100:.1f}%")

    if args.out:
        write_ppm(args.out + "_input.ppm", frame)
        # A visual: the residual of the first channel replicated to RGB, centred on grey.
        vis = np.clip(0.5 + residual[..., 0:1] * 4.0, 0, 1)
        write_ppm(args.out + "_residual.ppm", np.repeat(vis, 3, axis=2))
        np.save(args.out + "_residual.npy", residual)
        print(f"wrote {args.out}_input.ppm, {args.out}_residual.ppm, {args.out}_residual.npy")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
