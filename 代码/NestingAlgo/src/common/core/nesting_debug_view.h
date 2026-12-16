/**
 * @file nesting_debug_view.h
 * @brief Boost.Geometry conversion helpers for Graphical Debugging visualization.
 *
 * Usage: include this header where you need to inspect intermediate geometry data
 * during debugging with the VS Code "Graphical Debugging" extension
 * (AdamWulkiewicz.GraphicalDebugging).
 *
 * All functions are inline and header-only — no linking required.
 * Boost.Geometry is header-only; just ensure the Boost include directory
 * is on the compiler's include path.
 *
 * @version 0.1
 * @date 2026-06-09
 */

#pragma once

#include "contour_geometry.h"
#include "contour_types.h"
#include "nesting_contract.h"
#include "nesting_math.h"

#include "SVGNest/svgnest_geometry.h"

#include <boost/geometry.hpp>
#include <boost/geometry/geometries/point_xy.hpp>
#include <boost/geometry/geometries/polygon.hpp>
#include <boost/geometry/geometries/multi_polygon.hpp>
#include <boost/geometry/geometries/linestring.hpp>
#include <boost/geometry/geometries/multi_linestring.hpp>
#include <boost/geometry/geometries/box.hpp>
#include <boost/geometry/geometries/multi_point.hpp>

#include <cmath>
#include <limits>

namespace bg = boost::geometry;

// ═════════════════════════════════════════════════════════════════════
//  Type aliases
// ═════════════════════════════════════════════════════════════════════

namespace nesting::debug_view {

using BgPoint           = bg::model::d2::point_xy<double>;
using BgLineString      = bg::model::linestring<BgPoint>;
using BgMultiLineString = bg::model::multi_linestring<BgLineString>;
using BgBox             = bg::model::box<BgPoint>;
using BgPolygon         = bg::model::polygon<BgPoint, true, true>;
using BgMultiPolygon    = bg::model::multi_polygon<BgPolygon>;
using BgMultiPoint      = bg::model::multi_point<BgPoint>;

// ═════════════════════════════════════════════════════════════════════
//  Level-0: primitive conversions  (Point ↔ BgPoint, loop ↔ BgLineString)
// ═════════════════════════════════════════════════════════════════════

/// Convert a single project point to a BgPoint.
inline BgPoint to_bg_point(const common::Point &p) {
    return BgPoint(p.x, p.y);
}

/// Convert a loop (polyline) to a BgLineString. Does NOT auto-close.
inline BgLineString to_bg_linestring(const std::vector<common::Point> &loop) {
    BgLineString ls;
    ls.reserve(loop.size());
    for (const auto &pt : loop) {
        bg::append(ls, to_bg_point(pt));
    }
    return ls;
}

/// Append points from a loop into an existing Boost.Geometry ring/linestring.
template <typename Range>
inline void append_loop_to(Range &bgRange, const std::vector<common::Point> &loop) {
    for (const auto &pt : loop) bg::append(bgRange, to_bg_point(pt));
}

/// Convert a set of points to a BgMultiPoint.
inline BgMultiPoint to_bg_multipoint(const std::vector<common::Point> &pts) {
    BgMultiPoint mp;
    mp.reserve(pts.size());
    for (const auto &pt : pts) {
        bg::append(mp, to_bg_point(pt));
    }
    return mp;
}

/// Convert multiple loops to a BgMultiLineString.
inline BgMultiLineString to_bg_multilinestring(const std::vector<std::vector<common::Point>> &loops) {
    BgMultiLineString mls;
    mls.reserve(loops.size());
    for (const auto &loop : loops) {
        bg::append(mls, to_bg_linestring(loop));
    }
    return mls;
}

/// Build an axis-aligned BgBox from (minX, minY, maxX, maxY).
inline BgBox to_bg_box(double minX, double minY, double maxX, double maxY) {
    return BgBox(BgPoint(minX, minY), BgPoint(maxX, maxY));
}

/// Build a BgBox from the usable region of a SheetSpec (margin-aware).
inline BgBox to_bg_usable_box(const nesting::SheetSpec &spec) {
    return to_bg_box(spec.marginLeft, spec.marginBottom,
                     spec.width - spec.marginRight,
                     spec.height - spec.marginTop);
}

// ═════════════════════════════════════════════════════════════════════
//  Level-1: contour-level conversions  (outer + holes → BgPolygon)
// ═════════════════════════════════════════════════════════════════════

/// Convert a ContourGeometry (outer contours + holes) to a BgMultiPolygon.
/// Each outer contour becomes one polygon; holes are assigned to the
/// polygon whose outer ring contains them (simple area-based heuristic).
inline BgMultiPolygon to_bg_multipolygon(const common::ContourGeometry &geom) {
    BgMultiPolygon result;

    for (const auto &outer : geom.outerContours) {
        if (outer.size() < 3) continue;
        BgPolygon poly;
        // outer ring
        append_loop_to(poly.outer(), outer);
        bg::correct(poly);

        // holes — assign by contains check on first vertex
        for (const auto &hole : geom.holes) {
            if (hole.size() < 3) continue;
            BgPoint sample = to_bg_point(hole.front());
            try {
                if (bg::within(sample, poly)) {
                    poly.inners().resize(poly.inners().size() + 1);
                    append_loop_to(poly.inners().back(), hole);
                    bg::correct(poly);
                }
            } catch (...) {
                // ignore degeneracies
            }
        }
        result.push_back(std::move(poly));
    }
    return result;
}

// ═════════════════════════════════════════════════════════════════════
//  Level-2: placement → world-space polygon
// ═════════════════════════════════════════════════════════════════════

/// Build the world-space polygon of a placed part from its raw PlacementRuntime.
///
/// NOTE: This function does NOT access the TaskContext and therefore
/// uses only the bounding-box information stored in the placement.
/// For precise contour-shape polygons use the overload that accepts a
/// ContourGeometry reference.
inline BgPolygon to_bg_placement_bbox(const nesting::PlacementRuntime &p) {
    BgPolygon poly;
    double x0 = p.x;
    double y0 = p.y;
    double x1 = p.x + p.rotatedWidth;
    double y1 = p.y + p.rotatedHeight;
    bg::append(poly.outer(), BgPoint(x0, y0));
    bg::append(poly.outer(), BgPoint(x1, y0));
    bg::append(poly.outer(), BgPoint(x1, y1));
    bg::append(poly.outer(), BgPoint(x0, y1));
    bg::append(poly.outer(), BgPoint(x0, y0));  // close
    bg::correct(poly);
    return poly;
}

/// Build the precise world-space polygon of a placed part.
/// Requires the ContourGeometry that defines the part's shape.
/// Supports rotation by placement.rotationDeg.
/// Delegates to svgnest::rotate_shape for rotation correctness.
inline BgPolygon to_bg_placement_precise(
    const nesting::PlacementRuntime &p,
    const common::ContourGeometry &baseGeom) {
    // ── Build svgnest::Shape from ContourGeometry ───────────────────
    svgnest::Shape shape;
    for (const auto &outer : baseGeom.outerContours) {
        svgnest::Loop loop;
        loop.reserve(outer.size());
        for (const auto &pt : outer) loop.push_back({pt.x, pt.y});
        if (loop.size() >= 3) shape.outerContours.push_back(std::move(loop));
    }
    for (const auto &hole : baseGeom.holes) {
        svgnest::Loop loop;
        loop.reserve(hole.size());
        for (const auto &pt : hole) loop.push_back({pt.x, pt.y});
        if (loop.size() >= 3) shape.holes.push_back(std::move(loop));
    }
    if (shape.outerContours.empty()) {
        return to_bg_placement_bbox(p);
    }

    // ── Rotate → normalize (shift to origin) → translate ────────────
    auto rotated = svgnest::rotate_shape(shape, p.rotationDeg);
    svgnest::Shape outerOnly;
    outerOnly.outerContours = rotated.outerContours;
    const auto ob = svgnest::bounds_of_shape(outerOnly);
    const double tx = p.x - ob.minX;
    const double ty = p.y - ob.minY;

    // ── Convert to BgPolygon ────────────────────────────────────────
    BgPolygon poly;
    for (const auto &pt : rotated.outerContours.front())
        bg::append(poly.outer(), BgPoint(pt.x + tx, pt.y + ty));
    bg::correct(poly);

    for (const auto &hole : rotated.holes) {
        if (hole.size() < 3) continue;
        poly.inners().resize(poly.inners().size() + 1);
        for (const auto &pt : hole)
            bg::append(poly.inners().back(), BgPoint(pt.x + tx, pt.y + ty));
        bg::correct(poly);
    }

    return poly;
}

// ═════════════════════════════════════════════════════════════════════
//  Level-3: entire sheet visualization
// ═════════════════════════════════════════════════════════════════════

/// Collect all placed-part bboxes on a sheet into a BgMultiPolygon.
inline BgMultiPolygon to_bg_sheet_placements_bbox(const nesting::SheetRuntime &sheet) {
    BgMultiPolygon mp;
    for (const auto &p : sheet.placements) {
        mp.push_back(to_bg_placement_bbox(p));
    }
    return mp;
}

/// Collect all surface (non-hole) placed-part bboxes on a sheet.
inline BgMultiPolygon to_bg_sheet_surface_bbox(const nesting::SheetRuntime &sheet) {
    BgMultiPolygon mp;
    for (const auto &p : sheet.placements) {
        if (p.placedInsideHole) continue;
        mp.push_back(to_bg_placement_bbox(p));
    }
    return mp;
}

/// Collect all hole-placed-part bboxes on a sheet.
inline BgMultiPolygon to_bg_sheet_hole_bbox(const nesting::SheetRuntime &sheet) {
    BgMultiPolygon mp;
    for (const auto &p : sheet.placements) {
        if (!p.placedInsideHole) continue;
        mp.push_back(to_bg_placement_bbox(p));
    }
    return mp;
}

// ═════════════════════════════════════════════════════════════════════
//  Level-4: NFP / IFP visualization helpers
// ═════════════════════════════════════════════════════════════════════

/// Convert SVGNest NFP (multiple loops) to BgMultiPolygon.
/// Each loop becomes a polygon (outer ring only, no holes).
inline BgMultiPolygon to_bg_nfp(const std::vector<std::vector<common::Point>> &nfp) {
    BgMultiPolygon mp;
    for (const auto &loop : nfp) {
        if (loop.size() < 3) continue;
        BgPolygon poly;
        for (const auto &pt : loop) bg::append(poly.outer(), to_bg_point(pt));
        bg::correct(poly);
        mp.push_back(std::move(poly));
    }
    return mp;
}

}  // namespace nesting::debug_view
