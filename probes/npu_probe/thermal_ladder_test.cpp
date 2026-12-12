// Host harness for the thermal ladder policy (057): simulated 1 s windows only.
#include "thermal_ladder.hpp"

#include <cstdio>
#include <cstring>

namespace tl = thermal_ladder;

static int failures = 0;
static void check(bool cond, const char* what) {
    if (!cond) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

int main() {
    constexpr int64_t S = 1'000'000'000LL;

    // Heat ramp: 3 hot windows per step, dwell respected.
    {
        tl::State s;
        int64_t t = 0;
        auto hot3 = [&](int64_t& tt) {
            for (int i = 0; i < 3; ++i) {
                tt += S;
                tl::update(s, true, false, tt);
            }
        };
        s.last_change_ns = -100 * S;  // dwell already satisfied
        hot3(t);
        check(s.level == 1, "ramp: L0->L1 after 3 hot");
        hot3(t);  // no dwell yet (only 3 s since change)
        check(s.level == 1, "ramp: dwell blocks immediate second step");
        t += 8 * S;
        hot3(t);
        check(s.level == 2, "ramp: L1->L2 after dwell+streak");
    }

    // Recovery: one level at a time, long dwell, cool streak required.
    {
        tl::State s;
        s.level = 3;
        s.last_change_ns = 0;
        int64_t t = 0;
        for (int i = 0; i < 8; ++i) {
            t += S;
            tl::update(s, false, true, t);
        }
        check(s.level == 3, "recovery: up-dwell blocks early restore");
        t += 25 * S;
        for (int i = 0; i < 8; ++i) {
            t += S;
            tl::update(s, false, true, t);
        }
        check(s.level == 2, "recovery: one level restored after dwell+streak");
    }

    // Oscillation guard: alternating verdicts never accumulate a streak.
    {
        tl::State s;
        s.last_change_ns = -100 * S;
        for (int i = 0; i < 40; ++i) {
            tl::update(s, i % 2 == 0, i % 2 == 1, int64_t(i) * S);
        }
        check(s.level == 0, "oscillation: alternating windows never step");
    }

    // Floors and ceilings.
    {
        tl::State s;
        s.level = 4;
        s.last_change_ns = -100 * S;
        for (int i = 0; i < 5; ++i) tl::update(s, true, false, int64_t(i) * 20 * S);
        check(s.level == 4, "floor: stays at survival level");
        tl::State s2;
        for (int i = 0; i < 5; ++i) tl::update(s2, false, true, int64_t(i) * 40 * S);
        check(s2.level == 0, "ceiling: stays at best level");
    }

    // Knob order: resolution/FG degrade before backend; FSR4 baseline preserved to L2.
    {
        auto k0 = tl::knobs_for(0, true);
        auto k2 = tl::knobs_for(2, true);
        auto k3 = tl::knobs_for(3, true);
        check(std::strcmp(k0.backend, "FSR4/NPU") == 0 && std::strcmp(k2.backend, "FSR4/NPU") == 0,
              "knobs: FSR4 baseline kept through L2");
        check(std::strcmp(k3.backend, "TAAU") == 0, "knobs: backend drops at L3");
        check(k0.fg_allowed && !k2.fg_allowed, "knobs: FG drops early (L1+)");
        check(k0.dynres_min_pct > k2.dynres_min_pct && k2.dynres_min_pct > k3.dynres_min_pct,
              "knobs: dynres floor monotonic");
        check(k0.shadow_level > k3.shadow_level, "knobs: shadows degrade late");
        auto g0 = tl::knobs_for(0, false);
        check(std::strcmp(g0.backend, "TAAU") == 0, "knobs: TAAU baseline at L0");
    }

    if (failures == 0) std::printf("VERDICT=PASS\n");
    return failures ? 1 : 0;
}
