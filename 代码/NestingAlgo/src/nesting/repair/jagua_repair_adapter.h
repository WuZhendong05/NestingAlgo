#pragma once

#include "../ports/i_repair_strategy.h"
#include "refill_coordinator.h"

namespace nesting {

/// Adapter that delegates placement planning to the external jagua_solver
/// Rust binary (jagua-rs CDE + Ruin & Recreate), with optional fallback to
/// DefaultRepairStrategyAdapter if the new solver fails or leaves unplaced parts.
class JaguaRepairStrategyAdapter final : public ports::IRepairStrategy {
public:
    explicit JaguaRepairStrategyAdapter(bool fallbackToLegacy = false, int timeBudgetMs = 20000)
        : fallbackToLegacy_(fallbackToLegacy), timeBudgetMs_(timeBudgetMs) {}

    PlacementPlan run(
        TaskContext &context,
        const std::vector<PartInstance> &instances,
        NfpCacheManager &cache) override;

private:
    bool fallbackToLegacy_ = false;
    int timeBudgetMs_ = 20000;
};

}  // namespace nesting
