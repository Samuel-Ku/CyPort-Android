#!/usr/bin/env python3
"""018 interpretation-matrix reader for FSR4/NPU window logs.

Parses the periodic FSR4/NPU diag lines (015), daemon per-minute HTP lines
(018-9) and the HTP-vote line, then applies the pre-registered 018 matrix
top-down per window. This is a reading aid, not a verdict machine: entry
windows and governor-switch segments must be excluded by the operator, and
the eyball verdict stays human (018 honesty note).

Usage: matrix018_check.py [--arm 1080p|720p] [logfile ...]   (stdin if no file)
       matrix018_check.py --self-test
Exit 0 = input parsed and classified (classification itself may be BAD).
"""
import re
import statistics
import sys
from pathlib import Path


def num(pat, s, default=0.0):
    m = re.search(pat, s)
    return float(m.group(1)) if m else default


def parse_windows(text):
    wins = []
    for line in text.splitlines():
        if "FSR4/NPU " not in line:
            continue
        w = {
            "posts": num(r"posts=(\d+)", line),
            "held": num(r"held (\d+)", line),
            "regressions": num(r"regressions (\d+)", line),
            "new_per_s": num(r"new ([0-9.]+)/s", line),
            "rtt_avg": num(r"rtt avg ([0-9.]+)", line),
            "rtt_max": num(r"rtt avg [0-9.]+ max ([0-9.]+)", line),
            "stamp_wait_avg": num(r"stamp wait avg ([0-9.]+)", line),
            "npu_avg": num(r"npu avg ([0-9.]+)", line),
            "age_max": num(r"source age max ([0-9.]+)", line),
            "held_streak_max": num(r"held streak max (\d+)", line),
            "quarantined": num(r"quarantined (\d+)", line),
            "bridge_failures": num(r"bridge failures (\d+)", line),
            "no_motion": num(r"no-motion (\d+)", line),
        }
        w["held_share"] = (w["held"] / w["posts"]) if w["posts"] > 0 else 0.0
        wins.append(w)
    return wins


def classify_vote(text, wins, arm):
    m = re.search(r"HTP vote (?:profile=\S+ )?corner=(0x[0-9a-fA-F]+) rc=(0x[0-9a-fA-F]+)", text)
    vote_rc = int(m.group(2), 16) if m else None
    npus = [w["npu_avg"] for w in wins if w["npu_avg"] > 0]
    med_npu = statistics.median(npus) if npus else None
    ref_bad = 25.0 if arm == "1080p" else 10.0  # ~2x the 13.4 / 4.9 ms eta
    if vote_rc is not None and vote_rc != 0:
        return f"INVALID (HTP vote rc=0x{vote_rc:x})"
    if med_npu is not None and med_npu > ref_bad:
        return f"INVALID? (median npu {med_npu:.1f} ms ~2x eta; vote line: {'rc=0' if vote_rc == 0 else 'missing'})"
    return None


def classify_window(w):
    # Matrix order, top-down (018 Lines 50-60); first match wins.
    if w["regressions"] > 0:
        return "REGRESSION (residual queue/mid-scan)"
    if w["quarantined"] > 0:
        return "STAMP_TIMEOUT (020 confirmed; >=4/session needs exact deadline fix)"
    if w["rtt_avg"] >= 35:
        return "BRIDGE_LIMITED (next: 013 compact reply, not shaders)"
    if w["rtt_avg"] <= 15 and w["new_per_s"] < 25:
        where = "stamp/queue" if w["stamp_wait_avg"] >= 20 else "slots/pacing"
        return f"NOT_BRIDGE (rtt<=15, new<25: {where} via stamp_wait)"
    if w["held_share"] > 0.20 and w["rtt_avg"] < 25:
        return "WORKER_STARVED_NONTRANSPORT (stamp_wait decides queue vs pacing)"
    if w["new_per_s"] >= 30 and w["age_max"] <= 80:
        return "FRESHNESS_OK (remaining question: thermal endurance)"
    if w["age_max"] >= 150:
        return "STALE_IMAGE (age-RTT ~ queue depth; reduce source age)"
    return "UNCLASSIFIED (nominal band)"


def self_test():
    good = ("FSR4/NPU 10.0s: posts=300 (held 30, regressions 0, new 27.00/s) | worker round trips 270, "
            "rtt avg 30.0 max 60.0 ms, stamp wait avg 16.7 ms | npu avg 13.4 ms | source age max 70 ms, "
            "held streak max 3 | quarantined 0, bridge failures 0, no-motion 0")
    bridge = good.replace("rtt avg 30.0", "rtt avg 37.0")
    stale = good.replace("new 27.00/s", "new 24.00/s").replace("source age max 70", "source age max 160")
    regr = good.replace("regressions 0", "regressions 2")
    assert classify_window(parse_windows(bridge)[0]).startswith("BRIDGE_LIMITED")
    assert classify_window(parse_windows(stale)[0]).startswith("STALE_IMAGE")
    assert classify_window(parse_windows(regr)[0]).startswith("REGRESSION")
    assert classify_vote("HTP vote corner=0x60 rc=0x32c9", [], "1080p").startswith("INVALID")
    assert classify_vote("HTP vote corner=0x60 rc=0x0", parse_windows(good), "1080p") is None
    stage_line = "gpu stages avg us: feature 900 post 700 rcas 300 present 100 (n=600)"
    m = re.search(r"gpu stages avg us: feature ([0-9.]+) post ([0-9.]+) rcas ([0-9.]+) present ([0-9.]+)", stage_line)
    assert m and float(m.group(1)) == 900.0
    db = re.search(r"Descriptor buffer \(query only, not enabled\): descriptorBuffer=(\d)", 
                   "Descriptor buffer (query only, not enabled): descriptorBuffer=1 captureReplay=1 imageLayoutIgnored=1 pushDescriptors=1")
    assert db and db.group(1) == "1"
    dbs = re.search(r"Descriptor buffer sizes: offsetAlign=(\d+) maxBindings=(\d+)",
                    "Descriptor buffer sizes: offsetAlign=64 maxBindings=4 combinedSampler=128 sampledImage=64 storageImage=64 sampler=64 storageBuffer=128 robustStorageBuffer=128")
    assert dbs and dbs.group(1) == "64" and dbs.group(2) == "4"
    print("self-test PASS (bridge/stale/regression/vote classifications, gpu-stages + descriptor-buffer parse)")


def main():
    if "--self-test" in sys.argv:
        self_test()
        return 0
    arm = "720p" if "--arm" in sys.argv and "720p" in sys.argv else "1080p"
    args = [a for a in sys.argv[1:] if not a.startswith("--") and a != "720p" and a != "1080p"]
    text = "".join(Path(p).read_text(errors="replace") for p in args) if args else sys.stdin.read()
    wins = parse_windows(text)
    bad_vote = classify_vote(text, wins, arm)
    print(f"arm={arm} windows={len(wins)} vote={bad_vote or 'ok'}")
    for i, w in enumerate(wins):
        label = bad_vote or classify_window(w)
        print(f"w{i}: {label} | new={w['new_per_s']:.1f}/s rtt={w['rtt_avg']:.1f}ms "
              f"stampw={w['stamp_wait_avg']:.1f}ms npu={w['npu_avg']:.1f}ms age={w['age_max']:.0f}ms "
              f"heldshare={w['held_share']:.0%} regr={w['regressions']:.0f} quar={w['quarantined']:.0f} "
              f"nomotion={w['no_motion']:.0f}")
    minutes = re.findall(r"tcp htp minute: (\d+) frames, avg ([0-9.]+) us, worst ([0-9.]+) us, >50ms (\d+), >100ms (\d+)", text)
    if minutes:
        worst = max(float(m[2]) for m in minutes) * 1e-3
        over50 = sum(int(m[3]) for m in minutes)
        print(f"daemon minutes={len(minutes)} worst={worst:.0f}ms total>50ms={over50} "
              f"({'tail spikes expected; read via rtt max/held streak' if worst > 50 else 'no >50ms tail'})")
    db = re.search(r"Descriptor buffer \(query only, not enabled\): descriptorBuffer=(\d) captureReplay=(\d) "
                   r"imageLayoutIgnored=(\d) pushDescriptors=(\d)", text)
    if db:
        print(f"descriptor-buffer probe: buffer={db.group(1)} captureReplay={db.group(2)} "
              f"imageLayoutIgnored={db.group(3)} pushDescriptors={db.group(4)} "
              f"({'available for a rewrite' if db.group(1) == '1' else 'NOT available'})")
    dbs = re.search(r"Descriptor buffer sizes: offsetAlign=(\d+) maxBindings=(\d+) combinedSampler=(\d+) "
                    r"sampledImage=(\d+) storageImage=(\d+) sampler=(\d+) storageBuffer=(\d+) robustStorageBuffer=(\d+)", text)
    if dbs:
        print(f"descriptor-buffer sizes: align={dbs.group(1)} maxBindings={dbs.group(2)} "
              f"combinedSampler={dbs.group(3)} sampledImage={dbs.group(4)} storageImage={dbs.group(5)} "
              f"sampler={dbs.group(6)} storageBuffer={dbs.group(7)} robustStorageBuffer={dbs.group(8)}")
    stages = re.findall(r"gpu stages avg us: feature ([0-9.]+) post ([0-9.]+) rcas ([0-9.]+) present ([0-9.]+)", text)
    if stages:
        med = [statistics.median(float(s[i]) for s in stages) for i in range(4)]
        names = ["feature", "post", "rcas", "present"]
        dom = names[med.index(max(med))]
        print(f"gpu stages (007, median of {len(stages)}): feature {med[0]:.0f}us post {med[1]:.0f}us "
              f"rcas {med[2]:.0f}us present {med[3]:.0f}us; dominant={dom}")
    if re.search(r"ThermalGov.*switch:", text):
        print("note: governor switch lines present - score FSR4 only on segments between switches")
    return 0


if __name__ == "__main__":
    sys.exit(main())
