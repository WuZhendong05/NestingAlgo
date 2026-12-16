#include "svgnest_preprocessor.h"

#include <algorithm>
#include <limits>

namespace nesting {

SvgnestRectBounds svgnest_transformed_hole_bounds(
    const ContourGeometry &geometry,
    const std::vector<contour::Point> &hole,
    const PlacementRuntime &hostPlacement) {
    const auto contourBounds = common::svgnest_contour_transform_bounds(geometry, hostPlacement.rotationDeg);
    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    double maxX = std::numeric_limits<double>::lowest();
    double maxY = std::numeric_limits<double>::lowest();
    for (const auto &point : hole) {
        const auto rotated = common::svgnest_rotate_point(point, hostPlacement.rotationDeg);
        minX = std::min(minX, rotated.x - contourBounds.minX);
        minY = std::min(minY, rotated.y - contourBounds.minY);
        maxX = std::max(maxX, rotated.x - contourBounds.minX);
        maxY = std::max(maxY, rotated.y - contourBounds.minY);
    }
    return {
        hostPlacement.x + minX,
        hostPlacement.y + minY,
        maxX - minX,
        maxY - minY,
    };
}

}  // namespace nesting