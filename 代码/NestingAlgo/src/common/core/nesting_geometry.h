#pragma once

#include "nesting_contract.h"

#include "../../3rd/SVGNest/svgnest_geometry.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

namespace nesting {

using ContourLoops = std::vector<std::vector<contour::Point>>;

namespace {

constexpr double kGeometryTolerance = 1e-3;

svgnest::Loop to_svgnest_loop(const std::vector<contour::Point> &loop) {
    svgnest::Loop converted;
    converted.reserve(loop.size());
    for (const auto &point : loop) {
        converted.push_back({point.x, point.y});
    }
    return converted;
}

svgnest::Bounds outer_bounds_of_shape(const svgnest::Shape &shape) {
    svgnest::Shape outerOnly;
    outerOnly.outerContours = shape.outerContours;
    return svgnest::bounds_of_shape(outerOnly);
}

std::vector<svgnest::Loop> to_svgnest_loops(const std::vector<std::vector<contour::Point>> &loops) {
    std::vector<svgnest::Loop> converted;
    converted.reserve(loops.size());
    for (const auto &loop : loops) {
        converted.push_back(to_svgnest_loop(loop));
    }
    return converted;
}

std::optional<svgnest::Shape> contour_shape_for(const TaskContext &context, const std::string &contourId) {
    const auto contourIt = context.contourRecords.find(contourId);
    if (contourIt == context.contourRecords.end() || contourIt->second.outerContours.empty()) {
        return std::nullopt;
    }

    svgnest::Shape shape;
    shape.id = contourIt->second.contour_id;
    shape.outerContours = to_svgnest_loops(contourIt->second.outerContours);
    shape.holes = to_svgnest_loops(contourIt->second.holes);
    shape.bounds = {0.0, 0.0, contourIt->second.boundingBox.width, contourIt->second.boundingBox.height};
    shape.outerArea = contourIt->second.outerArea;
    shape.netArea = contourIt->second.netArea;
    return shape;
}

std::optional<svgnest::Shape> transformed_shape_for(const TaskContext &context, const PlacementRuntime &placement) {
    const auto baseShape = contour_shape_for(context, placement.contour_id);
    if (!baseShape.has_value()) {
        return std::nullopt;
    }

    // Match NfpCacheManager preprocessing (rotate → origin pin → quantize_q3) so
    // validation agrees with the silhouette used during placement/NFP.
    auto rotated = svgnest::rotate_shape(*baseShape, placement.rotationDeg);
    const auto outerBounds = outer_bounds_of_shape(rotated);
    rotated = svgnest::translate_shape(rotated, -outerBounds.minX, -outerBounds.minY);
    auto quantize_q3 = [](double value) {
        return static_cast<double>(std::llround(value * 1000.0)) / 1000.0;
    };
    for (auto &loop : rotated.outerContours) {
        for (auto &point : loop) {
            point.x = quantize_q3(point.x);
            point.y = quantize_q3(point.y);
        }
    }
    for (auto &hole : rotated.holes) {
        for (auto &point : hole) {
            point.x = quantize_q3(point.x);
            point.y = quantize_q3(point.y);
        }
    }
    return svgnest::translate_shape(rotated, placement.x, placement.y);
}

std::vector<svgnest::Loop> transform_loops(const ContourLoops &loops, double x, double y, double rotationDeg) {
    std::vector<svgnest::Loop> transformed;
    transformed.reserve(loops.size());
    for (const auto &loop : loops) {
        if (loop.size() >= 3) {
            transformed.push_back(svgnest::rotate_loop(to_svgnest_loop(loop), rotationDeg));
        }
    }
    svgnest::Shape boundsShape;
    boundsShape.outerContours = transformed;
    const auto bounds = svgnest::bounds_of_shape(boundsShape);
    for (auto &loop : transformed) {
        loop = svgnest::translate_loop(loop, x - bounds.minX, y - bounds.minY);
    }
    return transformed;
}

double local_squared_distance(const svgnest::Point &lhs, const svgnest::Point &rhs) {
    const auto dx = lhs.x - rhs.x;
    const auto dy = lhs.y - rhs.y;
    return dx * dx + dy * dy;
}

double cross(const svgnest::Point &a, const svgnest::Point &b, const svgnest::Point &c) {
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

bool bounds_overlap(const svgnest::Bounds &lhs, const svgnest::Bounds &rhs) {
    return !(lhs.maxX < rhs.minX - kGeometryTolerance ||
             rhs.maxX < lhs.minX - kGeometryTolerance ||
             lhs.maxY < rhs.minY - kGeometryTolerance ||
             rhs.maxY < lhs.minY - kGeometryTolerance);
}

bool point_on_segment_tolerant(const svgnest::Point &point, const svgnest::Point &start, const svgnest::Point &end) {
    const auto dx = end.x - start.x;
    const auto dy = end.y - start.y;
    const auto lengthSquared = dx * dx + dy * dy;
    if (lengthSquared <= kGeometryTolerance * kGeometryTolerance) {
        return local_squared_distance(point, start) <= kGeometryTolerance * kGeometryTolerance;
    }

    const auto projected = ((point.x - start.x) * dx + (point.y - start.y) * dy) / lengthSquared;
    if (projected < -kGeometryTolerance || projected > 1.0 + kGeometryTolerance) {
        return false;
    }

    const auto nearest = svgnest::Point{start.x + projected * dx, start.y + projected * dy};
    return local_squared_distance(point, nearest) <= kGeometryTolerance * kGeometryTolerance;
}

int orientation_sign(const svgnest::Point &a, const svgnest::Point &b, const svgnest::Point &c) {
    const auto abLength = std::hypot(b.x - a.x, b.y - a.y);
    const auto tolerance = kGeometryTolerance * std::max(1.0, abLength);
    const auto value = cross(a, b, c);
    if (value > tolerance) {
        return 1;
    }
    if (value < -tolerance) {
        return -1;
    }
    return 0;
}

bool segments_intersect_tolerant(
    const svgnest::Point &a1,
    const svgnest::Point &a2,
    const svgnest::Point &b1,
    const svgnest::Point &b2) {
    const auto o1 = orientation_sign(a1, a2, b1);
    const auto o2 = orientation_sign(a1, a2, b2);
    const auto o3 = orientation_sign(b1, b2, a1);
    const auto o4 = orientation_sign(b1, b2, a2);

    if (o1 == 0 && point_on_segment_tolerant(b1, a1, a2)) {
        return true;
    }
    if (o2 == 0 && point_on_segment_tolerant(b2, a1, a2)) {
        return true;
    }
    if (o3 == 0 && point_on_segment_tolerant(a1, b1, b2)) {
        return true;
    }
    if (o4 == 0 && point_on_segment_tolerant(a2, b1, b2)) {
        return true;
    }
    return o1 != o2 && o3 != o4;
}

bool loop_edges_intersect_tolerant(const svgnest::Loop &lhsLoop, const svgnest::Loop &rhsLoop) {
    for (std::size_t lhsIndex = 0; lhsIndex < lhsLoop.size(); ++lhsIndex) {
        const auto &a1 = lhsLoop[lhsIndex];
        const auto &a2 = lhsLoop[(lhsIndex + 1) % lhsLoop.size()];
        for (std::size_t rhsIndex = 0; rhsIndex < rhsLoop.size(); ++rhsIndex) {
            const auto &b1 = rhsLoop[rhsIndex];
            const auto &b2 = rhsLoop[(rhsIndex + 1) % rhsLoop.size()];
            if (segments_intersect_tolerant(a1, a2, b1, b2)) {
                return true;
            }
        }
    }
    return false;
}

bool loop_contains_vertex(const svgnest::Loop &outer, const svgnest::Loop &inner) {
    for (const auto &point : inner) {
        if (svgnest::point_in_polygon(point, outer)) {
            return true;
        }
    }
    return false;
}

bool loop_intersects_tolerant(const svgnest::Loop &lhsLoop, const svgnest::Loop &rhsLoop) {
    if (lhsLoop.size() < 3 || rhsLoop.size() < 3) {
        return false;
    }
    if (!bounds_overlap(svgnest::bounds_of_loop(lhsLoop), svgnest::bounds_of_loop(rhsLoop))) {
        return false;
    }
    if (loop_edges_intersect_tolerant(lhsLoop, rhsLoop)) {
        return true;
    }
    return loop_contains_vertex(lhsLoop, rhsLoop) || loop_contains_vertex(rhsLoop, lhsLoop);
}
bool loops_intersect(const std::vector<svgnest::Loop> &lhsLoops, const std::vector<svgnest::Loop> &rhsLoops) {
    for (const auto &lhsLoop : lhsLoops) {
        for (const auto &rhsLoop : rhsLoops) {
            if (loop_intersects_tolerant(lhsLoop, rhsLoop) ||
                svgnest::polygon_intersects(lhsLoop, rhsLoop) ||
                svgnest::polygon_contains_polygon(lhsLoop, rhsLoop) ||
                svgnest::polygon_contains_polygon(rhsLoop, lhsLoop)) {
                return true;
            }
        }
    }
    return false;
}

double squared_distance(const svgnest::Point &lhs, const svgnest::Point &rhs) {
    const auto dx = lhs.x - rhs.x;
    const auto dy = lhs.y - rhs.y;
    return dx * dx + dy * dy;
}

double point_segment_distance_squared(const svgnest::Point &point, const svgnest::Point &start, const svgnest::Point &end) {
    const auto dx = end.x - start.x;
    const auto dy = end.y - start.y;
    const auto lengthSquared = dx * dx + dy * dy;
    if (lengthSquared <= 1e-18) {
        return squared_distance(point, start);
    }

    const auto t = std::clamp(((point.x - start.x) * dx + (point.y - start.y) * dy) / lengthSquared, 0.0, 1.0);
    return squared_distance(point, {start.x + t * dx, start.y + t * dy});
}

double segment_distance_squared(
    const svgnest::Point &a1,
    const svgnest::Point &a2,
    const svgnest::Point &b1,
    const svgnest::Point &b2) {
    if (segments_intersect_tolerant(a1, a2, b1, b2) ||
        svgnest::segments_intersect(a1, a2, b1, b2) ||
        svgnest::point_on_segment(a1, b1, b2) ||
        svgnest::point_on_segment(a2, b1, b2) ||
        svgnest::point_on_segment(b1, a1, a2) ||
        svgnest::point_on_segment(b2, a1, a2)) {
        return 0.0;
    }

    return std::min({
        point_segment_distance_squared(a1, b1, b2),
        point_segment_distance_squared(a2, b1, b2),
        point_segment_distance_squared(b1, a1, a2),
        point_segment_distance_squared(b2, a1, a2),
    });
}

std::optional<double> loops_distance(const std::vector<svgnest::Loop> &lhsLoops, const std::vector<svgnest::Loop> &rhsLoops) {
    double bestSquared = std::numeric_limits<double>::max();
    for (const auto &lhsLoop : lhsLoops) {
        if (lhsLoop.size() < 2) {
            continue;
        }
        for (const auto &rhsLoop : rhsLoops) {
            if (rhsLoop.size() < 2) {
                continue;
            }
            for (std::size_t lhsIndex = 0; lhsIndex < lhsLoop.size(); ++lhsIndex) {
                const auto &a1 = lhsLoop[lhsIndex];
                const auto &a2 = lhsLoop[(lhsIndex + 1) % lhsLoop.size()];
                for (std::size_t rhsIndex = 0; rhsIndex < rhsLoop.size(); ++rhsIndex) {
                    const auto &b1 = rhsLoop[rhsIndex];
                    const auto &b2 = rhsLoop[(rhsIndex + 1) % rhsLoop.size()];
                    bestSquared = std::min(bestSquared, segment_distance_squared(a1, a2, b1, b2));
                    if (bestSquared <= 1e-18) {
                        return 0.0;
                    }
                }
            }
        }
    }

    if (bestSquared == std::numeric_limits<double>::max()) {
        return std::nullopt;
    }
    return std::sqrt(bestSquared);
}

}  // namespace

inline bool placement_boxes_overlap(const PlacementRuntime &lhs, const PlacementRuntime &rhs);

inline double placement_box_distance(const PlacementRuntime &lhs, const PlacementRuntime &rhs);

inline bool transformed_outer_contours_intersect(
    const ContourLoops &lhsLoops,
    double lhsX,
    double lhsY,
    double lhsRotationDeg,
    const ContourLoops &rhsLoops,
    double rhsX,
    double rhsY,
    double rhsRotationDeg);

inline std::optional<double> transformed_outer_contours_distance(
    const ContourLoops &lhsLoops,
    double lhsX,
    double lhsY,
    double lhsRotationDeg,
    const ContourLoops &rhsLoops,
    double rhsX,
    double rhsY,
    double rhsRotationDeg);

inline bool placements_overlap_geometry(
    const TaskContext &context,
    const PlacementRuntime &lhs,
    const PlacementRuntime &rhs);

inline bool placements_satisfy_min_gap(
    const TaskContext &context,
    const PlacementRuntime &lhs,
    const PlacementRuntime &rhs,
    double minGap);

inline bool placement_fits_host_hole(
    const TaskContext &context,
    const PlacementRuntime &hostPlacement,
    std::size_t holeIndex,
    const PlacementRuntime &candidate,
    double partGap = 0.0);

inline bool placement_boxes_overlap(const PlacementRuntime &lhs, const PlacementRuntime &rhs) {
    return !(lhs.x + lhs.rotatedWidth <= rhs.x ||
             rhs.x + rhs.rotatedWidth <= lhs.x ||
             lhs.y + lhs.rotatedHeight <= rhs.y ||
             rhs.y + rhs.rotatedHeight <= lhs.y);
}

inline double placement_box_distance(const PlacementRuntime &lhs, const PlacementRuntime &rhs) {
    const auto dx = std::max({lhs.x - (rhs.x + rhs.rotatedWidth), rhs.x - (lhs.x + lhs.rotatedWidth), 0.0});
    const auto dy = std::max({lhs.y - (rhs.y + rhs.rotatedHeight), rhs.y - (lhs.y + lhs.rotatedHeight), 0.0});
    return std::sqrt(dx * dx + dy * dy);
}

inline bool transformed_outer_contours_intersect(
    const ContourLoops &lhsLoops,
    double lhsX,
    double lhsY,
    double lhsRotationDeg,
    const ContourLoops &rhsLoops,
    double rhsX,
    double rhsY,
    double rhsRotationDeg) {
    return loops_intersect(
        transform_loops(lhsLoops, lhsX, lhsY, lhsRotationDeg),
        transform_loops(rhsLoops, rhsX, rhsY, rhsRotationDeg));
}

inline std::optional<double> transformed_outer_contours_distance(
    const ContourLoops &lhsLoops,
    double lhsX,
    double lhsY,
    double lhsRotationDeg,
    const ContourLoops &rhsLoops,
    double rhsX,
    double rhsY,
    double rhsRotationDeg) {
    return loops_distance(
        transform_loops(lhsLoops, lhsX, lhsY, lhsRotationDeg),
        transform_loops(rhsLoops, rhsX, rhsY, rhsRotationDeg));
}

inline bool placements_overlap_geometry(
    const TaskContext &context,
    const PlacementRuntime &lhs,
    const PlacementRuntime &rhs) {

	if (!placement_boxes_overlap(lhs, rhs)) {
		return false;
	}

    const auto lhsShape = transformed_shape_for(context, lhs);
    const auto rhsShape = transformed_shape_for(context, rhs);
    if (!lhsShape.has_value() || !rhsShape.has_value()) {
        return true;
    }

    return loops_intersect(lhsShape->outerContours, rhsShape->outerContours);
}

inline bool placements_satisfy_min_gap(
    const TaskContext &context,
    const PlacementRuntime &lhs,
    const PlacementRuntime &rhs,
    double minGap) {

	if (placement_box_distance(lhs, rhs) + kGeometryTolerance >= minGap) {
		return true;
	}

    const auto lhsShape = transformed_shape_for(context, lhs);
    const auto rhsShape = transformed_shape_for(context, rhs);
    if (!lhsShape.has_value() || !rhsShape.has_value()) {
        return false;
    }

    const auto distance = loops_distance(lhsShape->outerContours, rhsShape->outerContours);
    return distance.has_value() && *distance + kGeometryTolerance >= minGap;
}

inline bool placement_fits_host_hole(
    const TaskContext &context,
    const PlacementRuntime &hostPlacement,
    std::size_t holeIndex,
    const PlacementRuntime &candidate,
    double partGap) {
    const auto hostShape = contour_shape_for(context, hostPlacement.contour_id);
    const auto candidateShape = transformed_shape_for(context, candidate);
    if (!hostShape.has_value() || !candidateShape.has_value() || holeIndex >= hostShape->holes.size()) {
        return false;
    }

    const auto hostWorldShape = transformed_shape_for(context, hostPlacement);
    if (!hostWorldShape.has_value() || holeIndex >= hostWorldShape->holes.size()) {
        return false;
    }
    const auto &holeLoop = hostWorldShape->holes[holeIndex];

    // Shrink the hole wall inward by partGap so the candidate must keep the
    // required clearance from the host's solid material around the hole.
    const auto shrunkHole = partGap > kGeometryTolerance
        ? svgnest::loop_offset(holeLoop, -partGap)
        : holeLoop;
    if (shrunkHole.size() < 3) {
        return false;
    }

    for (const auto &candidateLoop : candidateShape->outerContours) {
        if (!svgnest::polygon_contains_polygon(shrunkHole, candidateLoop)) {
            return false;
        }
    }

    return true;
}

}  // namespace nesting