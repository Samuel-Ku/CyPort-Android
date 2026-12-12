// Host harness for the texture-pool guard policy (050): simulated pool states only.
#include "pool_guard.hpp"

#include <cstdio>

namespace pg = pool_guard;

static int failures = 0;
static void check(bool cond, const char* what) {
    if (!cond) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

int main() {
    constexpr uint64_t MB = 1ull << 20;
    // Budget 1000 MiB, hysteresis 100 MiB -> soft limit 900 MiB, release below 800 MiB.
    pg::Guard g(1000 * MB, 100 * MB);

    check(g.decide(50 * MB, 800 * MB, 10 * MB, true) == pg::Admit::Pool, "A fits free (demand)");
    check(g.decide(50 * MB, 800 * MB, 10 * MB, false) == pg::Admit::Pool, "A fits free (speculative)");
    check(g.decide(0, 800 * MB, 0, false) == pg::Admit::Pool, "A zero request");

    check(g.decide(0, 800 * MB, 10 * MB, true) == pg::Admit::GrowPool, "B demand grows under soft");
    check(g.decide(0, 800 * MB, 10 * MB, false) == pg::Admit::GrowPool, "B speculative grows under soft");

    check(g.decide(0, 950 * MB, 10 * MB, true) == pg::Admit::Dedicated, "C demand bypasses at/over soft");
    check(g.decide(10 * MB, 950 * MB, 50 * MB, true) == pg::Admit::Dedicated, "C demand over free but under soft+free? still dedicated");

    check(g.decide(0, 950 * MB, 10 * MB, false) == pg::Admit::DegradeMip, "D speculative degrades at/over soft");
    check(g.latched(), "D latch set");

    // E: hysteresis latch -- pool shrinks to 850 (still above release 800): stays degraded.
    check(g.decide(0, 850 * MB, 10 * MB, false) == pg::Admit::DegradeMip, "E latch holds inside hysteresis band");
    // Pool shrinks below release (800): speculative growth resumes.
    check(g.decide(0, 750 * MB, 10 * MB, false) == pg::Admit::GrowPool, "E latch releases below soft-hysteresis");
    check(!g.latched(), "E latch cleared");

    // F: demand is never mip-degraded even while latched.
    pg::Guard g2(1000 * MB, 100 * MB);
    (void)g2.decide(0, 950 * MB, 10 * MB, false);  // latch it
    check(g2.decide(0, 950 * MB, 10 * MB, true) == pg::Admit::Dedicated, "F demand never DegradeMip");

    if (failures == 0) std::printf("VERDICT=PASS\n");
    return failures ? 1 : 0;
}
