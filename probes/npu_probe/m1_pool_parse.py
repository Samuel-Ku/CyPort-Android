#!/usr/bin/env python3
"""Parse per-pool allocator segments from M1 diag lines (gpu_allocator take_window).

Segment format (gpu_allocator.cpp snprintf):
  buf t0: 42 x 16 MiB (1 sparse, 0 empty), used 512.0, free 160.0 (largest 16.0),
  growth ahead 3, game 40/812.4ms, retry 2, lock 45/2684.0ms(max 229.0)
  img t0: 11 x 32 MiB (...), ... lock 12/300.0ms(max 44.0)

Aggregates by kind (buf/img): game-synchronous blocks + ms, growth-lock waits + ms + max.
That max/sum pair is the buffer-burst A/B criterion (work/astra-ember/041, 043):
compare legs by buf-kind lock max/total and game ms.

Usage: m1_pool_parse.py <logfile> [--self-test]
"""
import re
import sys

SEG = re.compile(
    r"(buf|img) t(?P<type>\d+)(?P<map> map)?: (?P<blocks>\d+) x (?P<mib>\d+) MiB "
    r"\((?P<sparse>\d+) sparse, (?P<empty>\d+) empty\), used (?P<used>[\d.]+), free (?P<free>[\d.]+) "
    r"\(largest (?P<largest>[\d.]+)\), growth ahead (?P<ahead>\d+), game (?P<game>\d+)/(?P<game_ms>[\d.]+)ms, "
    r"retry (?P<retry>\d+), lock (?P<waits>\d+)/(?P<wait_ms>[\d.]+)ms\(max (?P<max_ms>[\d.]+)\)"
)


def parse_line(line):
    return [
        {
            "kind": m.group(1),
            "type": int(m.group("type")),
            "blocks": int(m.group("blocks")),
            "game": int(m.group("game")),
            "game_ms": float(m.group("game_ms")),
            "waits": int(m.group("waits")),
            "wait_ms": float(m.group("wait_ms")),
            "max_ms": float(m.group("max_ms")),
        }
        for m in SEG.finditer(line)
    ]


def summarize(segs):
    out = {}
    for s in segs:
        a = out.setdefault(s["kind"], {"game": 0, "game_ms": 0.0, "waits": 0, "wait_ms": 0.0, "max_ms": 0.0})
        a["game"] += s["game"]
        a["game_ms"] += s["game_ms"]
        a["waits"] += s["waits"]
        a["wait_ms"] += s["wait_ms"]
        a["max_ms"] = max(a["max_ms"], s["max_ms"])
    return out


def self_test():
    line = (
        "M1 ... buf t0: 43 x 16 MiB (1 sparse, 0 empty), used 512.0, free 160.0 (largest 16.0), "
        "growth ahead 3, game 40/812.4ms, retry 2, lock 45/2684.0ms(max 229.0); "
        "img t0: 11 x 32 MiB (0 sparse, 0 empty), used 300.0, free 52.0 (largest 32.0), "
        "growth ahead 1, game 10/120.5ms, retry 0, lock 12/300.0ms(max 44.0)"
    )
    segs = parse_line(line)
    assert len(segs) == 2, segs
    s = summarize(segs)
    assert s["buf"]["waits"] == 45 and s["buf"]["max_ms"] == 229.0, s
    assert s["img"]["game"] == 10 and s["img"]["wait_ms"] == 300.0, s
    print("self-test PASS (parses buf/img segments, aggregates waits/max)")
    return 0


def main(argv):
    if "--self-test" in argv:
        return self_test()
    if len(argv) < 2:
        print(__doc__)
        return 2
    text = open(argv[1], errors="replace").read()
    all_segs = []
    for line in text.splitlines():
        if "growth ahead" in line:
            all_segs += parse_line(line)
    if not all_segs:
        print("no per-pool segments found (need M1 lines with 'growth ahead')")
        return 1
    for kind, a in sorted(summarize(all_segs).items()):
        print(f"{kind}: game-blocks={a['game']} game-ms={a['game_ms']:.1f} "
              f"lock-waits={a['waits']} lock-ms={a['wait_ms']:.1f} lock-max-ms={a['max_ms']:.1f}")
    print(f"windows-segments={len(all_segs)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
