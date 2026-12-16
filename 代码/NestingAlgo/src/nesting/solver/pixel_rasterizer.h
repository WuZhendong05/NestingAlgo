#pragma once

#include "../../3rd/SVGNest/svgnest_geometry.h"
#include "../../common/core/contour_geometry.h"
#include "domain/nesting_model.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace nesting {

// ═════════════════════════════════════════════════════════════════════
//  Cell-based occupancy grid for fast collision pre-check.
//
//  Divides each sheet into a grid of cellSize×cellSize mm cells.
//  Occupancy is marked from real outer contours (not AABB), so concave
//  pockets (e.g. L-shape) stay free for nesting / interlocking.
//  Collision check is O(cells covered by the candidate contour).
//
//  Two-level funnel:
//    1. OccupancyGrid::collides_loops() — coarse contour raster
//    2. legal_on_sheet / contour distance — precise gap + intersection
// ═════════════════════════════════════════════════════════════════════

struct OccupancyGrid {
    double cellSize = 2.0;      // mm per cell
    double originX = 0.0;
    double originY = 0.0;      // sheet bottom-left (marginLeft, marginBottom)
    std::size_t cols = 0;
    std::size_t rows = 0;
    std::vector<uint8_t> cells; // 0=empty, 1=occupied (row-major)

    /// Check whether an AABB at (x, y) with given size overlaps any occupied cell.
    /// @param margin  extra safety margin in mm
    bool collides_aabb(double x, double y, double width, double height,
                       double margin) const;

    /// Mark the AABB region as occupied (fallback / physics_compactor).
    void mark_occupied(double x, double y, double width, double height);

    /// Mark cells whose centers lie inside any local-frame outer loop after
    /// translating by (tx, ty). Loops use the same bbox-normalized frame as
    /// PlacementRuntime (origin = rotated AABB lower-left).
    void mark_loops(const std::vector<svgnest::Loop> &localLoops, double tx, double ty);

    /// True if any cell whose center lies inside the translated candidate
    /// loops is already occupied.
    bool collides_loops(const std::vector<svgnest::Loop> &localLoops, double tx, double ty) const;

    /// Expand occupied cells by Chebyshev radius (used to fold part-gap into
    /// the coarse reject so legal_on_sheet is not the first gap filter).
    void dilate(int radiusCells);

    /// Clear all cells.
    void clear();
};

/// Build an OccupancyGrid from a SheetRuntime (existing placements).
/// Prefers outer-contour rasterization; falls back to AABB when contour
/// geometry is unavailable. dilateMm > 0 expands occupied cells by that
/// many millimetres (typical: effective part gap).
OccupancyGrid build_occupancy_grid(const SheetRuntime &sheet,
                                   const TaskContext &context,
                                   double cellSize,
                                   double dilateMm = 0.0);

}  // namespace nesting
