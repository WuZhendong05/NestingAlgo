#pragma once

#include "contour_types.h"

#include <string>
#include <vector>

namespace common {

struct BoundingBox {
    double width = 0.0;
    double height = 0.0;
};

struct ContourGeometry {
    std::string contour_id;
    BoundingBox boundingBox;
    double outerArea = 0.0;
    double netArea = 0.0;
    nlohmann::ordered_json geometry;
    std::vector<std::vector<Point>> outerContours;
    std::vector<std::vector<Point>> holes;
};

struct SvgnestTransformBounds {
    double minX = 0.0;
    double minY = 0.0;
};

struct SvgnestRectBounds {
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;
};

}  // namespace common