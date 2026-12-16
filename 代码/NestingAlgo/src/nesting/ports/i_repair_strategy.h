#pragma once

// RepairStrategyPort — L7 Repair & Replan boundary
//
// Stable contract: given an initial expanded instance list, execute the full
// BLF placement + failure rollback + refill iteration loop and return the
// terminal PlacementPlan.
//
// Guarantees:
//   - Every order in the returned plan either has placed_count == quantity
//     (full success) or appears in no sheet at all (full rollback).
//   - No partial order residuals are left in sheets[].
//
// The port accepts NfpCacheManager by reference because L4 geometry state
// is deliberately shared across the L5/L6/L7 execution chain for the task
// lifetime (§6 task-level cache).  The orchestrator owns the cache lifetime.
//
// Implementations MUST NOT construct BusinessResult or write failedMorders.
// Implementations MUST NOT modify TaskContext.contourRecords.

#include "../domain/nesting_model.h"
#include "../geometry/nfp_cache_manager.h"

#include <vector>

namespace nesting::ports {

class IRepairStrategy {
public:
    virtual ~IRepairStrategy() = default;

    /// Execute multi-round placement + repair and return the terminal plan.
    virtual PlacementPlan run(
        TaskContext &context,
        const std::vector<PartInstance> &instances,
        NfpCacheManager &cache) = 0;
};

}  // namespace nesting::ports
