#!/usr/bin/env python3
"""A/B of the upscaler implementations while the game runs, using the live marker watcher.

The runtime re-reads <game folder>/../cyport_upscaler every second and switches the MetalFX upscaler implementation
when it changes, so arms can be compared without restarting the game: this script rewrites the marker, waits for a
settle period, and parses the runtime's own 10-second windows from logcat.

Arms: taau (ours), sgsr2 (Qualcomm), npu (Hexagon). Requires the game to be running (the script does not start it).

Usage: tools/npu_ab.py --serial 192.168.2.233:5555 --arms taau,npu --seconds 30 --rounds 3
"""

import argparse
import re
import subprocess
import time

MARKER = "/storage/emulated/0/Download/games/cyport_upscaler"
FPS_RE = re.compile(r"Frame pacing 10\.0s: frames=(\d+) \(([\d.]+) fps, ([\d.]+) ms/frame\)")
GPU_RE = re.compile(r"GPU busy (\d+)%")
SWITCH_RE = re.compile(r"cyport_upscaler changed to (\d) while the game runs")


def adb(serial: str, *args: str, check: bool = False) -> str:
    cmd = ["adb", "-s", serial, *args]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if check and r.returncode != 0:
        raise SystemExit(f"{' '.join(cmd)} failed: {r.stderr.strip()}")
    return r.stdout


def set_arm(serial: str, arm: str) -> None:
    adb(serial, "shell", f"printf '{arm}' > {MARKER}", check=True)


def window_stats(serial: str, since_lines: int) -> tuple:
    """Parses the runtime's frame-pacing windows written since the arm was switched."""
    out = adb(serial, "logcat", "-d")
    lines = out.splitlines()[since_lines:]
    fps, gpu = [], []
    for line in lines:
        m = FPS_RE.search(line)
        if m:
            fps.append(float(m.group(2)))
        g = GPU_RE.search(line)
        if g:
            gpu.append(int(g.group(1)))
    if not fps:
        return None
    return {
        "windows": len(fps),
        "fps_avg": sum(fps) / len(fps),
        "fps_min": min(fps),
        "fps_max": max(fps),
        "gpu_avg": (sum(gpu) / len(gpu)) if gpu else None,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="A/B the upscaler implementations on a running game")
    ap.add_argument("--serial", default="192.168.2.233:5555")
    ap.add_argument("--arms", default="taau,npu")
    ap.add_argument("--seconds", type=int, default=30, help="measurement time per arm")
    ap.add_argument("--settle", type=int, default=6, help="seconds after a switch before measuring (history restarts)")
    ap.add_argument("--rounds", type=int, default=2, help="alternating rounds: A,B,A,B...")
    args = ap.parse_args()

    arms = [a.strip() for a in args.arms.split(",") if a.strip()]
    results = {a: [] for a in arms}

    for rnd in range(args.rounds):
        for arm in arms:
            before = len(adb(args.serial, "logcat", "-d").splitlines())
            set_arm(args.serial, arm)
            print(f"round {rnd + 1}: arm {arm} (settling {args.settle}s, measuring {args.seconds}s)")
            time.sleep(args.settle)
            start = len(adb(args.serial, "logcat", "-d").splitlines())
            time.sleep(args.seconds)
            stats = window_stats(args.serial, start)
            if stats is None:
                print("  no frame-pacing window in this arm: is the game running and rendering?")
                continue
            results[arm].append(stats)
            gpu = f", GPU {stats['gpu_avg']:.0f}%" if stats["gpu_avg"] is not None else ""
            print(f"  fps avg {stats['fps_avg']:.2f} (min {stats['fps_min']:.1f}, max {stats['fps_max']:.1f}), "
                  f"{stats['windows']} windows{gpu}")

    print("\nsummary")
    for arm in arms:
        rows = results[arm]
        if not rows:
            print(f"  {arm}: no data")
            continue
        avg = sum(r["fps_avg"] for r in rows) / len(rows)
        print(f"  {arm}: {avg:.2f} fps avg over {len(rows)} run(s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
