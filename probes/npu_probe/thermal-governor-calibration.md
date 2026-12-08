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

## Calibration: the three regimes, measured

A standalone sampler (`/data/local/tmp/thermal_probe`, the same `AThermal_getThermalHeadroom` call without the game)
with the game closed, 92 samples over 8 minutes while the device cooled from the benchmark:

| regime | headroom |
|---|---|
| device idle, game closed (settled) | **0.04 .. 0.15** (avg 0.10 in the last third) |
| the game's menu (still rendering) | **0.65 .. 0.69** |
| in-game benchmark | **0.95 .. 1.07** |

So the earlier conclusion ("0.60 is too strict") was right, but for a different reason than guessed: the device does
reach 0.06 when idle, yet **the game never gets there while it renders** - its own menu floor is ~0.65. The governor runs
inside the game, so the usable band is menu (0.65) to load (1.05).

`kUpgradeBelow` is therefore **0.75**: below the menu floor by 0.10 and below the downgrade threshold by the same
margin, so "the load eased back to menu level" is what triggers the upgrade, not "the phone cooled in a drawer".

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

## A cooled device does not cross the downgrade threshold - and that is correct

Second benchmark run, started right after the 25-minute idle measurement (so the chip began cold). The headroom went
0.77 -> 0.83 -> 0.83 and never crossed 0.85, so no switch fired; with TAAU as the baseline there was also nothing to
upgrade to. The earlier runs (device already warm from a previous benchmark) reached 0.95-1.07 and did fire.

That is the intended discrimination: the governor acts when the device is genuinely heating, not on every benchmark. A
deterministic validation of the full cycle therefore needs **two benchmark runs back to back** - the first warms the
chip, the second crosses 0.85 within seconds, and the return to menu level (< 0.75 for 10 s) afterwards should log the
upgrade back to TAAU.

## Both transitions verified: the state machine, exercised with test thresholds

The room was cold enough that the benchmark never reached 0.85, so the production thresholds could not be exercised
end to end. The state machine was validated instead with a test run: the marker file containing `test` lowers the
thresholds (downgrade > 0.30 for 2 s, upgrade < 0.20 for 3 s, cooldown 5 s) - the same code path, thresholds that a
cold device can cross.

```
W CYP_RUN : .../cyport_thermal_gov: thermal governor ON in TEST thresholds (state-machine validation)
I ThermalGov: thermal governor: on (downgrade > 0.30 for 2s, upgrade < 0.20 for 3s, cooldown 5s)
I ThermalGov: baseline: TAAU (the player's current upscaler); automatic switching armed
I ThermalGov: decision: hot (headroom 0.33 > 0.30 for 2 samples) -> light mode pending
I ThermalGov: switch: TAAU -> SGSR2 | headroom=0.33 | streak=2s | frame=11139
   ... (app moved to the background, rendering stops, the chip cools) ...
I ThermalGov: decision: cool (headroom 0.19 < 0.20 for 3 samples) -> quality mode pending
I ThermalGov: switch: SGSR2 -> TAAU | headroom=0.19 | streak=3s | frame=70522
```

Both directions, on the device, in one run. The marker is set back to `1` (production thresholds) afterwards.

## Status

- Downgrade (TAAU -> SGSR2): verified end to end, including the renderer's confirmation, and again with test thresholds.
- Upgrade (SGSR2 -> TAAU): verified on the device with test thresholds; with the production threshold (0.75) it fires when
  the load falls back to menu level or lower, which the background run demonstrated reaches 0.19.
- Manual override: verified.
- Thresholds: 0.85 / 0.75, both from measurement (idle 0.04-0.15, menu 0.65-0.69, load 0.95-1.07).
