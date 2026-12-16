#pragma once

#include "../../common/logging.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace nesting {

struct StrategyTimingBucket {
    std::uint64_t durationMs = 0;
    std::size_t calls = 0;
};

struct StrategyTimingStats {
    StrategyTimingBucket pairTile;
    StrategyTimingBucket svgnest;
    StrategyTimingBucket mixedPairSeed;
    StrategyTimingBucket existingNfp;
    StrategyTimingBucket denseRetry;
    StrategyTimingBucket newSheet;
    StrategyTimingBucket denseAfterTighten;
    StrategyTimingBucket absorbReplan;
    StrategyTimingBucket holeNesting;
    StrategyTimingBucket mainLoop;
    StrategyTimingBucket postPass;
    StrategyTimingBucket backfill;
    StrategyTimingBucket snapMargins;
    StrategyTimingBucket tailReplan;
    StrategyTimingBucket reseatTighten;
    StrategyTimingBucket continueFill;
    StrategyTimingBucket consolidate;
    StrategyTimingBucket mergeSparse;
    StrategyTimingBucket optimizeTail;
    StrategyTimingBucket sheetCombo;

    bool pairTileAccepted = false;
    bool svgnestAccepted = false;
    bool sheetComboSkipped = false;
    bool sheetComboAccepted = false;
    std::uint64_t totalMs = 0;
};

inline void strategy_timing_add(StrategyTimingBucket &bucket, std::uint64_t durationMs) {
    bucket.durationMs += durationMs;
    ++bucket.calls;
}

struct ScopedStrategyTimer {
    explicit ScopedStrategyTimer(StrategyTimingBucket *bucket)
        : bucket_(bucket), startedAt_(std::chrono::steady_clock::now()) {}

    ~ScopedStrategyTimer() {
        if (bucket_ == nullptr) {
            return;
        }
        const auto ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - startedAt_).count());
        strategy_timing_add(*bucket_, ms);
    }

    ScopedStrategyTimer(const ScopedStrategyTimer &) = delete;
    ScopedStrategyTimer &operator=(const ScopedStrategyTimer &) = delete;

    StrategyTimingBucket *bucket_ = nullptr;
    std::chrono::steady_clock::time_point startedAt_;
};

inline void log_strategy_timing_summary(
    const std::string &taskId,
    const StrategyTimingStats &stats,
    std::size_t sheetCount,
    std::size_t unplacedCount,
    std::size_t placedCount) {
    common::log_json(common::logger_or_default("nesting_timing"), spdlog::level::info,
        {"msg", common::json_string("strategy_timing_summary")},
        {"taskId", common::json_string(taskId)},
        {"totalMs", common::json_value(stats.totalMs)},
        {"placed", common::json_value(placedCount)},
        {"unplaced", common::json_value(unplacedCount)},
        {"sheetCount", common::json_value(sheetCount)},
        {"pair_tileMs", common::json_value(stats.pairTile.durationMs)},
        {"pair_tileCalls", common::json_value(stats.pairTile.calls)},
        {"pair_tileAccepted", common::json_value(stats.pairTileAccepted)},
        {"svgnestMs", common::json_value(stats.svgnest.durationMs)},
        {"svgnestCalls", common::json_value(stats.svgnest.calls)},
        {"svgnestAccepted", common::json_value(stats.svgnestAccepted)},
        {"mixed_pair_seedMs", common::json_value(stats.mixedPairSeed.durationMs)},
        {"mixed_pair_seedCalls", common::json_value(stats.mixedPairSeed.calls)},
        {"main_loopMs", common::json_value(stats.mainLoop.durationMs)},
        {"existing_nfpMs", common::json_value(stats.existingNfp.durationMs)},
        {"existing_nfpCalls", common::json_value(stats.existingNfp.calls)},
        {"dense_retryMs", common::json_value(stats.denseRetry.durationMs)},
        {"dense_retryCalls", common::json_value(stats.denseRetry.calls)},
        {"new_sheetMs", common::json_value(stats.newSheet.durationMs)},
        {"new_sheetCalls", common::json_value(stats.newSheet.calls)},
        {"dense_after_tightenMs", common::json_value(stats.denseAfterTighten.durationMs)},
        {"dense_after_tightenCalls", common::json_value(stats.denseAfterTighten.calls)},
        {"absorb_replanMs", common::json_value(stats.absorbReplan.durationMs)},
        {"absorb_replanCalls", common::json_value(stats.absorbReplan.calls)},
        {"hole_nestingMs", common::json_value(stats.holeNesting.durationMs)},
        {"hole_nestingCalls", common::json_value(stats.holeNesting.calls)},
        {"post_passMs", common::json_value(stats.postPass.durationMs)},
        {"backfillMs", common::json_value(stats.backfill.durationMs)},
        {"snap_marginsMs", common::json_value(stats.snapMargins.durationMs)},
        {"tail_replanMs", common::json_value(stats.tailReplan.durationMs)},
        {"tail_replanCalls", common::json_value(stats.tailReplan.calls)},
        {"reseat_tightenMs", common::json_value(stats.reseatTighten.durationMs)},
        {"continue_fillMs", common::json_value(stats.continueFill.durationMs)},
        {"consolidateMs", common::json_value(stats.consolidate.durationMs)},
        {"merge_sparseMs", common::json_value(stats.mergeSparse.durationMs)},
        {"optimize_tailMs", common::json_value(stats.optimizeTail.durationMs)},
        {"sheet_comboMs", common::json_value(stats.sheetCombo.durationMs)},
        {"sheet_comboCalls", common::json_value(stats.sheetCombo.calls)},
        {"sheet_comboSkipped", common::json_value(stats.sheetComboSkipped)},
        {"sheet_comboAccepted", common::json_value(stats.sheetComboAccepted)});
}

inline void log_refill_variant_timing(
    const std::string &taskId,
    std::size_t round,
    std::size_t variantCount,
    std::size_t evaluatedVariantCount,
    std::size_t selectedVariant,
    std::uint64_t roundDurationMs,
    const std::vector<std::uint64_t> &variantDurationsMs) {
    nlohmann::ordered_json variantsJson = nlohmann::ordered_json::array();
    for (std::size_t i = 0; i < variantDurationsMs.size(); ++i) {
        variantsJson.push_back({
            {"variantIndex", i},
            {"durationMs", variantDurationsMs[i]},
        });
    }
    common::log_json(common::logger_or_default("nesting_timing"), spdlog::level::info,
        {"msg", common::json_string("refill_variant_timing")},
        {"taskId", common::json_string(taskId)},
        {"round", common::json_value(round)},
        {"variantCount", common::json_value(variantCount)},
        {"evaluatedVariantCount", common::json_value(evaluatedVariantCount)},
        {"selectedVariant", common::json_value(selectedVariant)},
        {"roundDurationMs", common::json_value(roundDurationMs)},
        {"variants", variantsJson.dump()});
}

}  // namespace nesting
