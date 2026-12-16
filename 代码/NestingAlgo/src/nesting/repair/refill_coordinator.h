#pragma once

#include "domain/nesting_model.h"
#include "geometry/nfp_cache_manager.h"
#include "ports/i_repair_strategy.h"
#include "solver/sa_orchestrator.h"

namespace nesting {

// [L7 Repair & Replan | RepairStrategyPort implementation]
PlacementPlan refill_remaining_parts(
    TaskContext &context,
    const std::vector<PartInstance> &parts,
    NfpCacheManager &cache);

/// Default adapter (legacy): delegates to refill_remaining_parts().
class DefaultRepairStrategyAdapter final : public ports::IRepairStrategy {
public:
    PlacementPlan run(
        TaskContext &context,
        const std::vector<PartInstance> &instances,
        NfpCacheManager &cache) override
    {
        return refill_remaining_parts(context, instances, cache);
    }
};

/// SA-based adapter (NovaNest): uses Simulated Annealing + pixel pre-check.
/// Drop-in replacement for DefaultRepairStrategyAdapter.
class SaRepairStrategyAdapter final : public ports::IRepairStrategy {
public:
    explicit SaRepairStrategyAdapter(SaConfig cfg = {})
        : orchestrator_(std::move(cfg)) {}

    PlacementPlan run(
        TaskContext &context,
        const std::vector<PartInstance> &instances,
        NfpCacheManager &cache) override
    {
        return orchestrator_.run(context, instances, cache);
    }

private:
    SaOrchestrator orchestrator_;
};

}  // namespace nesting
