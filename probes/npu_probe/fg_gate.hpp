#pragma once
// Frame-generation gate (pure policy, optimization spec: FG only where the base rate sustains).
//
// fg_eco today follows GPU load between levels but never asks whether the BASE rate is
// sustainable: interpolating from an unstable base produces artifacts worse than no FG.
// This gate decides enable/disable from sustained measurements (harness percentiles):
//   - base fps p50 below 28: refuse (interpolation judder dominates)
//   - frame p95 above 36 ms: refuse (tails unstable)
//   - thermal headroom below 0.10 (when known): refuse (about to throttle)
//   - FSR4 backend: always refuse (colour-age mismatch vs FG depth/motion snapshots,
//     established exclusion from the 018 matrix work)
// NaN headroom (sensor unavailable) does not block on its own. Integration into the fg_eco
// level picker is deferred until this harness is proven and files are coordinated.

#include <cmath>

namespace fg_gate {

struct Inputs {
    double base_fps_p50 = 0.0;
    double frame_p95_ms = 0.0;
    float thermal_headroom = NAN;  // <1.0 = throttling forecast; NaN = unknown
    bool fsr4_backend = false;
};

inline bool fg_allowed(const Inputs& in) {
    if (in.fsr4_backend) return false;
    if (in.base_fps_p50 < 28.0) return false;
    if (in.frame_p95_ms > 36.0) return false;
    if (!std::isnan(in.thermal_headroom) && in.thermal_headroom < 0.10f) return false;
    return true;
}

}  // namespace fg_gate
