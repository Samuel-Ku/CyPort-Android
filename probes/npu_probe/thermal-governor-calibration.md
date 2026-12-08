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

## The downgrade path, verified on the device

Restarted the game with TAAU saved as the upscaler (the governor then takes TAAU as its baseline and arms), ran the
benchmark. Three log lines, in order:

```
I ThermalGov: baseline: TAAU (the player's current upscaler); automatic switching armed
I ThermalGov: decision: hot (headroom 0.89 > 0.85 for 3 samples) -> light mode pending
I ThermalGov: switch: TAAU -> SGSR2 | headroom=0.89 | streak=3s | frame=139542
I CYP_MTL : MetalFX temporal upscaler: ours (TAAU + RCAS) -> SGSR 2 (from the next encode)
```

So the whole chain works: ADPF headroom -> hysteresis decision -> switch applied on the render thread -> the renderer
confirms the new implementation.

**Honest caveat**: at these benchmark settings the game was not using the MetalFX temporal upscaler at all
(`MetalFX temporal encodes=0 ... FSR or none`), so the swap changed the installed implementation but not the picture. This
proves the control path, not a visual or FPS effect. To measure the effect, the game must actually use the MetalFX
temporal path (its own setting), and then compare TAAU against SGSR 2 under load.

**Upgrade path still unverified**: it needs ten consecutive samples below 0.60, and the idle reading was 0.68-0.69, so on
this device it would never fire. That threshold needs the long idle measurement before it is changed.

## Manual override, as specified

Switching the implementation by hand in the game's settings produced exactly the specified behaviour:

```
I ThermalGov: manual switch to TAAU; automatic switching disabled for this session
```

and the governor stayed out of the way for the rest of the session.
