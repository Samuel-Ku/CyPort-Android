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
PUMPING = re.compile(r"Frame pacing 10\.0s: frames=(\d+) \(([\d.]+) fps[^)]*\) draws/frame=([\d.]+) \| GPU busy (\d+)%")


SERIAL = ""  # --serial; empty = adb's own choice


def adb(*args: str) -> str:
    cmd = ["adb"] + (["-s", SERIAL] if SERIAL else []) + list(args)
    return subprocess.run(cmd, capture_output=True, text=True).stdout.strip()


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


def samples(game_root: str, log_name: str) -> list[tuple[float, float, int]]:
    """(fps, draws/frame, GPU busy) for every 10 s pacing window in the log so far."""
    out = adb("shell", f"grep -a 'Frame pacing' {game_root}/logs/{log_name} 2>/dev/null")
    return [(float(m.group(2)), float(m.group(3)), int(m.group(4))) for m in PUMPING.finditer(out)]


def in_world(rows: list[tuple[float, float, int]], need: int = 2, min_draws: float = 300, min_gpu: int = 60) -> bool:
    """The open world draws thousands of times per frame; menus and loading screens draw tens.

    The defaults suit a GPU-bound port. In a CPU-bound configuration (the POCO F8 Ultra at 720p with frame
    generation: ~78 draws/frame, GPU only ~14% busy) pass --min-draws / --min-gpu instead.
    """
    return len(rows) >= need and all(d >= min_draws and g >= min_gpu for _, d, g in rows[-need:])


def wait_world(game_root: str, log_name: str, timeout: int = 600, min_draws: float = 300,
               min_gpu: int = 60) -> bool:
    """Waits until the game is really rendering the world (draws and GPU load), not a menu or a loading screen."""
    end = time.time() + timeout
    while time.time() < end:
        if in_world(samples(game_root, log_name), min_draws=min_draws, min_gpu=min_gpu):
            return True
        time.sleep(5)
    return False


def write_marker(game_root: str, mode: int) -> None:
    marker = f"{game_root.rsplit('/', 1)[0]}/cyport_cpu_split"
    adb("shell", f"echo {mode} > {marker}")


def run_arms_live(pkg: str, game_root: str, arms: list[int], seconds: int, settle: int,
                  min_draws: float = 300, min_gpu: int = 60) -> list[dict]:
    """One game session, arms switched live through the marker (the runtime re-reads it every second)."""
    if not adb("shell", "pidof", f"{pkg}:game"):
        write_marker(game_root, 0)
        if not launch(pkg):
            return [{"error": "start button not found"}]
        if not wait_running(pkg):
            return [{"error": "game did not start"}]
    log_name = newest_log(game_root)
    if not wait_world(game_root, log_name, min_draws=min_draws, min_gpu=min_gpu):
        adb("shell", "am", "force-stop", pkg)
        return [{"error": "never reached the open world (draws/frame stayed low)"}]
    print(f"in the world; log {log_name}", flush=True)

    out = []
    for i, mode in enumerate(arms):
        write_marker(game_root, mode)
        print(f"arm {i + 1}/{len(arms)}: mode {mode}, settling {settle}s", flush=True)
        time.sleep(settle)
        start = len(samples(game_root, log_name))
        time.sleep(seconds)
        rows = samples(game_root, log_name)[start:]
        bound = [(f, d, g) for f, d, g in rows if d >= 300 and g >= 60]
        if not bound:
            out.append({"mode": mode, "error": "no in-world sample in the window", "log": log_name})
        else:
            out.append({
                "mode": mode,
                "log": log_name,
                "samples": len(bound),
                "fps_mean": round(statistics.mean(f for f, _, _ in bound), 2),
                "fps_min": min(f for f, _, _ in bound),
                "fps_max": max(f for f, _, _ in bound),
                "draws_mean": round(statistics.mean(d for _, d, _ in bound), 0),
                "gpu_mean": round(statistics.mean(g for _, _, g in bound), 1),
            })
        print(json.dumps(out[-1]), flush=True)
    write_marker(game_root, 0)
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--serial", default="", help="adb serial, e.g. 192.168.1.13:5555 (empty = adb's choice)")
    ap.add_argument("--package", default=PKG_DEFAULT)
    ap.add_argument("--game-root", default=GAME_DEFAULT)
    ap.add_argument("--arms", default="0,3,3,0", help="split modes in run order (ABBA by default)")
    ap.add_argument("--seconds", type=int, default=120, help="measurement window per arm")
    ap.add_argument("--settle", type=int, default=25, help="seconds after a mode switch before measuring")
    ap.add_argument("--min-draws", type=float, default=300,
                    help="draws per frame that mean 'in the world' (CPU-bound port: ~78, so pass ~40)")
    ap.add_argument("--min-gpu", type=int, default=60,
                    help="GPU busy percent that means 'in the world' (CPU-bound port: ~14, so pass ~5)")
    args = ap.parse_args()
    global SERIAL
    SERIAL = args.serial

    arms = [int(a) for a in args.arms.split(",") if a.strip()]
    results = run_arms_live(args.package, args.game_root, arms, args.seconds, args.settle)
    if any("error" in r for r in results):
        print(json.dumps(results, indent=2))
        return 1

    by_mode: dict[int, list[dict]] = {}
    for r in results:
        by_mode.setdefault(r["mode"], []).append(r)
    print("\nmode | runs | fps mean | GPU mean | draws | samples")
    for mode, rs in sorted(by_mode.items()):
        print(f"{mode:>4} | {len(rs):>4} | {statistics.mean(r['fps_mean'] for r in rs):>8.2f} | "
              f"{statistics.mean(r['gpu_mean'] for r in rs):>8.1f} | {statistics.mean(r['draws_mean'] for r in rs):>5.0f} | "
              f"{sum(r['samples'] for r in rs):>7}")
    out_path = Path("work") / "cpu_split_ab.json"
    out_path.parent.mkdir(exist_ok=True)
    out_path.write_text(json.dumps(results, indent=2))
    print(f"\nwritten to {out_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
