# Porting Cyber Engine Tweaks (CET) to GOG 2.5.0 on macOS arm64

Status: **validated on POCO at boot/Lua level (2026-12-24).** GOG-patched CET 1.38.0 reports bundle
version 2.5.0, installs all 15 CET hooks (13 direct, `CScript_TweakDBLoad` and
`PlayerSystem_OnPlayerSpawned` deferred and chained at tick 1 into ArchiveXL/Codeware), loads the Lua
VM through `ScriptBinderLoad`, runs a test mod's `onInit`, and receives `onTweak` / `onInit` from the
game. The game reached `Running` and stayed alive for a 35 s lab run to the title screen. Not yet
verified: opening the overlay visually over ADB, loading a save, or using CET APIs that call the
newly mapped spawner methods in-world. The earlier attempt with the prebuilt Steam CET dylib loaded
through CyPort, installed hooks at Steam RVAs and crashed during boot; that is why all address rows
had to be ported and verified against the GOG executable first.

Target executable: Cyberpunk 2077 GOG 2.5.0, arm64, SHA-256
`aadfdbdf145d6b7bc67f0898b4718d00816d84f0e6f1b7bf1057e04522b3f9ce`, LC_UUID
`1DFA005C-ED12-306F-B349-67BE555F2F72`. Image base is `0x100000000`; all offsets below are RVAs from
that base.

## Why a source build was used

Two prebuilt macOS CET packages were tried first:

1. `codeman101/CyberEngineTweaks` macOS build (CET 1.37.1-49-gb4a0e23, reports 1.38.0) from the
   ripperdoc release. On CyPort it needs the `dladdr` fix and, in the old binary, bypassing the
   `CFBundleGetValueForInfoDictionaryKey` version check (a branch at file offset `0x5868` was
   patched from `b.eq` to `b 0x589c` for the lab). Its `macos/MacAddresses.hpp` and SDK tables held
   **Steam** RVAs, so state-tick hooks landed on unrelated GOG functions and the game died.
2. The pinned source at `codeman101/CyberEngineTweaks@b4a0e23b3171e145d2f1dbe86f3115147180514c`
   already understands game version 2.5.0 and has a macOS CMake build. Building from source avoids
   the binary version-check patch and makes the address-table port reproducible.

Pinned build inputs:

- CET: `codeman101/CyberEngineTweaks@b4a0e23b3171e145d2f1dbe86f3115147180514c`
- SDK: `codeman101/RED4ext.SDK-macos@cc4ceeac66e562e54f732155fb50194464db3d56`
- Codeware: `codeman101/cp2077-codeware@e58683fb919157a590a9a2c3059b16c6f5260dc9`
- vendor-mac: LuaJIT 2.1-20260914, Dear ImGui v1.91.1-docking, sol2 v3.5.0, nlohmann/json v3.12.0,
  hopscotch-map v2.3.1, stb `2c980bb59875b0d32144a71867fbdebb2f77cd20`, TiltedCore v0.2.7
- spdlog v1.17.0 headers (header-only with Homebrew external fmt; the build host had no
  `libspdlog.a`), CMake 4.5+, AppleClang 21, deployment target 14.0.

## CyPort-specific Info.plist fallback

CyPort's CoreFoundation exports `CFBundleGetValueForInfoDictionaryKey` as a null stub. CET's
`Image::Initialize()` therefore read an empty bundle version, logged
`game bundle version '' (not supported by this build)` and exited initialization with
`CET macOS initialization failed: Unknown version`, before any hook was installed.

The fix in `src/Image.cpp` keeps the CFBundle lookup for real macOS but, if the version string is
still empty, reads `Info.plist` from `CetMac::ExePath().parent_path().parent_path() / "Info.plist"`
and extracts `<key>CFBundleShortVersionString</key>`'s following `<string>` value. This runs after
`dladdr` provides the executable path. With that fallback the build logs
`game bundle version '2.5.0' (supported, same build as the address table)` and initializes fully.
`tools/apply_gog_cet.py` applies this patch as well.

## Address-row problem

CET resolves game functions and data through hash→RVA rows contributed by three layers:

| Layer | File | Rows |
|---|---|---|
| RED4ext SDK | `include/RED4ext/Relocation-inl.hpp` | 35 |
| Codeware | `macos/MacSdkRows.inc` | 43 |
| CET | `macos/CetSdkRows.inc` | 18 |

After removing duplicate hashes there are **90 unique rows**. Some are code (hooks or call targets),
some are data (opcode handler table, vtables, global cells). Every row must be changed from its
Steam 2.5 value to the GOG 2.5 value; one wrong code row can crash the game as soon as a hook fires
or a call is made. The complete table is in [`data/cet-gog-2.5.0-rows.json`](data/cet-gog-2.5.0-rows.json);
`tools/apply_gog_cet.py` rewrites all three files from it.

Most rows came from the upstream GOG plugin tables and patch maps
(`guillemgonzalo/RED4ext-macos` `gog-2.5.0-port`). The remaining 14 CET-specific rows were located
directly in the GOG executable; then the four spawner calls were verified too.

## Key GOG 2.5.0 addresses

### State-tick hooks

The four states were located from their vtables in `__DATA_CONST`. Each state's `GetName()` returns
a literal string (`BaseInitialization`, `Initialization`, `Running`, `Shutdown`); its `GetType()`
returns the matching small integer. On this arm64 ABI the vtable slots after the two destructor slots
are `GetName +0x10`, `GetType +0x18`, `OnEnter +0x20`, `OnTick +0x28`, `OnExit +0x30`.

| Hook | GOG RVA |
|---|---|
| `CBaseInitializationState_OnTick` | `0x3C3AD9C` |
| `CInitializationState_OnTick` | `0x3C3C458` |
| `CRunningState_OnTick` | `0x3C3C5E8` |
| `CShutdownState_OnTick` | `0x3C3C77C` |

The index of the vtable is resolved through chained-fixup rebases (`dyld_info -fixups` was used
during the host analysis; Zword's fixed-up view was used to cross-check the bodies).

### Script and TDBID functions

| Function | GOG RVA | How it was identified |
|---|---|---|
| `CScript_RunPureScript` | `0x4198494` | upstream GOG table |
| `CBaseFunction_InternalExecute` | `0x4199490` | upstream GOG table |
| `CScript_TDBIDConstructorDerive` | `0xF82844` | caller of `TDBIDConstructorDerive` found through string `.vendorID` at `0x107581fc6`; the call target has inlined `strlen`, `ldr x2,[x0]` seed, and tail-calls `0x100f82300` |
| `CScript_ToStringDEBUG` | `0x341D044` | native-handler frame pattern; body dispatches through `OpcodeHandlers` at `0x109AAEF30` |
| `CScript_Log` | `0x42B47BC` | one-opcode native handler in the handler cluster, registered for the `Log` name |
| `CScript_LogError` | `0x42B489C` | registrar x3 target next to the `LogError` string |
| `CScript_LogWarning` | `0x42B497C` | registrar x3 target next to the `LogWarning` string |
| `CScript_LogChannel` | `0x42B4CFC` | two-opcode native handler; `LogChannel` registrar string |
| `CScript_LogChannelWarning` | `0x42B4F2C` | two-opcode native handler; `LogChannelWarning` registrar string |

The native handlers share a very recognizable AArch64 fingerprint derived from CET's macOS survey:
`stp xzr, xzr, [frame, #0x30]`, an increment of the byte at `[frame, #0x62]`, loading context from
`[frame, #0x40]`, and one `blr` (Log/LogError/LogWarning) or two `blr` (LogChannel/LogChannelWarning)
through the opcode table. Their registrar functions load the handler in `x3` before the native
function constructor. This separated the real five CET handlers from the other six
`ScriptLog*`/`LogChannelError` handlers in the same cluster.

### Script binder load

CET hooks the outer binder-load function (`CScript_TranslateBytecode` is inlined in it). The Steam
2.5 function had a unique signature: a 4-word prologue and an inlined loop that vcalls
`[element]+0x18`, checks `w0 == 5`, and runs five bool passes plus a `vcall [obj]+0x130` and
`vcall [obj]+0xf8`. A scan of the GOG executable for the exact prologue filtered by those call
patterns produced one candidate:

- GOG RVA: `0x420E77C`
- prologue words: `0xD10203FF, 0xA90367FA, 0xA9045FF8, 0xA90557F6`
  (bytes `FF 03 02 D1 FA 67 03 A9 F8 5F 04 A9 F6 57 05 A9`)

CET verifies these exact four words before enabling its script-binder hook. Matching them is what
lets CET load Lua mods.

### Spawner calls (`exEntitySpawner` support)

These are plain calls made only when a Lua script uses `exEntitySpawner`, not startup hooks. They
were located from the documented C++ field layout and the Steam method spacing, then verified with
Zword decompilation:

| Function | GOG RVA | Body check |
|---|---|---|
| `gameIGameSystem_Initialize` | `0x2B05D7C` | reads `[gi+0x78] + 0xA0`, writes this `+0x48/+0x50/+0x58/+0x60` |
| `gameIGameSystem_UnInitialize` | `0x2B05FC0` | touches lock byte `+0x42`, pending array `+0x20/+0x2C`, zeroes `+0x48/+0x50/+0x60` |
| `gameIGameSystem_Spawn` | `0x2B0657C` | checks `this+0x50`, copies settings, creates pending entity, builds entity ID |
| `gameIGameSystem_Despawn` | `0x2B076F4` | lock `+0x41`, array `+0x10`, listeners/cleanup, calls `Entity::Dispose` (`0x2CE0098`) |
| `gameIGameSystem_SpawnCallback` | `0x2D5E7B0` | `RuntimeEntityRegistry::RegisterEntity`, upstream verified |

The GOG methods preserve the same relative layout as the Steam 2.5 table: Initialize +0x244 →
UnInitialize, +0x5BC → Spawn, +0x1178 → Despawn. That spacing was a useful cross-check, not the only
evidence: each body was checked against the survey description.

### Vault pools

`MacVault.cpp` resolves the game's `red::memory::PoolStorageProxy<...>` methods by `dlsym()` and
self-checks their RVAs against the expected table for the first seven pools. The GOG executable's
`LC_SYMTAB` exports all of these symbols, so the correct approach was to read their addresses
directly from the GOG symbol table rather than guessing from Steam offsets:

| Pool | Allocate | AllocateAligned | Reallocate | ReallocateAligned | Free |
|---|---|---|---|---|---|
| `PoolRTTI` | `0x41A0CC8` | `0x41A0DE4` | `0x41A0F10` | `0x41A1048` | `0x41A112C` |
| `PoolRTTIFunction` | `0x41A13B0` | `0x41A14CC` | `0x41A15F8` | `0x41A1730` | `0x41A1814` |
| `PoolRTTIProperty` | `0x41A1A98` | `0x41A1BB4` | `0x41A1CE0` | `0x41A1E18` | `0x41A1EFC` |
| `PoolScript` | `0xF7CB58` | `0xF7CC74` | `0xF7CDA0` | `0xF7CED8` | `0xF7CFBC` |
| `PoolEngine` | `0x1F7B4` | `0x1F8D0` | `0x1F9FC` | `0x1FB34` | `0x1FC18` |
| `PoolRefCount` | `0x1FE9C` | `0x1FFB8` | `0x200E4` | `0x2021C` | `0x20300` |
| `PoolDefault` | `0x222BC` | `0x22484` | `0x22654` | `0x22828` | `0x2290C` |

The remaining generated pools in `MacPools.inc` were regenerated from every exported
`red::memory::PoolStorageProxy` symbol in the GOG binary (656 unique names). Duplicate names such as
two `PoolDebug` implementations were deduplicated by name. This matters because any engine allocation
from a pool whose dlsym name is missing returns null inside CET's allocator wrappers.

### Shared hook chains

CET and the plugins hook two shared functions:

- `CScript_TweakDBLoad` (`0x3418744`, CET hash `63182599`; the SDK row `3602585178` is the same
  function). ArchiveXL owns this hook and exports `archivexl_mac_hook_chain_attach`; CET defers to
  that owner at the first state tick.
- `PlayerSystem_OnPlayerSpawned` (`0x12B02F0`). Codeware owns it and exports
  `codeware_mac_hook_chain_attach`; CET chains through Codeware.

`MacShims.cpp` maps those owner functions by target RVA; those two constants were updated from the
Steam values to the GOG RVAs above. The plugin chain exports exist in the GOG-patched dylibs.

## Building the GOG CET dylib

The actual build was done with the pinned trees and a small patch script. `tools/apply_gog_cet.py`
in this folder automates the same changes:

1. Clone the pinned source trees into `$CET_BUILD_ROOT/{cet,sdk,codeware,vendor-mac}` and clone
   spdlog v1.17.0 into `$CET_BUILD_ROOT/spdlog`.
2. Run:
   ```sh
   CET_BUILD_ROOT=/tmp/cet-build \
   CYBERPUNK_GOG_BIN=/path/to/Cyberpunk2077 \
   python3 -B modding/tools/apply_gog_cet.py
   ```
   It rewrites the three address-row files from `data/cet-gog-2.5.0-rows.json`, updates
   `MacAddresses.hpp` (`ScriptBinderLoad = 0x420E77C`), `MacShims.cpp` shared owners,
   `MacVault.cpp` core-pool RVAs and `MacPools.inc` (from the GOG executable's symbol table), plus
   the `Image.cpp` Info.plist version fallback for CyPort's null `CFBundleGetValueForInfoDictionaryKey`.
   It also applies the small CMake adaptations needed on a host without `libspdlog.a`: version-tag
   fallback, GOG row anchor for inserting Codeware/CET rows, and a header-only spdlog include path.
3. Configure and build:
   ```sh
   /tmp/cet-venv/bin/cmake -S "$CET_BUILD_ROOT/cet/macos" -B "$CET_BUILD_ROOT/cet/macos/build" \
     -DCMAKE_BUILD_TYPE=Release \
     -DRED4EXT_SDK_DIR="$CET_BUILD_ROOT/sdk" \
     -DCODEWARE_DIR="$CET_BUILD_ROOT/codeware" \
     -DCET_VENDOR_MAC="$CET_BUILD_ROOT/vendor-mac"
   /tmp/cet-venv/bin/cmake --build "$CET_BUILD_ROOT/cet/macos/build" -j10
   ```

Output after the Info.plist fallback: `cyber_engine_tweaks.dylib`, 10,958,608 bytes, SHA-256
`92d465a75c774155a5c6c6a3b0e9f198260e3a5cadcca8954510306771a7a643`. Its undefined-import symbol
set (542 symbols) is identical to the prebuilt macOS CET dylib, so the same CyPort libc++/shim
bundle covers it. The imports and `MacPools.inc` were generated from the GOG binary's `LC_SYMTAB` and
the output was checked with the project's undefined-symbol script.

## Known limitations

- **Oodle:** the macOS game links Oodle but does not export `OodleLZ_Decompress`. CET's script
  (`InitializeTweakDBMetadata`) logs an error and disables TweakDB name/resource metadata; it is
  non-fatal. Locating the internal decompressor and exposing it to CET is a possible future improvement.
- **Mod features:** the upstream GOG plugin stack still has unported ArchiveXL/Codeware hooks. Don't
  expect every mod to render or every `.xl` feature to work; see the status table in the
  [modding README](README.md).
- **Device validation scope:** the POCO lab run proves boot, hook installation/chaining, ScriptBinder/
  Lua VM startup, a test mod's `onInit`, `onTweak`, and a 35 s run to the title screen without a
  crash. It did not load a save, verify the ImGui overlay visually (ADB `keyevent 68` did not open
  it), or exercise spawner/item APIs. The lab run also kept the nine upstream plugin hooks that
  still fail with `Detour error -2` (TweakXL 1, Codeware 2, ArchiveXL 6); `hookstats.json` recorded
  128 installed hooks including CET's 13 direct hooks. RTTIExtender logged that the FunctionalTests
  systems are not added to the macOS game instance, so `exEntitySpawner` is driven without a system
  object; an in-world spawn test is still pending.

## Upstream references

- [codeman101/CyberEngineTweaks](https://github.com/codeman101/CyberEngineTweaks) — macOS port of CET.
- [codeman101/RED4ext.SDK-macos](https://github.com/codeman101/RED4ext.SDK-macos),
  [codeman101/cp2077-codeware](https://github.com/codeman101/cp2077-codeware) — macOS SDK and Codeware.
- [guillemgonzalo/RED4ext-macos `gog-2.5.0-port`](https://github.com/guillemgonzalo/RED4ext-macos/tree/gog-2.5.0-port/gog)
  (commit `64350f3a97adfe05a47215d5b69b43020796fcb6`) — GOG candidates and plugin patchers.
- [alporak/ripperdoc](https://github.com/alporak/ripperdoc) — prebuilt macOS CET release used for the
  first load attempts.
- [Thijs2004/CyPort](https://github.com/Thijs2004/CyPort) — original iOS CyPort, reference for CET
  setup/plugin layout.
