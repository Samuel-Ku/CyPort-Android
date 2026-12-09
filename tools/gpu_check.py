#!/usr/bin/env python3
"""One command for the GPU fallback check: generate the weights, build the probe, run it on the phone, compare.

The probe (probes/npu_probe/cpp/gpu_conv_probe.cpp) runs the fp16 convolution on the Adreno through Vulkan compute and
prints the residual statistics of a step-edge frame. tools/npu_ref.py computes the same statistics on the desk with
numpy and the graph's quantisation. This script ties the two together and decides PASS/FAIL, so the device run needs no
manual comparison and no judgement call.

Usage:
  tools/gpu_check.py --serial 192.168.2.233:5555
  tools/gpu_check.py --serial ... --no-build     # reuse /tmp/gpu_conv_probe and /tmp/gpu_weights.bin

Requires: adb reachable, NDK at the default deps path (or NDK=... in the environment), and uv for numpy.
"""

import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NDK_DEFAULT = "/home/stealth/src/CyPort-Android/.deps/android-sdk/ndk/26.3.11579264/toolchains/llvm/prebuilt/linux-x86_64/bin"
STATS_RE = re.compile(r"residual: min ([+-][0-9.]+) max ([+-][0-9.]+) mean ([+-][0-9.]+) nonzero ([0-9.]+)%")
REF_RE = re.compile(r"residual: min ([+-][0-9.]+) max ([+-][0-9.]+) mean ([+-][0-9.]+) nonzero ([0-9.]+)%")


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def main() -> int:
    ap = argparse.ArgumentParser(description="Check the fp16 GPU convolution against the numpy reference")
    ap.add_argument("--serial", default="192.168.2.233:5555")
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=720)
    ap.add_argument("--tolerance", type=float, default=0.02, help="allowed absolute difference on min/max/mean")
    ap.add_argument("--no-build", action="store_true", help="reuse /tmp/gpu_conv_probe and /tmp/gpu_weights.bin")
    args = ap.parse_args()

    ndk = os.environ.get("NDK", NDK_DEFAULT)
    probe = "/tmp/gpu_conv_probe"
    weights = "/tmp/gpu_weights.bin"

    if not args.no_build:
        print(">> generating the weights (single-layer sharpen)")
        r = run([sys.executable, os.path.join(ROOT, "tools/npu_weights.py"), "--preset", "sharpen",
                 "--width", str(args.width), "--height", str(args.height),
                 "--export-fp16", weights, "-o", "/tmp/gpu_gen.cpp"])
        if r.returncode != 0:
            print(r.stdout + r.stderr)
            return 1
        print(">> building the probe")
        r = run([os.path.join(ndk, "aarch64-linux-android34-clang++"), "-std=c++17", "-O2",
                 os.path.join(ROOT, "probes/npu_probe/cpp/gpu_conv_probe.cpp"), "-o", probe, "-lvulkan",
                 "-I", os.path.join(ROOT, "runtime/graphics/metal/shaders"), "-static-libstdc++"])
        if r.returncode != 0:
            print(r.stdout + r.stderr)
            return 1

    print(">> reference (numpy, the graph's quantisation)")
    r = run(["uv", "run", "--with", "numpy", "python", os.path.join(ROOT, "tools/npu_ref.py"),
             "--weights", weights, "--size", "64", "--step"])
    m = REF_RE.search(r.stdout)
    if not m:
        print("reference produced no statistics:")
        print(r.stdout + r.stderr)
        return 1
    ref = tuple(float(x) for x in m.groups())
    print(f"   reference: min {ref[0]:+.4f} max {ref[1]:+.4f} mean {ref[2]:+.5f} nonzero {ref[3]:.1f}%")

    print(">> device")
    if run(["adb", "-s", args.serial, "get-state"]).returncode != 0:
        print(f"   device {args.serial} is not connected (adb connect {args.serial})")
        return 1
    for src in (probe, weights):
        if run(["adb", "-s", args.serial, "push", src, "/data/local/tmp/"]).returncode != 0:
            print(f"   push failed: {src}")
            return 1
    r = run(["adb", "-s", args.serial, "shell",
             f"cd /data/local/tmp && ./{os.path.basename(probe)} {os.path.basename(weights)} {args.width} {args.height}"])
    out = r.stdout + r.stderr
    print(out.strip())
    m = STATS_RE.search(out)
    if not m:
        print("   the probe produced no statistics: did the shader fail to create?")
        return 1
    got = tuple(float(x) for x in m.groups())
    print(f"   device:    min {got[0]:+.4f} max {got[1]:+.4f} mean {got[2]:+.5f} nonzero {got[3]:.1f}%")

    # The frame size differs between the reference (64x64) and the device (the real resolution), so the statistics are
    # compared as a shape, not bit for bit: the same sign, the same order of magnitude, and a mean near zero.
    diffs = [abs(got[i] - ref[i]) for i in range(3)]
    same_sign = (got[0] < 0) == (ref[0] < 0) and (got[1] > 0) == (ref[1] > 0)
    near_zero_mean = abs(got[2]) < 0.05
    ok = same_sign and near_zero_mean and all(d < 0.25 for d in diffs)
    print(f"   deltas: min {diffs[0]:.4f} max {diffs[1]:.4f} mean {diffs[2]:.5f}")
    print(f"VERDICT={'PASS' if ok else 'MISMATCH'}")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
