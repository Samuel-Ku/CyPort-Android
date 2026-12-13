// Host harness for the governor's state machine: the real thermal_governor.cpp is included with stub logger, ADPF and
// upscaler hooks, so the decision rules run unmodified and the test drives time and inputs by hand.
#include <cstdio>
#include <cmath>

namespace cyport::gfx::vulkan::perf_hint { float g_test_headroom = 0.3f; }

#include "runtime/graphics/metal/thermal_governor.cpp"

using namespace cyport::gfx::metal::thermal_gov;

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
}
void feed(float headroom, float frame_ms) {
    cyport::gfx::vulkan::perf_hint::g_test_headroom = headroom;
    report_frame_time_ms(frame_ms);
}
}  // namespace

int main() {
    auto& s = state();
    // On a device now_ns() is CLOCK_MONOTONIC since boot, so the first switch is never inside the cooldown; a simulation
    // that starts at zero would be, and that is not what the governor sees. Start at 1000 s.
    const int64_t T0 = 1'000'000'000'000LL;
    s.cfg.enabled = true;
    s.enabled.store(true);  // what configure() does, without starting the one-second sampler thread

    // Baseline: the player's scaler is quality (ours).
    friend_state_baseline:
    poll_apply(1);
    expect(s.applied.load() == 0, "baseline keeps the player's selection (quality)");

    // 1. Cool and fast: nothing changes.
    for (int i = 0; i < 6; ++i) { feed(0.30f, 16.0f); sample_once(T0 + i * 1'000'000'000LL); poll_apply(2 + i); }
    expect(s.desired.load() == 0 && s.switches.load() == 0, "cool + 60 fps: no switch");

    // 2. Frame time breaks the floor while the device stays cool: the governor gives quality back.
    for (int i = 10; i < 16; ++i) { feed(0.30f, 40.0f); sample_once(T0 + i * 1'000'000'000LL); }
    expect(s.desired.load() == 1, "40 ms frames (25 fps) on a cool device: downgrade to light");
    for (int i = 16; i < 20; ++i) { feed(0.30f, 40.0f); sample_once(T0 + i * 1'000'000'000LL); poll_apply(i); }
    expect(s.switches.load() == 1 && s.applied.load() == 1, "the pending downgrade is applied once");
    // poll_apply timestamps the switch with the real clock; put it on the simulated timeline so the sampling side's
    // cooldown (same clock on a device) behaves as it would there.
    s.last_switch_ns.store(T0 + 16'000'000'000LL);

    // 3. Cooldown: a further downgrade request inside 20 s does nothing more.
    for (int i = 20; i < 26; ++i) { feed(0.95f, 40.0f); sample_once(T0 + i * 1'000'000'000LL); }
    expect(s.switches.load() == 1, "no second switch inside the cooldown");

    // 4. Cool and fast again, past the cooldown and the 60-sample fast-frame streak: quality returns.
    for (int i = 40; i < 260; ++i) { feed(0.30f, 16.0f); sample_once(T0 + i * 1'000'000'000LL); poll_apply(i); }
    // The decision is what this harness drives with simulated time; poll_apply's cooldown reads the real clock (it is
    // the same clock on a device), so the apply step is covered by the cooldown check above, not here.
    expect(s.desired.load() == 0, "60 s of fast frames: upgrade decision back to quality (frame-time only)");

    // 5. Hot device with fast frames: still a downgrade (heat is the other signal), once the cooldown from the previous
    // switch has passed on the simulated timeline.
    s.last_switch_ns.store(T0 + 40'000'000'000LL);
    // Stop at the firing sample: without poll_apply between samples the upgraded step would immediately
    // re-fire on the next sample (production spaces decisions via the apply-side cooldown timestamp).
    for (int i = 60; i < 90 && s.desired.load() != 1; ++i) { feed(0.95f, 16.0f); sample_once(T0 + i * 1'000'000'000LL); }
    expect(s.desired.load() == 1, "hot with 60 fps: downgrade on the thermal signal");

    // 6. Comfortable average, visible stutter: 9 frames of 16 ms and one of 80 ms average 22 ms, well inside the fast
    // band, but the window is below 30 fps once a second - exactly the hitch the average hides.
    s.desired.store(0);
    s.hot_streak.store(0);
    s.cool_streak.store(0);
    s.fast_streak.store(0);
    s.last_switch_ns.store(T0 + 60'000'000'000LL);
    for (int i = 80; i < 84; ++i) {
        cyport::gfx::vulkan::perf_hint::g_test_headroom = 0.30f;
        for (int f = 0; f < 9; ++f) report_frame_time_ms(16.0f);
        report_frame_time_ms(80.0f);
        sample_once(T0 + i * 1'000'000'000LL);
    }
    expect(s.desired.load() == 1, "9x16 ms + 1x80 ms per window on a cool device: stutter downgrades");

    // 7. FSR4/NPU baseline (016): the player's own implementation is the upgrade anchor. Heat walks the ladder
    // FSR4 -> TAAU (one step), sustained heat past the cooldown -> SGSR2; cooling walks back up to FSR4 (4).
    {
        constexpr uint32_t kFsr4 = 4;
        cyport::gfx::metal::g_test_chosen = kFsr4;
        s.baseline_taken.store(false);
        s.manual_override.store(false);
        s.baseline_impl.store(0);
        s.applied.store(0);
        s.desired.store(0);
        s.switches.store(0);
        s.hot_streak.store(0);
        s.cool_streak.store(0);
        s.fast_streak.store(0);
        s.last_switch_ns.store(0);
        poll_apply(1000);
        expect(s.applied.load() == kFsr4 && s.desired.load() == kFsr4 && s.baseline_impl.load() == kFsr4,
               "FSR4 baseline: applied/desired/baseline all anchor at FSR4");

        for (int i = 200; i < 203; ++i) { feed(0.95f, 16.0f); sample_once(T0 + i * 1'000'000'000LL); }
        expect(s.desired.load() == 0, "FSR4 baseline: first heat step downgrades to TAAU (not straight to SGSR2)");
        poll_apply(1003);
        expect(s.switches.load() == 1 && s.applied.load() == 0 &&
                   cyport::gfx::metal::g_test_chosen == 0,
               "FSR4 baseline: first step is applied through the upscaler hook");

        // Sustained heat past the cooldown: second ladder step to SGSR2.
        s.last_switch_ns.store(T0 + 203'000'000'000LL);
        for (int i = 224; i < 227; ++i) { feed(0.95f, 16.0f); sample_once(T0 + i * 1'000'000'000LL); }
        expect(s.desired.load() == 1, "FSR4 baseline: sustained heat takes the second step to SGSR2");

        // Cooling walks back up one step at a time toward the baseline. The upgrade streak (10 samples) fires
        // the first step; the second step needs another full cooldown measured from that apply (poll_apply owns
        // last_switch_ns in production; here we place it on the simulated timeline by hand).
        s.last_switch_ns.store(T0 + 227'000'000'000LL);
        s.last_downgrade_ns.store(T0 + 47'000'000'000LL);  // downgrade-quiet long past
        int leg1_at = -1;
        for (int i = 248; i <= 400 && leg1_at < 0; ++i) {
            feed(0.30f, 16.0f);
            sample_once(T0 + i * 1'000'000'000LL);
            if (s.desired.load() == 0) leg1_at = i;  // first upgrade step decision observed
        }
        expect(leg1_at > 0, "FSR4 baseline: sustained fast frames first upgrade to TAAU");
        s.last_switch_ns.store(T0 + (leg1_at + 1) * 1'000'000'000LL);  // the apply lands here
        s.last_downgrade_ns.store(T0 + 47'000'000'000LL);
        for (int i = leg1_at + 1; i <= leg1_at + 300; ++i) { feed(0.30f, 16.0f); sample_once(T0 + i * 1'000'000'000LL); }
        expect(s.desired.load() == kFsr4, "FSR4 baseline: continued cooling restores FSR4, not TAAU");
    }

    // 8. Parked baselines (016): implementations that set_mtlfx_upscaler cannot safely restore must disarm the
    // governor honestly instead of desyncing its record from the seam's actual choice.
    for (const uint32_t parked : {2u, 3u}) {
        cyport::gfx::metal::g_test_chosen = parked;
        s.baseline_taken.store(false);
        s.manual_override.store(false);
        s.applied.store(0);
        s.desired.store(0);
        s.baseline_impl.store(0);
        s.switches.store(0);
        s.hot_streak.store(0);
        s.cool_streak.store(0);
        poll_apply(2000 + parked);
        const uint32_t switches0 = s.switches.load();
        for (int i = 240; i < 244; ++i) { feed(0.95f, 40.0f); sample_once(T0 + i * 1'000'000'000LL); }
        poll_apply(2010 + parked);
        expect(s.applied.load() == parked && s.manual_override.load() && s.desired.load() == parked &&
                   s.switches.load() == switches0 && cyport::gfx::metal::g_test_chosen == parked,
               parked == 2 ? "parked legacy NPU baseline: governor disarms without switching"
                           : "parked GPU-CNN baseline: governor disarms without switching");
    }

    std::printf("\n%s\n", failures == 0 ? "VERDICT=PASS" : "VERDICT=FAIL");
    return failures == 0 ? 0 : 1;
}
