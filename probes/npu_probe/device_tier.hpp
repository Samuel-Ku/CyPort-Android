#pragma once
// Device-tier selection policy (pure, optimization spec: preset tiers by sustained capability).
//
// Tiers are capability-based, not marketing-based (053 audit): RAM/process budget,
// proven sustained clocks, NPU path presence. A device claims Flagship only with proven
// sustained capability AND a large budget; unknown sustained capability ceilings at Mid.
// Presets express the spec cut-list through donor settings (resolution floor first,
// crowd/pacing last): every field is monotonic non-improving Flagship -> Mid -> Low except
// cheap-on-Adreno anisotropy steps, which the harness asserts explicitly.

#include <cstdint>

namespace device_tier {

enum class Tier { Flagship = 0, Mid = 1, Low = 2 };

struct Inputs {
    uint64_t ram_bytes = 0;
    uint64_t process_budget_bytes = 0;  // 0 = unknown -> fall back to ram
    bool sustained_flagship = false;    // proven by sustained harness run, not by model name
    bool has_npu_path = false;
};

struct Preset {
    const char* name;
    int dynres_min_pct;    // dynamic-resolution floor, percent of output
    int crowd_level;       // 0 Low, 1 Medium, 2 High (donor CrowdDensity)
    bool motion_blur;      // full-screen pass: only the flagship tier keeps the player's choice
    int anisotropy;
    bool hdd_auto;         // stream districts instead of holding them (HDDMode Auto)
    int shadow_level;      // 0..3 donor shadow quality ladder (3 = highest)
};

inline Tier select_tier(const Inputs& in) {
    const uint64_t budget = in.process_budget_bytes ? in.process_budget_bytes : in.ram_bytes;
    const uint64_t gib = 1ull << 30;
    if (budget < 5 * gib || in.ram_bytes < 7 * gib) return Tier::Low;
    if (in.ram_bytes >= 10 * gib && in.sustained_flagship) return Tier::Flagship;
    return Tier::Mid;
}

inline Preset preset_for(Tier t) {
    switch (t) {
        case Tier::Flagship:
            return {"flagship", 60, 2, true, 8, true, 3};
        case Tier::Mid:
            return {"mid", 50, 1, false, 8, true, 2};
        case Tier::Low:
            return {"low", 40, 0, false, 2, true, 1};
    }
    return {"mid", 50, 1, false, 8, true, 2};
}

}  // namespace device_tier
