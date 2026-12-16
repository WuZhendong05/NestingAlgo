#pragma once

#include "../../common/core/contour_geometry.h"

namespace nesting {

// ═════════════════════════════════════════════════════════════════════
//  Nesting ring filter — keeps only outermost and innermost rings.
//
//  Given a ContourGeometry with outerContours and holes already
//  classified by containment level (odd → hole, even → outer), this
//  function builds a parent-child tree and discards intermediate
//  "step" rings (e.g. pockets that are not through-cuts).
//
//  After filtering:
//    - outerContours contains only the level-0 ring (the silhouette).
//    - holes contains only the leaf rings (deepest nestings).
// ═════════════════════════════════════════════════════════════════════

void filter_nesting_rings(common::ContourGeometry &geom);

}  // namespace nesting
