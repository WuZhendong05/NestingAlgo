#pragma once

#include "contour_types.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

namespace common {

using Json = nlohmann::ordered_json;

namespace semantic_contour {

constexpr double kPointTolerance = 1e-6;
constexpr double kPi = 3.14159265358979323846;

inline bool same_point(const Point &lhs, const Point &rhs) {
    return std::abs(lhs.x - rhs.x) <= kPointTolerance && std::abs(lhs.y - rhs.y) <= kPointTolerance;
}

inline void append_distinct_point(std::vector<Point> &points, const Point &point) {
    if (points.empty() || !same_point(points.back(), point)) {
        points.push_back(point);
    }
}

inline void close_ring(std::vector<Point> &points) {
    if (points.size() > 2 && !same_point(points.front(), points.back())) {
        points.push_back(points.front());
    }
}

inline double json_number(const Json &value, double fallback = 0.0) {
    if (value.is_number()) {
        return value.get<double>();
    }
    if (value.is_boolean()) {
        return value.get<bool>() ? 1.0 : 0.0;
    }
    return fallback;
}

inline std::vector<Point> points_from_flat_pairs(const Json &value) {
    std::vector<Point> points;
    if (!value.is_array()) {
        return points;
    }
    for (std::size_t index = 0; index + 1 < value.size(); index += 2) {
        points.push_back({json_number(value[index]), json_number(value[index + 1])});
    }
    return points;
}

inline std::vector<Point> sample_circular_arc(
    const Point &center,
    double radius,
    double start_angle_radians,
    double end_angle_radians,
    bool ccw,
    double step_radians = kPi / 24.0) {
    double delta = end_angle_radians - start_angle_radians;
    if (ccw) {
        while (delta <= 0.0) {
            delta += 2.0 * kPi;
        }
    } else {
        while (delta >= 0.0) {
            delta -= 2.0 * kPi;
        }
    }

    const std::size_t segments = std::max<std::size_t>(1, static_cast<std::size_t>(std::ceil(std::abs(delta) / step_radians)));
    std::vector<Point> points;
    points.reserve(segments + 1);
    for (std::size_t index = 0; index <= segments; ++index) {
        const double angle = start_angle_radians + delta * static_cast<double>(index) / static_cast<double>(segments);
        points.push_back({center.x + radius * std::cos(angle), center.y + radius * std::sin(angle)});
    }
    return points;
}

inline std::vector<Point> sample_bulge_segment(const Point &start, const Point &end, double bulge) {
    const double chord = std::hypot(end.x - start.x, end.y - start.y);
    if (chord <= kPointTolerance || std::abs(bulge) <= 1e-9) {
        return {start, end};
    }
    const double abs_bulge = std::abs(bulge);
    const double center_offset = chord * (1.0 - abs_bulge * abs_bulge) / (4.0 * bulge);
    const double radius = chord * (1.0 + abs_bulge * abs_bulge) / (4.0 * abs_bulge);
    const Point midpoint{(start.x + end.x) / 2.0, (start.y + end.y) / 2.0};
    const Point normal{-(end.y - start.y) / chord, (end.x - start.x) / chord};
    const Point center{midpoint.x + normal.x * center_offset, midpoint.y + normal.y * center_offset};
    const double start_angle = std::atan2(start.y - center.y, start.x - center.x);
    const double end_angle = start_angle + 4.0 * std::atan(bulge);
    return sample_circular_arc(center, radius, start_angle, end_angle, bulge >= 0.0);
}

inline Point catmull_rom_point(const Point &p0, const Point &p1, const Point &p2, const Point &p3, double t) {
    const double t2 = t * t;
    const double t3 = t2 * t;
    return {
        0.5 * ((2.0 * p1.x) + (-p0.x + p2.x) * t + (2.0 * p0.x - 5.0 * p1.x + 4.0 * p2.x - p3.x) * t2 + (-p0.x + 3.0 * p1.x - 3.0 * p2.x + p3.x) * t3),
        0.5 * ((2.0 * p1.y) + (-p0.y + p2.y) * t + (2.0 * p0.y - 5.0 * p1.y + 4.0 * p2.y - p3.y) * t2 + (-p0.y + 3.0 * p1.y - 3.0 * p2.y + p3.y) * t3),
    };
}

inline std::vector<Point> sample_spline_points(const Json &primitive) {
    const int degree = std::max(1, static_cast<int>(std::llround(json_number(primitive.size() > 1 ? primitive[1] : Json{}, 3.0))));
    const bool closed = json_number(primitive.size() > 2 ? primitive[2] : Json{}, 0.0) != 0.0;
    const std::vector<Point> control_points = points_from_flat_pairs(primitive.size() > 3 ? primitive[3] : Json{});
    if (control_points.size() <= 2) {
        return control_points;
    }

    auto get_point = [&](int index) {
        if (closed) {
            const int size = static_cast<int>(control_points.size());
            const int normalized = ((index % size) + size) % size;
            return control_points[static_cast<std::size_t>(normalized)];
        }
        if (index < 0) {
            return control_points.front();
        }
        if (index >= static_cast<int>(control_points.size())) {
            return control_points.back();
        }
        return control_points[static_cast<std::size_t>(index)];
    };

    const int samples_per_segment = std::max(8, degree * 4);
    const int segment_count = closed ? static_cast<int>(control_points.size()) : static_cast<int>(control_points.size()) - 1;
    std::vector<Point> points;
    for (int segment_index = 0; segment_index < segment_count; ++segment_index) {
        for (int step_index = 0; step_index < samples_per_segment; ++step_index) {
            if (segment_index > 0 && step_index == 0) {
                continue;
            }
            append_distinct_point(points, catmull_rom_point(
                get_point(segment_index - 1),
                get_point(segment_index),
                get_point(segment_index + 1),
                get_point(segment_index + 2),
                static_cast<double>(step_index) / static_cast<double>(samples_per_segment)));
        }
    }

    append_distinct_point(points, control_points.back());
    if (closed) {
        close_ring(points);
    }
    return points;
}

inline std::vector<Point> primitive_to_points(const Json &primitive, std::string *error = nullptr) {
    auto fail = [&](const std::string &message) {
        if (error != nullptr) {
            *error = message;
        }
        return std::vector<Point>{};
    };

    if (!primitive.is_array() || primitive.empty() || !primitive[0].is_string()) {
        return fail("invalid primitive");
    }

    const std::string type = primitive[0].get<std::string>();
    if (type == "L") {
        if (primitive.size() < 5) {
            return fail("invalid line primitive");
        }
        return {{json_number(primitive[1]), json_number(primitive[2])}, {json_number(primitive[3]), json_number(primitive[4])}};
    }
    if (type == "P") {
        const bool closed = json_number(primitive.size() > 1 ? primitive[1] : Json{}, 0.0) != 0.0;
        auto points = points_from_flat_pairs(primitive.size() > 2 ? primitive[2] : Json{});
        if (closed) {
            close_ring(points);
        }
        return points;
    }
    if (type == "LW") {
        const bool closed = json_number(primitive.size() > 1 ? primitive[1] : Json{}, 0.0) != 0.0;
        const Json &raw = primitive.size() > 2 ? primitive[2] : Json{};
        std::vector<Point> points;
        if (!raw.is_array()) {
            return points;
        }
        struct VertexBulge {
            Point point;
            double bulge = 0.0;
        };
        std::vector<VertexBulge> vertices;
        for (std::size_t index = 0; index + 2 < raw.size(); index += 3) {
            vertices.push_back({{json_number(raw[index]), json_number(raw[index + 1])}, json_number(raw[index + 2])});
        }
        if (vertices.size() <= 1) {
            for (const auto &vertex : vertices) {
                points.push_back(vertex.point);
            }
            return points;
        }
        const std::size_t segment_count = closed ? vertices.size() : vertices.size() - 1;
        for (std::size_t index = 0; index < segment_count; ++index) {
            const auto &current = vertices[index];
            const auto &next = vertices[(index + 1) % vertices.size()];
            const auto segment_points = std::abs(current.bulge) > 1e-9
                ? sample_bulge_segment(current.point, next.point, current.bulge)
                : std::vector<Point>{current.point, next.point};
            for (const auto &point : segment_points) {
                append_distinct_point(points, point);
            }
        }
        if (closed) {
            close_ring(points);
        }
        return points;
    }
    if (type == "A") {
        if (primitive.size() < 7) {
            return fail("invalid arc primitive");
        }
        const Point center{json_number(primitive[1]), json_number(primitive[2])};
        const bool ccw = primitive.size() <= 6 || !primitive[6].is_boolean() || primitive[6].get<bool>();
        return sample_circular_arc(
            center,
            std::abs(json_number(primitive[3])),
            json_number(primitive[4]) * kPi / 180.0,
            json_number(primitive[5]) * kPi / 180.0,
            ccw);
    }
    if (type == "C") {
        if (primitive.size() < 4) {
            return fail("invalid circle primitive");
        }
        const Point center{json_number(primitive[1]), json_number(primitive[2])};
        auto points = sample_circular_arc(center, std::abs(json_number(primitive[3])), 0.0, 2.0 * kPi, true);
        close_ring(points);
        return points;
    }
    if (type == "E") {
        if (primitive.size() < 9) {
            return fail("invalid ellipse primitive");
        }
        const Point center{json_number(primitive[1]), json_number(primitive[2])};
        const Point major_axis{json_number(primitive[3]), json_number(primitive[4])};
        const bool ccw = primitive.size() <= 8 || !primitive[8].is_boolean() || primitive[8].get<bool>();
        const double start_param = json_number(primitive[6]);
        const double end_param = json_number(primitive[7]);
        const std::vector<Point> raw = [&]() {
            const double major_radius = std::hypot(major_axis.x, major_axis.y);
            const double minor_radius = major_radius * std::abs(json_number(primitive[5]));
            if (major_radius <= 0.0 || minor_radius <= 0.0) {
                return std::vector<Point>{};
            }
            double delta = end_param - start_param;
            if (ccw) {
                while (delta <= 0.0) delta += 2.0 * kPi;
            } else {
                while (delta >= 0.0) delta -= 2.0 * kPi;
            }
            const double arc_length = std::abs(delta) * (major_radius + minor_radius) * 0.5;
            const std::size_t segments = std::max<std::size_t>(8, static_cast<std::size_t>(std::ceil(arc_length / 0.5)));
            std::vector<Point> points;
            points.reserve(segments + 1);
            const Point minor_axis{-major_axis.y * json_number(primitive[5]), major_axis.x * json_number(primitive[5])};
            for (std::size_t index = 0; index <= segments; ++index) {
                const double t = static_cast<double>(index) / static_cast<double>(segments);
                const double param = start_param + delta * t;
                points.push_back({
                    center.x + major_axis.x * std::cos(param) + minor_axis.x * std::sin(param),
                    center.y + major_axis.y * std::cos(param) + minor_axis.y * std::sin(param),
                });
            }
            return points;
        }();
        auto points = raw;
        const double sweep = std::abs(end_param - start_param);
        if (points.size() > 2 && (std::abs(std::fmod(sweep, 2.0 * kPi)) <= 1e-6 || std::abs(sweep - 2.0 * kPi) <= 1e-6)) {
            close_ring(points);
        }
        return points;
    }
    if (type == "S") {
        return sample_spline_points(primitive);
    }

    return fail("unsupported primitive");
}

inline Json reverse_primitive(const Json &primitive) {
    if (!primitive.is_array() || primitive.empty() || !primitive[0].is_string()) {
        return primitive;
    }

    const std::string type = primitive[0].get<std::string>();
    if (type == "L" && primitive.size() >= 5) {
        Json reversed = primitive;
        reversed[1] = primitive[3];
        reversed[2] = primitive[4];
        reversed[3] = primitive[1];
        reversed[4] = primitive[2];
        return reversed;
    }
    if (type == "P" && primitive.size() >= 3 && primitive[2].is_array()) {
        Json reversed = primitive;
        Json points = Json::array();
        std::vector<Point> parsed = points_from_flat_pairs(primitive[2]);
        std::reverse(parsed.begin(), parsed.end());
        for (const auto &point : parsed) {
            points.push_back(point.x);
            points.push_back(point.y);
        }
        reversed[2] = std::move(points);
        return reversed;
    }
    if (type == "LW" && primitive.size() >= 3 && primitive[2].is_array()) {
        Json reversed = primitive;
        const bool closed = json_number(primitive[1], 0.0) != 0.0;
        const Json &raw = primitive[2];
        struct VertexBulge {
            Point point;
            double bulge = 0.0;
        };
        std::vector<VertexBulge> vertices;
        for (std::size_t index = 0; index + 2 < raw.size(); index += 3) {
            vertices.push_back({{json_number(raw[index]), json_number(raw[index + 1])}, json_number(raw[index + 2])});
        }
        Json reversed_raw = Json::array();
        for (std::size_t new_index = 0; new_index < vertices.size(); ++new_index) {
            const std::size_t old_index = vertices.size() - 1 - new_index;
            double bulge = 0.0;
            if (closed) {
                const std::size_t previous_index = (old_index + vertices.size() - 1) % vertices.size();
                bulge = -vertices[previous_index].bulge;
            } else if (old_index > 0) {
                bulge = -vertices[old_index - 1].bulge;
            }
            reversed_raw.push_back(vertices[old_index].point.x);
            reversed_raw.push_back(vertices[old_index].point.y);
            reversed_raw.push_back(bulge);
        }
        reversed[2] = std::move(reversed_raw);
        return reversed;
    }
    if (type == "A" && primitive.size() >= 7) {
        Json reversed = primitive;
        reversed[4] = primitive[5];
        reversed[5] = primitive[4];
        reversed[6] = !primitive[6].get<bool>();
        return reversed;
    }
    if (type == "E" && primitive.size() >= 9) {
        Json reversed = primitive;
        reversed[6] = primitive[7];
        reversed[7] = primitive[6];
        reversed[8] = !primitive[8].get<bool>();
        return reversed;
    }
    if (type == "S" && primitive.size() >= 4 && primitive[3].is_array()) {
        Json reversed = primitive;
        std::vector<Point> control = points_from_flat_pairs(primitive[3]);
        std::reverse(control.begin(), control.end());
        Json points = Json::array();
        for (const auto &point : control) {
            points.push_back(point.x);
            points.push_back(point.y);
        }
        reversed[3] = std::move(points);
        if (primitive.size() > 5 && primitive[5].is_array()) {
            Json weights = primitive[5];
            std::reverse(weights.begin(), weights.end());
            reversed[5] = std::move(weights);
        }
        return reversed;
    }
    return primitive;
}

inline Json build_fallback_geometry(const ContourDocument &document) {
    Json geometry = Json::object();
    geometry["v"] = 1;
    geometry["q"] = 3;
    geometry["qa"] = 3;

    Json rings = Json::array();
    const auto append_ring = [&](bool is_hole, const Polyline &polyline) {
        Json ring = Json::object();
        ring["isHole"] = is_hole;
        if (!polyline.layer.empty()) {
            ring["layer"] = polyline.layer;
        }
        Json points = Json::array();
        std::size_t limit = polyline.vertices.size();
        if (limit > 1 && same_point(polyline.vertices.front(), polyline.vertices.back())) {
            --limit;
        }
        for (std::size_t index = 0; index < limit; ++index) {
            points.push_back(polyline.vertices[index].x);
            points.push_back(polyline.vertices[index].y);
        }
        Json primitive = Json::array();
        primitive.push_back("P");
        primitive.push_back(1);
        primitive.push_back(std::move(points));
        Json primitives = Json::array();
        primitives.push_back(std::move(primitive));
        ring["primitives"] = std::move(primitives);
        rings.push_back(std::move(ring));
    };

    for (const auto &outer : document.outer_contours) {
        append_ring(false, outer);
    }
    for (const auto &hole : document.holes) {
        append_ring(true, hole);
    }
    geometry["r"] = std::move(rings);
    return geometry;
}

inline bool hydrate_document_loops_from_geometry(ContourDocument *document, std::string *error = nullptr) {
    if (document == nullptr) {
        if (error != nullptr) {
            *error = "null contour document";
        }
        return false;
    }

    if (!document->geometry.is_object()) {
        if (error != nullptr) {
            *error = "missing semantic contour rings";
        }
        return false;
    }

    const Json *ring_source = nullptr;
    if (document->geometry.contains("topology") && document->geometry["topology"].is_object() &&
        document->geometry["topology"].contains("r") && document->geometry["topology"]["r"].is_array()) {
        ring_source = &document->geometry["topology"]["r"];
    } else if (document->geometry.contains("r") && document->geometry["r"].is_array()) {
        ring_source = &document->geometry["r"];
    } else {
        if (error != nullptr) {
            *error = "missing semantic contour rings";
        }
        return false;
    }

    document->outer_contours.clear();
    document->holes.clear();

    for (const auto &ring : *ring_source) {
        const bool is_hole = ring.is_array()
            ? (ring.size() > 0 && json_number(ring[0], 0.0) != 0.0)
            : ring.value("isHole", false);
        const Json primitives = ring.is_array()
            ? (ring.size() > 1 && ring[1].is_array() ? ring[1] : Json::array())
            : ring.value("primitives", Json::array());

        Polyline polyline;
        if (ring.is_object()) {
            polyline.layer = ring.value("layer", std::string{});
        }

        std::string primitive_error;
        for (const auto &primitive : primitives) {
            const auto points = primitive_to_points(primitive, &primitive_error);
            if (!primitive_error.empty()) {
                if (error != nullptr) {
                    *error = primitive_error;
                }
                return false;
            }
            for (const auto &point : points) {
                append_distinct_point(polyline.vertices, point);
            }
        }

        if (polyline.vertices.size() > 2) {
            close_ring(polyline.vertices);
        }
        if (polyline.vertices.size() < 2) {
            continue;
        }
        if (is_hole) {
            document->holes.push_back(std::move(polyline));
        } else {
            document->outer_contours.push_back(std::move(polyline));
        }
    }

    return !document->outer_contours.empty() || !document->holes.empty();
}

}  // namespace semantic_contour

}  // namespace common
