#!/usr/bin/env python3
"""Compile every compute shader and regenerate its SPIR-V include, deterministically.

The build embeds `shaders/<name>.spv.inc`, which is generated from `<name>.comp` by glslangValidator. That step was
done by hand this session ~10 times and once shipped a stale `.spv` after a failed compile (the failed run left the old
file, the include was regenerated from it, and the APK carried the old shader - two build cycles lost). This script
does the whole set in one call and can fail a build when an include is out of date.

  python3 tools/shaders_rebuild.py            # compile everything, rewrite the includes
  python3 tools/shaders_rebuild.py --check    # compile, compare, exit 1 on any stale include (no writes)
  python3 tools/shaders_rebuild.py --check fsr4_post   # one shader by name

Exit codes: 0 clean, 1 stale include (check mode) or compile failure.
"""
from __future__ import annotations

import argparse
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SHADER_DIR = ROOT / "runtime" / "graphics" / "metal" / "shaders"


def compile_shader(comp: Path) -> tuple[bytes, str]:
    """Compiles one .comp to SPIR-V bytes; returns (bytes, error text)."""
    out = comp.with_suffix(".spv")
    proc = subprocess.run(
        ["glslangValidator", "-V", "--target-env", "vulkan1.1", str(comp), "-o", str(out)],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        return b"", (proc.stdout + proc.stderr).strip()
    return out.read_bytes(), ""


def include_bytes(spv: bytes) -> str:
    words = struct.unpack("<%dI" % (len(spv) // 4), spv)
    return "\n".join(",".join("0x%08x" % w for w in words[i : i + 4]) + "," for i in range(0, len(words), 4)) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="do not write; exit 1 when an include is stale")
    ap.add_argument("names", nargs="*", help="shader names (default: the fsr4_* set this tree generates)")
    args = ap.parse_args()

    # Scope: the shaders this tree generates from source. The older includes in the tree were produced by a different
    # generator (vulkan1.3 target, a header comment and `u`-suffixed words), so rewriting them here would change their
    # SPIR-V target for no reason; --check would flag them as stale on every run.
    comps = sorted(SHADER_DIR.glob("fsr4_*.comp"))
    if args.names:
        wanted = set(args.names)
        comps = [c for c in comps if c.stem in wanted or c.name in wanted]
        if not comps:
            print(f"no shader matches {sorted(wanted)}", file=sys.stderr)
            return 1

    stale: list[str] = []
    failed: list[str] = []
    for comp in comps:
        spv, err = compile_shader(comp)
        if err:
            print(f"FAIL {comp.name}\n{err}", file=sys.stderr)
            failed.append(comp.name)
            continue
        inc = comp.with_suffix(".spv.inc")
        want = include_bytes(spv)
        have = inc.read_text() if inc.exists() else ""
        if want == have:
            continue
        if args.check:
            stale.append(comp.name)
        else:
            inc.write_text(want)
            print(f"wrote {inc.name} ({len(spv)} bytes)")

    if failed:
        print(f"\n{len(failed)} shader(s) failed to compile: {', '.join(failed)}", file=sys.stderr)
        return 1
    if args.check and stale:
        print(f"\n{len(stale)} include(s) out of date: {', '.join(stale)}", file=sys.stderr)
        print("run: python3 tools/shaders_rebuild.py", file=sys.stderr)
        return 1
    if args.check:
        print(f"shaders: {len(comps)} up to date")
    else:
        print(f"shaders: {len(comps)} compiled")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
