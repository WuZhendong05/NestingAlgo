#pragma once

#include "domain/nesting_model.h"

#include <optional>

namespace nesting {

using ContourLoops = std::vector<std::vector<contour::Point>>;

bool placement_boxes_overlap(const PlacementRuntime &lhs, const PlacementRuntime &rhs);

double placement_box_distance(const PlacementRuntime &lhs, const PlacementRuntime &rhs);

bool transformed_outer_contours_intersect(
	const ContourLoops &lhsLoops,
	double lhsX,
	double lhsY,
	double lhsRotationDeg,
	const ContourLoops &rhsLoops,
	double rhsX,
	double rhsY,
	double rhsRotationDeg);

std::optional<double> transformed_outer_contours_distance(
	const ContourLoops &lhsLoops,
	double lhsX,
	double lhsY,
	double lhsRotationDeg,
	const ContourLoops &rhsLoops,
	double rhsX,
	double rhsY,
	double rhsRotationDeg);

bool placements_overlap_geometry(
	const TaskContext &context,
	const PlacementRuntime &lhs,
	const PlacementRuntime &rhs);

bool placements_satisfy_min_gap(
	const TaskContext &context,
	const PlacementRuntime &lhs,
	const PlacementRuntime &rhs,
	double minGap);

bool placement_fits_host_hole(
	const TaskContext &context,
	const PlacementRuntime &hostPlacement,
	std::size_t holeIndex,
	const PlacementRuntime &candidate,
	double partGap = 0.0);

/// True when the solid outer contour (not just the AABB) lies inside [minX,maxX]x[minY,maxY].
bool placement_contour_inside_bounds(
	const TaskContext &context,
	const PlacementRuntime &placement,
	double minX,
	double minY,
	double maxX,
	double maxY,
	double epsilon = 1e-9);

}  // namespace nesting