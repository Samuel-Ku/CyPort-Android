#pragma once

// Developer switches from marker files, read once when the game starts (docs/marker_files.md; docs/runtime-audit.md
// V10). The launcher's settings arrive in RunnerConfig; these are the files a developer creates by hand: empty files
// (or files with a few words) next to the game folder, and command files in the log folder. Every file the runner
// reads at start is read here, in one place; command files watched while the game runs (cyport_probe, the live part
// of cyport_cvars.txt) stay with their modules.

#include <cstdint>
#include <string>
#include <vector>

namespace cyport::game {

struct MarkerSettings {
    std::string marker_dir;  // the folder that holds the game folder: where the cyport_* markers are looked for

    // Forensic GPU breadcrumbs for one run after a lost device (<log dir>/cyport_breadcrumbs_next_run, left by the
    // runtime and deleted here). Always on: the launcher's Debug switch (RunnerConfig::gpu_breadcrumbs); the old
    // marker file cyport_gpu_breadcrumbs is only logged as ignored.
    bool breadcrumbs_next_run = false;

    // --- Markers next to the game folder ---
    bool no_autorelease = false;   // cyport_no_autorelease: -autorelease is a no-op again (before 0.1.96)
    bool no_qos = false;           // cyport_no_qos: Darwin QoS classes are not mapped to thread priorities
    // cyport_cpu_split: D10 Prime/Performance split mode (0-3) for this run, overriding the launcher's A/B bits;
    // -1 = the file is not there.
    int cpu_split = -1;
    // cyport_thermal_gov: the thermal governor (1) switches the MetalFX upscaler implementation when the ADPF thermal
    // headroom approaches throttling; 0 = off, -1 = the file is not there (the env var can still enable it).
    int thermal_gov = -1;
    // The word "test" in the same marker: lower thresholds, to exercise the governor's state machine on a device that is
    // too cold to reach the calibrated 0.85 (validation only).
    bool thermal_gov_test = false;

    // cyport_console: the console preset. Enables the governor's frame-time floor and starts from the cheapest upscaler,
    // so the frame rate is held first and quality is given back only when there is room. The value picks the floor:
    // "1"/"30" -> 30 fps, "60" -> 60 fps.
    bool console_mode = false;

    // cyport_anf: Adreno Neural Fusion frame generation (libanf.so). Opt-in: it is new, and the game must be unaffected
    // when the library is absent.
    bool anf_fg = false;

    // cyport_mobile_profile: apply the mobile profile to the game's hidden settings (crowd density, motion blur,
    // anisotropy, HDD mode) at launch, with a one-time backup of the player's file.
    bool mobile_profile = false;
    int console_fps = 30;
    bool upscaler_npu = false;  // detect a legacy visible Hexagon request to warn that it is ignored
    bool upscaler_gpu = false;  // the Adreno fp16 implementation (gpu_upscale.*)
    bool npu_shadow = false;   // cyport_npu_shadow: startup-only; never selects the visible upscaler
    int npu_shadow_pd = 0;     // 0 unsigned (app skel), 1 signed, 2 system skel
    bool gbuffer_null_fs = false;  // cyport_gbuffer_null_fs: G-buffer fragment shaders replaced (measurement)
    bool gbuffer_null_vs = false;  // cyport_gbuffer_null_vs: G-buffer vertex shaders replaced too (measurement)
    bool heap_placement = false;   // cyport_heap_placement: MTLHeap resources placed in the heap's blocks
    bool heap_placement_off = false;  // the word "off" in it: not even the low-memory default (0.1.287)
    bool heap_aliasing = false;    //   ... with the word "alias": makeAliasable gives memory back to the heap
    bool texture_pool = true;      // cyport_no_texture_pool = false: one allocation per texture (P10)
    bool shader_modules_on_disk = true;  // cyport_keep_shader_modules = false: every function keeps its VkShaderModule
    bool async_render_pso = false;  // cyport_async_pso_compile = true: render PSOs compiled by the pool (experiment)
    bool pipeline_library = true;   // cyport_no_pipeline_library = false: no pipeline-library fast link (0.1.270)
    bool compute_precompile = true; // cyport_no_compute_precompile = false: compute pipelines only at first dispatch
    // cyport_relaxed_precision: RelaxedPrecision experiment. Without the file the default list below; with it, the
    // file's words (empty = every fragment and compute shader); "off" / "none" turns it off.
    // fs:7249 left the default on 2026-12-03: the real Turnip compiler gives it 30 registers / 6 waves with and
    // without fp16 and 5-7 % more instructions with it (docs/optimization-audit-9.md, section 6).
    bool relaxed_precision = true;
    std::string relaxed_shaders = "fs:8b3c fs:9f78";
    uint32_t sync_test_sites = 0;   // cyport_sync_test words (MetalDebugOptions::sync_test_sites)
    bool sync_test_serial = false;  //   ... the word "serial"
    bool depth_clamp = true;        // cyport_no_depth_clamp = false: setDepthClipMode:Clamp ignored
    uint32_t shader_quirks = 0;     // cyport_shader_quirks: Qualcomm shader variants (MetalDebugOptions bits)
    bool prerotate = true;          // cyport_no_prerotate = false: the compositor rotates every frame
    bool raw_galaxy = false;        // cyport_raw_galaxy: guest libGalaxy.dylib instead of the offline GOG shim
    bool turnip_gmem = false;       // cyport_turnip_gmem: Turnip chooses GMEM / sysmem itself (no TU_DEBUG sysmem)
    uint32_t args_ring_delay = 0;   // cyport_args_ring_delay [N]: args ring chunks idle N presents before reuse (16)
    // cyport_split_indexed_draws (Mesa issue 17166, Adreno 830 + Turnip hang): 0 = no file (the runtime decides by
    // GPU and driver), 1 = "off", 2 = forced on, 3 = forced on without a barrier ("nowait"); threshold 0 = 6144.
    uint32_t split_indexed_draws = 0;
    // cyport_vrs: fragment shading rate for the game's pipelines. 0 = no file; "1x2", "2x2", "2x4" = that fragment
    // size (packed (width << 8) | height); "off" = explicitly off.
    uint32_t vrs_rate = 0;
    // cyport_dp4a: run the INT8 dot-product check once at start-up (shaders/dp4a_probe.comp).
    bool dp4a_probe = false;
    // cyport_fsr4_selftest: run the FSR4/NPU pipeline self-test once at start-up.
    bool fsr4_selftest = false;
    bool reserve_burst = false;     // cyport_reserve_burst: optional image-pool refill A/B on Turnip
    bool reserve_burst_buffers = false;  // cyport_reserve_burst_buffers: also burst-refill buffer (kLinear) pools
    uint32_t split_indexed_threshold = 0;
    bool mali_rt = false;           // cyport_mali_rt: ray query on ARM Mali too (off there by default, unverified)
    bool mali_draw_records = true;  // false = cyport_no_mali_draw_records (Mali forensic runs: no CPU draw records)
    // cyport_vk_validation: Khronos validation layer (debug APK only) with synchronization validation; the word
    // "core" adds the core checks. Passed to the Vulkan context as CYPORT_VK_VALIDATION=sync|core.
    std::string vk_validation;
    // cyport_no_shader_pretranslate: no background translation of the game's whole shader caches (0.1.292).
    bool no_shader_pretranslate = false;

    // --- Files in the log folder ---
    std::vector<std::string> game_args;  // cyport_game_args.txt: extra command-line arguments, one per line
    std::string cvar_commands;           // path of cyport_cvars.txt (cp2077_cvars reads it); empty without a log
};

// Reads every marker and start-up command file once and logs each one that is present. `game_root`: the game folder
// (the markers sit next to it); `log_dir`: the folder of the log file, empty when there is none.
MarkerSettings read_marker_settings(const std::string& game_root, const std::string& log_dir);

}  // namespace cyport::game
