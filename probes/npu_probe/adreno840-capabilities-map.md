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

## 2026-12-09: technologies found after a survey (what is worth trying next)

| technology | what it gives | availability on this phone | state in the port |
|---|---|---|---|
| **`VK_QCOM_image_processing`** (weighted sampling up to 64x64, box filter, block matching) | convolution/upscale filters in the texture unit: Qualcomm's own deck reports 0.25x the time and 0.1x the energy of the manual implementation | Adreno 8-series; **must be confirmed from the logged device extension list** | not used |
| **`VK_QCOM_tile_memory_heap`** (8/14 MB tile heap exposed as a memory heap) | intermediate buffers stay in tile memory instead of LPDDR: less bandwidth, less power, more sustained fps | **explicitly listed for Snapdragon 8 Elite Gen 5** (Vulkanised 2026 deck), and the port already queries the extension | queried, not used |
| **`VK_QCOM_data_graph_model`** (built on `VK_ARM_data_graph`) | run QNN models through Vulkan data-graph pipelines on the **Hexagon NPU** or the GPU - the sanctioned app-level path, which may bypass the SELinux/process-domain wall that blocks direct QNN | needs a driver that exposes the data-graph queue family; **our QAIRT 2.53 has no tool to build the Vulkan pipeline-cache blob**, so a newer SDK is required | not used; this is the most promising NPU route |
| **Adreno Neural Fusion (ANF)** - neural SR + frame generation, `libanf.so` + BSD-3 headers | exactly our goal (SR + FG) with an official Vulkan contract | README says **Snapdragon 8 Elite Gen 6 and higher**; Gen 5 support has to be tested with `IsTechniqueSupported` | not used |
| **AFME 3.0** (Adreno Frame Motion Engine) | driver-side frame interpolation | listed in the Gen 5 product brief, but **no public application API was found** - OEM/Game Turbo internal | not available to a sideloaded app |
| **`VK_QCOM_render_pass_shader_resolve` / `VK_EXT_custom_resolve`** | MSAA custom resolve inside tile memory, no store/load round trip | QCOM extension, QCOM 8-series | not used |

Verification is one log read: the port logs the driver's whole extension list (`Device extensions (N) [i]: ...`), so
`adb logcat | grep "Device extensions"` answers which of these exist on this HyperOS build.

### What this means for the 30 fps floor

1. The floor itself comes from **rendering at 30 and generating to 60** - the port already has two frame-generation
   paths (LSFG from the player's Lossless.dll and the FSR 3 path), plus ADPF and the thermal governor for the
   frequency side. The new SDKs do not change that; they make it cheaper.
2. **`image_processing`** is the cheapest quality win: a weighted sampler can do the spatial upscale/sharpening part
   that currently costs a compute pass.
3. **`tile_memory_heap`** is the cheapest power win, and power is what a sustained 30 fps is really limited by on a
   phone.
4. **`data_graph_model`** is the only remaining path to the NPU from an app that does not fight the firmware.

## 2026-12-09 (device): the GPU upscaler path is parked

Measured on the phone with the in-game benchmark (MetalFX + dynamic resolution, target 30, 51-65% of 1280x720),
same settings for both runs:

| implementation | average fps | min fps | full-screen presentation |
|---|---:|---:|---|
| renderer's own TAAU (kImplOurs) | 39.20 | 23.79 | yes |
| GPU CNN path (kImplGpu, embedded weights) | 32.30 | 24.96 | **no** - 1280x720 in the top-left corner |

Two separate problems, both real:

1. cost: the GPU path is four full-frame passes (upload -> convolution -> store -> composite) where TAAU is two, so
   it loses ~7 fps on this GPU;
2. presentation: with the GPU path the frame lands unscaled in the corner of the 2608x1200 drawable, even though the
   composite dispatches at the output image's own extent. Something in how the game consumes the scaler output
   differs between the early-return implementations and the renderer's own path; it needs a real investigation, not
   a guess.

Decision: the marker `gpu` stays for experiments, the default is `taau`. The GPU path served its purpose (it proved
the shader chain and the weight pipeline end to end, including the embedded-weights packaging) but it is not a
performance path on this device.

The next lever for the console experience is ANF frame generation: the driver accepts the FG technique on this phone
(CreateTechnique and DispatchTechnique both succeed), and frame generation does not compete with whichever upscaler
runs.

## 2026-12-09 (device): Adreno Neural Fusion is closed - the blocker is the driver, not the integration

What was built and measured:

- libanf.so is packaged next to the runtime's libraries (build flag --anf-sdk, binary not committed) and the public
  BSD headers are vendored; `anf_fg.*` loads the library from its own directory and creates the ANF instance;
- on the phone the library loads and prints `Adreno Neural Fusion 0.43.0`, but `CreateInstance` returns ERROR;
- the reason is in the port's own log: `driver=turnip` - the game runs on Mesa's Turnip Vulkan driver, and ANF is part
  of Qualcomm's Adreno driver. The standalone probe worked because it ran outside the game, on the system driver.

The only way to make ANF run is the launcher's DRIVER setting switched to the stock Adreno driver. That driver is very
raw on this phone (visible artefacts in the game), so the trade - better frames from ANF against a broken picture - is
not worth it. ANF stays behind the cyport_anf marker as a record, off by default and not shipped unless asked.

## The frame-generation lever that does work on Turnip

The port already implements the game's own MetalFX frame generation: enable it in the game
(Graphics -> Frame Generation -> MetalFX) and pick the engine in the launcher (GRAPHICS -> Game frame generation:
METALFX uses the game's motion vectors and depth when the MetalFX upscaler is on, CAMERA uses camera motion only,
LSFG needs a Lossless.dll). That is the same 30 -> 60 result ANF would have given, on the driver the game actually
runs well on, and it is the recommended next measurement.
