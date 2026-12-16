#include "tail_sheet_trimmer.h"

#include "../../common/logging.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

namespace nesting {

namespace {

// Floating-point tolerance for gap comparisons and ceil denoising.
// 1e-6 mm is far below any manufacturing precision and only guards against
// values like 350.0000001 being spuriously ceil-ed to 351.
constexpr double kTrimmingEpsilon = 1e-6;

enum class TrimDecision {
    Applied,
    Disabled,
    EmptyPlan,
    EmptyTailSheet,
    GapBelowThreshold,
    MinExceedsOriginal,
    NoShrinkAfterClamp,
};

const char *trim_decision_reason(TrimDecision decision) {
    switch (decision) {
        case TrimDecision::Applied:
            return "applied";
        case TrimDecision::Disabled:
            return "trimming_disabled";
        case TrimDecision::EmptyPlan:
            return "empty_plan";
        case TrimDecision::EmptyTailSheet:
            return "empty_tail_sheet";
        case TrimDecision::GapBelowThreshold:
            return "gap_below_threshold";
        case TrimDecision::MinExceedsOriginal:
            return "min_exceeds_original";
        case TrimDecision::NoShrinkAfterClamp:
            return "no_shrink_after_clamp";
    }
    return "unknown";
}

// Finds the index of the tail sheet: the LAST sheet carrying at least one
// placement. Sheets after it (if any) are empty and never worth trimming.
std::size_t find_tail_sheet_index(const PlacementPlan &plan) {
    for (std::size_t index = plan.sheets.size(); index-- > 0;) {
        if (!plan.sheets[index].placements.empty()) {
            return index;
        }
    }
    return static_cast<std::size_t>(-1);
}

// Ceil with denoise: a value already integral up to epsilon must not round up.
double ceil_mm(double value) {
    return std::ceil(value - kTrimmingEpsilon);
}

}  // namespace

bool apply_tail_sheet_trimming(const TaskContext &context, PlacementPlan &plan) {
    const auto decide = [&](TrimDecision decision) {
        // trimming=0 / empty plan are the everyday no-op path — stay silent to
        // avoid log noise. Only an explicitly enabled trimming logs its skips.
        if (decision == TrimDecision::Disabled || decision == TrimDecision::EmptyPlan) {
            return false;
        }
        if (decision == TrimDecision::Applied) {
            return true;
        }
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("tail_sheet_trimming_skipped")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string(trim_decision_reason(decision))},
            {"trimmingGap", common::json_value(context.trimmingGap)},
            {"trimmingMinWidth", common::json_value(context.trimmingMinWidth)},
            {"trimmingMinLength", common::json_value(context.trimmingMinLength)});
        return false;
    };

    if (context.trimming != 1) {
        return decide(TrimDecision::Disabled);
    }
    if (plan.sheets.empty()) {
        return decide(TrimDecision::EmptyPlan);
    }

    const auto tailIndex = find_tail_sheet_index(plan);
    if (tailIndex == static_cast<std::size_t>(-1)) {
        return decide(TrimDecision::EmptyTailSheet);
    }

    SheetRuntime &tailSheet = plan.sheets[tailIndex];

    // Part-cluster bounding box over placement AABBs. Hole-nested placements are
    // covered as well: their AABBs live inside the host's AABB, so including
    // them can only keep the envelope the same or larger — conservative & safe.
    double xmax = std::numeric_limits<double>::lowest();
    double ymax = std::numeric_limits<double>::lowest();
    for (const auto &placement : tailSheet.placements) {
        xmax = std::max(xmax, placement.x + placement.rotatedWidth);
        ymax = std::max(ymax, placement.y + placement.rotatedHeight);
    }

    const SheetSpec &spec = tailSheet.spec;
    const double gapX = spec.width - xmax;    // right free space (request `length` axis)
    const double gapY = spec.height - ymax;   // top free space  (request `width` axis)

    // Condition 1: enough trimmable leftover on at least one of top/right.
    if (gapX <= context.trimmingGap + kTrimmingEpsilon &&
        gapY <= context.trimmingGap + kTrimmingEpsilon) {
        return decide(TrimDecision::GapBelowThreshold);
    }

    // Cut size: one-shot shrink to the "margin-tight" minimal usable region.
    // Round FIRST (ceil), then compare (>=) — boundary rules 1/2/3 of the spec.
    const double tightLength = ceil_mm(xmax + spec.marginRight);  // X (internal width)
    const double tightWidth = ceil_mm(ymax + spec.marginTop);     // Y (internal height)

    // Condition 2 (spec §5 refined): when the margin-tight size is below the
    // machine minimum, EXPAND the cut to the minimum instead of giving up —
    // then only keep the expanded cut when this is a manual nesting task
    // (triggerType != "1") OR the expanded board still reaches the original
    // sheet utilization threshold (partArea / (L1*W1) >= spec.utilization;
    // a threshold <= 0 counts as unconstrained).
    const bool minDimensionsOk = tightLength >= context.trimmingMinLength &&
                                 tightWidth >= context.trimmingMinWidth;

    double finalLength = tightLength;
    double finalWidth = tightWidth;
    if (!minDimensionsOk) {
        finalLength = std::max(tightLength, context.trimmingMinLength);
        finalWidth = std::max(tightWidth, context.trimmingMinWidth);

        // The original board can never satisfy the minimum on an axis whose
        // expanded size exceeds it — no valid trimmed board exists, fall back.
        if (finalLength > spec.width + kTrimmingEpsilon ||
            finalWidth > spec.height + kTrimmingEpsilon) {
            return decide(TrimDecision::MinExceedsOriginal);
        }

        const bool manualNesting = context.triggerType != "1";  // "1" = auto trigger
        const double expandedArea = finalLength * finalWidth;
        const double expandedUtilization =
            expandedArea > 0.0 ? tailSheet.grossAreaUsed / expandedArea : 0.0;
        const double utilizationThreshold = spec.utilization;
        const bool utilizationOk = utilizationThreshold <= 0.0 ||
                                   expandedUtilization + kTrimmingEpsilon >= utilizationThreshold;

        if (!manualNesting && !utilizationOk) {
            common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                {"msg", common::json_string("tail_sheet_trimming_skipped")},
                {"taskId", common::json_string(context.taskId)},
                {"reason", common::json_string("min_expand_utilization_fail")},
                {"triggerType", common::json_string(context.triggerType)},
                {"tightLength", common::json_value(tightLength)},
                {"tightWidth", common::json_value(tightWidth)},
                {"expandedLength", common::json_value(finalLength)},
                {"expandedWidth", common::json_value(finalWidth)},
                {"expandedUtilization", common::json_value(expandedUtilization)},
                {"utilizationThreshold", common::json_value(utilizationThreshold)},
                {"grossAreaUsed", common::json_value(tailSheet.grossAreaUsed)},
                {"trimmingGap", common::json_value(context.trimmingGap)},
                {"trimmingMinWidth", common::json_value(context.trimmingMinWidth)},
                {"trimmingMinLength", common::json_value(context.trimmingMinLength)});
            return false;
        }
    }

    // Defensive clamp: the cut can never grow the board beyond its original size.
    const double newWidth = std::min(finalLength, spec.width);
    const double newHeight = std::min(finalWidth, spec.height);

    // trimmingApplied requires an actual shrink on at least one edge; a clamped
    // no-op (numerically identical size) must not be reported as trimmed.
    const bool shrunk = newWidth < spec.width - kTrimmingEpsilon ||
                        newHeight < spec.height - kTrimmingEpsilon;
    if (!shrunk) {
        return decide(TrimDecision::NoShrinkAfterClamp);
    }

    const double previousWidth = spec.width;
    const double previousHeight = spec.height;
    const double previousArea = spec.width * spec.height;

    tailSheet.spec.width = newWidth;
    tailSheet.spec.height = newHeight;
    // Part coordinates and rotations stay untouched by design.

    const double newArea = newWidth * newHeight;
    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("tail_sheet_trimming_applied")},
        {"taskId", common::json_string(context.taskId)},
        {"sheetId", common::json_string(tailSheet.sheetId)},
        {"sizeType", common::json_string(spec.sizeType)},
        {"mode", common::json_string(minDimensionsOk ? "margin_tight" : "expanded_to_min")},
        {"fromWidth", common::json_value(previousWidth)},
        {"fromHeight", common::json_value(previousHeight)},
        {"toWidth", common::json_value(newWidth)},
        {"toHeight", common::json_value(newHeight)},
        {"gapX", common::json_value(gapX)},
        {"gapY", common::json_value(gapY)},
        {"partClusterXmax", common::json_value(xmax)},
        {"partClusterYmax", common::json_value(ymax)},
        {"fromArea", common::json_value(previousArea)},
        {"toArea", common::json_value(newArea)},
        {"newUtilization", common::json_value(newArea > 0.0 ? tailSheet.grossAreaUsed / newArea : 0.0)},
        {"placementCount", common::json_value(tailSheet.placements.size())});

    return true;
}

}  // namespace nesting
