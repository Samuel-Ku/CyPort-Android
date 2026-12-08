# Thermal governor: first device data and what it says about the thresholds

Run on the POCO F8 Ultra (build 0.1.314), marker `cyport_thermal_gov=1`, in-game benchmark (720p, GPU-bound, ~39 fps,
GPU busy 89 %).

## What worked

```
W CYP_RUN : /storage/emulated/0/Download/games/cyport_thermal_gov: thermal governor ON for this run
I ThermalGov: thermal governor: on (downgrade > 0.85 for 3s, upgrade < 0.60 for 10s, cooldown 20s)
I ThermalGov: baseline: SGSR2 (the player's current upscaler); automatic switching armed
```

The sampling thread reads the headroom once a second and the baseline is taken from the player's current upscaler. No
false switching, no interference with the render thread.

## Headroom measured (ADPF window line, once per 10 s)

| moment | headroom |
|---|---|
| before the benchmark (game on title screen) | 0.68, 0.69 |
| benchmark ramping up | 0.81 |
| benchmark under load | **0.95, 1.06, 1.07** |
| after the benchmark | 1.06 ... 0.89 ... 0.97 ... 0.89 (still hot) |

So the scale behaves exactly as the NDK header describes: 1.0 is the SEVERE threshold and the benchmark sits above it.
The downgrade threshold of 0.85 is therefore in the right place — the device crosses it within seconds of real load.

## What did not happen, and why

No switch was logged, and that is correct: the governor's baseline was SGSR2 (already the light mode), so the "hot"
branch had nothing to switch to. A downgrade is only observable with the quality mode (TAAU) as the baseline.

## Calibration problem found

`kUpgradeBelow = 0.60` is **too strict for this device**: the headroom sat at 0.68-0.69 with the game idle on the title
screen, i.e. it never entered the upgrade band, so a cooled-down device would stay in the light mode forever. The
hysteresis band (0.60..0.85) also overlaps the idle reading, which is the opposite of what it should be.

Before changing the constant, the honest measurement to make is a **long idle observation** (20-30 min after a benchmark
run, game closed or on the title screen) to see where the headroom settles on a genuinely cool device. Then the upgrade
threshold moves to something like "below the idle value by a margin" instead of a guessed number.

## Next test: the downgrade path

Set the upscaler implementation to the quality mode (TAAU / "ours") in the game's graphics settings, run the benchmark
again: the governor should log `[ThermalGov] switch: TAAU -> SGSR2 | headroom=... | streak=3s | frame=...` within a few
seconds of crossing 0.85.
