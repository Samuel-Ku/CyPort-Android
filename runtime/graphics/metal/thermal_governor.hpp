#pragma once

#include <cstdint>
#include <string>

// Thermal governor: the small controller that connects the two halves the runtime already has — the ADPF thermal
// headroom (`vk::perf_hint::thermal_headroom()`) and the live switch of the game's MetalFX upscaler
// (`metal::set_mtlfx_upscaler()`).
//
// Scale, as the NDK header defines it (android/thermal.h, API 31+): a value in (0, 1] that scales with temperature,
// where **1.0 is the SEVERE throttling threshold** — higher means closer to throttling, lower means more headroom. NaN
// means unsupported or sampled faster than once a second.
//
// With hysteresis, because switching restarts the upscaler's temporal history and that is visible for a few frames:
//   - forget about it while the device is cool (headroom below kUpgradeBelow for kUpgradeSamples seconds),
//   - switch to the cheaper implementation when the device stays hot (headroom above kDowngradeAbove for
//     kDowngradeSamples seconds),
//   - never switch more often than kCooldownSec, and never at all once the player has moved the switch by hand.
//
// The sampling runs on a thread of its own once a second (the API forbids faster); the switch itself is applied on the
// render thread so the upscaler's state is never touched from two threads.
namespace cyport::gfx::metal::thermal_gov {

// Thresholds (headroom units; see above). Exposed for the log line and for calibration runs.
// Calibrated on the POCO F8 Ultra (2026-12-08, probes/npu_probe/thermal-governor-calibration.md):
//   device idle (game closed) 0.04..0.15  |  the game's menu (still rendering) 0.65..0.69  |  in-game benchmark 0.95..1.07
// The governor runs inside the game, so the relevant band is the last two rows: 0.85 marks real load, and 0.75 is below
// the menu floor with a 0.10 margin, which a 0.60 threshold (true idle) would never reach while the game renders.
constexpr float kDowngradeAbove = 0.85f;  // hot: heading for the severe threshold
constexpr float kUpgradeBelow = 0.75f;    // back to menu-level load or cooler; 0.10 of margin from the downgrade
constexpr int kDowngradeSamples = 3;      // 3 s of sustained heat
constexpr int kUpgradeSamples = 10;       // 10 s of sustained cooling
constexpr int kCooldownSec = 20;          // minimum spacing between two switches

struct Config {
    bool enabled = false;  // opt-in: CYPORT_THERMAL_GOV=1

    // Frame-time floor: the second signal, and the one the player actually feels. A frame longer than slow_above_ms means
    // the game is below ~30 fps, and the governor answers by trading upscaler quality (ours is the cheapest, SGSR 2 the
    // more expensive one). Restoring needs both a cool device and a comfortable frame time, so the trade cannot
    // oscillate around the floor.
    float slow_above_ms = 34.0f;   // ~29 fps: below this the floor is broken
    float fast_below_ms = 27.0f;   // ~37 fps: enough margin to give quality back
    // Upgrade-by-frame-time (040 addendum 2): the headroom-gated upgrade proved unreachable on device - after a
    // heat soak the ADPF headroom stays >= 0.75 through minutes of title/pause rendering, so quality was never
    // given back. The upgrade now keys on sustained fast frames alone (this many consecutive 1 s samples below
    // fast_below_ms, no stutter): if the floor holds comfortably for a minute the step up is safe by
    // construction, and a hot device simply downgrades again after the cooldown. Oscillation is bounded by
    // the 60 s streak + cooldown; the old headroom path (upgrade_below) is kept only as a logging reference.
    int upgrade_fast_samples = 60;
    // Stutter: the average hides the frames the player actually notices. A window in which more than this fraction of
    // frames took longer than stutter_ms counts as slow even when the average is comfortable.
    float stutter_ms = 50.0f;      // ~20 fps: a hitch, not a dip
    float stutter_ratio = 0.05f;   // 5% of the window

    // The thresholds above are the calibrated defaults; a test run (the marker file containing "test") lowers them so
    // the state machine itself can be exercised on a device that is too cold to reach 0.85.
    float downgrade_above = kDowngradeAbove;
    float upgrade_below = kUpgradeBelow;
    int downgrade_samples = kDowngradeSamples;
    int upgrade_samples = kUpgradeSamples;
    int cooldown_sec = kCooldownSec;
};

// Starts (or stops) the sampling thread. Safe from the runner before the first frame.
void configure(const Config& cfg);
void shutdown();

// Once per presented frame, on the render thread, before the command buffer is encoded: applies a pending switch.
// `frame` is only used for the log line.
void poll_apply(uint64_t frame);

// Once per presented frame, on the render thread: how long the last frame took. The governor averages these over its
// one-second window; without this input it only reacts to thermal headroom, which is how it ran before.
void report_frame_time_ms(float ms);

// The averaged frame time of the last window, or NaN when no frames were reported.
float last_frame_ms();

// One line for the panel/log: current mode, last headroom, streak.
std::string status_text();

}  // namespace cyport::gfx::metal::thermal_gov
