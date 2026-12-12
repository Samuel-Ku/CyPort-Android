#pragma once
// Multi-knob thermal step-down ladder (pure policy, optimization spec: governor order).
//
// The shipped governor switches only the upscaler backend. The spec order is: resolution
// floor first, then post/FG, then shadows, backend last-resort -- with restore on cool-down
// in reverse, one level at a time, under dwell + streak hysteresis so it cannot oscillate.
// This module owns only decisions (like thermal_gov): the caller applies knobs (scaler
// rescale, FG gate, backend switch, donor shadow cvar) and feeds 1 s window verdicts.
// Crowd density is deliberately absent: it lives in the settings file, not a runtime knob.

#include <cstdint>

namespace thermal_ladder {

constexpr int kLevels = 5;  // 0 = best quality .. 4 = survival
constexpr int64_t kDownDwellNs = 10'000'000'000LL;
constexpr int64_t kUpDwellNs = 30'000'000'000LL;
constexpr int kDownStreak = 3;   // hot windows before stepping down
constexpr int kUpStreak = 8;     // cool windows before stepping up

struct State {
    int level = 0;
    int hot_streak = 0;
    int cool_streak = 0;
    int64_t last_change_ns = 0;
};

struct Knobs {
    const char* backend;  // "FSR4/NPU" baseline preserved until L3, then TAAU
    bool fg_allowed;      // FG gate (fg_gate policy) still applies on top
    int dynres_min_pct;
    int shadow_level;  // 0..3 donor ladder
};

inline Knobs knobs_for(int level, bool fsr4_baseline) {
    const char* base = fsr4_baseline ? "FSR4/NPU" : "TAAU";
    switch (level) {
        case 0: return {base, true, 60, 3};
        case 1: return {base, false, 50, 3};
        case 2: return {base, false, 45, 2};
        case 3: return {"TAAU", false, 40, 1};
        default: return {"TAAU", false, 35, 0};
    }
}

// Feed one 1 s window verdict. Returns the (possibly unchanged) level.
inline int update(State& s, bool hot, bool cool, int64_t now_ns) {
    if (hot) {
        ++s.hot_streak;
        s.cool_streak = 0;
    } else if (cool) {
        ++s.cool_streak;
        s.hot_streak = 0;
    } else {
        s.hot_streak = 0;
        s.cool_streak = 0;
    }
    if (s.hot_streak >= kDownStreak && s.level < kLevels - 1 &&
        now_ns - s.last_change_ns >= kDownDwellNs) {
        ++s.level;
        s.last_change_ns = now_ns;
        s.hot_streak = 0;
    } else if (s.cool_streak >= kUpStreak && s.level > 0 &&
               now_ns - s.last_change_ns >= kUpDwellNs) {
        --s.level;
        s.last_change_ns = now_ns;
        s.cool_streak = 0;
    }
    return s.level;
}

}  // namespace thermal_ladder
