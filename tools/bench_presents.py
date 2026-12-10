#!/usr/bin/env python3
"""Passively record/test actual SurfaceFlinger presents of the CyPort test game layer.

Capture only reads adb state; it does not start a game, enforce thermal stops, or
change settings. Report with the scene bounds in *device monotonic* nanoseconds,
not the runtime log's wall clock. A present interval needs a same-layer poll
containing both of its endpoints to count as verified.
"""

import argparse
import json
import math
import re
import shlex
import statistics
import subprocess
import time
from pathlib import Path

LAYER = re.compile(
    r"RequestedLayerState\{([^\n{}]*SurfaceView\[com\.cyport\.android\.test/"
    r"com\.cyport\.android\.GameActivity\]\(BLAST\)#\d+)"
)
ROW = re.compile(r"\s*(\d+)\s+(\d+)\s+(\d+)\s*")
M3_CLOCK_RANGE = re.compile(r"mono_ns=\[(\d+),(\d+)\)")


def parse_latency(text):
    period, _, body = text.partition("\n")
    period = int(period.strip()) if period.strip().isdigit() else 0
    ts = set()
    for line in body.splitlines():
        match = ROW.fullmatch(line)
        if match and 0 < (actual := int(match[2])) < 2**62:
            ts.add(actual)
    return period, sorted(ts)


def capture(serial, output, seconds, interval):
    def adb(command):
        return subprocess.check_output(["adb", "-s", serial, "shell", command], text=True, timeout=4)

    start = time.monotonic()
    layer = None
    newest = None
    with output.open("x", encoding="utf-8", buffering=1) as f:
        while time.monotonic() - start < seconds:
            if not layer:
                layers = list(dict.fromkeys(LAYER.findall(adb("dumpsys SurfaceFlinger --list"))))
                # A stale layer may coexist with a replacement; don't silently switch between them.
                layer = layers[0] if len(layers) == 1 else None
                newest = None
            if layer:
                period, ts = parse_latency(adb("dumpsys SurfaceFlinger --latency " + shlex.quote(layer)))
                print(json.dumps({"layer": layer, "period_ns": period, "actual_ns": ts,
                                  "received_wall_ns": time.time_ns()}), file=f)
                if not ts or ts[-1] == newest:
                    layer = None
                else:
                    newest = ts[-1]
            time.sleep(interval)


def summarize(polls, start_ns, end_ns):
    selected = set()
    proven = set()
    layers = set()
    periods = set()
    for poll in polls:
        ts = sorted(set(t for t in poll["actual_ns"] if start_ns <= t < end_ns))
        if not ts:
            continue
        layers.add(poll["layer"])
        periods.add(poll["period_ns"])
        selected.update(ts)
        proven.update(zip(ts, ts[1:]))
    if len(layers) != 1 or len(periods) != 1 or not next(iter(periods)):
        raise ValueError("report requires one observed game layer and one valid refresh period")
    ts = sorted(selected)
    if len(ts) < 2:
        raise ValueError("too few scene presents")
    verified, uncertain = [], []
    for a, b in zip(ts, ts[1:]):
        (verified if (a, b) in proven else uncertain).append((a, b))
    if not verified:
        raise ValueError("no actual intervals with both endpoints observed in one poll")
    ms = sorted((b - a) / 1e6 for a, b in verified)

    def percentile(p):
        return ms[max(0, math.ceil(p * len(ms)) - 1)]

    return {
        "layer": next(iter(layers)),
        "period_ns": next(iter(periods)),
        "first_present_ns": ts[0],
        "last_present_ns": ts[-1],
        "window_bounds_ns": [start_ns, end_ns],
        "observed_fps_lower_bound": (len(ts) - 1) * 1e9 / (ts[-1] - ts[0]),
        "verified_intervals": len(verified),
        "unverified_intervals": len(uncertain),
        "p50_ms": statistics.median(ms),
        "p95_ms": percentile(.95),
        "p99_ms": percentile(.99),
        "verified_max_ms": ms[-1],
        "over_33_5_ms": sum(t > 33.5 for t in ms),
        "over_50_ms": sum(t > 50 for t in ms),
        "long_intervals_ns": sorted([a, b] for a, b in verified if b - a > 50_000_000),
        "unverified_intervals_ns": [[a, b] for a, b in uncertain],
    }


def correlate_m3(display_intervals, log):
    """Return overlaps in the device monotonic clock, never an inferred cause."""
    gpu = []
    for i, line in enumerate(log, 1):
        if "(M3), longest:" not in line:
            continue
        for a, b in M3_CLOCK_RANGE.findall(line):
            begin, end = int(a), int(b)
            if begin < end:
                gpu.append((i, begin, end))
    matches = []
    for a, b in display_intervals:
        for line, g0, g1 in gpu:
            ns = min(b, g1) - max(a, g0)
            if ns > 0:
                matches.append({"display_ns": [a, b], "gpu_gap_ns": [g0, g1], "log_line": line,
                                "overlap_ms": ns / 1e6, "overlap_fraction": ns / (b - a)})
    return sorted(matches, key=lambda row: (-row["overlap_ms"], row["log_line"]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    record = commands.add_parser("capture")
    record.add_argument("--serial", required=True)
    record.add_argument("--output", type=Path, required=True)
    record.add_argument("--seconds", type=float, required=True)
    record.add_argument("--interval", type=float, default=1.0)
    report = commands.add_parser("report")
    report.add_argument("polls", type=Path)
    report.add_argument("--start-ns", type=int, required=True)
    report.add_argument("--end-ns", type=int, required=True)
    report.add_argument("--m3-log", type=Path, help="matching runtime log with mono_ns gap ranges")
    args = parser.parse_args()
    if args.command == "capture":
        if not 0 < args.seconds <= 600 or not .25 <= args.interval <= 2:
            parser.error("capture duration must be <=600 s, polling interval must be .25–2 s")
        capture(args.serial, args.output, args.seconds, args.interval)
    else:
        if not 0 <= args.start_ns < args.end_ns:
            parser.error("invalid scene bounds")
        try:
            with args.polls.open(encoding="utf-8") as f:
                result = summarize(map(json.loads, f), args.start_ns, args.end_ns)
            if args.m3_log:
                with args.m3_log.open(encoding="utf-8", errors="replace") as log:
                    result["m3_overlaps"] = correlate_m3(result["long_intervals_ns"], log)
            print(json.dumps(result, indent=2))
        except ValueError as exc:
            parser.error(str(exc))


if __name__ == "__main__":
    main()
