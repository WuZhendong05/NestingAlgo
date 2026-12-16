#pragma once

#include "../domain/nesting_model.h"

namespace nesting {

/// Applies tail-sheet adaptive trimming to the placement plan.
///
/// Rule source: doc/input/拼板尾料切料规则.md
///  - Only the tail sheet (last non-empty sheet; a single-sheet plan means that
///    sheet IS the tail sheet) is considered.
///  - Cuts only the top (Y) and right (X) edges; the bottom-left origin and all
///    part coordinates / rotations stay untouched.
///  - Coordinate mapping: request `length`/L0 (X axis) is internal `spec.width`,
///    request `width`/W0 (Y axis) is internal `spec.height`.
///
/// Decision flow:
///  1. trimming != 1            -> no cut
///  2. gapX <= trimming_gap AND gapY <= trimming_gap -> no cut
///  3. L1 = ceil(xmax + marginRight), W1 = ceil(ymax + marginTop)
///     a) L1 >= trimming_min_length AND W1 >= trimming_min_width:
///        cut to the margin-tight L1 x W1
///     b) otherwise (refined rule, spec §5): EXPAND to
///        L1 = max(L1, min_length), W1 = max(W1, min_width) and keep the cut
///        only when this is a manual nesting task (triggerType != "1") OR the
///        expanded board still reaches the original sheet utilization
///        (partArea / (L1*W1) >= spec.utilization; threshold <= 0 unconstrained).
///        Expanded sizes beyond the original board can never be satisfied ->
///        fall back to the original board.
///  4. shrink spec.width/height, trimmingApplied = 1; parts stay untouched
///
/// @return true when the tail sheet was actually trimmed.
bool apply_tail_sheet_trimming(const TaskContext &context, PlacementPlan &plan);

}  // namespace nesting
