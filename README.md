<p align="center">
  <img src="android-app/src/main/res/mipmap-xxxhdpi/ic_launcher.png" width="128" alt="CyPort-Android icon">
</p>

<h1 align="center">CyPort-Android</h1>

<p align="center">
  Runs the <b>macOS (Apple silicon) build of Cyberpunk 2077</b> natively on Android ARM64 phones,<br>
  with no CPU emulation and no virtual machine.
</p>

---

CyPort-Android is a small, purpose-built runtime. It loads the game's own ARM64 Mach-O binary and runs it directly
on the phone's CPU. It provides only what that one binary needs: the Darwin system interface, the Objective-C
runtime, the macOS frameworks the game calls, and a Metal → Vulkan layer with its own AIR → SPIR-V shader
translator. It is not a general macOS emulator. Anything the game asks for that is not implemented is written to the
log by name.

The project is named after, and was guided by, [CyPort](https://github.com/Thijs2004/CyPort), which runs the same
macOS build on iOS. CyPort-Android is a separate implementation for Android: see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

> **You need your own copy of Cyberpunk 2077 for macOS.** No game files are included, and none will be. Do not open
> issues asking for them, and do not attach them anywhere.

## Status

Experimental. The reference phone is an **OPPO K13 Turbo Pro** (Snapdragon 8s Gen 4, Adreno 825, Android 16,
12 GB RAM, not rooted). On that phone:

- the base game and **Phantom Liberty** start, saves load, and the world is playable, at roughly 15-30 fps depending
  on settings, resolution and heat;
- it works on Qualcomm's own Vulkan driver and on Mesa Turnip drivers installed through the launcher.

The launcher, the game-file check and a full game run were also verified on a **POCO F8 Ultra** (Snapdragon 8
Elite Gen 5 / SM8850, Adreno 840, 12 GB RAM, Android 17 / HyperOS 4). The test configuration is a user-installed
patched `Turnip_Gen8_V39-patched` driver (Mesa 27.0.0-devel) with `TU_DEBUG=sysmem` and LSFG x2: the game held
**60 FPS for 22 minutes**, GPU busy about 90 %, `thermal status none`, with no `DEVICE_LOST`. See
[Adreno 840 / Snapdragon 8 Elite Gen 5](#adreno-840--snapdragon-8-elite-gen-5) for the driver/API differences and
caveats.

Other Snapdragon / Adreno phones may work. Other GPUs (Mali, Xclipse, PowerVR) have not been tried. Expect bugs,
long first starts while shaders compile, and heat.

Native mod bring-up is also researched in the lab on the same GOG 2.5.0 build: RED4ext 1.29.1,
GOG-patched TweakXL/ArchiveXL/Codeware and a GOG-ported CET 1.38.0 load through a libc++/Mach shim;
CET boots, its hooks chain and Lua mods run `onInit`. This is lab-only research, not part of the stock
APK; see [Native mods (research)](#native-mods-research).

## Adreno 840 / Snapdragon 8 Elite Gen 5

Tested on a **POCO F8 Ultra** (model 25102PCBEG, SM8850, Adreno 840, 12 GB RAM, Android 17 / HyperOS 4). The
launcher starts, the game-file check accepts the installed voice packs, and a full run was made:

- driver: **Turnip_Gen8_V39-patched** (Mesa 27.0.0-devel, `TU_DEBUG=sysmem`), Vulkan **1.4.367**, device ID
  `0x44050a31`;
- 60 FPS guest frames, LSFG x2 to the 120 Hz panel (37 200 generated frames on 37 691 game frames), GPU busy
  about 90 %, `thermal status none`, no `DEVICE_LOST` in 22 minutes;
- Qualcomm's system driver on the same phone reports Vulkan **1.4.295**, **190 device extensions** and the full
  `VK_KHR_ray_tracing_pipeline`; it was checked with device init and a PSO warm-up pass (the PSO library was empty at that point), not with a long run.

The runtime needs no Adreno 840-specific code path to boot: the GPU is identified from the Vulkan device name
(`Adreno (TM) 840` -> model code `0x840`), and the generic Adreno paths handle it.

### What is actually new compared with Adreno 830

On paper the 840 is a faster 830, not a new architecture: both are 3 nm A8xx parts with LPDDR5X-5300; the 840 runs
at 1200 MHz instead of 1100 MHz (3686.4 vs 3379.2 GFLOPS FP32, about +9 %). The bigger difference is the software
stack:

- **Vulkan 1.4** on the 840 (system 1.4.295, Turnip 1.4.367) against **Vulkan 1.3.284** in the Adreno 830 log.
- The 840 **system driver exposes 190 extensions; the 830 one 165**, and 25 are absent from the 830 log:
  `VK_KHR_ray_tracing_pipeline` (the 830 exposes ray query only), `VK_EXT_mesh_shader`,
  `VK_KHR_cooperative_matrix`, `VK_ARM_data_graph` / `VK_ARM_tensors` / `VK_QCOM_data_graph_model`,
  `VK_QCOM_tile_shading` / `VK_QCOM_tile_memory_heap`, `VK_QCOM_queue_perf_hint`,
  `VK_KHR_pipeline_binary` / `VK_EXT_graphics_pipeline_library`,
  `VK_KHR_present_id2` / `VK_KHR_present_wait2` / `VK_EXT_present_timing`, `VK_KHR_maintenance7`.
- Turnip on the 840 exposes mesh shaders, `VK_EXT_present_timing`, `VK_KHR_present_id2` / `present_wait2` and
  maintenance7, but not the Qualcomm tile/AI/RT-pipeline extensions.

Caveat: the 830 log is from a different (older) Qualcomm driver build, so part of the 25-extension gap is driver
version, not silicon. The full RT pipeline, mesh shader, cooperative matrix, data graph/tensors and tile-shading
extensions are the ones most likely to be 840-generation capabilities.

### Driver choice

- **Tested: patched Turnip.** `Turnip_Gen8_V39-patched` (Mesa 27.0.0-devel) reports device ID `0x44050a31` and
  runs. Unpatched upstream Mesa lists `0x44050A31` only, while some retail SM8850 units report the v2 ID
  `0x44050A21`; such a build refuses the GPU. Use a patched build (Mesa MR, or `butilly/mesa-turnip` PR #17/#18)
  or the system driver.
- **System Qualcomm driver:** Vulkan 1.4.295, 190 extensions, full RT pipeline; checked here with device init and
  PSO warm-up. It is the safer choice for RT experiments and exposes the QCOM tile/AI extensions Turnip lacks.

### Ray tracing: keep it off for now

The runtime requests `VK_KHR_ray_query` from every driver that exposes it (the game's own Ray Tracing setting then
decides whether it traces). On Adreno 8xx an RT pipeline can link a function whose `functionHandleWithFunction` is
`0`; the runtime builds the pipeline with that invalid handle and the GPU can be lost (`read-invalid addr=0x0`,
reported on Adreno 830). The 840 system driver now exposes the full RT pipeline, which makes RT more tempting, but
the invalid-handle bug is in the port's translation, not in the driver. Leave Ray Tracing off until the handle
check lands.

### Memory and clocks

- Leave **Memory for the game = AUTO** on the 12 GB phone: the log shows 11 083 MiB, the game's low-memory mode
  off and the Metal working set at 3 GiB. The 3 GiB cap is deliberate: the game sizes its heaps from it, and
  Adreno's maximum single allocation is 1 GiB. Forcing 8 / 6 / 4 GB turns on low-memory mode and lowers texture
  quality; it is a small-RAM workaround, not an upgrade.
- **GPU Turbo worked on this phone:** the log shows `MAX CLOCK: KGSL context 85` and `GPU turbo: max clock`
  (PWR_MAX power constraint refreshed every 40 ms). The GPU clock itself is not readable on this firmware
  (`GPU clock n/a`), so compare FPS with Turbo off if in doubt.

### Settings that work well on this class of phone

- The tested run used 1280x720 render resolution and LSFG x2: 60 FPS guest frames, 120 Hz panel, GPU about 90 %.
- 1080p for sharper output (720p for more headroom), FSR 3 Quality, a 60 FPS limit with LSFG x2 if the panel
  supports 120 Hz.
- Ray tracing off; GPU Turbo max-clock; ADPF on; big cores for game threads.
- PSO warm-up on; shader pre-translation (0.1.293+) once, about 850 MB of cache.
- `TU_DEBUG` flags (`sysmem`, `nolrz`, `syncdraw`, `nocb`) apply to Turnip runs only; the system driver ignores
  them.

### What could be improved (research; not implemented here)

1. **Turnip A840 v2 detection.** A patched Turnip works, but an unpatched one refuses the GPU. The launcher should
   detect that and say so instead of a generic start failure.
2. **RT handle guard.** Check every linked-function handle before creating an RT pipeline; if one is `0`, skip that
   pipeline, log it, and hide/disable the game's Ray Tracing setting rather than losing the device.
3. **Use the 840 presentation and pipeline extensions.** `VK_KHR_present_id2` / `present_wait2` /
   `VK_EXT_present_timing` could tighten LSFG pacing (223 generated frames were left out in the test run), and
   `VK_KHR_pipeline_binary` / `VK_EXT_graphics_pipeline_library` could cut shader-compile stutter.
4. **Tile memory control.** `VK_QCOM_tile_shading` / `VK_QCOM_tile_memory_heap` are exposed by the system driver
   (not Turnip); they could give the Metal->Vulkan layer explicit GMEM/tile control for render passes.
5. **A840 profile.** A launcher profile with the tested driver, 720p/1080p, LSFG x2, RT off, Turbo max-clock, Auto
   memory and PSO warm-up, with the reasons shown in the UI.
6. **Logging.** Print the raw Vulkan `deviceID` and the A840 v2/v3 variant in the device banner, so Turnip and
   system-driver reports are unambiguous.

## Native mods (research)

Prebuilt macOS arm64 mods for *Cyberpunk 2077* can be loaded in the lab on the GOG 2.5.0 arm64 build
on the POCO F8 Ultra. Notes, patches, address tables and the build helper live in
[`modding/`](modding/README.md); no game files, mod archives or third-party binaries are stored here.

**Verified on POCO (GOG 2.5.0 executable `aadfdbdf…22b3f9ce`):**

- **Runtime compatibility:** two small Darwin fixes (`dlsym` C++ mangled-symbol fallback and `dladdr`)
  plus a lab bundle with Apple libc++/libc++abi/libunwind and Mach/ObjC shims let the prebuilt macOS
  dylibs load.
- **RED4ext 1.29.1 + plugins:** RED4ext initializes (2/2 core hooks, 5/5 SDK self-checks), and
  GOG-patched TweakXL 1.11.4, ArchiveXL 1.27.4 and Codeware 1.21.2 load. TweakXL imports YAML tweaks
  in memory (213k+ records) without changing on-disk TweakDB files; ArchiveXL loads `.xl` extensions
  (After Dark Lingerie loaded its 22 archives and ran 15 s to rendered frames).
- **CET 1.38.0 (GOG port):** built from pinned source with all 90 SDK/Codeware/CET address rows remapped,
  pool tables regenerated, shared hook chains wired and a CyPort `Info.plist` version fallback. On device
  it reports bundle 2.5.0, installs 15/15 CET hooks (13 direct, 2 chained at tick 1 into
  ArchiveXL/Codeware), starts the Lua VM through `ScriptBinderLoad`, runs a test mod's `onInit`, fires
  `onTweak` / `onInit`, and stays alive 35 s to the title screen. `hookstats.json` recorded 128/128
  installed hooks.
- **Mod files staged:** After Dark Lingerie, Panam/Judy/NPCs Hyst body archives and Nola Romantic
  Lingerie `.archive` / `.xl` / YAML were installed on the device with `cymod verify` 24/24 OK; saves and
  `UserSettings.json` were unchanged.

**Known limits / not yet done:**

- Some upstream ArchiveXL/Codeware/TweakXL hooks are unported on GOG (9 hooks still fail `Detour -2`:
  TweakXL 1, Codeware 2, ArchiveXL 6); features depending on them (Equipment-EX, Virtual Atelier,
  `WidgetSpawningService`, some voice/appearance hooks) do not work yet.
- CET TweakDB name metadata is unavailable because the macOS executable does not export
  `OodleLZ_Decompress` (non-fatal). `exEntitySpawner` is driven without a FunctionalTests system object
  (non-fatal warning); in-world spawner/item behavior is untested.
- CET was validated at boot/Lua level: overlay rendering was not opened visually over ADB, no save was
  loaded, and in-world visual placement of adult mods is pending.
- Everything here is lab-only: the owner APK and original `red4ext/` are restored after tests, saves are
  compared by hash only and never copied off the device. The stock launcher build does not include the
  runtime fixes or the libc++ bundle yet.

Details: [modding README](modding/README.md) · [runtime stack](modding/runtime-stack.md) ·
[CET GOG port](modding/cet-gog-2.5.0-port.md) · [mod install notes](modding/mod-install-notes.md) ·
[patches](modding/patches) · [address table](modding/data) · [build helper](modding/tools).

## Features

- Mach-O loader and Darwin / Objective-C runtime for the game binary (no `dyld`, no Darwin kernel).
- Metal → Vulkan translation, with an AIR → SPIR-V shader translator and a persistent pipeline cache.
- Output upscaling with **AMD FSR 1** or **Snapdragon GSR 1**, a render-resolution setting and a widescreen mode.
- The game's own upscalers: **AMD FSR 3** is added to the game's Resolution Scaling menu (the default on the first
  run, quality "Quality"), and the game's **MetalFX** upscaler runs either on the port's own implementation or on
  **Snapdragon GSR 2**.
- Frame generation:
  - the game's own **AMD FSR 3** frame generation (with Resolution Scaling = AMD FSR 3);
  - the game's own **MetalFX Frame Interpolation** option, reimplemented on Vulkan;
  - **LSFG** (Lossless Scaling frame generation), using the shaders from *your own* `Lossless.dll`;
  - while any of them runs, the app asks the display for its fastest refresh rate.
- Custom Vulkan drivers: install Mesa Turnip or Qualcomm driver packages (adrenotools `.zip`) from the launcher. On
  SM8850 / Adreno 840, an unpatched Turnip can refuse the v2 chip ID; a patched build works (see the Adreno 840
  section).
- Optional ray tracing through Vulkan ray query, on drivers that expose it (experimental; keep it off on Adreno 8xx
  for now, see the Adreno 840 section).
- In-game overlay: HUD (FPS, temperatures, CPU / GPU / RAM load), per-group graphics presets, upscaler, frame
  generation, FPS limit, CPU core selection, GPU Turbo, low latency, Android ADPF hints.
- On-screen gamepad, plus USB / Bluetooth controllers.
- An offline GOG Galaxy shim, so the game and its DLC start without the GOG client.
- English interface by default, Ukrainian available (the EN / UA switch at the top of the launcher).

## Requirements

**Phone**

- Android 12 or newer (API 31+), 64-bit ARM (arm64-v8a).
- A Snapdragon SoC with an Adreno GPU. This is the only tested hardware.
- RAM: 12 GB is the tested size (OPPO K13 Turbo Pro and POCO F8 Ultra). The launcher can tell the game that the
  phone has less (SYSTEM tab, "Memory for the game"), in case the system closes it for lack of memory.
- Free storage for the installed game, plus room for the shader cache.

**Game files** (yours)

- *Cyberpunk 2077* for **macOS, version 2.5** (the GOG release), optionally with *Phantom Liberty*. The launcher
  needs the installed game folder: the folder that contains `Cyberpunk2077.app`. This project has no installer for the
  `.pkg` files. Install the game the way you normally would and copy that folder to the phone.
- Default location on the phone: `/sdcard/cyport-android/game`. Another folder can be chosen on the **SYSTEM** tab.

**Optional**

- `Lossless.dll` from your own installation of [Lossless Scaling](https://store.steampowered.com/app/993090/)
  (Steam), for LSFG frame generation. Choose it on the launcher's **GRAPHICS** tab. It is copied into the app's
  private storage and never leaves the phone. The game's MetalFX frame generation works without it.
- Vulkan driver packages (Mesa Turnip builds in the adrenotools `.zip` format), installed on the **GRAPHICS** tab.

## Install and run

1. Build the APK (below), or take one from the releases if there are any. Install it on the phone.
2. Copy the game folder to `/sdcard/cyport-android/game`, or to another folder that you then choose on the
   **SYSTEM** tab.
3. On the **SYSTEM** tab, grant *All files access*. The runtime needs it to read the game files and write logs.
4. Tap **Start** on the **GAME** tab. The first start compiles a large number of shaders. Later starts reuse the
   cache.

Before a start, the launcher checks the game folder against the files of a complete 2.5.0 install: names and sizes,
not contents. It also checks again each time you return to the launcher. If a file is missing or has the wrong size
(a copy cut short, or another game version), a red box above **Start** says so, and the game does not start. Tap the
box to see the list of files, grouped by folder. **Check** on the **SYSTEM** tab runs the same check. Phantom Liberty
and the voice-over languages are optional: any installed `lang_*_voice.archive` is accepted (Polish, Russian,
English, whatever the copy has), and a missing voice pack never blocks a start. `tools/game_manifest.py` writes the
list from a complete game folder.

Logs go to the `logs` subfolder of the game folder, for example `/sdcard/cyport-android/game/logs`. The **LOGS** tab
shows the latest one and can share it. Please attach the log when you report a problem.

## Building

The build does not use Gradle. `tools/build_apk.py` calls the Android tools directly: `clang++` from the NDK for the
native runtime, `kotlinc` and `d8` for the launcher, then `aapt2`, `zipalign` and `apksigner`. Before building, it
checks for each tool it needs and downloads any that are missing.

### Quick start

Windows:

```powershell
.\build.bat
```

Linux / macOS (Python 3.9+ must be on `PATH`):

```sh
./build.sh
```

The APK is written to `work/CyPort-Android.apk`.

### Modes

| Command | What it does |
|---|---|
| `build.bat` / `./build.sh` | Build `work/CyPort-Android.apk` |
| `build.bat install` | Build, install over USB (`adb`, USB debugging on) and start the launcher |
| `build.bat deps` | Only check and download the toolchain |
| `build.bat clean` | Rebuild every native object (drop the object cache) |
| `build.bat ludashi` | Also build `work/CyPort-Android-ludashi.apk`, install both and start that one |

The `ludashi` variant is the same app under the package name `com.ludashi.benchmark` (label "CyPort LD"). Some vendor
firmwares lift their performance limits for known benchmark packages. It installs next to the normal app.

Any further arguments are passed to `tools/build_apk.py`; run `python tools/build_apk.py --help` for the full list. On
Windows, `nopause` skips the final "press a key".

Every build increases `versionCode` / `versionName` and prints the new version on the first line.

### Dependencies

These are used if found, and downloaded into `.deps/` if not:

| Tool | Looked for in | Downloaded from |
|---|---|---|
| Python 3.9+ (Windows only) | `py -3`, `python` | python.org embeddable package (SHA-256 checked) |
| JDK 17+ | `JAVA_HOME`, Android Studio's bundled JBR, common JDK folders, `PATH` | Eclipse Temurin 21 (Adoptium, SHA-256 checked) |
| Kotlin compiler 2.x | `KOTLIN_HOME`, Android Studio's Kotlin plugin, `PATH` | JetBrains GitHub release 2.2.21 (SHA-256 checked) |
| Android SDK: platform-tools, build-tools 36.0.0, platform android-36, NDK r26d | `ANDROID_HOME`, `ANDROID_SDK_ROOT`, the default Android Studio SDK folder | Google's command-line tools (SHA-1 checked), then Google's SDK installer |

- **Kotlin version.** The build pins Kotlin 2.2.21: build-tools 36.0.0's D8 reads Kotlin metadata up to 2.2.0, and a
  2.3 compiler produces 2.3 metadata that D8 rejects. Set `KOTLIN_HOME` to override the compiler.
- **Android SDK licence.** Before any SDK package is installed, the build shows the
  [Android SDK terms](https://developer.android.com/studio/terms) and asks you to accept them. Pass `--accept-licenses`
  only if you have read and accept them, for example on CI. The NDK alone is about 700 MB.
- `--no-download` never downloads anything. It fails with a hint instead.
- `CYPORT_DEPS_DIR` moves the download folder somewhere other than `.deps/`.
- `python tools/toolchain.py` checks (and fetches) the toolchain without building.

The APK is signed with a debug key that is created on the first build (`work/debug.keystore`). Keep that file if you
want to install later builds over earlier ones.

Gradle files exist under `android-app/` for IDE indexing only. They are not used to build and are not maintained.

## Repository layout

| Path | Contents |
|---|---|
| `runtime/` | The native runtime (C++20): Mach-O loader, Darwin / libSystem, Objective-C runtime, frameworks, Metal → Vulkan, shader translator, game-specific code |
| `android-app/` | The launcher, in-game overlay and gamepad (Kotlin), and the JNI bridge |
| `tools/` | Build scripts and Python analysis tools (Mach-O inspection, export labels, cvar scan, ...) |
| `tests/`, `probes/` | Test programs built with the NDK and run on the phone over `adb` (Darwin ABI, loader, Objective-C, shader translator), and the device probe |
| `modding/` | Research notes, patches, address tables and helper scripts for native macOS mods (RED4ext / TweakXL / ArchiveXL / Codeware / CET); not part of the stock build |
| `runtime/third_party/` | The only third-party code: the LSFG engine (GPL-3.0) and DXVK's DXBC translator (zlib) |

## Licence

CyPort-Android's own code is released under the [MIT licence](LICENSE).

The APK also contains third-party code under other licences. The most important is the LSFG frame-generation engine
in `runtime/third_party/lsfg/`, which is **GPL-3.0**. It is built as a separate library (`libcyp_lsfg.so`) that the
runtime loads only when needed, and its full source is in this repository. Anyone who distributes the APK must follow
the GPL-3.0 terms for it. [runtime/third_party/README.md](runtime/third_party/README.md) explains what that means, and
how to build without it. [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) lists every component
with its licence. The APK carries the same texts in `assets/licenses/`.

## Disclaimer

CyPort-Android is an unofficial fan project. It is not affiliated with, endorsed by, or supported by CD PROJEKT RED,
CD PROJEKT S.A., GOG, Apple, Valve, the developers of Lossless Scaling, Qualcomm, AMD or Google. *Cyberpunk 2077* and
*Phantom Liberty* are trademarks of CD PROJEKT S.A. Other names are trademarks of their respective owners.

The project contains no game code or assets. It is meant for people who own the game and want to play it on their own
device. Use it at your own risk: it can make the phone very hot, and custom GPU drivers can be unstable.

## Credits

- [CyPort](https://github.com/Thijs2004/CyPort) by Thijs Mussig, the iOS port that showed this was possible and served
  as the specification.
- [Bannerlator](https://github.com/The412Banner/bannerlator) and the projects behind it (lsfg-vk, Winlator,
  WinNative, Eden), for the LSFG engine port.
- [DXVK](https://github.com/doitsujin/dxvk), whose DXBC → SPIR-V translator the LSFG engine uses.
- AMD [FidelityFX FSR 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR) and Qualcomm
  [Snapdragon GSR](https://github.com/SnapdragonStudios/snapdragon-gsr), for the upscalers.
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (Turnip / ir3) and
  [libadrenotools](https://github.com/bylaws/libadrenotools), as references for the GPU and driver loading.
