#!/usr/bin/env python3
"""Temporal-delta compression probe for the FSR4 bridge input tensor (1080p arm).

Question: if the client sent XOR-delta against the previous mulr tensor instead of raw
bytes, how much smaller would the wire payload be under a small camera pan? The dominant
RTT term measured on device was sender scheduling gaps (011-result), not bandwidth, so
this only matters if the ratio is dramatic. Real tensor: work/artifacts/fsr4_in.raw
(960x540x16 int8 = 8,294,400 B, the 1080p Performance mulr input).

Frame2 is synthesized by panning frame1 by (dx=3px, dy=2px) with edge replication --
a crude stand-in for consecutive frames. Measures zstd-1 sizes of raw and XOR-delta.
"""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "work/artifacts/fsr4_in.raw"
W, H, C = 960, 540, 16
ROW = W * C


def pan(data: bytes, dx: int, dy: int) -> bytes:
    out = bytearray(len(data))
    for y in range(H):
        sy = min(max(y - dy, 0), H - 1)
        srow = sy * ROW
        drow = y * ROW
        for x in range(W):
            sx = min(max(x - dx, 0), W - 1)
            out[drow + x * C: drow + (x + 1) * C] = data[srow + sx * C: srow + (sx + 1) * C]
    return bytes(out)


def zstd_size(data: bytes, level: int = 1) -> int:
    p = subprocess.run(["zstd", "-q", "-c", f"-{level}"], input=data,
                       capture_output=True, check=True)
    return len(p.stdout)


def xor_bytes(a: bytes, b: bytes) -> bytes:
    return (int.from_bytes(a, "little") ^ int.from_bytes(b, "little")).to_bytes(len(a), "little")


def main() -> int:  # result 2026-12-12: raw+zstd 64,946 B, xor-delta+zstd 58,769 B (-9.5%);
    # synthetic tensor compresses to 0.8% raw (unrepresentative entropy), and the device
    # bottleneck is sender scheduling gaps (011), not payload bytes -> delta coding rejected.
    f1 = SRC.read_bytes()
    assert len(f1) == W * H * C, len(f1)
    f2 = pan(f1, 3, 2)
    delta = xor_bytes(f1, f2)
    changed = sum(1 for a, b in zip(f1, f2) if a != b)
    print(f"frame2 vs frame1: {changed}/{len(f1)} bytes differ ({100.0 * changed / len(f1):.1f}%)")
    r_raw = zstd_size(f2)
    r_delta = zstd_size(delta)
    print(f"zstd-1 raw frame2      : {r_raw:>10,} B ({100.0 * r_raw / len(f1):.1f}% of raw)")
    print(f"zstd-1 xor-delta frame2: {r_delta:>10,} B ({100.0 * r_delta / len(f1):.1f}% of raw)")
    print(f"delta saves            : {100.0 * (r_raw - r_delta) / r_raw:.1f}% vs raw+zstd")
    return 0


if __name__ == "__main__":
    sys.exit(main())
