#pragma once

#include "ports/i_repair_strategy.h"
#include "geometry/nfp_cache_manager.h"

#include <cstddef>
#include <random>
#include <vector>

namespace nesting {

// ═════════════════════════════════════════════════════════════════════
//  Simulated Annealing configuration.
// ═════════════════════════════════════════════════════════════════════
struct SaConfig {
    double   initialTemperature   = 100.0;   // 起始温度
    double   coolingRate          = 0.92;    // 冷却速率
    double   minTemperature       = 0.1;     // 终止温度
    std::size_t iterationsPerTemp = 5;       // 每温度迭代次数
    std::size_t maxRestarts       = 2;       // 多起点次数
    std::size_t proxyIterations   = 160;     // proxy SA neighbour evaluations per restart
    std::size_t minProxyPartCount = 32;      // smaller batches are faster with deterministic variants
    std::size_t maxSaVariants     = 2;       // exact placer will evaluate at most this many SA orders
    std::size_t maxExactEvaluations = 3;     // SaOrchestrator direct mode full place_parts() cap
    double   occupancyCellSize    = 2.0;  // mm per grid cell
    bool     enableCompaction     = true;
    unsigned randomSeed           = 42;
};

// ═════════════════════════════════════════════════════════════════════
//  SA orchestrator — replaces the greedy BLF + refill loop with
//  stochastic global optimisation via Simulated Annealing.
//
//  Implements IRepairStrategy so it drops into the existing
//  nesting_worker_main.cpp pipeline without any interface change.
// ═════════════════════════════════════════════════════════════════════
class SaOrchestrator final : public ports::IRepairStrategy {
public:
    explicit SaOrchestrator(SaConfig cfg = {});
    ~SaOrchestrator() override = default;

    PlacementPlan run(TaskContext        &context,
                      const std::vector<PartInstance> &instances,
                      NfpCacheManager    &cache) override;

private:
    SaConfig cfg_;
    mutable std::mt19937 rng_;

    // ── SA state representation ──────────────────────────────────
    struct State {
        std::vector<std::size_t> order;      // permutation of [0..N-1]
        // Rotation angles are handled internally by place_parts()
        // via enumerate_rotations / adaptiveSparseRotation.
    };

    State random_initial_state(std::size_t partCount);
    State neighbour(const State &current);
    double energy_of_plan(const PlacementPlan &plan,
                          const TaskContext &context) const;

    // Produce a PartInstance list ordered and rotated per state.
    std::vector<PartInstance> reorder_instances(
        const std::vector<PartInstance> &source,
        const State &state) const;
};

// Build low-cost SA order variants for the existing refill coordinator.
// The proxy uses rectangle shelf packing, so it is fast enough to run before
// the exact geometry placer and returns only a small set of promising orders.
std::vector<std::vector<PartInstance>> build_sa_order_variants(
    const TaskContext &context,
    const std::vector<PartInstance> &instances,
    SaConfig cfg = {});

}  // namespace nesting
