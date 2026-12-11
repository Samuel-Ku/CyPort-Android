"""Emit the FSR4 feature pass's pass-0 weight buffer from the extracted weights.

The fused feature shader (runtime/graphics/metal/shaders/fsr4_features.comp) reads `wb`: 256 fp16-pair words of the
model's first convolution (16 filters x 2x2 taps x 8 input channels) followed by 8 fp16-pair words of bias. The
reference deployment's file is md5 0915f25de428aaeee396701e3abfd341 and this script reproduces it byte for byte from
fsr4_quality_weights.npz - which is also the gate that our weight extraction is faithful.

Outputs (caller decides where, the AMD weights stay out of the repository):
  pass0_wb.raw  1056 bytes, the buffer the shader binds at slot 1
  pass0_wb.inc  the same bytes as a C array, for a build that embeds them

  python3 tools/fsr4_gen_weights.py <fsr4_quality_weights.npz> <out_dir>
"""
import sys
from pathlib import Path

import numpy as np

TARGET_MD5 = "0915f25de428aaeee396701e3abfd341"


def pack_halves(pair) -> np.uint32:
    """One word: the low half in the low 16 bits, the high half in the high 16 bits."""
    a = np.asarray(pair, dtype=np.float32).reshape(-1)
    lo = np.float16(a[0]).view(np.uint16) if a[0].dtype != np.float32 else a[0].astype(np.float16).view(np.uint16)
    hi = np.float16(a[1]).view(np.uint16) if a[1].dtype != np.float32 else a[1].astype(np.float16).view(np.uint16)
    return np.uint32(int(lo) | (int(hi) << 16))


def main() -> int:
    npz_path, out_dir = Path(sys.argv[1]), Path(sys.argv[2])
    out_dir.mkdir(parents=True, exist_ok=True)
    d = np.load(npz_path)
    w = d["pass0_weight_fkyxc"].astype(np.float32)  # [16][2][2][8]
    b = d["pass0_bias"].astype(np.float32)  # [16]

    words = []
    for f in range(16):
        for ky in range(2):
            for kx in range(2):
                for c2 in range(4):
                    words.append(pack_halves(w[f, ky, kx, 2 * c2:2 * c2 + 2]))
    for f2 in range(8):
        words.append(pack_halves(b[2 * f2:2 * f2 + 2]))
    arr = np.array(words, dtype=np.uint32)

    raw = out_dir / "pass0_wb.raw"
    raw.write_bytes(arr.tobytes())
    import hashlib

    md5 = hashlib.md5(arr.tobytes()).hexdigest()
    inc = out_dir / "pass0_wb.inc"
    lines = [f"0x{w:08x}u," for w in arr]
    inc.write_text("\n".join(lines) + "\n")
    print(f"wrote {raw} ({len(arr) * 4} bytes) and {inc}")
    print(f"md5 {md5} {'MATCHES the reference deployment' if md5 == TARGET_MD5 else 'DOES NOT MATCH - investigate'}")
    return 0 if md5 == TARGET_MD5 else 1


if __name__ == "__main__":
    raise SystemExit(main())
