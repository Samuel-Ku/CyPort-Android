# Native Cyberpunk 2077 mods on CyPort-Android (research notes)

These notes record how prebuilt **macOS arm64 Cyberpunk 2077 mods** (RED4ext, TweakXL, ArchiveXL,
Codeware and a GOG-ported CET build) were brought up on CyPort-Android, using the GOG 2.5.0 build on a
POCO F8 Ultra (Snapdragon 8 Elite Gen 5 / Adreno 840, Android 17). They are research notes and lab
recipes, not part of the stock runtime or launcher.

No game files, mod archives, third-party dylibs or save data are stored in this repository. You need
your own licensed copy of the game and any mod you want to try. The documentation and helper scripts in
this folder are contributed under the repository's MIT licence; the address data is interoperability
research for your own copy of the game, not game code.

## Status (2026-12-24)

| Area | Result on POCO |
|---|---|
| CyPort Darwin fixes | `dlsym` C++ mangled-symbol fallback and `darwin_dladdr` were implemented and used in a lab APK (see `patches/`). |
| RED4ext 1.29.1 | Loads through the lab stack; native hook self-test passes, 2/2 core hooks attach, 5/5 SDK self-checks pass; game reaches `Running` and renders frames. |
| GOG-patched TweakXL 1.11.4, ArchiveXL 1.27.4, Codeware 1.21.2 | Load as RED4ext plugins. TweakXL imports YAML tweaks in memory; ArchiveXL loads `.xl` files. Some upstream-documented hooks still fail on GOG and stay disabled. |
| YAML + ArchiveXL mod | *After Dark Lingerie* (Nola Dreamer, v1.3): TweakXL imported 213,779 records / 3,448,468 flats; ArchiveXL loaded `.xl` and enumerated 22 archives; 3 `OutfitSlots` warnings because Equipment-EX is absent; 15 s lab run rendered frames without a crash. In-world visible placement was not checked. |
| Archive body/lingerie mods | Panam Body Enhanced, Judy Enhanced Body, NPCs Enhancement - Hyst Bodies (archive-only) and Nola Romantic Lingerie NSFW staged on the device; archive manager verified 24 files, saves/settings unchanged during installation. Visual/in-world confirmation is still pending. |
| CET for GOG 2.5.0 | **Boot/Lua validation passed on POCO.** GOG-patched CET 1.38.0 (`cyber_engine_tweaks.dylib`, 10,958,608 bytes, SHA-256 `92d465a75c774155a5c6c6a3b0e9f198260e3a5cadcca8954510306771a7a643`) reports bundle version 2.5.0, installs all 15 CET hooks (13 direct, 2 chained at tick 1 into ArchiveXL/Codeware), loads the Lua VM through `ScriptBinderLoad`, runs a test mod's `onInit` (`GetVersion()` = v1.38.0), and fires `onTweak` and `onInit` from `TweakDBLoad` / `PlayerSystem_OnPlayerSpawned`. Game reached `Running` and stayed alive 35 s to the title screen; all 128 recorded hookstats entries installed. Overlay rendering was not visually opened; no save was loaded and no in-world spawner/item test was run. |
| Not done | Virtual Atelier, Equipment-EX (needs unported Codeware `WidgetSpawningService` hooks), CET TweakDB name metadata (the macOS game does not export `OodleLZ_Decompress`), visual CET overlay check, in-world CET spawner/item checks. |

This proves that the macOS mod loaders can run on CyPort at configuration/loader level. It does not
claim any FPS, RAM, battery or thermal improvement, and it is not a main-branch launcher feature.

## Documents and helpers

- [runtime-stack.md](runtime-stack.md) — why the prebuilt plugins failed, the libc++/Mach shim design,
  the two CyPort runtime patches, staging layout and verification.
- [cet-gog-2.5.0-port.md](cet-gog-2.5.0-port.md) — how Cyber Engine Tweaks was ported from Steam to GOG
  2.5.0 addresses: address tables, locating the missing functions, pool mapping and build steps.
- [mod-install-notes.md](mod-install-notes.md) — archive/TweakXL/ArchiveXL mod layout and what was
  actually tested on the device.
- `patches/dlsym-cxx-symbol-fallback.patch` — proposed CyPort fix for `dlsym(RTLD_MAIN_ONLY, "_ZN...")`
  and other C++ mangled lookups; applies to current `main`.
- `patches/darwin-dladdr.patch` — proposed CyPort implementation of `dladdr`; applies to current `main`.
- `data/cet-gog-2.5.0-rows.json` — all 90 SDK/Codeware/CET address rows with GOG 2.5.0 RVAs for the
  executable SHA-256 `aadfdbdf145d6b7bc67f0898b4718d00816d84f0e6f1b7bf1057e04522b3f9ce`.
- `tools/apply_gog_cet.py` — builds a GOG-patched CET source tree from the pinned sources (see the CET
  document for prerequisites and environment variables).

## Safety and reproducibility

- Run mod tests only on a copy of the game folder that you can replace, and keep the original `red4ext/`
  tree, `archive/Mac/mod/`, `r6/tweaks/` and launcher profile backed up.
- Do not copy save data off the phone. If a test is not supposed to change saves, record hashes of
  `UserSettings.json` and the save tree before and after; the game itself may rewrite generated files
  such as `saves/EnabledMods.json` and `saves/HDRUserSettings.json` on start.
- Restore the original launcher APK and original `red4ext/` bundle after a lab run. Removing the
  `cyber_engine_tweaks` plugin folder turns CET back off.
- The libc++/shim bundle is a lab bridge. It is not a production replacement for proper Apple C++
  runtime ABI support in CyPort.

## Prior art and credits

- [codeman101/RED4ext-macos](https://github.com/codeman101/RED4ext-macos) and
  [guillemgonzalo/RED4ext-macos, branch `gog-2.5.0-port`](https://github.com/guillemgonzalo/RED4ext-macos/tree/gog-2.5.0-port/gog)
  (commit `64350f3a97adfe05a47215d5b69b43020796fcb6`, MIT): prebuilt macOS RED4ext and GOG offset
  patchers for TweakXL/ArchiveXL/Codeware.
- [codeman101/CyberEngineTweaks](https://github.com/codeman101/CyberEngineTweaks) (commit
  `b4a0e23b3171e145d2f1dbe86f3115147180514c`), [codeman101/RED4ext.SDK-macos](https://github.com/codeman101/RED4ext.SDK-macos)
  and [codeman101/cp2077-codeware](https://github.com/codeman101/cp2077-codeware): macOS CET port,
  SDK and Codeware sources.
- [alporak/ripperdoc](https://github.com/alporak/ripperdoc): prebuilt macOS CET package used for the
  first load attempts.
- LLVM libc++/libc++abi/libunwind (Apache-2.0 WITH LLVM-exception), built by Homebrew LLVM 22 and used
  only in the lab bundle; no binaries are committed here.
- Cyberpunk 2077 and Phantom Liberty are trademarks of CD PROJEKT S.A. This is an unofficial fan
  project, not affiliated with or endorsed by CD PROJEKT RED or GOG.
