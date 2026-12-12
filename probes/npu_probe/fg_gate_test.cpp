// Host harness for the FG gate policy (056): simulated sustained measurements only.
#include "fg_gate.hpp"

#include <cstdio>
#include <limits>

namespace fg = fg_gate;

static int failures = 0;
static void check(bool cond, const char* what) {
    if (!cond) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

int main() {
    const float nan = std::numeric_limits<float>::quiet_NaN();

    check(fg::fg_allowed({30.0, 33.0, 0.5f, false}), "healthy 30fps allows");
    check(fg::fg_allowed({28.0, 36.0, 0.10f, false}), "boundary values allow");
    check(!fg::fg_allowed({27.9, 33.0, 0.5f, false}), "base below 28 refused");
    check(!fg::fg_allowed({30.0, 36.1, 0.5f, false}), "p95 above 36 refused");
    check(!fg::fg_allowed({30.0, 33.0, 0.09f, false}), "headroom below 0.10 refused");
    check(fg::fg_allowed({30.0, 33.0, nan, false}), "unknown headroom does not block");
    check(!fg::fg_allowed({45.0, 22.0, 0.9f, true}), "FSR4 backend always refused");
    check(!fg::fg_allowed({0.0, 0.0, nan, false}), "zero measurements refused");
    check(fg::fg_allowed({60.0, 17.0, 1.0f, false}), "60fps cool allows");

    if (failures == 0) std::printf("VERDICT=PASS\n");
    return failures ? 1 : 0;
}
