#include "thermal_governor.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <thread>

#include "../../core/logger.hpp"
#include "../vulkan/perf_hint.hpp"
#include "metal_api.hpp"

namespace cyport::gfx::metal::thermal_gov {
namespace {

constexpr const char* kTag = "ThermalGov";

constexpr uint32_t kModeQuality = 0;  // ours: TAAU + RCAS
constexpr uint32_t kModeLight = 1;    // SGSR 2

struct State {
    Config cfg;  // thresholds and sample counts for this run
    std::atomic<bool> enabled{false};
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> desired{kModeQuality};
    std::atomic<uint64_t> applied{kModeQuality};
    std::atomic<float> last_headroom{NAN};
    std::atomic<int> hot_streak{0};
    std::atomic<int> cool_streak{0};
    std::atomic<bool> manual_override{false};
    std::atomic<bool> baseline_taken{false};
    std::atomic<int64_t> last_switch_ns{0};
    std::atomic<uint32_t> switches{0};
};

State& state() {
    static State s;
    return s;
}

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::thread& sampler() {
    static std::thread t;
    return t;
}

std::mutex& sampler_mtx() {
    static std::mutex m;
    return m;
}

const char* mode_name(uint32_t mode) {
    return mode == kModeLight ? "SGSR2" : "TAAU";
}

// One sampling step (once a second; the API rejects faster calls). Pure decision, no renderer calls.
void sample_once(int64_t now) {
    State& s = state();
    const float headroom = vk::perf_hint::thermal_headroom();
    if (std::isnan(headroom)) return;
    s.last_headroom.store(headroom, std::memory_order_relaxed);
    if (s.manual_override.load(std::memory_order_relaxed)) return;

    // The header defines 1.0 as the severe threshold, so "hot" is a large value and "cool" a small one.
    const Config& cfg = state().cfg;
    if (headroom > cfg.downgrade_above) {
        const int streak = s.hot_streak.fetch_add(1, std::memory_order_relaxed) + 1;
        s.cool_streak.store(0, std::memory_order_relaxed);
        if (streak >= cfg.downgrade_samples && s.desired.load(std::memory_order_relaxed) != kModeLight) {
            const int64_t since = now - s.last_switch_ns.load(std::memory_order_relaxed);
            if (since >= int64_t(cfg.cooldown_sec) * 1'000'000'000) {
                s.desired.store(kModeLight, std::memory_order_relaxed);
                CYP_LOGI(kTag, "decision: hot (headroom %.2f > %.2f for %d samples) -> light mode pending", headroom,
                         cfg.downgrade_above, streak);
            }
        }
    } else if (headroom < cfg.upgrade_below) {
        const int streak = s.cool_streak.fetch_add(1, std::memory_order_relaxed) + 1;
        s.hot_streak.store(0, std::memory_order_relaxed);
        if (streak >= cfg.upgrade_samples && s.desired.load(std::memory_order_relaxed) != kModeQuality) {
            const int64_t since = now - s.last_switch_ns.load(std::memory_order_relaxed);
            if (since >= int64_t(cfg.cooldown_sec) * 1'000'000'000) {
                s.desired.store(kModeQuality, std::memory_order_relaxed);
                CYP_LOGI(kTag, "decision: cool (headroom %.2f < %.2f for %d samples) -> quality mode pending", headroom,
                         cfg.upgrade_below, streak);
            }
        }
    } else {
        // In the band between the thresholds nothing happens; that is the hysteresis.
        s.hot_streak.store(0, std::memory_order_relaxed);
        s.cool_streak.store(0, std::memory_order_relaxed);
    }
}

void run() {
    while (!state().stop.load()) {
        const int64_t now = now_ns();
        sample_once(now);
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

}  // namespace

void configure(const Config& cfg) {
    std::lock_guard<std::mutex> guard(sampler_mtx());
    State& s = state();
    s.cfg = cfg;
    s.enabled.store(cfg.enabled);
    if (!cfg.enabled) {
        CYP_LOGI(kTag, "thermal governor: off");
        return;
    }
    if (sampler().joinable()) return;  // already running
    s.stop.store(false);
    sampler() = std::thread(run);
    sampler().detach();
    CYP_LOGI(kTag, "thermal governor: on (downgrade > %.2f for %ds, upgrade < %.2f for %ds, cooldown %ds)",
             cfg.downgrade_above, cfg.downgrade_samples, cfg.upgrade_below, cfg.upgrade_samples, cfg.cooldown_sec);
}

void shutdown() {
    state().stop.store(true);
    state().enabled.store(false);
}

void poll_apply(uint64_t frame) {
    State& s = state();
    if (!s.enabled.load(std::memory_order_relaxed)) return;

    MtlfxUpscaleState ups{};
    get_mtlfx_upscale_state(ups);
    const uint32_t chosen = ups.chosen;

    // The first frame establishes the baseline: whatever the player has selected is where the governor starts from,
    // not a manual change (the launcher's saved setting is applied before the first frame, so reading it later would
    // otherwise look like a hand switch).
    if (!s.baseline_taken.exchange(true)) {
        s.applied.store(chosen, std::memory_order_relaxed);
        s.desired.store(chosen, std::memory_order_relaxed);
        CYP_LOGI(kTag, "baseline: %s (the player's current upscaler); automatic switching armed", mode_name(chosen));
        return;
    }

    // The player's own choice wins for the rest of the session: if the implementation is not the one the governor
    // applied, someone changed it by hand and the governor steps aside (one note in the log, not one per frame).
    const uint32_t applied = static_cast<uint32_t>(s.applied.load(std::memory_order_relaxed));
    if (chosen != applied) {
        if (!s.manual_override.exchange(true)) {
            CYP_LOGI(kTag, "manual switch to %s; automatic switching disabled for this session", mode_name(chosen));
        }
        return;
    }
    if (s.manual_override.load(std::memory_order_relaxed)) return;

    const uint32_t desired = static_cast<uint32_t>(s.desired.load(std::memory_order_relaxed));
    if (desired == applied) return;
    const int64_t since = now_ns() - s.last_switch_ns.load(std::memory_order_relaxed);
    if (since < int64_t(s.cfg.cooldown_sec) * 1'000'000'000) return;

    set_mtlfx_upscaler(desired);
    s.applied.store(desired, std::memory_order_relaxed);
    s.last_switch_ns.store(now_ns(), std::memory_order_relaxed);
    s.switches.fetch_add(1, std::memory_order_relaxed);
    const float headroom = s.last_headroom.load(std::memory_order_relaxed);
    const int streak = (desired == kModeLight ? s.hot_streak.load() : s.cool_streak.load());
    CYP_LOGI(kTag, "switch: %s -> %s | headroom=%.2f | streak=%ds | frame=%llu", mode_name(applied),
             mode_name(desired), headroom, streak, static_cast<unsigned long long>(frame));
}

std::string status_text() {
    const State& s = state();
    if (!s.enabled.load()) return "off";
    const float headroom = s.last_headroom.load();
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s (headroom %.2f, %u switch%s)%s", mode_name(static_cast<uint32_t>(s.applied.load())),
                  std::isnan(headroom) ? -1.0f : headroom, s.switches.load(), s.switches.load() == 1 ? "" : "es",
                  s.manual_override.load() ? ", manual" : "");
    return buf;
}

}  // namespace cyport::gfx::metal::thermal_gov
