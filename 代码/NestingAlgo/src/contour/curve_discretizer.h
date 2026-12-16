#pragma once

#include "contour_model.h"

#include <vector>

namespace contour {

std::vector<Point> discretize_curve(const std::vector<Point> &polyline, double step);
std::vector<Point> discretize_arc(const Point &center, double radius, double startAngleDeg, double endAngleDeg, double step);
std::vector<Point> discretize_arc(const Point &center, double radius, double startAngleDeg, double endAngleDeg, bool ccw, double step);
std::vector<Point> discretize_circle(const Point &center, double radius, double step);
std::vector<Point> discretize_ellipse(
	const Point &center,
	const Point &majorAxis,
	double minorToMajorRatio,
	double startParam,
	double endParam,
	bool ccw,
	double step);

}  // namespace contour
