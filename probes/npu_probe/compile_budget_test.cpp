// Host harness for the compile-budget scheduler policy (049): simulated clock,
// asserts external decisions only (which ids compile per frame, overruns, drain).
#include "compile_budget.hpp"

#include <cstdio>
#include <initializer_list>

namespace cb = compile_budget;

static int failures = 0;
static void check(bool cond, const char* what) {
    if (!cond) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

static bool ids_eq(const cb::Plan& p, std::initializer_list<uint64_t> want) {
    return p.compile_ids == std::vector<uint64_t>(want);
}

int main() {
    constexpr int64_t MS = 1000000;

    // A: burst of normal 3 ms compiles under a 4 ms frame budget drains one per frame.
    {
        cb::Scheduler s;
        for (uint64_t i = 1; i <= 5; ++i) s.enqueue({i, 3 * MS, 0, 0, 0});
        auto p1 = s.plan_frame(0, 4 * MS);
        check(ids_eq(p1, {1}) && !p1.overrun && p1.spent_ns == 3 * MS, "A frame1 drains one");
        auto p2 = s.plan_frame(16 * MS, 4 * MS);
        check(ids_eq(p2, {2}), "A frame2 drains next");
        check(s.pending() == 3, "A remaining queued");
    }

    // B: urgent oversized compile is forced alone, flagged overrun.
    {
        cb::Scheduler s;
        s.enqueue({1, 2 * MS, 0, 0, 0});
        s.enqueue({2, 9 * MS, 0, 1, 0});
        auto p = s.plan_frame(0, 4 * MS);
        check(ids_eq(p, {2}) && p.overrun, "B urgent forced alone");
        check(s.pending() == 1, "B normal still queued");
    }

    // C: deadline order beats enqueue order; both fit the budget.
    {
        cb::Scheduler s;
        s.enqueue({1, 2 * MS, 100 * MS, 0, 0});
        s.enqueue({2, 2 * MS, 1 * MS, 0, 0});
        auto p = s.plan_frame(0, 4 * MS);
        check(ids_eq(p, {2, 1}) && !p.overrun, "C deadline order");
    }

    // D: empty queue plans nothing.
    {
        cb::Scheduler s;
        auto p = s.plan_frame(0, 4 * MS);
        check(p.compile_ids.empty() && p.spent_ns == 0 && !p.overrun, "D empty");
    }

    // E: zero-cost requests never blocked by the budget.
    {
        cb::Scheduler s;
        s.enqueue({1, 0, 0, 0, 0});
        s.enqueue({2, 0, 0, 0, 0});
        s.enqueue({3, 100 * MS, 0, 0, 0});
        auto p = s.plan_frame(0, 4 * MS);
        check(ids_eq(p, {1, 2}), "E zero-cost always taken");
    }

    // F: overdue normal request is forced (starvation guard), flagged overrun.
    {
        cb::Scheduler s;
        s.enqueue({7, 9 * MS, 5 * MS, 0, 0});
        auto early = s.plan_frame(0, 4 * MS);
        check(early.compile_ids.empty() && s.pending() == 1, "F not forced before deadline");
        auto late = s.plan_frame(6 * MS, 4 * MS);
        check(ids_eq(late, {7}) && late.overrun, "F forced after deadline");
    }

    // G: priority beats deadline at equal budget pressure.
    {
        cb::Scheduler s;
        s.enqueue({1, 3 * MS, 1 * MS, 0, 0});   // deadline soon, normal
        s.enqueue({2, 3 * MS, 0, 1, 0});       // urgent, no deadline
        auto p = s.plan_frame(0, 4 * MS);
        check(ids_eq(p, {2}), "G priority first, budget spent");
    }

    if (failures == 0) std::printf("VERDICT=PASS\n");
    return failures ? 1 : 0;
}
