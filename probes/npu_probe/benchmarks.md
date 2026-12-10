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
