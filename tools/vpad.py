#!/usr/bin/env python3
"""Virtual Xbox-style gamepad CLI for driving the game over adb (no overlay tap guessing).

The port's on-screen pad only responds while faded in and menu focus navigation with synthesized taps is
unreliable; SELinux also refuses sendevent into the existing uinput-xiaomi node. Instead this spawns
tools/vpad_inject.c (compiled to work/artifacts/vpad_inject and pushed to /data/local/tmp) which creates a
real kernel gamepad via /dev/uinput as the shell user and emits button/hat/stick events on stdin commands.

Usage:
  tools/vpad.py press a|x|y|b|lb|rb|lt|rt|start|back|l3|r3|up|down|left|right [more...]
  tools/vpad.py seq "down down a"          # press sequence, 450 ms apart
  tools/vpad.py stick lx ly rx ry          # set sticks (-32768..32767), neutral again with `stick 0 0 0 0`
  tools/vpad.py bench [--wait-title 90]    # cold-start flow: launch -> title A -> load -> gameplay ->
                                           # pause (start) -> Settings -> Video -> run benchmark, then
                                           # watch logcat until the results screen (menu pacing x2)

The injector process is started once per CLI invocation and kept for its duration (one enumeration).
Build the injector first if missing:
  $NDK/aarch64-linux-android34-clang -O2 -o work/artifacts/vpad_inject tools/vpad_inject.c
"""
import argparse
import shlex
import signal
import struct
import subprocess
import sys
import time
import zlib

signal.signal(signal.SIGPIPE, signal.SIG_DFL)  # die quietly when stdout is piped to `tail`

SERIAL = "192.168.1.13:5555"
DEV_BIN = "/data/local/tmp/vpad_inject"
ROOT = __import__("pathlib").Path(__file__).resolve().parent.parent
BUTTONS = {"a", "b", "x", "y", "lb", "rb", "lt", "rt", "l3", "r3", "back", "start", "mode",
           "up", "down", "left", "right"}


def adb(*args, timeout=60):
    # Logcat carries non-UTF8 bytes (Polish diacritics in some lines); decode leniently instead of dying.
    return subprocess.run(["adb", "-s", SERIAL, *args], capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout)


def ensure_injector():
    local = ROOT / "work/artifacts/vpad_inject"
    if not local.exists():
        sys.exit(f"injector binary missing: {local} (build it per the header comment)")
    r = adb("shell", f"test -x {DEV_BIN} || cp /data/local/tmp/vpad_inject.new {DEV_BIN}")
    if "No such" in (r.stdout + r.stderr) or r.returncode != 0 or True:
        adb("push", str(local), "/data/local/tmp/vpad_inject.new")
        adb("shell", f"cp /data/local/tmp/vpad_inject.new {DEV_BIN}; chmod 755 {DEV_BIN}")


class Pad:
    def __init__(self):
        ensure_injector()
        self.p = subprocess.Popen(["adb", "-s", SERIAL, "shell", DEV_BIN],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        line = self.p.stdout.readline().strip()
        if line != "READY":
            err = self.p.stderr.readline() if self.p.poll() is not None else ""
            sys.exit(f"vpad_inject did not come up (got {line!r} {err!r}); check /dev/uinput access as shell")

    def cmd(self, s):
        self.p.stdin.write(s + "\n")
        self.p.stdin.flush()
        ack = self.p.stdout.readline().strip()
        if ack != "OK":
            print(f"vpad: {s!r} -> {ack!r}", file=sys.stderr)

    def press(self, name):
        if name not in BUTTONS:
            sys.exit(f"unknown button {name!r} (want one of {sorted(BUTTONS)})")
        self.cmd(name)

    def stick(self, lx, ly, rx, ry):
        self.cmd(f"stick {lx} {ly} {rx} {ry}")

    def close(self):
        try:
            self.p.stdin.write("exit\n")
            self.p.stdin.flush()
            self.p.wait(timeout=5)
        except Exception:
            self.p.kill()


def shell(cmd):
    adb("shell", cmd)


def tap(x, y):
    shell(f"input tap {x} {y}")


def logcat_has(pattern, timeout_s):
    t0 = time.time()
    while time.time() - t0 < timeout_s:
        r = adb("logcat", "-d", timeout=30)
        if pattern in r.stdout:
            return True
        time.sleep(5)
    return False


def fresh_press(names, gap=0.45):
    """Press with a freshly created pad, mirroring the manual session that worked: each CLI invocation made
    a new uinput device and the game accepted it immediately, while a long-lived pad's presses stalled at
    'input held, game has not assigned a player index yet'."""
    pad = Pad()
    try:
        for name in names:
            pad.press(name)
            time.sleep(gap)
    finally:
        pad.close()


def heavy_window_count(since_idx=0):
    """Pacing windows with draws/frame > 500: the benchmark's heavy scenes (measured 2541/5169/5065).
    Menu and gameplay sit at 21-106, so >=2 heavy windows prove the benchmark actually ran."""
    r = adb("logcat", "-d", timeout=30)
    lines = [ln for ln in r.stdout.splitlines() if "Frame pacing" in ln]
    heavy = []
    for ln in lines[since_idx:]:
        if "draws/frame=" in ln:
            try:
                d = int(ln.split("draws/frame=")[1].split()[0].split(".")[0])
            except (IndexError, ValueError):
                continue
            if d > 500:
                heavy.append(d)
    return heavy


def screencap_red_fraction():
    """Fraction of red-dominant pixels in the title prompt box (bottom-centre, 1050-1400 x 950-1010).

    The title screen's 'press Start' prompt draws a red-bordered box there (~14% red pixels measured);
    the main menu and settings draw none (0%). Pure-stdlib PNG decode (screencap PNGs are 8-bit RGB/RGBA).
    Returns None when the capture or decode fails."""
    try:
        data = subprocess.run(["adb", "-s", SERIAL, "exec-out", "screencap", "-p"],
                              capture_output=True, timeout=30).stdout
        if data[:8] != b"\x89PNG\r\n\x1a\n":
            return None
        pos, idat, w, h, bitdepth, colortype = 8, b"", 0, 0, 8, 6
        while pos < len(data):
            ln, typ = struct.unpack(">I4s", data[pos:pos + 8])
            pos += 8
            chunk = data[pos:pos + ln]
            pos += ln + 4
            if typ == b"IHDR":
                w, h, bitdepth, colortype = struct.unpack(">IIBB", chunk[:10])
            elif typ == b"IDAT":
                idat += chunk
            elif typ == b"IEND":
                break
        if bitdepth != 8 or colortype not in (2, 6) or w < 1400 or h < 1010:
            return None
        ch = 3 if colortype == 2 else 4
        raw = zlib.decompress(idat)
        stride = w * ch
        out = bytearray(w * h * ch)
        prev = bytearray(stride)
        p = 0
        for y in range(h):
            f = raw[p]
            p += 1
            line = bytearray(raw[p:p + stride])
            p += stride
            if f == 1:
                for i in range(ch, stride):
                    line[i] = (line[i] + line[i - ch]) & 255
            elif f == 2:
                for i in range(stride):
                    line[i] = (line[i] + prev[i]) & 255
            elif f == 3:
                for i in range(stride):
                    a = line[i - ch] if i >= ch else 0
                    line[i] = (line[i] + ((a + prev[i]) // 2)) & 255
            elif f == 4:
                for i in range(stride):
                    a = line[i - ch] if i >= ch else 0
                    b = prev[i]
                    c = prev[i - ch] if i >= ch else 0
                    pp = a + b - c
                    pa, pb, pc = abs(pp - a), abs(pp - b), abs(pp - c)
                    pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                    line[i] = (line[i] + pr) & 255
            out[y * stride:(y + 1) * stride] = line
            prev = line
        n = tot = 0
        for y in range(950, 1010):
            base = y * stride
            for x in range(1050, 1400):
                i = base + x * ch
                tot += 1
                if out[i] > 150 and out[i + 1] < 90 and out[i + 2] < 140:
                    n += 1
        return n / tot if tot else None
    except Exception:
        return None


def _decode_png(data, max_row=None):
    """Decode an 8-bit RGB/RGBA PNG (stdlib only). Returns (w, h, ch, pixels) or None.

    Stops after max_row rows when given (filters only need the previous row, so a prefix is exact)."""
    try:
        if data[:8] != b"\x89PNG\r\n\x1a\n":
            return None
        pos, idat, w, h, bitdepth, colortype = 8, b"", 0, 0, 8, 6
        while pos < len(data):
            ln, typ = struct.unpack(">I4s", data[pos:pos + 8])
            pos += 8
            chunk = data[pos:pos + ln]
            pos += ln + 4
            if typ == b"IHDR":
                w, h, bitdepth, colortype = struct.unpack(">IIBB", chunk[:10])
            elif typ == b"IDAT":
                idat += chunk
            elif typ == b"IEND":
                break
        if bitdepth != 8 or colortype not in (2, 6):
            return None
        ch = 3 if colortype == 2 else 4
        raw = zlib.decompress(idat)
        stride = w * ch
        rows = h if max_row is None else min(h, max_row)
        out = bytearray(w * rows * ch)
        prev = bytearray(stride)
        p = 0
        for y in range(rows):
            f = raw[p]
            p += 1
            line = bytearray(raw[p:p + stride])
            p += stride
            if f == 1:
                for i in range(ch, stride):
                    line[i] = (line[i] + line[i - ch]) & 255
            elif f == 2:
                for i in range(stride):
                    line[i] = (line[i] + prev[i]) & 255
            elif f == 3:
                for i in range(stride):
                    a = line[i - ch] if i >= ch else 0
                    line[i] = (line[i] + ((a + prev[i]) // 2)) & 255
            elif f == 4:
                for i in range(stride):
                    a = line[i - ch] if i >= ch else 0
                    b = prev[i]
                    c = prev[i - ch] if i >= ch else 0
                    pp = a + b - c
                    pa, pb, pc = abs(pp - a), abs(pp - b), abs(pp - c)
                    pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                    line[i] = (line[i] + pr) & 255
            out[y * stride:(y + 1) * stride] = line
            prev = line
        return w, rows, ch, bytes(out)
    except Exception:
        return None


def _screencap_png():
    try:
        return subprocess.run(["adb", "-s", SERIAL, "exec-out", "screencap", "-p"],
                              capture_output=True, timeout=30).stdout
    except Exception:
        return b""


def menu_focus_is_kontynuuj():
    """True when the main-menu focus box sits on KONTYNUUJ (the top item).

    The focused item carries cyan corner brackets; counting cyan edge pixels in the KONTYNUUJ row band
    (x 425-465 + 845-895, y 430-500) measured 214-254 px focused vs 0 unfocused on device captures.
    Menu focus persists between sessions and wraps, so this is the anchor for deterministic
    navigation: cycle UP until this reads true, then DOWN x3 lands on USTAWIENIA."""
    dec = _decode_png(_screencap_png(), max_row=520)
    if dec is None:
        return False
    w, h, ch, px = dec
    if w < 900 or h < 500:
        return False
    n = 0
    for y in range(430, 500):
        base = y * w * ch
        for x in list(range(425, 465)) + list(range(845, 895)):
            i = base + x * ch
            if px[i + 1] > 140 and px[i + 2] > 140 and px[i] < 130:
                n += 1
    return n > 100


def bench_flow(package="com.cyport.android", upscaler="fsr4"):
    """Cold start to benchmark results, mirroring the proven manual sequence (2026-12-12 12:13-12:17):
    launch -> tap START -> ~30 s -> A (title) -> ~50 s load -> main menu -> fresh-pad down x3 + A
    (USTAWIENIA) -> RB x4 (WIDEO) -> up x6 -> A (confirm dialog) -> A (run) -> heavy pacing windows.
    Pacing 'menu' heuristics are NOT trusted: the title, loading and menu all showed 21-61 draws/frame."""
    print(f"launching launcher ({package}, upscaler={upscaler})...")
    shell(f"am force-stop {package}; sleep 1")
    shell(f"echo -n {upscaler} > /storage/emulated/0/Download/games/cyport_upscaler")
    adb("logcat", "-c")
    shell(f"am start -n {package}/.MainActivity")
    # Wait until the launcher window is actually the resumed activity before tapping START (a tap sent
    # during the launch splash is lost, which silently no-ops the whole flow).
    t0 = time.time()
    while time.time() - t0 < 40:
        r = adb("shell", "dumpsys activity activities 2>/dev/null | grep -m1 topResumedActivity")
        if f"{package}/.MainActivity" in r.stdout or f"{package}/com.cyport.android.MainActivity" in r.stdout:
            break
        time.sleep(2)
    time.sleep(5)
    tap(134, 2447)  # GRA tab (the launcher restores the last-used tab; START lives there)
    time.sleep(3)  # tab content swap takes a moment; tapping START into the old page loses the press
    tap(600, 1325)  # launcher START button centre
    # Title advance: with a gamepad connected the prompt asks for Start (the ≡ glyph) - proven on device
    # 2026-12-12 (menu within seconds). A also worked once when touch was the active device. Detect the
    # title by its prompt box pixels (screencap_red_fraction > 5%); boot splash and menu both score ~0,
    # and pacing draws/frame cannot separate them (splash and menu both sit at ~61).
    print("waiting for the title prompt, then press Start (A on retries)")
    seen_prompt = False
    for attempt in range(20):
        red = screencap_red_fraction()
        print(f"  attempt {attempt}: title prompt red fraction={red}")
        if seen_prompt and red is not None and red < 0.05:
            print("title prompt gone (menu or loading)")
            break
        if red is not None and red >= 0.05:
            seen_prompt = True
            fresh_press(["start"] if attempt % 2 == 0 else ["a"])
        time.sleep(6)
    time.sleep(5)  # menu settle
    # Intro video skip: after the title Start, an intro clip plays before the main menu. Per the player's
    # manual experience B skips it (Start too): send B, Start, B to cover both orders.
    print("intro skip: B, Start, B (fresh pads)")
    fresh_press(["b"])
    time.sleep(1.5)
    fresh_press(["start"])
    time.sleep(1.5)
    fresh_press(["b"])
    time.sleep(3)
    # Menu focus persists between sessions and wraps, so anchor it: cycle UP until the focus box is
    # detected on KONTYNUUJ (top item), then DOWN x3 deterministically lands on USTAWIENIA.
    print("anchoring menu focus on KONTYNUUJ (UP cycles detected by screenshot)...")
    for attempt in range(8):
        if menu_focus_is_kontynuuj():
            print("focus on KONTYNUUJ")
            break
        print(f"  attempt {attempt}: not on KONTYNUUJ, pressing UP")
        fresh_press(["up"])
        time.sleep(1.2)
    print("main menu: down x3 -> USTAWIENIA, A (fresh pad)")
    fresh_press(["down"] * 3 + ["a"])
    time.sleep(6)
    print("settings: RB x4 -> WIDEO tab (fresh pad)")
    fresh_press(["rb"] * 4)
    time.sleep(3)
    print("focus the benchmark button: up x6 (fresh pad)")
    fresh_press(["up"] * 6)
    time.sleep(2)
    print("A: confirm dialog; A: run (fresh pad each)")
    fresh_press(["a"])
    time.sleep(2)
    fresh_press(["a"])
    print("benchmark should be running; waiting for heavy windows (>500 draws/frame)...")
    t0 = time.time()
    heavy = []
    while time.time() - t0 < 240:
        heavy = heavy_window_count()
        if len(heavy) >= 2:
            break
        time.sleep(10)
    if heavy:
        print(f"benchmark ran: {len(heavy)} heavy windows {heavy[:6]}")
        print("waiting for the results screen (light windows after the heavy ones)...")
        t0 = time.time()
        while time.time() - t0 < 120:
            time.sleep(10)
            r = adb("logcat", "-d", timeout=30)
            lines = [ln for ln in r.stdout.splitlines() if "Frame pacing" in ln]
            if lines and "draws/frame=" in lines[-1]:
                try:
                    d = int(lines[-1].split("draws/frame=")[1].split()[0].split(".")[0])
                except (IndexError, ValueError):
                    continue
                if d < 200:
                    print("results screen reached (light pacing window after the benchmark)")
                    break
    else:
        print("no heavy windows seen; the benchmark may not have started - check the screen")



def main():
    global SERIAL
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--serial", default=SERIAL)
    sub = ap.add_subparsers(dest="op", required=True)
    p = sub.add_parser("press"); p.add_argument("buttons", nargs="+")
    s = sub.add_parser("seq"); s.add_argument("sequence")
    st = sub.add_parser("stick"); st.add_argument("values", nargs=4, type=int)
    b = sub.add_parser("bench"); b.add_argument("--wait-title", type=int, default=90)
    b.add_argument("--package", default="com.cyport.android")
    b.add_argument("--upscaler", default="fsr4")
    args = ap.parse_args()
    SERIAL = args.serial
    if args.op == "bench":
        bench_flow(package=args.package, upscaler=args.upscaler)  # drives its own fresh pads per step
        return
    pad = Pad()
    try:
        if args.op == "press":
            for name in args.buttons:
                pad.press(name)
                time.sleep(0.45)
        elif args.op == "seq":
            for name in args.sequence.split():
                pad.press(name)
                time.sleep(0.45)
        elif args.op == "stick":
            pad.stick(*args.values)
    finally:
        pad.close()


if __name__ == "__main__":
    main()
