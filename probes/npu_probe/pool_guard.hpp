#pragma once
// Texture-pool admission guard (pure policy, optimization spec: texture-pool discipline).
//
// texmem today always places by growing a new block -- no budget, no hysteresis (050 audit).
// This policy decides, per texture admission, between placing into existing pool free space,
// growing the pool, bypassing to a dedicated allocation, or degrading the mip level for
// speculative loads. Demand loads are never mip-degraded (visible pop-in); speculative loads
// stop growing the pool at the soft limit and stay degraded until the pool falls below
// soft-hysteresis (the latch prevents load/drop thrash around the boundary).
// Owns no allocation; texmem integration comes after this harness proves the decisions.

#include <cstdint>

namespace pool_guard {

enum class Admit { Pool, GrowPool, Dedicated, DegradeMip };

class Guard {
  public:
    Guard(uint64_t budget_bytes, uint64_t hysteresis_bytes)
        : budget_(budget_bytes), hysteresis_(hysteresis_bytes) {}

    Admit decide(uint64_t pool_free_bytes, uint64_t pool_total_bytes, uint64_t request_bytes,
                 bool demand) {
        if (request_bytes == 0 || request_bytes <= pool_free_bytes) return Admit::Pool;
        const uint64_t soft = budget_ > hysteresis_ ? budget_ - hysteresis_ : 0;
        if (latched_ && pool_total_bytes < soft - (soft > hysteresis_ ? hysteresis_ : soft)) {
            latched_ = false;
        }
        if (!demand) {
            if (latched_ || pool_total_bytes >= soft) {
                latched_ = true;
                return Admit::DegradeMip;
            }
            return Admit::GrowPool;
        }
        // Demand: grow while under the soft limit, otherwise bypass to dedicated so the
        // pool stays bounded without ever degrading a visible texture.
        return pool_total_bytes >= soft ? Admit::Dedicated : Admit::GrowPool;
    }

    bool latched() const { return latched_; }

  private:
    uint64_t budget_;
    uint64_t hysteresis_;
    bool latched_ = false;
};

}  // namespace pool_guard
