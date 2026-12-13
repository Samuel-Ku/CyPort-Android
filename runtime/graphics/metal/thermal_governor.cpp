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
// The upscaler implementations (mtlfx::kImplOurs..kImplFsr4): the governor's two targets are 0 and 1, and 4 is
// a governable baseline anchor (016). 2 and 3 are parked paths that set_mtlfx_upscaler cannot safely restore
// (2 is a silent no-op, unconfigured 3 silently remaps to ours) - the governor disarms on those instead.
constexpr uint32_t kImplFsr4 = 4;
constexpr uint32_t kImplNpuLegacy = 2;
constexpr uint32_t kImplGpuCnn = 3;

struct State {
    Config cfg;  // thresholds and sample counts for this run
    std::atomic<bool> enabled{false};
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> desired{kModeQuality};
    std::atomic<uint64_t> applied{kModeQuality};
    std::atomic<uint32_t> baseline_impl{kModeQuality};  // the player's upscaler at the first frame (016)
    std::atomic<float> last_headroom{NAN};
    std::atomic<float> last_frame_ms{NAN};
    std::atomic<uint64_t> frame_us_total{0};
    std::atomic<uint32_t> frame_us_count{0};
    std::atomic<uint32_t> frame_over_budget{0};
    std::atomic<int> hot_streak{0};
    std::atomic<int> cool_streak{0};
    std::atomic<int> fast_streak{0};  // consecutive samples with frame_ms < fast_below and no stutter
    std::atomic<bool> manual_override{false};
    std::atomic<bool> baseline_taken{false};
    std::atomic<int64_t> last_switch_ns{0};
    std::atomic<int64_t> last_downgrade_ns{0};  // upgrade quiet period anchor (040 oscillation bound)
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

// Honest names for every implementation id (016): "anything != SGSR2 is TAAU" mislabelled FSR4 in the baseline
// and manual-switch lines, which is exactly where a long log gets misread.
const char* impl_name(uint32_t impl) {
    switch (impl) {
        case kModeQuality: return "TAAU";
        case kModeLight: return "SGSR2";
        case kImplNpuLegacy: return "NPU-legacy";
        case kImplGpuCnn: return "GPU-CNN";
        case kImplFsr4: return "FSR4/NPU";
    }
    return "?";
}

// Cost ladder over the governable implementations (0 = the player's baseline anchor down to the cheapest):
// FSR4/NPU -> TAAU -> SGSR2. The governor walks ONE step per decision (subject to the same samples+cooldown),
// so an FSR4 player loses the NPU upscaler last (after TAAU has already proven insufficient) instead of
// jumping straight to the cheapest path on the first hot streak - and regains in the same order.
int impl_rank(uint32_t impl) {
    switch (impl) {
        case kImplFsr4: return 0;
        case kModeQuality: return 1;
        case kModeLight: return 2;
        default: return 1;
    }
}
uint32_t impl_at_rank(int rank) {
    return rank <= 0 ? kImplFsr4 : (rank == 1 ? kModeQuality : kModeLight);
}
uint32_t step_down(uint32_t from) {
    const int r = impl_rank(from);
    return r >= 2 ? from : impl_at_rank(r + 1);
}
uint32_t step_up(uint32_t from, uint32_t baseline) {
    const int r_base = impl_rank(baseline);
    const int r_from = impl_rank(from);
    const int r = r_from > r_base ? r_from - 1 : r_base;
    return r == r_from ? from : impl_at_rank(r);
}

// One sampling step (once a second; the API rejects faster calls). Pure decision, no renderer calls.
void sample_once(int64_t now) {
    State& s = state();
    const float headroom = vk::perf_hint::thermal_headroom();
    // The frame-time window is drained on every sample, even when the thermal API is unsupported, because that is the
    // signal with the tighter latency: three seconds of a broken floor is already visible to the player.
    const uint32_t frames = s.frame_us_count.exchange(0, std::memory_order_relaxed);
    const uint64_t total_us = s.frame_us_total.exchange(0, std::memory_order_relaxed);
    const uint32_t over_budget = s.frame_over_budget.exchange(0, std::memory_order_relaxed);
    const float stutter_ratio = frames > 0 ? static_cast<float>(over_budget) / static_cast<float>(frames) : 0.0f;
    const float frame_ms = frames > 0 ? static_cast<float>(total_us) / frames / 1000.0f : NAN;
    if (!std::isnan(frame_ms)) s.last_frame_ms.store(frame_ms, std::memory_order_relaxed);
    if (!std::isnan(headroom)) s.last_headroom.store(headroom, std::memory_order_relaxed);
    if (std::isnan(headroom) && std::isnan(frame_ms)) return;
    if (s.manual_override.load(std::memory_order_relaxed)) return;

    const Config& cfg = state().cfg;
    // Both inputs share the sample counts and the cooldown; only the thresholds differ. "Worse" wins, so a cool device
    // that still cannot hold the floor is downgraded anyway.
    const bool hot = !std::isnan(headroom) && headroom > cfg.downgrade_above;
    const bool stutter = frames > 0 && stutter_ratio > cfg.stutter_ratio;
    const bool slow = (!std::isnan(frame_ms) && frame_ms > cfg.slow_above_ms) || stutter;
    // Frame-time-only upgrade signal (040): sustained comfortably-fast frames, regardless of headroom.
    const bool fast_ok = !std::isnan(frame_ms) && frame_ms < cfg.fast_below_ms && !stutter;
    if (fast_ok) {
        s.fast_streak.fetch_add(1, std::memory_order_relaxed);
    } else {
        s.fast_streak.store(0, std::memory_order_relaxed);
    }
    bool downgraded = false;
    if (hot || slow) {
        const int streak = s.hot_streak.fetch_add(1, std::memory_order_relaxed) + 1;
        s.cool_streak.store(0, std::memory_order_relaxed);
        const uint32_t cur = s.desired.load(std::memory_order_relaxed);
        const uint32_t target = step_down(cur);  // one ladder step (FSR4 -> TAAU -> SGSR2), never a jump
        if (streak >= cfg.downgrade_samples && target != cur) {
            const int64_t since = now - s.last_switch_ns.load(std::memory_order_relaxed);
            if (since >= int64_t(cfg.cooldown_sec) * 1'000'000'000) {
                s.desired.store(target, std::memory_order_relaxed);
                downgraded = true;
                s.last_downgrade_ns.store(now, std::memory_order_relaxed);
                CYP_LOGI(kTag,
                         "decision: %s (headroom %.2f, frame %.1f ms, %u/%u over %.0f ms, %d samples) -> %s "
                         "pending (one step down)",
                         slow ? (hot ? "hot and slow" : (stutter ? "stuttering" : "slow")) : "hot", headroom, frame_ms,
                         over_budget, frames, cfg.stutter_ms, streak, impl_name(target));
            }
        }
    }
    // Frame-time-only upgrade (040): evaluated independently of the hot branch - a hot device whose frames are
    // comfortably fast for a full minute at light load (title/pause) earns one step back even while the headroom
    // is still pegged; a genuinely loaded scene re-triggers the downgrade after the cooldown. Never on a sample
    // that just downgraded, and never while slow (fast_streak would be 0 then anyway).
    // Downgrade-quiet period: after a downgrade decision, no upgrade for 180 s. Without it a hot device at
    // light load (pause/title, headroom pegged >=0.85, frames fast) limit-cycles SGSR2<->TAAU every cooldown
    // (observed on device, 040): the upgrade would fire, the still-hot downgrade would answer 3 s later, ad
    // infinitum. 180 s of quiet lets the soak actually decay before quality is handed back.
    const int64_t downgrade_age = now - s.last_downgrade_ns.load(std::memory_order_relaxed);
    if (!slow && !downgraded && downgrade_age >= 180'000'000'000LL &&
        s.fast_streak.load(std::memory_order_relaxed) >= cfg.upgrade_fast_samples) {
        const uint32_t target =
            step_up(s.desired.load(std::memory_order_relaxed), s.baseline_impl.load(std::memory_order_relaxed));
        if (s.desired.load(std::memory_order_relaxed) != target) {
            const int64_t since = now - s.last_switch_ns.load(std::memory_order_relaxed);
            if (since >= int64_t(cfg.cooldown_sec) * 1'000'000'000) {
                s.desired.store(target, std::memory_order_relaxed);
                s.hot_streak.store(0, std::memory_order_relaxed);
                CYP_LOGI(kTag,
                         "decision: sustained fast frames (frame %.1f ms < %.1f for %d samples, headroom %.2f) -> %s "
                         "pending (one step up)",
                         frame_ms, cfg.fast_below_ms, s.fast_streak.load(std::memory_order_relaxed), headroom,
                         impl_name(target));
            }
        }
    }
    if (!hot && !slow && s.fast_streak.load(std::memory_order_relaxed) < cfg.upgrade_fast_samples) {
        // Neither downgrade nor upgrade conditions: the hysteresis band.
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

void report_frame_time_ms(float ms) {
    State& s = state();
    if (!s.enabled.load(std::memory_order_relaxed) || !(ms > 0.0f) || ms > 1000.0f) return;
    s.frame_us_total.fetch_add(static_cast<uint64_t>(ms * 1000.0f), std::memory_order_relaxed);
    s.frame_us_count.fetch_add(1, std::memory_order_relaxed);
    if (ms > s.cfg.stutter_ms) s.frame_over_budget.fetch_add(1, std::memory_order_relaxed);
}

float last_frame_ms() {
    return state().last_frame_ms.load(std::memory_order_relaxed);
}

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
    CYP_LOGI(kTag, "thermal governor: on (downgrade > %.2f for %ds, upgrade after %ds of frames < %.1f ms, cooldown %ds)",
             cfg.downgrade_above, cfg.downgrade_samples, cfg.upgrade_fast_samples, cfg.fast_below_ms, cfg.cooldown_sec);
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
        // Parked implementations are not governable (016): set_mtlfx_upscaler(2) is a silent no-op and an
        // unconfigured 3 silently remaps to ours - "restoring" either would desync the record from reality and
        // look like a manual switch. Disarm honestly instead.
        if (chosen == kImplNpuLegacy || chosen == kImplGpuCnn) {
            s.applied.store(chosen, std::memory_order_relaxed);
            s.desired.store(chosen, std::memory_order_relaxed);
            s.manual_override.store(true, std::memory_order_relaxed);
            CYP_LOGI(kTag, "baseline: %s (a parked path: set_mtlfx_upscaler cannot restore it); automatic "
                            "switching disabled for this session",
                     impl_name(chosen));
            return;
        }
        s.applied.store(chosen, std::memory_order_relaxed);
        s.desired.store(chosen, std::memory_order_relaxed);
        s.baseline_impl.store(chosen, std::memory_order_relaxed);
        CYP_LOGI(kTag, "baseline: %s (the player's current upscaler); automatic switching armed", impl_name(chosen));
        return;
    }

    // The player's own choice wins for the rest of the session: if the implementation is not the one the governor
    // applied, someone changed it by hand and the governor steps aside (one note in the log, not one per frame).
    const uint32_t applied = static_cast<uint32_t>(s.applied.load(std::memory_order_relaxed));
    if (chosen != applied) {
        if (!s.manual_override.exchange(true)) {
            CYP_LOGI(kTag, "manual switch to %s; automatic switching disabled for this session", impl_name(chosen));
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
    const int streak =
        impl_rank(desired) > impl_rank(applied) ? s.hot_streak.load() : s.fast_streak.load();
    CYP_LOGI(kTag, "switch: %s -> %s | headroom=%.2f | streak=%ds | frame=%llu", impl_name(applied),
             impl_name(desired), headroom, streak, static_cast<unsigned long long>(frame));
}

std::string status_text() {
    State& s = state();
    if (!s.cfg.enabled) return "disabled by config";
    char buffer[224];
    const float headroom = s.last_headroom.load(std::memory_order_relaxed);
    const float frame_ms = s.last_frame_ms.load(std::memory_order_relaxed);
    std::snprintf(buffer, sizeof(buffer),
                  "%s, headroom %.2f, frame %.1f ms, hot %d/%d fast %d/%d, switches %u%s",
                  impl_name(static_cast<uint32_t>(s.applied.load(std::memory_order_relaxed))), headroom, frame_ms,
                  s.hot_streak.load(std::memory_order_relaxed), s.cfg.downgrade_samples,
                  s.fast_streak.load(std::memory_order_relaxed), s.cfg.upgrade_fast_samples,
                  s.switches.load(std::memory_order_relaxed),
                  s.manual_override.load(std::memory_order_relaxed) ? ", manual override" : "");
    return buffer;
}

}  // namespace cyport::gfx::metal::thermal_gov
