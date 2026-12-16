#include "contour_normalizer.h"

#include "../common/logging.h"

#include <algorithm>

namespace contour {

namespace {

double signed_area(const std::vector<Point> &points) {
    if (points.size() < 3) {
        return 0.0;
    }
    double area = 0.0;
    for (std::size_t i = 0; i + 1 < points.size(); ++i) {
        area += points[i].x * points[i + 1].y - points[i + 1].x * points[i].y;
    }
    return area / 2.0;
}

Polyline normalize_loop(Polyline polyline, bool outer) {
    if (polyline.vertices.size() > 1 && (polyline.vertices.front().x != polyline.vertices.back().x ||
                                         polyline.vertices.front().y != polyline.vertices.back().y)) {
        polyline.vertices.push_back(polyline.vertices.front());
    }
    const auto area = signed_area(polyline.vertices);
    const bool should_be_ccw = outer;
    if ((area > 0.0) != should_be_ccw) {
        std::reverse(polyline.vertices.begin(), polyline.vertices.end());
    }
    return polyline;
}

}  // namespace

Polyline normalize_contour(const Polyline &polyline) {
    auto normalized = normalize_loop(polyline, true);
    common::log_json(common::logger_or_default("contour"), spdlog::level::debug,
        {"msg", common::json_string("contour_normalized")},
        {"vertexCount", common::json_value(normalized.vertices.size())});
    return normalized;
}

ContourDocument normalize_document(const ContourDocument &document) {
    ContourDocument normalized;
    normalized.geometry = document.geometry;
    for (const auto &outer : document.outer_contours) {
        normalized.outer_contours.push_back(normalize_loop(outer, true));
    }
    for (const auto &hole : document.holes) {
        normalized.holes.push_back(normalize_loop(hole, false));
    }
    common::log_json(common::logger_or_default("contour"), spdlog::level::debug,
        {"msg", common::json_string("document_normalized")},
        {"outerCount", common::json_value(normalized.outer_contours.size())},
        {"holeCount", common::json_value(normalized.holes.size())});
    return normalized;
}

}  // namespace contour
