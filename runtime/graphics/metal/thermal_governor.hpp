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

struct Config {
    bool enabled = false;  // opt-in: CYPORT_THERMAL_GOV=1
};

// Thresholds (headroom units; see above). Exposed for the log line and for calibration runs.
constexpr float kDowngradeAbove = 0.85f;  // hot: approaching the severe threshold
constexpr float kUpgradeBelow = 0.60f;    // cool again, with margin so it cannot flap around one value
constexpr int kDowngradeSamples = 3;      // 3 s of sustained heat
constexpr int kUpgradeSamples = 10;       // 10 s of sustained cooling
constexpr int kCooldownSec = 20;          // minimum spacing between two switches

// Starts (or stops) the sampling thread. Safe from the runner before the first frame.
void configure(const Config& cfg);
void shutdown();

// Once per presented frame, on the render thread, before the command buffer is encoded: applies a pending switch.
// `frame` is only used for the log line.
void poll_apply(uint64_t frame);

// One line for the panel/log: current mode, last headroom, streak.
std::string status_text();

}  // namespace cyport::gfx::metal::thermal_gov
