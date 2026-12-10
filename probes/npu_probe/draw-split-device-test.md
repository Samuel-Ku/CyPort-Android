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
