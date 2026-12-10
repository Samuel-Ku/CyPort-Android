# Draw split + SM8850 profile: the device test (pending, phone was offline)

Build 0.1.356 carries three ports from the archived upstream (CyPort-Android main): the Adreno 830 + Turnip
indexed-draw split (Mesa issue 17166), the Adreno 830 diagnostics and the SM8850 720p launcher profile. Nothing
has been run on the phone yet - it was unreachable (no Wi-Fi route, no USB) when the port was made.

## Test package and markers

The test package is `com.cyport.android.test`; never touch `com.cyport.android` for experiments. Markers live in
the folder that holds the game folder (`/storage/emulated/0/Download/games/`).

| marker | value | what it does |
|---|---|---|
| `cyport_split_indexed_draws` | `1` | forces the split on (the auto decision is Adreno 830 only) |
| | `2` | forces it on without a barrier between chunks (`nowait`) |
| | `off` | turns it off |
| | a number | the chunk size in indices (default 6144) |
| absent | | decided by GPU and driver: off on our Adreno 840 |

The auto gate keys on `model == 0x830` and Turnip; our phone is 0x840, so only the marker can turn it on there.

## What to look for

1. **Install 0.1.356 test APK**, start the game as usual (MetalFX Quality + frame generation, FPS limit 30).
2. Baseline run with the marker **absent**, then the same run with `cyport_split_indexed_draws` = `1`.
   Compare the benchmark (average / min / max) and watch for `VK_ERROR_DEVICE_LOST`, "RBBM: GPC error" or a
   tombstone in logcat - those are the fault the split exists to prevent.
3. The log names the decision on the "MetalFX" / draw-split line; if it says "not Adreno 830 (only the 830
   hangs)", the marker did not take.
4. If the split helps, extend `draw_split::decide` to 0x840 (or keep the marker as the way to enable it).

## SM8850 profile

GAME tab (GRAPHICS section) shows the "Спробувати профіль SM8850 · 720p" button on this phone only
(`Build.SOC_MODEL == "SM8850"`). It sets 720p wide + low latency off. Verifying it is one screenshot of the tab
and one start.

## Diagnostics

Debug tab (ВІДЛАДКА) gained two toggles: `robustBufferAccess` and "Перевірка меж малювання" (DRAW BOUNDS lines
in the log). Both are for artefact hunts, not gameplay; they cost fps while on.

## Outcome on the phone (2026-12-10, build 0.1.363)

- Baseline, marker absent: `Indexed draw split ... OFF -- not Adreno 830 (only the 830 hangs) | GPU model 0x840,
  Turnip yes, Mesa 26.3.0-devel`. The auto gate is Adreno 830 only, as upstream intended.
- Marker "1" is NOT "on": a number in the file is the chunk size, so 1 became the 16-index minimum and the runtime
  split 7875 draws into 2.27 million chunks with 2.26 million barriers in ten seconds - a good reminder that the
  marker takes either words ("on", "nowait", "off") or a chunk size.
- Marker "on" (default 6144): forced ON, and in gameplay it split 2475 draws into 5550 chunks with 3075 barriers per
  ten seconds. No DEVICE_LOST, no RBBM/GPC error, no crash: the workaround is harmless on this GPU.
- The in-game benchmark is not a useful test for it: its scene produced **0 draws above 6144 indices**, so the split
  does nothing there. Its result (29.64 avg with FSR 3, 540p, no frame generation) is a different configuration and
  not comparable to the MetalFX Quality + frame generation runs (59.55 avg / 56.07 min).

Conclusion: keep the split auto (off on 840, on for 830), and use the marker only if a large-draw hang ever shows up
on this phone. Nothing in the test argues for enabling it by default here.
