#pragma once

#include "domain/nesting_model.h"

#include <cstddef>

namespace nesting {

// ═════════════════════════════════════════════════════════════════════
//  Post-placement physics compaction.
//
//  After all parts are placed, slides each part toward the bottom-left
//  corner of its sheet in small increments, as long as no collision
//  occurs.  This closes microscopic gaps that the discrete BLF
//  placement leaves behind, typically recovering 1–3 % utilization.
//
//  Collision checking uses the OccupancyGrid for speed.
// ═════════════════════════════════════════════════════════════════════

struct CompactionConfig {
    double   maxSlideDistance = 5.0;    // mm
    double   slideStep        = 0.5;    // mm
    double   cellSize         = 2.0;    // mm per grid cell
    std::size_t maxPasses     = 3;      // number of full passes over all parts
};

/// Apply gravity-style compaction to every sheet in the plan.
/// Parts are sorted by (x+y) descending so those farthest from the
/// origin move first, preventing mutual blocking.
void compact(PlacementPlan &plan, const TaskContext &context,
             const CompactionConfig &cfg = {});

}  // namespace nesting
