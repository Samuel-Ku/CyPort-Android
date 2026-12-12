// Host harness for device-tier selection (053): simulated capability inputs only.
#include "device_tier.hpp"

#include <cstdio>

namespace dt = device_tier;

static int failures = 0;
static void check(bool cond, const char* what) {
    if (!cond) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

int main() {
    constexpr uint64_t GIB = 1ull << 30;
    using T = dt::Tier;

    check(dt::select_tier({12 * GIB, 0, true, true}) == T::Flagship, "12GiB sustained+npu -> Flagship");
    check(dt::select_tier({12 * GIB, 0, false, true}) == T::Mid, "12GiB unproven sustained -> Mid ceiling");
    check(dt::select_tier({8 * GIB, 0, true, false}) == T::Mid, "8GiB -> Mid");
    check(dt::select_tier({6 * GIB, 0, true, false}) == T::Low, "6GiB -> Low");
    check(dt::select_tier({4 * GIB, 0, false, false}) == T::Low, "4GiB -> Low");
    check(dt::select_tier({12 * GIB, 3 * GIB, true, true}) == T::Low, "small process budget dominates -> Low");
    check(dt::select_tier({16 * GIB, 9 * GIB, true, false}) == T::Flagship, "16GiB/9GiB sustained -> Flagship");

    // Cut-list monotonicity: no field improves as the tier drops (anisotropy is cheap on
    // Adreno: Mid keeps 8, Low drops to 2; hdd_auto stays on for every tier).
    const dt::Preset f = dt::preset_for(T::Flagship);
    const dt::Preset m = dt::preset_for(T::Mid);
    const dt::Preset l = dt::preset_for(T::Low);
    check(f.dynres_min_pct >= m.dynres_min_pct && m.dynres_min_pct >= l.dynres_min_pct, "dynres floor monotonic");
    check(f.crowd_level >= m.crowd_level && m.crowd_level >= l.crowd_level, "crowd monotonic (cut late, but monotonic)");
    check(f.shadow_level >= m.shadow_level && m.shadow_level >= l.shadow_level, "shadow monotonic");
    check(f.anisotropy >= m.anisotropy && m.anisotropy >= l.anisotropy, "anisotropy monotonic");
    check(f.motion_blur && !m.motion_blur && !l.motion_blur, "motion blur flagship-only");
    check(f.hdd_auto && m.hdd_auto && l.hdd_auto, "HDD streaming on for all tiers");
    check(f.crowd_level == 2 && l.crowd_level == 0, "crowd preserved longest on flagship, lowest on low");

    if (failures == 0) std::printf("VERDICT=PASS\n");
    return failures ? 1 : 0;
}
