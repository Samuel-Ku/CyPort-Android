# Running macOS RED4ext plugins on CyPort-Android

This is the technical record of the lab setup that first loaded native macOS arm64 RED4ext plugins in
Cyberpunk 2077 (GOG 2.5.0, arm64) under CyPort-Android. It is written for someone integrating the
changes into the runtime later.

Tested game executable: SHA-256 `aadfdbdf145d6b7bc67f0898b4718d00816d84f0e6f1b7bf1057e04522b3f9ce`,
LC_UUID `1DFA005C-ED12-306F-B349-67BE555F2F72`, bundle version 5814786, version 2.5.0. The GOG
`Info.plist` has no `buildId`; loading was gated by the exact executable hash and version instead.

## What failed with the unmodified runtime

Prebuilt macOS plugins were built against Apple libc++ and macOS frameworks. They import Apple
runtime symbols that CyPort's existing `libcxx_bridge` was not written to provide, including libc++
stream/filestream/filesystem pieces and Mach VM/thread/ObjC helpers. In addition, two small Darwin
entry points were missing or wrong:

1. `dlsym(RTLD_DEFAULT/RTLD_MAIN_ONLY, "_ZN...")` could not find C++ mangled symbols. In a Mach-O
   symbol table every C/C++ symbol has a leading underscore. `DyldRuntime::lookup_symbol()` assumed a
   name without the underscore and always added one, so a caller passing the Itanium mangled name
   `"_ZN3red..."` was looked up as `"__ZN3red..."`. This broke template exports such as
   `red::memory::PoolStorageProxy<PoolRTTIFunction>::Allocate`; RED4ext's allocation self-check then
   received null and aborted.
2. `darwin_dladdr()` was a stub returning 0. RED4ext/CET use `dladdr()` to name a plugin and to find
   the plugin directory. Without it CET's plugin-folder path came back empty and directory creation
   failed.

## Two generic CyPort patches

Both are small, independent Darwin compatibility fixes and apply cleanly to current `main`:

- [`patches/dlsym-cxx-symbol-fallback.patch`](patches/dlsym-cxx-symbol-fallback.patch) — in
  `runtime/loader/dyld_compat.cpp`, try the exact requested spelling first, then `"_" + name`. This
  handles both C names (`"malloc"` -> `_malloc`) and already-mangled C++ names (`"_ZN..."` unchanged).
- [`patches/darwin-dladdr.patch`](patches/darwin-dladdr.patch) — in
  `runtime/darwin/darwin_sysctl_env.cpp`, implement `darwin_dladdr()` via
  `DyldRuntime::find_image_for_address()` and fill the Darwin `Dl_info` layout (`dli_fname`,
  `dli_fbase`). `dli_sname`/`dli_saddr` are left null; callers that only need the image base and path
  work. This is also safe for the signal-handler path because `find_image_for_address()` uses its
  own lock-free table.

These patches were applied to a lab APK derived from the runtime base and verified on the POCO
before RED4ext was tested. They are proposed upstream changes, not yet merged into the main build.

## Lab libc++ and system shim bundle

Instead of modifying CyPort's static Android libc++ bridge, the lab bundle wraps the prebuilt plugins
with a full Apple libc++ runtime placed in the game's `red4ext/` directory:

```text
<game_root>/red4ext/
  RED4ext.dylib          # tiny wrapper: open shims, libc++, then RED4ext-real.dylib
  RED4ext-real.dylib     # the original prebuilt RED4ext.dylib (v0.3.0 bundle)
  libSystem.B.dylib      # C shim for Mach VM/thread/atomic helpers
  libobjc.A.dylib        # tiny ObjC method shim
  libc++.1.dylib         # Apple libc++ runtime (Homebrew LLVM 22)
  libc++abi.1.dylib      # Apple libc++abi (Homebrew LLVM 22)
  libunwind.1.dylib      # libunwind (Homebrew LLVM 22)
  config.ini
  bin/x64/cyberpunk2077_addresses.json
  plugins/
    ArchiveXL/ArchiveXL.dylib
    Codeware/Codeware.dylib
    TweakXL/TweakXL.dylib
    cyber_engine_tweaks/...        # when testing CET
```

The wrapper's whole job is to call `dlopen()` in this order: `libSystem.B.dylib`,
`libobjc.A.dylib`, `libc++.1.dylib`, `RED4ext-real.dylib`. The three libc++ libraries were copied
from Homebrew LLVM 22 and their install names changed to `@loader_path/...` so they resolve beside
the wrapper; `libc++.1.dylib` then resolves its `libc++abi.1.dylib` and `libunwind.1.dylib`
dependencies. The shims are built with the host Xcode clang for `arm64-apple-macos11` as plain
`-dynamiclib`s named `libSystem.B.dylib` and `libobjc.A.dylib`.

What the C shims provide (lab-only, not production):

- Mach VM: `mach_vm_allocate`, `mach_vm_deallocate`, `mach_vm_protect`, `mach_vm_region` /
  `vm_region_64` backed by `/proc/self/maps` with real page protections, `vm_read_overwrite`,
  `vm_deallocate`. Readable/executable page permissions matter: RED4ext's detour engine refuses to
  restore a target region if the callback reports RWX incorrectly.
- Mach threads: `mach_thread_self`, `task_threads`, `thread_suspend`, `thread_resume`,
  `thread_info`, `thread_get_state`, `pthread_threadid_np`, `sys_icache_invalidate`.
- C runtime helpers needed by the prebuilt libraries: `wmemcmp`, `wmemchr`, `_exit` via Linux
  syscall 231, `raise` via `tgkill`, backtrace stubs, `uselocale` stub.
- `libobjc.A.dylib`: `class_getInstanceMethod` and `method_setImplementation` return NULL (RED4ext
  only probes these on macOS).

Caveats in this lab design:

- `_NSGetExecutablePath` in the lab shim hardcodes the game executable path for the device layout.
  A production implementation should derive it from the loader's main image.
- The bundle is a full LLVM libc++ runtime next to the game, not a small set of added Android
  libc++ symbols. It is acceptable for a mod-stack lab; it is not a polished launcher feature.
- The libc++ bundle is built for host macOS and loaded on the device by CyPort's Mach-O loader; the
  rest of the runtime remains on Android's own shared libraries. Keep the two worlds separate.

## RED4ext address database and GOG-patched plugins

RED4ext needs a small address database for its own core hooks. The prebuilt v0.3.0 bundle has its own
`bin/x64/cyberpunk2077_addresses.json`; for the lab, a 25-entry staging database was mounted instead:

- two hooks were verified from CyPort runtime traces: `WinMain` RVA `0xF7B728` and
  `CGameApplication_AddState` RVA `0x3C39BB8`;
- 23 additional GOG candidates came from the upstream GOG port fork and were marked
  `verified: true` for lab staging only. They are not independently verified production entries;
  the main runtime's fail-closed database is separate.

TweakXL, ArchiveXL and Codeware compile their own address tables into their dylibs. The upstream
fork [guillemgonzalo/RED4ext-macos, branch `gog-2.5.0-port`, commit
`64350f3a97adfe05a47215d5b69b43020796fcb6`](https://github.com/guillemgonzalo/RED4ext-macos/tree/gog-2.5.0-port/gog)
provides scripts that patch the prebuilt macOS dylibs for the GOG executable. The patched hashes in
the lab were:

| Plugin | Patched dylib SHA-256 |
|---|---|
| TweakXL 1.11.4 | `e821cb410d77d0e85ea50e768a89c2571c5bb32c67d7896e43663c0386b99ab2` |
| ArchiveXL 1.27.4 | `bee42ef148eda2a3739ceb5c5fbb757135300b5a32d7fc51979f4932394add99` |
| Codeware 1.21.2 | `ddc8ef88ead9b782802ce89f13df3b2777ca2b37e43952910d64e1e6409e5223` |

On POCO the result was:

- RED4ext 1.29.1 initialized, native hook engine self-test passed, 2/2 core hooks attached, and the
  game reached `Running` and rendered frames.
- With no plugins, all five SDK checks passed: `memory_pool_default`, `rtti_get_type`, `cname_pool`,
  `cstring`, `native_function_registration`.
- TweakXL loaded and imported a YAML tweak into memory (`213586 records / 3434633 flats` in the
  first clean run; `213779 / 3443468` after the lingerie YAML); on-disk `tweakdb.bin`,
  `tweakdb_ep1.bin` and `final.redscripts` hashes remained unchanged.
- Known failed hooks: TweakXL 1 (`Detour error -2` on its one unsupported stat hook), Codeware 2 and
  ArchiveXL 6 at startup. Upstream documents additional unported GOG hooks for ArchiveXL and
  Codeware, so some appearance/item/voice features stay off even though the plugins load.

## Lab APK and rollback evidence

The lab APK was the owner/base build plus the `Red4extLoad` loader change and the two patches above;
only `libcyport.so` differed from the owner APK. It is a lab artifact and is not part of this
repository. After each test the owner APK and original `red4ext/` tree were restored and checked:

- original RED4ext dylib SHA-256 `1e1e15144cd2ef9839a1851583b0a8e5fe69d4b584cbd7ab7e13d119f233a8a2`;
- `UserSettings.json` SHA-256 `f8fdaa22b9a8772a0981472a77a9c3b4597212ab12bbdc10247800b88394c68a`;
- 126 save files recorded by an aggregate manifest and unchanged;
- no save bytes were copied off the device.

The game itself may regenerate `saves/EnabledMods.json` and `saves/HDRUserSettings.json` on start;
that is unrelated to mod installation and should be noted in comparison logs.

## What this does not prove

This stack is a compatibility bring-up. No frame-rate, memory, battery or thermal comparison was
performed, and no production launcher integration decision was made. It also does not make every mod
work: ArchiveXL/Codeware features that depend on unported GOG hooks (AppearanceDefinition groups,
localization voice-overs, WidgetSpawningService, ItemFactory checks) remain limited.
