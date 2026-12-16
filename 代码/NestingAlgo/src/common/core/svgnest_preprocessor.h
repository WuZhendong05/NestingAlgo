#pragma once

#include "contour_geometry.h"

#include <string>
#include <utility>

namespace common {

bool svgnest_cpp_migrated_enabled();
bool preprocess_contour_with_svgnest(
    const ContourDocument &document,
    const std::string &contourId,
    ContourGeometry *geometry);
std::pair<double, double> svgnest_rotated_dimensions(const BoundingBox &box, double rotationDeg);
Point svgnest_rotate_point(const Point &point, double rotationDeg);
SvgnestTransformBounds svgnest_contour_transform_bounds(const ContourGeometry &geometry, double rotationDeg);

}  // namespace common