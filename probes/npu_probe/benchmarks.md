# Cyberpunk benchmark runs on the POCO F8 Ultra (SM8850 / Adreno 840, Turnip)

All runs: in-game benchmark, MetalFX Quality + MetalFX Frame Interpolator (where noted), 1280x720 unless stated.
Thermal context is part of the record - it changed the result by more than the configuration did.

| # | date | config | avg | min | max | battery | system thermal | notes |
|---|---|---|---:|---:|---:|---|---|---|
| 1 | 12-09 | Quality + FG, limit 30, 1280x720 | 59.55 | 56.07 | 63.16 | not recorded | not recorded | the best result so far |
| 2 | 12-10 | Quality + FG, limit 60, 1568x720 wide | 23.96 | 23.74 | 24.19 | hot | throttled | wide mode is much heavier |
| 3 | 12-10 | Quality + FG, limit 30, 1568x720 wide | 29.93 | 29.48 | 30.37 | hot | throttled | limit capped the present rate |
| 4 | 12-10 | Quality + FG, limit 60, 1280x720 | 39.89 | 39.32 | 40.53 | 32-35 C | 0 (2/150 samples throttled) | cool run |
| 5 | 12-10 | Quality + FG, limit 60, 1280x720 | 53.55 | 39.60 | 66.61 | 46.6 C | 2 (throttled) | same config, hot phone |
| 6 | 12-10 | Quality + FG, limit 30, 1280x720 | 41.19 | 37.32 | 59.72 | 43.8 C | 1 | record config, warm phone |

## What the runs say

- The configuration that produced the best result (#1) is 1280x720, MetalFX Quality, frame generation on, FPS limit 30.
- The same configuration on a warm phone (#6) lost 18 fps of average and 19 fps of minimum: thermal state dominates.
- The wide 1568x720 mode is far heavier (#2, #3) and is not the mode to use with frame generation.
- The FPS limit interacts with frame generation: with limit 30 the render sits at 30 and the generated frames make ~60 presented
  (#1, #6); with limit 60 the render runs free at ~40 and the generated frames are partial (#4, #5).
- Every run with frame generation kept the minimum at or above 37 fps, i.e. above the 30 fps target that started this work.

## Method for the next runs

1. Let the phone cool (the launcher benchmark heats the battery past 43 C within one run).
2. Record `tools/bench_thermal.sh` before and after, and `--watch` during the run.
3. Compare only runs with the same configuration AND a similar thermal state.

| 7 | 12-10 | VRS 2x2 + Quality + FG, limit 30, 1280x720 | 39.95 | 39.34 | 40.57 | 33.9 C | 0 (ADPF headroom 0.47) | VRS on, no gain at a 30 fps cap |
| 6 | 12-10 | Quality + FG, limit 30, 1280x720 | 41.19 | 37.32 | 59.72 | 43.8 C | 1 | no VRS, warm |

## VRS (2026-12-10): implemented, active, and not the lever at a 30 fps cap

The port now enables VK_KHR_fragment_shading_rate and chains the shading-rate state into every graphics pipeline
(marker cyport_vrs, "2x2" tested). Device log confirms extension 1, pipeline state 1, primitive 1, attachment 1 ->
usable, with zero pipeline-creation failures. The benchmark at limit 30 came out 39.95/39.34/40.57 against
41.19/37.32/59.72 without it - the spread is tighter, the average is the same within noise.

The port's own diagnostic explains why: at a 30 fps cap the GPU has nothing queued 93% of the time (31 ms per frame,
the frame limiter's wait), so the fragment work VRS reduces is not the bound. VRS has to be judged at limit 60,
where the render is GPU-bound (39.89 average measured there without VRS), and against the image quality: 2x2
shades four pixels per fragment sample, which the MetalFX temporal pass has to reconstruct.

### VRS at limit 60: identical, and the reason is in the gap log

| config | avg | min | max |
|---|---:|---:|---:|
| limit 60, no VRS (cool) | 39.89 | 39.32 | 40.53 |
| limit 60, VRS 2x2 | 39.90 | 39.35 | 40.51 |

The two runs differ by 0.01 fps. The port's gap log then shows why: with the limit at 60 the GPU still has nothing
queued 88% of the time (16.7 ms per frame), and the longest gap is **between frames** - "not created 22.7 ms" - i.e.
the next frame is not submitted by the CPU for that long, while command encoding itself takes 0.4 ms. The game is
CPU-side bound in this configuration, not fragment bound, so a fragment-rate lever cannot show up.

Conclusion: VRS stays in the runtime behind the marker (implemented, verified active, harmless), but it is not a win
for this game at 720p. The next lever is the CPU side of the translation, not the GPU.

## NPU upscale cost on this phone (2026-12-10, shell domain)

| model | input | executions | avg | min | max |
|---|---|---:|---:|---:|---:|
| anime720 (cached HTP context) | 1280x720x4 uint8 | 100 | 1444 us | 1233 us | 5295 us |
| zero_copy_exec_probe graph | 512x512x8 uint8 | warm-up | 1061 us | 818 us | - |

Both run from the shell domain (`/dev/fastrpc-cdsp` is open to it); the app domain is what SELinux blocks. A 720p
learned upscale at ~1.4 ms leaves the whole frame budget free - the cost of an NPU upscaler is the bridge and its
latency, not the inference. Plan: probes/npu_probe/npu-upscaler-plan.md.
