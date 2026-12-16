#include "refill_coordinator.h"

#include "solver/placement_engine.h"
#include "solver/strategy_timing.h"
#include "../../common/logging.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cmath>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nesting {

namespace {

struct ReleasedRegion {
    double width = 0.0;
    double height = 0.0;
};

struct PlanScore {
    std::size_t unplacedCount = 0;
    std::size_t placedCount = 0;
    std::size_t successfulOrderCount = 0;
    std::size_t sheetCount = 0;
    double grossArea = 0.0;
    double sheetArea = 0.0;
};

constexpr double kScoreEpsilon = 1e-9;
constexpr double kCompleteVariantTimeoutShare = 0.10;
constexpr std::uint64_t kDefaultCompleteVariantBudgetMs = 30000;
constexpr std::uint64_t kMinCompleteVariantBudgetMs = 10000;
constexpr std::uint64_t kMaxCompleteVariantBudgetMs = 60000;
constexpr std::size_t kMaxSaGuidedOrderVariants = 3;

std::uint64_t elapsed_ms_since(const std::chrono::steady_clock::time_point &startedAt) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startedAt).count());
}

std::uint64_t complete_variant_budget_ms(const TaskContext &context) {
    if (context.timeoutSeconds <= 0) {
        return kDefaultCompleteVariantBudgetMs;
    }
    const auto scaled = static_cast<std::uint64_t>(std::llround(
        static_cast<double>(context.timeoutSeconds) * 1000.0 * kCompleteVariantTimeoutShare));
    return std::clamp(scaled, kMinCompleteVariantBudgetMs, kMaxCompleteVariantBudgetMs);
}

std::size_t pending_order_count(const TaskContext &context) {
    std::size_t count = 0;
    for (const auto &order : context.orderContexts) {
        if (order.status == OrderStatus::Pending && order.quantity > 0) {
            ++count;
        }
    }
    return count;
}

bool is_complete_success_plan(const TaskContext &context, const PlanScore &score) {
    return score.unplacedCount == 0 && score.successfulOrderCount >= pending_order_count(context);
}

std::unordered_map<std::string, int> count_by_order(const std::vector<SheetRuntime> &sheets) {
    std::unordered_map<std::string, int> counts;
    for (const auto &sheet : sheets) {
        for (const auto &placement : sheet.placements) {
            ++counts[placement.morder_no];
        }
    }
    return counts;
}

PlanScore score_plan(const TaskContext &context, const PlacementPlan &plan) {
    PlanScore score;
    score.unplacedCount = plan.unplacedInstances.size();
    score.sheetCount = plan.sheets.size();
    const auto placedByOrder = count_by_order(plan.sheets);
    for (const auto &order : context.orderContexts) {
        if (order.status != OrderStatus::Pending) {
            continue;
        }
        const auto placedIt = placedByOrder.find(order.morder_no);
        if (placedIt != placedByOrder.end() && placedIt->second == order.quantity) {
            ++score.successfulOrderCount;
        }
    }
    for (const auto &sheet : plan.sheets) {
        score.placedCount += sheet.placements.size();
        score.grossArea += sheet.grossAreaUsed;
        score.sheetArea += std::max(0.0, sheet.spec.width * sheet.spec.height);
    }
    return score;
}

double gross_utilization(const PlanScore &score) {
    return score.sheetArea > 0.0 ? score.grossArea / score.sheetArea : 0.0;
}

// Area of the non-hole part whose AABB origin is closest to the sheet bottom-left
// (min y, then min x). Used so equal-quality plans keep the largest piece at BL.
double bottom_left_placement_area(const PlacementPlan &plan) {
    const PlacementRuntime *best = nullptr;
    for (const auto &sheet : plan.sheets) {
        for (const auto &placement : sheet.placements) {
            if (placement.placedInsideHole) {
                continue;
            }
            if (best == nullptr ||
                placement.y < best->y - kScoreEpsilon ||
                (std::abs(placement.y - best->y) <= kScoreEpsilon && placement.x < best->x - kScoreEpsilon)) {
                best = &placement;
            }
        }
    }
    return best == nullptr ? 0.0 : best->area;
}

bool better_plan(const TaskContext &context, const PlacementPlan &lhs, const PlacementPlan &rhs) {
    const auto lhsScore = score_plan(context, lhs);
    const auto rhsScore = score_plan(context, rhs);
    if (lhsScore.unplacedCount != rhsScore.unplacedCount) {
        return lhsScore.unplacedCount < rhsScore.unplacedCount;
    }
    if (lhsScore.successfulOrderCount != rhsScore.successfulOrderCount) {
        return lhsScore.successfulOrderCount > rhsScore.successfulOrderCount;
    }
    if (lhsScore.placedCount != rhsScore.placedCount) {
        return lhsScore.placedCount > rhsScore.placedCount;
    }
    const auto lhsUtilization = gross_utilization(lhsScore);
    const auto rhsUtilization = gross_utilization(rhsScore);
    if (std::abs(lhsUtilization - rhsUtilization) > kScoreEpsilon) {
        return lhsUtilization > rhsUtilization;
    }
    if (std::abs(lhsScore.sheetArea - rhsScore.sheetArea) > kScoreEpsilon) {
        return lhsScore.sheetArea < rhsScore.sheetArea;
    }
    if (lhsScore.sheetCount != rhsScore.sheetCount) {
        return lhsScore.sheetCount < rhsScore.sheetCount;
    }
    // First-pass layouts should keep the largest piece at bottom-left when quality ties.
    const auto lhsBlArea = bottom_left_placement_area(lhs);
    const auto rhsBlArea = bottom_left_placement_area(rhs);
    if (std::abs(lhsBlArea - rhsBlArea) > kScoreEpsilon) {
        return lhsBlArea > rhsBlArea;
    }
    return false;
}

std::vector<PartInstance> sorted_variant(std::vector<PartInstance> instances, int strategy) {
    std::stable_sort(instances.begin(), instances.end(), [&](const PartInstance &lhs, const PartInstance &rhs) {
        switch (strategy) {
        case 1:
            if (lhs.outerArea != rhs.outerArea) {
                return lhs.outerArea > rhs.outerArea;
            }
            break;
        case 2:
            if (lhs.outerArea != rhs.outerArea) {
                return lhs.outerArea < rhs.outerArea;
            }
            break;
        case 3:
            if (lhs.bboxWidth != rhs.bboxWidth) {
                return lhs.bboxWidth > rhs.bboxWidth;
            }
            break;
        case 4:
            if (lhs.bboxHeight != rhs.bboxHeight) {
                return lhs.bboxHeight > rhs.bboxHeight;
            }
            break;
        case 5: {
            const auto lhsLongest = std::max(lhs.bboxWidth, lhs.bboxHeight);
            const auto rhsLongest = std::max(rhs.bboxWidth, rhs.bboxHeight);
            if (lhsLongest != rhsLongest) {
                return lhsLongest > rhsLongest;
            }
            break;
        }
        default:
            break;
        }
        if (lhs.morder_no != rhs.morder_no) {
            return lhs.morder_no < rhs.morder_no;
        }
        return lhs.instanceSeq < rhs.instanceSeq;
    });
    return instances;
}

bool same_instance_sequence(const std::vector<PartInstance> &lhs, const std::vector<PartInstance> &rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        if (lhs[index].instanceId != rhs[index].instanceId) {
            return false;
        }
    }
    return true;
}

bool starts_with_largest_area(const std::vector<PartInstance> &instances) {
    if (instances.empty()) {
        return true;
    }
    double maxArea = instances.front().outerArea;
    for (const auto &instance : instances) {
        maxArea = std::max(maxArea, instance.outerArea);
    }
    return instances.front().outerArea + kScoreEpsilon >= maxArea;
}

std::vector<std::vector<PartInstance>> build_instance_order_variants(
    const TaskContext &context,
    const std::vector<PartInstance> &instances,
    bool preferLargestFirst) {
    std::vector<std::vector<PartInstance>> variants;
    // Anchor the search on largest-first when required so BL is seeded by the biggest part.
    variants.push_back(preferLargestFirst ? sorted_variant(instances, 1) : instances);
    for (auto &variant : build_sa_order_variants(context, instances)) {
        // First-round nesting must start with a largest-area part so BL is not occupied by a tiny remnant.
        if (preferLargestFirst && !starts_with_largest_area(variant)) {
            continue;
        }
        const auto duplicate = std::any_of(variants.begin(), variants.end(), [&](const auto &existing) {
            return same_instance_sequence(existing, variant);
        });
        if (!duplicate) {
            variants.push_back(std::move(variant));
        }
    }
    const auto maxVariantCount = variants.size() > 1 ? kMaxSaGuidedOrderVariants : std::numeric_limits<std::size_t>::max();
    for (int strategy = 1; strategy <= 5 && variants.size() < maxVariantCount; ++strategy) {
        // Strategy 2 is ascending area (small-first). That is for refill fragment packing only;
        // using it on the first pass parks the smallest part at bottom-left.
        if (preferLargestFirst && strategy == 2) {
            continue;
        }
        auto variant = sorted_variant(instances, strategy);
        if (preferLargestFirst && !starts_with_largest_area(variant)) {
            continue;
        }
        const auto duplicate = std::any_of(variants.begin(), variants.end(), [&](const auto &existing) {
            return same_instance_sequence(existing, variant);
        });
        if (!duplicate) {
            variants.push_back(std::move(variant));
        }
    }
    return variants;
}

PlacementPlan place_best_variant(
    TaskContext &context,
    const std::vector<PartInstance> &instances,
    NfpCacheManager &cache,
    const std::vector<SheetRuntime> &lockedSheets,
    std::size_t iteration) {
    // Fresh first round (no locked sheets): keep largest-first so the BL seed is the biggest part.
    // Later refill rounds may intentionally start with small parts to fill fragments.
    const bool preferLargestFirst = iteration == 0 && lockedSheets.empty();
    const auto variants = build_instance_order_variants(context, instances, preferLargestFirst);
    const auto variantSearchStartedAt = std::chrono::steady_clock::now();
    const auto completeVariantBudgetMs = complete_variant_budget_ms(context);
    PlacementPlan bestPlan;
    bool haveBest = false;
    std::size_t bestVariantIndex = 0;
    std::size_t evaluatedVariantCount = 0;
    std::vector<std::uint64_t> variantDurationsMs;
    variantDurationsMs.reserve(variants.size());

    for (std::size_t variantIndex = 0; variantIndex < variants.size(); ++variantIndex) {
        const auto variantStartedAt = std::chrono::steady_clock::now();
        auto candidatePlan = place_parts(context, variants[variantIndex], cache, lockedSheets);
        variantDurationsMs.push_back(elapsed_ms_since(variantStartedAt));
        ++evaluatedVariantCount;
        if (!haveBest || better_plan(context, candidatePlan, bestPlan)) {
            bestPlan = std::move(candidatePlan);
            bestVariantIndex = variantIndex;
            haveBest = true;
        }

        const auto elapsedMs = elapsed_ms_since(variantSearchStartedAt);
        const auto bestScore = score_plan(context, bestPlan);
        double minSpecArea = std::numeric_limits<double>::infinity();
        for (const auto &spec : context.sheetSpecs) {
            const double area = std::max(0.0, spec.width * spec.height);
            if (area > 0.0 && area < minSpecArea) {
                minSpecArea = area;
            }
        }
        const bool reachedSingleMinSheetLowerBound =
            is_complete_success_plan(context, bestScore) &&
            bestScore.sheetCount == 1 &&
            std::isfinite(minSpecArea) &&
            bestScore.sheetArea <= minSpecArea + kScoreEpsilon;
        if (variantIndex + 1 < variants.size() &&
            (reachedSingleMinSheetLowerBound ||
             (is_complete_success_plan(context, bestScore) &&
              elapsedMs >= completeVariantBudgetMs))) {
            common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                {"msg", common::json_string("refill_variant_search_cutoff")},
                {"taskId", common::json_string(context.taskId)},
                {"round", common::json_value(iteration + 1)},
                {"reason", common::json_string(reachedSingleMinSheetLowerBound ? "single_min_sheet_lower_bound" : "complete_plan_time_budget")},
                {"evaluatedVariantCount", common::json_value(evaluatedVariantCount)},
                {"variantCount", common::json_value(variants.size())},
                {"selectedVariant", common::json_value(bestVariantIndex)},
                {"elapsedMs", common::json_value(elapsedMs)},
                {"budgetMs", common::json_value(completeVariantBudgetMs)},
                {"grossUtilization", common::json_value(gross_utilization(bestScore))},
                {"sheetCount", common::json_value(bestScore.sheetCount)},
                {"placedCount", common::json_value(bestScore.placedCount)},
                {"successfulOrderCount", common::json_value(bestScore.successfulOrderCount)},
                {"unplacedCount", common::json_value(bestScore.unplacedCount)});
            break;
        }
    }

    const auto score = score_plan(context, bestPlan);
    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("refill_variant_selection_completed")},
        {"taskId", common::json_string(context.taskId)},
        {"round", common::json_value(iteration + 1)},
        {"variantCount", common::json_value(variants.size())},
        {"evaluatedVariantCount", common::json_value(evaluatedVariantCount)},
        {"selectedVariant", common::json_value(bestVariantIndex)},
        {"grossUtilization", common::json_value(gross_utilization(score))},
        {"sheetCount", common::json_value(score.sheetCount)},
        {"placedCount", common::json_value(score.placedCount)},
        {"successfulOrderCount", common::json_value(score.successfulOrderCount)},
        {"unplacedCount", common::json_value(score.unplacedCount)});
    log_refill_variant_timing(
        context.taskId,
        iteration + 1,
        variants.size(),
        evaluatedVariantCount,
        bestVariantIndex,
        elapsed_ms_since(variantSearchStartedAt),
        variantDurationsMs);
    return bestPlan;
}

std::vector<SheetRuntime> keep_only_orders(const std::vector<SheetRuntime> &sheets, const std::unordered_set<std::string> &allowedOrders) {
    std::vector<SheetRuntime> filtered = sheets;
    for (auto &sheet : filtered) {
        std::unordered_set<std::string> removedPlacementIds;
        std::vector<PlacementRuntime> kept;
        kept.reserve(sheet.placements.size());
        for (const auto &placement : sheet.placements) {
            const bool allowedOrder = allowedOrders.find(placement.morder_no) != allowedOrders.end();
            const bool allowedParent = placement.parentPlacementId.empty() || removedPlacementIds.find(placement.parentPlacementId) == removedPlacementIds.end();
            if (allowedOrder && allowedParent) {
                kept.push_back(placement);
            } else {
                removedPlacementIds.insert(placement.placementId);
            }
        }
        sheet.placements = std::move(kept);
        sheet.grossAreaUsed = 0.0;
        sheet.netAreaUsed = 0.0;
        sheet.totalFrontToolList.clear();
        sheet.totalBackToolList.clear();
        for (const auto &placement : sheet.placements) {
            sheet.grossAreaUsed += placement.area;
            sheet.netAreaUsed += placement.netArea;
            sheet.totalFrontToolList.insert(sheet.totalFrontToolList.end(), placement.frontToolList.begin(), placement.frontToolList.end());
            sheet.totalBackToolList.insert(sheet.totalBackToolList.end(), placement.backToolList.begin(), placement.backToolList.end());
        }
        std::sort(sheet.totalFrontToolList.begin(), sheet.totalFrontToolList.end());
        sheet.totalFrontToolList.erase(std::unique(sheet.totalFrontToolList.begin(), sheet.totalFrontToolList.end()), sheet.totalFrontToolList.end());
        std::sort(sheet.totalBackToolList.begin(), sheet.totalBackToolList.end());
        sheet.totalBackToolList.erase(std::unique(sheet.totalBackToolList.begin(), sheet.totalBackToolList.end()), sheet.totalBackToolList.end());
    }
    return filtered;
}

bool can_fit_any_released_region(const PartInstance &instance, const std::vector<ReleasedRegion> &releasedRegions) {
    for (const auto &region : releasedRegions) {
        const bool directFit = instance.bboxWidth <= region.width && instance.bboxHeight <= region.height;
        const bool rotatedFit = instance.bboxHeight <= region.width && instance.bboxWidth <= region.height;
        if (directFit || rotatedFit) {
            return true;
        }
    }
    return false;
}

void sort_refill_candidates(std::vector<PartInstance> &instances, const std::vector<ReleasedRegion> &releasedRegions) {
    std::stable_sort(instances.begin(), instances.end(), [&](const PartInstance &lhs, const PartInstance &rhs) {
        const bool lhsFits = can_fit_any_released_region(lhs, releasedRegions);
        const bool rhsFits = can_fit_any_released_region(rhs, releasedRegions);
        if (lhsFits != rhsFits) {
            return lhsFits > rhsFits;
        }
        if (lhs.outerArea != rhs.outerArea) {
            return lhs.outerArea < rhs.outerArea;
        }
        if (lhs.morder_no != rhs.morder_no) {
            return lhs.morder_no < rhs.morder_no;
        }
        return lhs.instanceSeq < rhs.instanceSeq;
    });
}

}  // namespace

PlacementPlan refill_remaining_parts(TaskContext &context, const std::vector<PartInstance> &parts, NfpCacheManager &cache) {
    std::vector<PartInstance> current = parts;
    std::vector<SheetRuntime> lockedSheets;
    std::unordered_set<std::string> lockedOrders;
    std::unordered_map<std::string, std::vector<PartInstance>> instancesByOrder;
    for (const auto &instance : parts) {
        instancesByOrder[instance.morder_no].push_back(instance);
    }

    const auto taskStartedAt = std::chrono::steady_clock::now();

    for (std::size_t iteration = 0; iteration < context.maxRefillIterations && !current.empty(); ++iteration) {
        // §9.2 timeout budget: stop refill when fewer than 20 % of total time remains.
        if (context.timeoutSeconds > 0) {
            const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - taskStartedAt).count();
            if (context.timeoutSeconds - elapsed < context.timeoutSeconds * 0.20) {
                break;
            }
        }

        auto roundPlan = place_best_variant(context, current, cache, lockedSheets, iteration);
        const auto placedCounts = count_by_order(roundPlan.sheets);
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("refill_round_completed")},
            {"taskId", common::json_string(context.taskId)},
            {"round", common::json_value(iteration + 1)},
            {"sheetCount", common::json_value(roundPlan.sheets.size())});

        std::vector<std::string> roundSuccessOrders;
        for (const auto &entry : instancesByOrder) {
            if (lockedOrders.find(entry.first) != lockedOrders.end()) {
                continue;
            }
            const auto *order = find_order(context, entry.first);
            if (order != nullptr && order->status == OrderStatus::Pending && placedCounts.find(entry.first) != placedCounts.end() &&
                placedCounts.at(entry.first) == order->quantity) {
                roundSuccessOrders.push_back(entry.first);
            }
        }

        if (roundSuccessOrders.empty()) {
            for (const auto &entry : instancesByOrder) {
                if (lockedOrders.find(entry.first) != lockedOrders.end()) {
                    continue;
                }
                context.failureDetails.emplace(entry.first, FailureDetail{
                    "PLACEMENT_INCOMPLETE",
                    "Unable to place all instances while satisfying hard constraints.",
                });
                if (auto *order = find_order(context, entry.first); order != nullptr) {
                    order->status = OrderStatus::Failed;
                    order->failureDetail = context.failureDetails[entry.first];
                }
            }
            common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
                {"msg", common::json_string("refill_no_progress")},
                {"taskId", common::json_string(context.taskId)},
                {"remainingInstances", common::json_value(roundPlan.unplacedInstances.size())},
                {"placedInstances", common::json_value(count_by_order(roundPlan.sheets).empty() ? 0U : [&roundPlan]() {
                    std::size_t placed = 0;
                    for (const auto &sheet : roundPlan.sheets) {
                        placed += sheet.placements.size();
                    }
                    return placed;
                }())});
            return roundPlan;
        }

        for (const auto &morderNo : roundSuccessOrders) {
            lockedOrders.insert(morderNo);
        }

        std::unordered_set<std::string> releasedOrders;
        for (const auto &entry : instancesByOrder) {
            if (lockedOrders.find(entry.first) == lockedOrders.end()) {
                releasedOrders.insert(entry.first);
            }
        }

        std::vector<ReleasedRegion> releasedRegions;
        for (const auto &sheet : roundPlan.sheets) {
            for (const auto &placement : sheet.placements) {
                if (releasedOrders.find(placement.morder_no) != releasedOrders.end()) {
                    releasedRegions.push_back({placement.rotatedWidth, placement.rotatedHeight});
                }
            }
        }

        lockedSheets = keep_only_orders(roundPlan.sheets, lockedOrders);
        current.clear();
        for (const auto &entry : instancesByOrder) {
            if (lockedOrders.find(entry.first) == lockedOrders.end()) {
                current.insert(current.end(), entry.second.begin(), entry.second.end());
            }
        }
        sort_refill_candidates(current, releasedRegions);
    }

    if (!current.empty()) {
        for (const auto &instance : current) {
            context.failureDetails.emplace(instance.morder_no, FailureDetail{
                "PLACEMENT_INCOMPLETE",
                "Unable to place all instances while satisfying hard constraints.",
            });
            if (auto *order = find_order(context, instance.morder_no); order != nullptr) {
                order->status = OrderStatus::Failed;
                order->failureDetail = context.failureDetails[instance.morder_no];
            }
        }
        common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
            {"msg", common::json_string("refill_incomplete")},
            {"taskId", common::json_string(context.taskId)},
            {"remainingInstances", common::json_value(current.size())});
    }

    return {lockedSheets, current};
}

}  // namespace nesting
