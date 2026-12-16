#pragma once

#include "contour_types.h"
#include "contour_geometry.h"

#include <vector>

// Half-edge based outermost contour extraction.
// Takes raw DXF paths (as from parse_dxf) or ContourGeometry and returns
// the single largest-area closed outer contour, ignoring all holes and
// internal cycles.

namespace common {

/// Extract from raw DXF parsed paths.
std::vector<contour::Point> extract_outermost_contour(
    const std::vector<contour::ParsedContourPath> &paths);

/// Extract from an already-loaded ContourGeometry (e.g. from contour cache).
/// Returns the largest-area outer contour as a simplified polygon.
/// Returns empty if no valid contour found.
std::vector<contour::Point> extract_outermost_contour_from_geometry(
    const ContourGeometry &geom);

}  // namespace common
