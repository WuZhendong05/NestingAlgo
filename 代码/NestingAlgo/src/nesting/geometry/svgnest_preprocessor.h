#pragma once

#include "../../common/core/svgnest_preprocessor.h"
#include "domain/nesting_model.h"

namespace nesting {

using common::svgnest_cpp_migrated_enabled;
using common::preprocess_contour_with_svgnest;
using common::svgnest_rotated_dimensions;
using common::svgnest_rotate_point;
using common::svgnest_contour_transform_bounds;
using common::SvgnestTransformBounds;
using common::SvgnestRectBounds;

SvgnestRectBounds svgnest_transformed_hole_bounds(
    const ContourGeometry &geometry,
    const std::vector<contour::Point> &hole,
    const PlacementRuntime &hostPlacement);

}  // namespace nesting