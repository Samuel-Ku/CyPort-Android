#!/usr/bin/env python3
"""A/B harness for the SM8850 Prime/Performance split (spec issue #4, D10) and other thread-policy experiments.

It drives the *test* package over adb, measures only GPU-bound windows (a menu is not gameplay), alternates the arms
in ABBA order so thermal drift does not land on one arm, and prints a table plus JSON with the per-arm numbers.

The split mode reaches the runtime through the cyport_cpu_split marker next to the game folder, so no launcher
interaction is needed between arms; a run reads it at start.

Usage:
  python3 tools/cpu_split_ab.py --package com.cyport.android.test --game-root /sdcard/Download/games/CP2077 \
      --arms 0,3,3,0 --seconds 240 --cooldown 60
"""

from __future__ import annotations

import argparse
import json
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

PKG_DEFAULT = "com.cyport.android.test"
GAME_DEFAULT = "/sdcard/Download/games/CP2077"
PUMPING = re.compile(r"Frame pacing 10\.0s: frames=(\d+) \(([\d.]+) fps[^|]*\| GPU busy (\d+)%")


def adb(*args: str) -> str:
    return subprocess.run(["adb", *args], capture_output=True, text=True).stdout.strip()


def newest_log(game_root: str) -> str:
    return adb("shell", f"ls -t {game_root}/logs 2>/dev/null | head -1")


def start_button(pkg: str) -> tuple[int, int] | None:
    adb("shell", "uiautomator dump /sdcard/ui_ab.xml")
    xml = adb("shell", "cat /sdcard/ui_ab.xml")
    m = re.search(r'text="(START|ЗАПУСК)"[^>]*bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"', xml)
    if not m:
        return None
    x1, y1, x2, y2 = (int(m.group(i)) for i in range(2, 6))
    return (x1 + x2) // 2, (y1 + y2) // 2


def launch(pkg: str) -> bool:
    adb("shell", "am", "start", "-W", "-n", f"{pkg}/com.cyport.android.MainActivity")
    for _ in range(20):
        time.sleep(1)
        pos = start_button(pkg)
        if pos:
            adb("shell", "input", "tap", str(pos[0]), str(pos[1]))
            return True
    return False


def wait_running(pkg: str, timeout: int = 180) -> bool:
    end = time.time() + timeout
    while time.time() < end:
        if adb("shell", "pidof", f"{pkg}:game"):
            return True
        time.sleep(3)
    return False


def gpu_busy(game_root: str, log_name: str) -> list[tuple[float, int]]:
    out = adb("shell", f"grep -a 'Frame pacing' {game_root}/logs/{log_name} 2>/dev/null")
    rows = []
    for m in PUMPING.finditer(out):
        rows.append((float(m.group(2)), int(m.group(3))))
    return rows


def wait_gpu_bound(game_root: str, log_name: str, need: int = 3, timeout: int = 240) -> bool:
    """Waits until the last `need` pacing samples are all GPU-bound (>= 70 %) - i.e. the game is rendering the world."""
    end = time.time() + timeout
    while time.time() < end:
        rows = gpu_busy(game_root, log_name)
        if len(rows) >= need and all(g >= 70 for _, g in rows[-need:]):
            return True
        time.sleep(5)
    return False


def run_arm(pkg: str, game_root: str, mode: int, seconds: int) -> dict:
    marker = f"{game_root.rsplit('/', 1)[0]}/cyport_cpu_split"
    adb("shell", f"echo {mode} > {marker}")
    if not launch(pkg):
        return {"mode": mode, "error": "start button not found"}
    if not wait_running(pkg):
        return {"mode": mode, "error": "game did not start"}
    log_name = newest_log(game_root)
    if not wait_gpu_bound(game_root, log_name):
        adb("shell", "am", "force-stop", pkg)
        return {"mode": mode, "error": "never reached a GPU-bound window"}
    samples_start = len(gpu_busy(game_root, log_name))
    time.sleep(seconds)
    rows = gpu_busy(game_root, log_name)[samples_start:]
    adb("shell", "am", "force-stop", pkg)
    bound = [(f, g) for f, g in rows if g >= 70]
    if not bound:
        return {"mode": mode, "error": "no GPU-bound sample in the window", "log": log_name}
    return {
        "mode": mode,
        "log": log_name,
        "samples": len(bound),
        "fps_mean": round(statistics.mean(f for f, _ in bound), 2),
        "fps_min": min(f for f, _ in bound),
        "fps_max": max(f for f, _ in bound),
        "gpu_mean": round(statistics.mean(g for _, g in bound), 1),
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--package", default=PKG_DEFAULT)
    ap.add_argument("--game-root", default=GAME_DEFAULT)
    ap.add_argument("--arms", default="0,3,3,0", help="split modes in run order (ABBA by default)")
    ap.add_argument("--seconds", type=int, default=240)
    ap.add_argument("--cooldown", type=int, default=60, help="seconds between arms (lets the phone cool a little)")
    args = ap.parse_args()

    arms = [int(a) for a in args.arms.split(",") if a.strip()]
    results = []
    for i, mode in enumerate(arms):
        print(f"=== arm {i + 1}/{len(arms)}: split mode {mode} ===", flush=True)
        results.append(run_arm(args.package, args.game_root, mode, args.seconds))
        print(json.dumps(results[-1]), flush=True)
        if i + 1 < len(arms):
            time.sleep(args.cooldown)

    by_mode: dict[int, list[dict]] = {}
    for r in results:
        if "error" not in r:
            by_mode.setdefault(r["mode"], []).append(r)
    print("\nmode | runs | fps mean | GPU mean | samples")
    for mode, rs in sorted(by_mode.items()):
        print(f"{mode:>4} | {len(rs):>4} | {statistics.mean(r['fps_mean'] for r in rs):>8.2f} | "
              f"{statistics.mean(r['gpu_mean'] for r in rs):>8.1f} | {sum(r['samples'] for r in rs):>7}")
    out = Path("work") / "cpu_split_ab.json"
    out.parent.mkdir(exist_ok=True)
    out.write_text(json.dumps(results, indent=2))
    print(f"\nwritten to {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
