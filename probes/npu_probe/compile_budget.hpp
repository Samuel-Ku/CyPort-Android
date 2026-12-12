#pragma once
// Per-frame pipeline-compile budget scheduler (pure policy, spec step: pipeline budgeting).
//
// The translation layer compiles pipelines synchronously on the game thread at first use;
// compiles >150 ms are logged by name because they stall frames (049 audit). This policy
// decides, per frame, WHICH queued compiles run now under a millisecond budget, which wait,
// and which single oversized compile is forced (draw-blocking urgent or past deadline) so the
// queue can never starve. It owns no threads and no Vulkan calls -- the PSO path will feed it
// requests and execute the returned plan; that integration is deliberately separate (049).
//
// Deterministic and host-testable with a simulated clock (gov_test pattern).

#include <algorithm>
#include <cstdint>
#include <vector>

namespace compile_budget {

struct Request {
    uint64_t id = 0;
    int64_t est_ns = 0;      // estimated compile cost
    int64_t deadline_ns = 0; // simulated-clock deadline; 0 = never
    int priority = 0;        // >0 = urgent (a draw is blocked on it now)
    int64_t enqueued_ns = 0;
};

struct Plan {
    std::vector<uint64_t> compile_ids;
    int64_t spent_ns = 0;
    bool overrun = false;  // one forced compile exceeded the budget (starvation guard)
};

class Scheduler {
  public:
    void enqueue(Request r) { queue_.push_back(r); }

    size_t pending() const { return queue_.size(); }

    Plan plan_frame(int64_t now_ns, int64_t budget_ns) {
        Plan out;
        if (queue_.empty()) return out;
        std::vector<size_t> order(queue_.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            const Request& x = queue_[a];
            const Request& y = queue_[b];
            if (x.priority != y.priority) return x.priority > y.priority;
            const int64_t dx = x.deadline_ns ? x.deadline_ns : INT64_MAX;
            const int64_t dy = y.deadline_ns ? y.deadline_ns : INT64_MAX;
            if (dx != dy) return dx < dy;
            return x.enqueued_ns < y.enqueued_ns;
        });
        std::vector<char> take(queue_.size(), 0);
        for (size_t idx : order) {
            const Request& r = queue_[idx];
            const bool overdue = r.deadline_ns != 0 && now_ns >= r.deadline_ns;
            if (out.spent_ns == 0 && out.compile_ids.empty() && (r.priority > 0 || overdue) &&
                r.est_ns > budget_ns) {
                take[idx] = 1;
                out.compile_ids.push_back(r.id);
                out.spent_ns += r.est_ns;
                out.overrun = true;
                break;  // forced single compile consumes the frame's budget
            }
            if (out.spent_ns + r.est_ns <= budget_ns) {
                take[idx] = 1;
                out.compile_ids.push_back(r.id);
                out.spent_ns += r.est_ns;
            }
            // else: defer to a later frame (draws fall back / wait within budget upstream)
        }
        Scheduler keep;
        for (size_t i = 0; i < queue_.size(); ++i) {
            if (!take[i]) keep.queue_.push_back(queue_[i]);
        }
        queue_.swap(keep.queue_);
        return out;
    }

  private:
    std::vector<Request> queue_;
};

}  // namespace compile_budget
