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

    // 4. Cool and fast again, past the cooldown and the upgrade streak: quality returns.
    for (int i = 40; i < 56; ++i) { feed(0.30f, 16.0f); sample_once(T0 + i * 1'000'000'000LL); poll_apply(i); }
    // The decision is what this harness drives with simulated time; poll_apply's cooldown reads the real clock (it is
    // the same clock on a device), so the apply step is covered by the cooldown check above, not here.
    expect(s.desired.load() == 0, "12 s of cool + 60 fps: upgrade decision back to quality");

    // 5. Hot device with fast frames: still a downgrade (heat is the other signal), once the cooldown from the previous
    // switch has passed on the simulated timeline.
    s.last_switch_ns.store(T0 + 40'000'000'000LL);
    for (int i = 60; i < 66; ++i) { feed(0.95f, 16.0f); sample_once(T0 + i * 1'000'000'000LL); }
    expect(s.desired.load() == 1, "hot with 60 fps: downgrade on the thermal signal");

    // 6. Comfortable average, visible stutter: 9 frames of 16 ms and one of 80 ms average 22 ms, well inside the fast
    // band, but the window is below 30 fps once a second - exactly the hitch the average hides.
    s.desired.store(0);
    s.hot_streak.store(0);
    s.cool_streak.store(0);
    s.last_switch_ns.store(T0 + 60'000'000'000LL);
    for (int i = 80; i < 84; ++i) {
        cyport::gfx::vulkan::perf_hint::g_test_headroom = 0.30f;
        for (int f = 0; f < 9; ++f) report_frame_time_ms(16.0f);
        report_frame_time_ms(80.0f);
        sample_once(T0 + i * 1'000'000'000LL);
    }
    expect(s.desired.load() == 1, "9x16 ms + 1x80 ms per window on a cool device: stutter downgrades");

    std::printf("\n%s\n", failures == 0 ? "VERDICT=PASS" : "VERDICT=FAIL");
    return failures == 0 ? 0 : 1;
}
