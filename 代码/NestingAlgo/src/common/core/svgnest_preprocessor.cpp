#include "svgnest_preprocessor.h"

#include "../../3rd/SVGNest/svgnest_geometry.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace common {

namespace {

bool has_bbox_covering_outer_loop(
    const std::vector<svgnest::Loop> &outerContours,
    double bboxWidth,
    double bboxHeight) {
    if (outerContours.empty() || bboxWidth <= 0.0 || bboxHeight <= 0.0) {
        return false;
    }

    const double minWidth = bboxWidth * 0.95;
    const double minHeight = bboxHeight * 0.95;
    for (const auto &outer : outerContours) {
        if (outer.empty()) {
            continue;
        }

        double minX = std::numeric_limits<double>::max();
        double minY = std::numeric_limits<double>::max();
        double maxX = std::numeric_limits<double>::lowest();
        double maxY = std::numeric_limits<double>::lowest();
        for (const auto &point : outer) {
            minX = std::min(minX, point.x);
            minY = std::min(minY, point.y);
            maxX = std::max(maxX, point.x);
            maxY = std::max(maxY, point.y);
        }

        if ((maxX - minX) >= minWidth && (maxY - minY) >= minHeight) {
            return true;
        }
    }

    return false;
}

svgnest::ContourDocument to_svgnest_document(const ContourDocument &document) {
    svgnest::ContourDocument converted;

    auto convert_polyline = [](const Polyline &polyline) {
        svgnest::Polyline convertedPolyline;
        convertedPolyline.vertices.reserve(polyline.vertices.size());
        for (const auto &point : polyline.vertices) {
            convertedPolyline.vertices.push_back({point.x, point.y});
        }
        return convertedPolyline;
    };

    converted.outer_contours.reserve(document.outer_contours.size());
    for (const auto &outer : document.outer_contours) {
        converted.outer_contours.push_back(convert_polyline(outer));
    }

    converted.holes.reserve(document.holes.size());
    for (const auto &hole : document.holes) {
        converted.holes.push_back(convert_polyline(hole));
    }

    return converted;
}

}  // namespace

bool svgnest_cpp_migrated_enabled() {
    return true;
}

bool preprocess_contour_with_svgnest(
    const ContourDocument &document,
    const std::string &contourId,
    ContourGeometry *geometry) {
    if (geometry == nullptr || document.outer_contours.empty()) {
        return false;
    }

    const auto svgnest_doc = to_svgnest_document(document);
    const auto shape = svgnest::preprocess_shape(svgnest_doc, contourId);
    if (shape.outerContours.empty()) {
        return false;
    }

    geometry->contour_id = contourId;
    geometry->geometry = document.geometry;
    geometry->boundingBox.width = shape.bounds.width();
    geometry->boundingBox.height = shape.bounds.height();
    const double bboxArea = std::max(0.0, geometry->boundingBox.width) * std::max(0.0, geometry->boundingBox.height);
    geometry->outerContours.clear();
    geometry->holes.clear();

    geometry->outerContours.reserve(shape.outerContours.size());
    for (const auto &outer : shape.outerContours) {
        std::vector<Point> normalized;
        normalized.reserve(outer.size());
        for (const auto &point : outer) {
            normalized.push_back({point.x, point.y});
        }
        geometry->outerContours.push_back(std::move(normalized));
    }

    geometry->holes.reserve(shape.holes.size());
    for (const auto &hole : shape.holes) {
        std::vector<Point> normalized;
        normalized.reserve(hole.size());
        for (const auto &point : hole) {
            normalized.push_back({point.x, point.y});
        }
        geometry->holes.push_back(std::move(normalized));
    }

    const double holeArea = std::max(0.0, shape.outerArea - shape.netArea);
    const bool missingCoveringOuterLoop = !has_bbox_covering_outer_loop(
        shape.outerContours,
        geometry->boundingBox.width,
        geometry->boundingBox.height);
    geometry->outerArea = shape.outerArea;
    if ((geometry->outerArea <= 0.0 ||
         (missingCoveringOuterLoop && geometry->outerArea < bboxArea)) &&
        bboxArea > 0.0) {
        geometry->outerArea = bboxArea;
    }
    geometry->netArea = std::max(0.0, geometry->outerArea - holeArea);
    return geometry->boundingBox.width > 0.0 && geometry->boundingBox.height > 0.0;
}

std::pair<double, double> svgnest_rotated_dimensions(const BoundingBox &box, double rotationDeg) {
    const auto radians = svgnest::normalize_rotation(rotationDeg) * 3.14159265358979323846 / 180.0;
    const auto cosine = std::abs(std::cos(radians));
    const auto sine = std::abs(std::sin(radians));
    return {
        box.width * cosine + box.height * sine,
        box.width * sine + box.height * cosine,
    };
}

Point svgnest_rotate_point(const Point &point, double rotationDeg) {
    const auto radians = svgnest::normalize_rotation(rotationDeg) * 3.14159265358979323846 / 180.0;
    const auto cosine = std::cos(radians);
    const auto sine = std::sin(radians);
    return {point.x * cosine - point.y * sine, point.x * sine + point.y * cosine};
}

SvgnestTransformBounds svgnest_contour_transform_bounds(const ContourGeometry &geometry, double rotationDeg) {
    SvgnestTransformBounds bounds;
    bounds.minX = std::numeric_limits<double>::max();
    bounds.minY = std::numeric_limits<double>::max();
    for (const auto &loop : geometry.outerContours) {
        for (const auto &point : loop) {
            const auto rotated = svgnest_rotate_point(point, rotationDeg);
            bounds.minX = std::min(bounds.minX, rotated.x);
            bounds.minY = std::min(bounds.minY, rotated.y);
        }
    }
    if (bounds.minX == std::numeric_limits<double>::max()) {
        bounds.minX = 0.0;
        bounds.minY = 0.0;
    }
    return bounds;
}

}  // namespace common