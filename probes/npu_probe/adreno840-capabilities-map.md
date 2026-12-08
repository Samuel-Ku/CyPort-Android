# Adreno 840 / SM8850 hardware features vs the CyPort port — what already exists, what is missing

Audit of the five hardware/system technologies proposed for extra FPS and heat headroom, against the port's code. The
point is to avoid building what is already there and to name the one real gap.

| # | feature | state in the port | evidence |
|---|---|---|---|
| 1 | **AFME / Qualcomm Frame Generation** | not integrated; the port has its own frame generation instead: FSR 3 over the MetalFX upscaler, plus LSFG from the player's Lossless.dll. VisionBoost is the sanctioned OEM path (no applicationId impersonation). | `cp2077_runner.cpp:1252`, `runtime/graphics/framegen/lsfg_host.cpp` |
| 2 | **SGSR 2** | **already implemented and switchable at runtime**: the game's MetalFX temporal upscaler has two implementations, ours (TAAU + RCAS) and Snapdragon Game Super Resolution 2 (`shaders/sgsr2_*.comp`); the panel switches them live and the new one restarts its history. Falls back to ours when motion vectors are missing. | `runtime/graphics/metal/metal_api.hpp:237-248` |
| 3 | **ADPF (PerformanceHintSession)** | **fully implemented**: sessions, target work duration, per-frame reporting, hinted-thread scanning every 10 s on its own thread, `setPreferPowerEfficiency` (API 35), an A/B switch for the legacy measure, and a settings toggle. | `runtime/graphics/vulkan/perf_hint.{hpp,cpp}`, `cp2077_runner.cpp:1847-1878` |
| 4 | **Thermal headroom** | **read already, but only logged**: `AThermal_getThermalHeadroom` via libandroid, cached for 1 s, printed in the ADPF window line. It does not drive any decision. | `perf_hint.cpp:611` (`thermal_headroom()`), used at `perf_hint.cpp:436` |
| 5 | **Adreno Vulkan extensions** | `VK_QCOM_tile_shading` and `VK_QCOM_tile_memory_heap` are queried into capabilities; the driver's **entire extension list is logged** sorted, so availability of anything else is a log read, not a guess. `VK_KHR_dynamic_rendering` is checked as a feature. `VK_QCOM_render_pass_transform` and `VK_EXT_fragment_density_map` are not handled anywhere. | `runtime/graphics/vulkan/vk_context.cpp:330-350` |
| 6 | **MediaCodec zero-copy video** | absent; no `AMediaCodec` in the runtime. CP2077 plays its cutscenes through the engine's own decoder, so a zero-copy path would have to intercept the engine, not the platform. | — |

## The one real gap

**Thermal-driven adaptation.** The port already reads the thermal headroom and can switch its upscaler implementation
at runtime, but nothing connects the two: the headroom is informational and the upscaler choice is a manual setting.

That is the smallest change with a measurable effect, and it is exactly what the NPU upscaler needs as its consumer:

1. A governor (opt-in, with hysteresis so it cannot flap): headroom below a threshold for N seconds switches the
   MetalFX upscaler implementation to the cheaper one; sustained recovery switches back.
2. The same hook is where the NPU upscaler slots in later — it is one more implementation of the same interface
   (`set_mtlfx_upscaler`), so the render path does not need a second integration point.
3. Every switch is logged with the measured headroom, so an A/B can be read from the log rather than argued about.

## What is not worth building

- **AFME**: the port already has two frame-generation paths, and the Qualcomm SDK is not available offline. VisionBoost,
  the OEM route, already works without touching the renderer.
- **MediaCodec zero-copy**: the video is decoded by the game engine; the platform decoder is not in the path to
  intercept.
- **render pass transform / fragment density map**: worth *checking in the driver extension log* before writing code,
  and only meaningful if the port's own passes (not the game's) dominate. The extension list is already logged.
