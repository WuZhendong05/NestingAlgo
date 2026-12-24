#include "dxf_parser_adapter.h"
#include "semantic_contour_utils.h"

#include "../common/logging.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>
#include <iostream>

namespace contour {

namespace {

std::string trim_copy(std::string text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

bool is_number_token(const std::string &text) {
    if (text.empty()) {
        return false;
    }
    for (char ch : text) {
        if (!std::isdigit(static_cast<unsigned char>(ch)) && ch != '-' && ch != '+' && ch != '.') {
            return false;
        }
    }
    return true;
}

Point make_point(const std::string &x_text, const std::string &y_text) {
    return {std::stod(x_text), std::stod(y_text)};
}

enum class EntityKind {
    None,
    Line,
    LwPolyline,
    Polyline,
    Arc,
    Circle,
    Ellipse,
    Spline,
};

struct VertexBulge {
    Point point;
    double bulge = 0.0;
};

struct LineState {
    std::string layer;
    Point start;
    Point end;
    bool hasStartX = false;
    bool hasStartY = false;
    bool hasEndX = false;
    bool hasEndY = false;
};

struct PolylineState {
    std::string layer;
    bool closed = false;
    std::vector<VertexBulge> vertices;
};

struct CurveState {
    std::string layer;
    Point center;
    double radius = 0.0;
    double startAngle = 0.0;
    double endAngle = 0.0;
    double elevation = 0.0;
    double extrusionX = 0.0;
    double extrusionY = 0.0;
    double extrusionZ = 1.0;
    bool hasCenterX = false;
    bool hasCenterY = false;
    bool hasRadius = false;
    bool hasStartAngle = false;
    bool hasEndAngle = false;
};

struct Point3 {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
};

Point3 cross(const Point3 &left, const Point3 &right) {
    return {
        left.y * right.z - left.z * right.y,
        left.z * right.x - left.x * right.z,
        left.x * right.y - left.y * right.x,
    };
}

Point3 normalize(const Point3 &point) {
    const double length = std::sqrt(point.x * point.x + point.y * point.y + point.z * point.z);
    return length > 1e-12 ? Point3{point.x / length, point.y / length, point.z / length} : Point3{0.0, 0.0, 1.0};
}

bool has_default_extrusion(const CurveState &curve) {
    return std::abs(curve.extrusionX) <= 1e-12 &&
        std::abs(curve.extrusionY) <= 1e-12 &&
        std::abs(curve.extrusionZ - 1.0) <= 1e-12;
}

Point transform_ocs_point(const CurveState &curve, const Point &point) {
    const Point3 normal = normalize({curve.extrusionX, curve.extrusionY, curve.extrusionZ});
    const Point3 reference = std::abs(normal.x) < (1.0 / 64.0) && std::abs(normal.y) < (1.0 / 64.0)
        ? Point3{0.0, 1.0, 0.0}
        : Point3{0.0, 0.0, 1.0};
    const Point3 x_axis = normalize(cross(reference, normal));
    const Point3 y_axis = cross(normal, x_axis);
    return {
        point.x * x_axis.x + point.y * y_axis.x + curve.elevation * normal.x,
        point.x * x_axis.y + point.y * y_axis.y + curve.elevation * normal.y,
    };
}

ParsedContourPath make_transformed_curve_path(const CurveState &curve, std::vector<Point> points, bool closed) {
    ParsedContourPath path;
    path.polyline.layer = curve.layer;
    for (auto &point : points) {
        point = transform_ocs_point(curve, point);
    }
    path.polyline.vertices = points;

    nlohmann::ordered_json primitive = nlohmann::ordered_json::array();
    primitive.push_back("P");
    primitive.push_back(closed ? 1 : 0);
    nlohmann::ordered_json raw = nlohmann::ordered_json::array();
    for (const auto &point : points) {
        raw.push_back(point.x);
        raw.push_back(point.y);
    }
    primitive.push_back(std::move(raw));
    path.primitives.push_back(std::move(primitive));
    return path;
}

struct EllipseState {
    std::string layer;
    Point center;
    Point majorAxis;
    double minorToMajorRatio = 0.0;
    double startParam = 0.0;
    double endParam = 2.0 * semantic_contour::kPi;
    double normalZ = 1.0;
    bool hasCenterX = false;
    bool hasCenterY = false;
    bool hasMajorAxisX = false;
    bool hasMajorAxisY = false;
    bool hasMinorToMajorRatio = false;
};

struct SplineState {
    int flags = 0;
    std::string layer;
    int degree = 3;
    bool closed = false;
    std::vector<Point> controlPoints;
    std::vector<double> knots;
    std::vector<double> weights;
    std::optional<double> pendingX;
};

std::vector<std::pair<std::string, std::string>> tokenize_pairs(const std::string &text) {
    std::istringstream input(text);
    std::vector<std::pair<std::string, std::string>> pairs;
    std::string code;
    std::string value;
    while (std::getline(input, code) && std::getline(input, value)) {
        pairs.emplace_back(trim_copy(std::move(code)), trim_copy(std::move(value)));
    }
    return pairs;
}

std::optional<std::string> find_model_space_handle(const std::vector<std::pair<std::string, std::string>> &pairs) {
    bool in_tables = false;
    bool in_block_record = false;
    std::string handle;

    for (const auto &[code, value] : pairs) {
        if (code == "0") {
            if (value == "SECTION") {
                in_tables = false;
                in_block_record = false;
                continue;
            }
            if (value == "ENDSEC") {
                in_tables = false;
                in_block_record = false;
                continue;
            }
            in_block_record = in_tables && value == "BLOCK_RECORD";
            if (in_block_record) {
                handle.clear();
            }
            continue;
        }
        if (code == "2" && !in_tables) {
            in_tables = value == "TABLES";
            continue;
        }
        if (!in_block_record) {
            continue;
        }
        if (code == "5") {
            handle = value;
        } else if (code == "2" && value == "*Model_Space" && !handle.empty()) {
            return handle;
        }
    }
    return std::nullopt;
}

void append_vertex(PolylineState &state, double x, double y) {
    state.vertices.push_back({{x, y}, 0.0});
}

std::vector<Point> sample_polyline_vertices(const PolylineState &state) {
    if (state.vertices.size() <= 1) {
        std::vector<Point> points;
        for (const auto &vertex : state.vertices) {
            points.push_back(vertex.point);
        }
        return points;
    }

    std::vector<Point> points;
    const std::size_t segment_count = state.closed ? state.vertices.size() : state.vertices.size() - 1;
    for (std::size_t index = 0; index < segment_count; ++index) {
        const auto &current = state.vertices[index];
        const auto &next = state.vertices[(index + 1) % state.vertices.size()];
        const auto segment_points = std::abs(current.bulge) > 1e-9
            ? semantic_contour::sample_bulge_segment(current.point, next.point, current.bulge)
            : std::vector<Point>{current.point, next.point};
        for (const auto &point : segment_points) {
            semantic_contour::append_distinct_point(points, point);
        }
    }
    if (state.closed) {
        semantic_contour::close_ring(points);
    }
    return points;
}

ParsedContourPath make_line_path(const LineState &line) {
    ParsedContourPath path;
    path.polyline.layer = line.layer;
    path.polyline.vertices = {line.start, line.end};
    nlohmann::ordered_json primitive = nlohmann::ordered_json::array();
    primitive.push_back("L");
    primitive.push_back(line.start.x);
    primitive.push_back(line.start.y);
    primitive.push_back(line.end.x);
    primitive.push_back(line.end.y);
    path.primitives.push_back(std::move(primitive));
    return path;
}

ParsedContourPath make_polyline_path(const PolylineState &polyline, const char *type_name, bool preserve_entity_type_tag) {
    ParsedContourPath path;
    path.polyline.layer = polyline.layer;
    path.polyline.vertices = sample_polyline_vertices(polyline);

    nlohmann::ordered_json primitive = nlohmann::ordered_json::array();
    primitive.push_back(type_name);
    primitive.push_back(polyline.closed ? 1 : 0);

    nlohmann::ordered_json raw = nlohmann::ordered_json::array();
    if (std::string(type_name) == "LW") {
        for (std::size_t index = 0; index < polyline.vertices.size(); ++index) {
            raw.push_back(polyline.vertices[index].point.x);
            raw.push_back(polyline.vertices[index].point.y);
            raw.push_back(polyline.vertices[index].bulge);
        }
    } else {
        for (const auto &vertex : polyline.vertices) {
            raw.push_back(vertex.point.x);
            raw.push_back(vertex.point.y);
        }
    }
    primitive.push_back(std::move(raw));
    if (preserve_entity_type_tag) {
        primitive.push_back("POLYLINE");
    }
    path.primitives.push_back(std::move(primitive));
    return path;
}

ParsedContourPath make_arc_path(const CurveState &curve) {
    if (!has_default_extrusion(curve)) {
        return make_transformed_curve_path(
            curve,
            discretize_arc(curve.center, curve.radius, curve.startAngle, curve.endAngle, 0.5),
            false);
    }
    ParsedContourPath path;
    path.polyline.layer = curve.layer;
    path.polyline.vertices = discretize_arc(curve.center, curve.radius, curve.startAngle, curve.endAngle, 0.5);
    nlohmann::ordered_json primitive = nlohmann::ordered_json::array();
    primitive.push_back("A");
    primitive.push_back(curve.center.x);
    primitive.push_back(curve.center.y);
    primitive.push_back(curve.radius);
    primitive.push_back(curve.startAngle);
    primitive.push_back(curve.endAngle);
    primitive.push_back(true);
    path.primitives.push_back(std::move(primitive));
    return path;
}

ParsedContourPath make_circle_path(const CurveState &curve) {
    if (!has_default_extrusion(curve)) {
        return make_transformed_curve_path(curve, discretize_circle(curve.center, curve.radius, 0.5), true);
    }
    ParsedContourPath path;
    path.polyline.layer = curve.layer;
    path.polyline.vertices = discretize_circle(curve.center, curve.radius, 0.5);
    nlohmann::ordered_json primitive = nlohmann::ordered_json::array();
    primitive.push_back("C");
    primitive.push_back(curve.center.x);
    primitive.push_back(curve.center.y);
    primitive.push_back(curve.radius);
    path.primitives.push_back(std::move(primitive));
    return path;
}

ParsedContourPath make_ellipse_path(const EllipseState &ellipse) {
    ParsedContourPath path;
    path.polyline.layer = ellipse.layer;
    path.polyline.vertices = discretize_ellipse(
        ellipse.center,
        ellipse.majorAxis,
        ellipse.minorToMajorRatio,
        ellipse.startParam,
        ellipse.endParam,
        true,
        0.5);
    const double sweep = ellipse.endParam - ellipse.startParam;
    const bool closes = std::abs(std::fmod(std::abs(sweep), 2.0 * semantic_contour::kPi)) <= 1e-6 ||
        std::abs(std::abs(sweep) - 2.0 * semantic_contour::kPi) <= 1e-6;
    if (closes) {
        semantic_contour::close_ring(path.polyline.vertices);
    }
    nlohmann::ordered_json primitive = nlohmann::ordered_json::array();
    primitive.push_back("E");
    primitive.push_back(ellipse.center.x);
    primitive.push_back(ellipse.center.y);
    primitive.push_back(ellipse.majorAxis.x);
    primitive.push_back(ellipse.majorAxis.y);
    primitive.push_back(ellipse.minorToMajorRatio);
    primitive.push_back(ellipse.startParam);
    primitive.push_back(ellipse.endParam);
    primitive.push_back(true);
    path.primitives.push_back(std::move(primitive));
    return path;
}

ParsedContourPath make_spline_path(const SplineState &spline) {
    ParsedContourPath path;
    path.polyline.layer = spline.layer;
    nlohmann::ordered_json primitive = nlohmann::ordered_json::array();
    primitive.push_back("S");
    primitive.push_back(spline.degree);
    primitive.push_back(spline.closed ? 1 : 0);
    nlohmann::ordered_json control = nlohmann::ordered_json::array();
    for (const auto &point : spline.controlPoints) {
        control.push_back(point.x);
        control.push_back(point.y);
    }
    primitive.push_back(std::move(control));
    nlohmann::ordered_json knots = nlohmann::ordered_json::array();
    for (double knot : spline.knots) {
        knots.push_back(knot);
    }
    primitive.push_back(std::move(knots));
    nlohmann::ordered_json weights = nlohmann::ordered_json::array();
    for (double weight : spline.weights) {
        weights.push_back(weight);
    }
    primitive.push_back(std::move(weights));
    path.primitives.push_back(primitive);
    path.polyline.vertices = semantic_contour::sample_spline_points(primitive);
    return path;
}

}  // namespace

std::vector<ParsedContourPath> parse_dxf(const std::string &text, std::string *error, bool for_source_export) {
    const auto pairs = tokenize_pairs(text);
    const auto model_space_handle = find_model_space_handle(pairs);
    std::vector<ParsedContourPath> paths;
    LineState line;
    PolylineState lwpolyline;
    PolylineState legacy_polyline;
    CurveState curve;
    EllipseState ellipse;
    SplineState spline;
    EntityKind entityKind = EntityKind::None;
    bool legacy_vertex_active = false;
    std::optional<double> legacy_vertex_x;
    bool entity_in_model_space = !model_space_handle.has_value();

    auto fail = [&](const std::string &message) {
        if (error != nullptr) {
            *error = message;
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("dxf_parse_failed")},
            {"reason", common::json_string(message)});
        return std::vector<ParsedContourPath>{};
    };

    auto finalize_entity = [&]() -> bool {
        if (!entity_in_model_space) {
            line = {};
            lwpolyline = {};
            legacy_polyline = {};
            curve = {};
            ellipse = {};
            spline = {};
            entityKind = EntityKind::None;
            legacy_vertex_active = false;
            legacy_vertex_x.reset();
            return true;
        }
        if (entityKind == EntityKind::Line) {
            if (line.hasStartX && line.hasStartY && line.hasEndX && line.hasEndY) {
                paths.push_back(make_line_path(line));
            }
        } else if (entityKind == EntityKind::LwPolyline) {
            if (!lwpolyline.vertices.empty()) {
                paths.push_back(make_polyline_path(lwpolyline, "LW", false));
            }
        } else if (entityKind == EntityKind::Polyline) {
            if (legacy_vertex_active && legacy_vertex_x.has_value() && !legacy_polyline.vertices.empty()) {
                return false;
            }
            if (!legacy_polyline.vertices.empty()) {
                const bool has_bulge = std::any_of(legacy_polyline.vertices.begin(), legacy_polyline.vertices.end(), [](const VertexBulge &vertex) {
                    return std::abs(vertex.bulge) > 1e-9;
                });
                paths.push_back(make_polyline_path(legacy_polyline, has_bulge ? "LW" : "P", true));
            }
        } else if (entityKind == EntityKind::Arc) {
            if (!curve.hasCenterX || !curve.hasCenterY || !curve.hasRadius || !curve.hasStartAngle || !curve.hasEndAngle) {
                return false;
            }
            if (for_source_export && curve.extrusionX == 0 && curve.extrusionY == 0 && curve.extrusionZ < 0) {
                curve.center.x = -curve.center.x;
                const double start = curve.startAngle;
                curve.startAngle = 180.0 - curve.endAngle;
                curve.endAngle = 180.0 - start;
                curve.extrusionZ = 1;
            }
            paths.push_back(make_arc_path(curve));
        } else if (entityKind == EntityKind::Circle) {
            if (!curve.hasCenterX || !curve.hasCenterY || !curve.hasRadius) {
                return false;
            }
            if (for_source_export && curve.extrusionX == 0 && curve.extrusionY == 0 && curve.extrusionZ < 0) {
                curve.center.x = -curve.center.x;
                curve.extrusionZ = 1;
            }
            paths.push_back(make_circle_path(curve));
        } else if (entityKind == EntityKind::Ellipse) {
            if (!ellipse.hasCenterX || !ellipse.hasCenterY || !ellipse.hasMajorAxisX || !ellipse.hasMajorAxisY || !ellipse.hasMinorToMajorRatio) {
                return false;
            }
            if (for_source_export && ellipse.normalZ < 0) {
                const double start = ellipse.startParam;
                ellipse.startParam = -ellipse.endParam;
                ellipse.endParam = -start;
            }
            paths.push_back(make_ellipse_path(ellipse));
        } else if (entityKind == EntityKind::Spline) {
            if (!spline.controlPoints.empty()) {
                auto path = make_spline_path(spline);
                if (for_source_export) path.primitives.front().push_back(spline.flags);
                paths.push_back(std::move(path));
            }
        }

        line = {};
        lwpolyline = {};
        legacy_polyline = {};
        curve = {};
        ellipse = {};
        spline = {};
        entityKind = EntityKind::None;
        legacy_vertex_active = false;
        legacy_vertex_x.reset();
        return true;
    };

    auto finalize_legacy_vertex = [&]() -> bool {
        if (!legacy_vertex_active) {
            return true;
        }
        if (legacy_vertex_x.has_value()) {
            return false;
        }
        return true;
    };

    enum class Section {
        None,
        Entities,
        Other,
    };
    Section section = Section::None;
    bool awaiting_section_name = false;

    for (const auto &[code, value] : pairs) {
        if (awaiting_section_name) {
            if (code == "2") {
                section = value == "ENTITIES" ? Section::Entities : Section::Other;
                awaiting_section_name = false;
            }
            continue;
        }
        if (code == "0" && value == "SECTION") {
            section = Section::None;
            awaiting_section_name = true;
            continue;
        }
        if (code == "0" && value == "ENDSEC") {
            section = Section::None;
            continue;
        }
        if (section != Section::Entities) {
            continue;
        }
        if (code == "0") {
            if (entityKind == EntityKind::Polyline && value == "VERTEX") {
                if (!finalize_legacy_vertex()) {
                    return fail("invalid polyline vertex");
                }
                legacy_vertex_active = true;
                legacy_vertex_x.reset();
                continue;
            }
            if (entityKind == EntityKind::Polyline && value == "SEQEND") {
                if (!finalize_legacy_vertex() || !finalize_entity()) {
                    return fail("invalid polyline entity");
                }
                continue;
            }
            if (entityKind != EntityKind::None) {
                const bool legacy_starts_new_entity = !(entityKind == EntityKind::Polyline && (value == "VERTEX" || value == "SEQEND"));
                if (legacy_starts_new_entity && !finalize_entity()) {
                    return fail("invalid dxf entity");
                }
            }

            if (value == "LWPOLYLINE") {
                entityKind = EntityKind::LwPolyline;
            } else if (value == "LINE") {
                entityKind = EntityKind::Line;
            } else if (value == "POLYLINE") {
                entityKind = EntityKind::Polyline;
            } else if (value == "ARC") {
                entityKind = EntityKind::Arc;
            } else if (value == "CIRCLE") {
                entityKind = EntityKind::Circle;
            } else if (value == "ELLIPSE") {
                entityKind = EntityKind::Ellipse;
            } else if (value == "SPLINE") {
                entityKind = EntityKind::Spline;
            } else {
                entityKind = EntityKind::None;
            }
            entity_in_model_space = !model_space_handle.has_value();
            continue;
        }
        if (entityKind == EntityKind::None) {
            continue;
        }

        if (code == "330" && !(entityKind == EntityKind::Polyline && legacy_vertex_active)) {
            entity_in_model_space = !model_space_handle.has_value() || value == *model_space_handle;
            continue;
        }

        if (code == "8") {
            if (entityKind == EntityKind::Line) {
                line.layer = value;
            } else if (entityKind == EntityKind::LwPolyline) {
                lwpolyline.layer = value;
            } else if (entityKind == EntityKind::Polyline) {
                legacy_polyline.layer = value;
            } else if (entityKind == EntityKind::Arc || entityKind == EntityKind::Circle) {
                curve.layer = value;
            } else if (entityKind == EntityKind::Ellipse) {
                ellipse.layer = value;
            } else if (entityKind == EntityKind::Spline) {
                spline.layer = value;
            }
            continue;
        }

        if (entityKind == EntityKind::Line) {
            if (code == "10") {
                line.start.x = std::stod(value);
                line.hasStartX = true;
                continue;
            }
            if (code == "20") {
                line.start.y = std::stod(value);
                line.hasStartY = true;
                continue;
            }
            if (code == "11") {
                line.end.x = std::stod(value);
                line.hasEndX = true;
                continue;
            }
            if (code == "21") {
                line.end.y = std::stod(value);
                line.hasEndY = true;
                continue;
            }
            continue;
        }

        if (entityKind == EntityKind::LwPolyline) {
            if (code == "70") {
                lwpolyline.closed = (std::stoi(value) & 1) != 0;
                continue;
            }
            if (code == "10") {
                append_vertex(lwpolyline, std::stod(value), 0.0);
                continue;
            }
            if (code == "20" && !lwpolyline.vertices.empty()) {
                lwpolyline.vertices.back().point.y = std::stod(value);
                continue;
            }
            if (code == "42" && !lwpolyline.vertices.empty()) {
                lwpolyline.vertices.back().bulge = std::stod(value);
                continue;
            }
            continue;
        }

        if (entityKind == EntityKind::Polyline) {
            if (!legacy_vertex_active) {
                if (code == "70") {
                    legacy_polyline.closed = (std::stoi(value) & 1) != 0;
                }
                continue;
            }
            if (code == "10") {
                legacy_vertex_x = std::stod(value);
                continue;
            }
            if (code == "20" && legacy_vertex_x.has_value()) {
                append_vertex(legacy_polyline, *legacy_vertex_x, std::stod(value));
                legacy_vertex_x.reset();
                continue;
            }
            if (code == "42" && !legacy_polyline.vertices.empty()) {
                legacy_polyline.vertices.back().bulge = std::stod(value);
                continue;
            }
            continue;
        }

        if (entityKind == EntityKind::Arc || entityKind == EntityKind::Circle) {
            if (code == "10") {
                curve.center.x = std::stod(value);
                curve.hasCenterX = true;
                continue;
            }
            if (code == "20") {
                curve.center.y = std::stod(value);
                curve.hasCenterY = true;
                continue;
            }
            if (code == "30") {
                curve.elevation = std::stod(value);
                continue;
            }
            if (code == "210") {
                curve.extrusionX = std::stod(value);
                continue;
            }
            if (code == "220") {
                curve.extrusionY = std::stod(value);
                continue;
            }
            if (code == "230") {
                curve.extrusionZ = std::stod(value);
                continue;
            }
            if (code == "40") {
                curve.radius = std::stod(value);
                curve.hasRadius = true;
                continue;
            }
            if (entityKind == EntityKind::Arc && code == "50") {
                curve.startAngle = std::stod(value);
                curve.hasStartAngle = true;
                continue;
            }
            if (entityKind == EntityKind::Arc && code == "51") {
                curve.endAngle = std::stod(value);
                curve.hasEndAngle = true;
                continue;
            }
        }

        if (entityKind == EntityKind::Ellipse) {
            if (code == "230") {
                ellipse.normalZ = std::stod(value);
                continue;
            }
            if (code == "10") {
                ellipse.center.x = std::stod(value);
                ellipse.hasCenterX = true;
                continue;
            }
            if (code == "20") {
                ellipse.center.y = std::stod(value);
                ellipse.hasCenterY = true;
                continue;
            }
            if (code == "11") {
                ellipse.majorAxis.x = std::stod(value);
                ellipse.hasMajorAxisX = true;
                continue;
            }
            if (code == "21") {
                ellipse.majorAxis.y = std::stod(value);
                ellipse.hasMajorAxisY = true;
                continue;
            }
            if (code == "40") {
                ellipse.minorToMajorRatio = std::stod(value);
                ellipse.hasMinorToMajorRatio = true;
                continue;
            }
            if (code == "41") {
                ellipse.startParam = std::stod(value);
                continue;
            }
            if (code == "42") {
                ellipse.endParam = std::stod(value);
                continue;
            }
            continue;
        }

        if (entityKind == EntityKind::Spline) {
            if (code == "70") {
                spline.flags = std::stoi(value);
                spline.closed = (spline.flags & 1) != 0;
                continue;
            }
            if (code == "71") {
                spline.degree = std::max(1, std::stoi(value));
                continue;
            }
            if (code == "10") {
                spline.pendingX = std::stod(value);
                continue;
            }
            if (code == "20" && spline.pendingX.has_value()) {
                spline.controlPoints.push_back({*spline.pendingX, std::stod(value)});
                spline.pendingX.reset();
                continue;
            }
            if (code == "40") {
                spline.knots.push_back(std::stod(value));
                continue;
            }
            if (code == "41") {
                spline.weights.push_back(std::stod(value));
                continue;
            }
        }
    }

    if (entityKind != EntityKind::None) {
        if (!finalize_entity()) {
            return fail("invalid dxf entity");
        }
    }

    if (paths.empty() && !text.empty() && text.find("SECTION") == std::string::npos) {
        return fail("no dxf entities found");
    }
    common::log_json(common::logger_or_default("contour"), spdlog::level::debug,
        {"msg", common::json_string("dxf_parse_summary")},
        {"polylineCount", common::json_value(paths.size())});
    return paths;
}

}  // namespace contour
