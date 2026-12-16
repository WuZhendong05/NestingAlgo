#include "sheet_artifact_export.h"

#include "../common/core/semantic_contour_utils.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <iomanip>
#include <optional>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

namespace projection {
using namespace nesting;

namespace {

constexpr double kPi = 3.14159265358979323846;

void assign_error(std::string *error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

contour::Point rotate_point(const contour::Point &point, double rotationDeg) {
    const auto radians = normalize_rotation(rotationDeg) * kPi / 180.0;
    const auto cosine = std::cos(radians);
    const auto sine = std::sin(radians);
    return {point.x * cosine - point.y * sine, point.x * sine + point.y * cosine};
}

contour::Point transform_point(const contour::Point &point, const Pose2D &pose) {
    const auto rotated = rotate_point(point, pose.rotation);
    return {rotated.x + pose.x, rotated.y + pose.y};
}

contour::Point transform_source_point(const contour::Point &point, const Pose2D &pose, const contour::Point &datum, bool flipY = false) {
    const double localY = flipY ? -(point.y - datum.y) : (point.y - datum.y);
    const auto rotated = rotate_point({point.x - datum.x, localY}, pose.rotation);
    return {pose.x + rotated.x, pose.y + rotated.y};
}

using Json = nlohmann::ordered_json;

constexpr double kGeometryTolerance = 1e-9;

struct ExportPath {
    std::vector<contour::Point> points;
    bool closed = false;
    bool isHole = false;
};

struct ExportBounds {
    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    double maxX = std::numeric_limits<double>::lowest();
    double maxY = std::numeric_limits<double>::lowest();
};

bool has_bounds(const ExportBounds &bounds) {
    return bounds.minX <= bounds.maxX && bounds.minY <= bounds.maxY;
}

void extend_bounds(ExportBounds *bounds, const contour::Point &point) {
    if (bounds == nullptr) {
        return;
    }
    bounds->minX = std::min(bounds->minX, point.x);
    bounds->minY = std::min(bounds->minY, point.y);
    bounds->maxX = std::max(bounds->maxX, point.x);
    bounds->maxY = std::max(bounds->maxY, point.y);
}

ExportBounds bounds_for_paths(const std::vector<ExportPath> &paths) {
    ExportBounds bounds;
    for (const auto &path : paths) {
        for (const auto &point : path.points) {
            extend_bounds(&bounds, point);
        }
    }
    if (!has_bounds(bounds)) {
        bounds = {};
    }
    return bounds;
}

ExportBounds bounds_for_loops(const std::vector<std::vector<contour::Point>> &loops) {
    ExportBounds bounds;
    for (const auto &loop : loops) {
        for (const auto &point : loop) {
            extend_bounds(&bounds, point);
        }
    }
    if (!has_bounds(bounds)) {
        bounds = {};
    }
    return bounds;
}

contour::Point bounds_datum(const ExportBounds &bounds) {
    return has_bounds(bounds) ? contour::Point{bounds.minX, bounds.minY} : contour::Point{};
}

contour::Point semantic_helper_datum(const ExportBounds &bounds, const BoundingBox &boundingBox) {
    if (!has_bounds(bounds) || boundingBox.width <= 0.0 || boundingBox.height <= 0.0) {
        return {};
    }
    const double width = bounds.maxX - bounds.minX;
    const double height = bounds.maxY - bounds.minY;
    if (width >= boundingBox.width * 0.75 && height >= boundingBox.height * 0.75) {
        return {bounds.minX, bounds.minY};
    }
    return {};
}

std::vector<contour::Point> scale_points(const std::vector<contour::Point> &points, double scale) {
    if (scale == 0.0 || std::abs(scale - 1.0) <= kGeometryTolerance) {
        return points;
    }
    std::vector<contour::Point> scaled;
    scaled.reserve(points.size());
    for (const auto &point : points) {
        scaled.push_back({point.x / scale, point.y / scale});
    }
    return scaled;
}

std::vector<contour::Point> transform_points(const std::vector<contour::Point> &points, const Pose2D &pose) {
    std::vector<contour::Point> transformed;
    transformed.reserve(points.size());
    for (const auto &point : points) {
        transformed.push_back(transform_point(point, pose));
    }
    return transformed;
}

std::vector<contour::Point> transform_source_points(
    const std::vector<contour::Point> &points,
    const Pose2D &pose,
    const contour::Point &datum,
    bool flipY = false) {
    std::vector<contour::Point> transformed;
    transformed.reserve(points.size());
    for (const auto &point : points) {
        transformed.push_back(transform_source_point(point, pose, datum, flipY));
    }
    return transformed;
}

double path_length(const std::vector<contour::Point> &points) {
    double length = 0.0;
    for (std::size_t index = 1; index < points.size(); ++index) {
        length += std::hypot(points[index].x - points[index - 1].x, points[index].y - points[index - 1].y);
    }
    return length;
}

bool has_visible_path_extent(const ExportPath &path) {
    return path.points.size() >= 2 && path_length(path.points) > kGeometryTolerance;
}

double distance_point_to_segment(const contour::Point &point, const contour::Point &start, const contour::Point &end) {
    const double dx = end.x - start.x;
    const double dy = end.y - start.y;
    const double segment_length_sq = dx * dx + dy * dy;
    if (segment_length_sq <= kGeometryTolerance * kGeometryTolerance) {
        return std::hypot(point.x - start.x, point.y - start.y);
    }
    const double projection = std::max(
        0.0,
        std::min(1.0, (((point.x - start.x) * dx) + ((point.y - start.y) * dy)) / segment_length_sq));
    const double nearest_x = start.x + dx * projection;
    const double nearest_y = start.y + dy * projection;
    return std::hypot(point.x - nearest_x, point.y - nearest_y);
}

bool path_covered_by_topology_boundary(const ExportPath &path, const std::vector<ExportPath> &topology_paths) {
    if (path.closed || path.points.size() < 2) {
        return false;
    }

    struct Segment {
        contour::Point start;
        contour::Point end;
    };

    std::vector<Segment> topology_segments;
    for (const auto &topology_path : topology_paths) {
        if (!topology_path.closed || topology_path.points.size() < 2) {
            continue;
        }
        for (std::size_t index = 1; index < topology_path.points.size(); ++index) {
            topology_segments.push_back({topology_path.points[index - 1], topology_path.points[index]});
        }
    }
    if (topology_segments.empty()) {
        return false;
    }

    const auto topology_bounds = bounds_for_paths(topology_paths);
    const double min_dimension = has_bounds(topology_bounds)
        ? std::min(topology_bounds.maxX - topology_bounds.minX, topology_bounds.maxY - topology_bounds.minY)
        : 0.0;
    const double boundary_tolerance = std::max(0.15, std::min(0.35, std::max(min_dimension * 0.01, 0.15)));
    const double endpoint_tolerance = std::max(0.15, boundary_tolerance * 0.75);
    const double relaxed_duplicate_tolerance = std::max(0.9, std::min(1.1, boundary_tolerance * 3.5));

    std::vector<contour::Point> probe_points;
    probe_points.reserve(path.points.size() * 2 - 1);
    for (std::size_t index = 0; index < path.points.size(); ++index) {
        probe_points.push_back(path.points[index]);
        if (index > 0) {
            const auto &start = path.points[index - 1];
            const auto &end = path.points[index];
            probe_points.push_back({(start.x + end.x) / 2.0, (start.y + end.y) / 2.0});
        }
    }

    auto min_distance_to_boundary = [&](const contour::Point &point) {
        double min_distance = std::numeric_limits<double>::infinity();
        for (const auto &segment : topology_segments) {
            min_distance = std::min(min_distance, distance_point_to_segment(point, segment.start, segment.end));
        }
        return min_distance;
    };

    std::vector<double> probe_distances;
    probe_distances.reserve(probe_points.size());
    for (const auto &point : probe_points) {
        probe_distances.push_back(min_distance_to_boundary(point));
    }
    if (!probe_distances.empty() && std::all_of(probe_distances.begin(), probe_distances.end(), [&](double distance) {
            return distance <= boundary_tolerance;
        })) {
        return true;
    }

    const double start_distance = min_distance_to_boundary(path.points.front());
    const double end_distance = min_distance_to_boundary(path.points.back());
    ExportBounds path_bounds;
    for (const auto &point : path.points) {
        extend_bounds(&path_bounds, point);
    }

    return start_distance <= endpoint_tolerance &&
           end_distance <= endpoint_tolerance &&
           std::all_of(probe_distances.begin(), probe_distances.end(), [&](double distance) {
               return distance <= relaxed_duplicate_tolerance;
           }) &&
           std::max(path_bounds.maxX - path_bounds.minX, path_bounds.maxY - path_bounds.minY) <= relaxed_duplicate_tolerance * 3.0 &&
           path_length(path.points) <= relaxed_duplicate_tolerance * 5.0;
}

bool is_closed_primitive(const Json &primitive) {
    if (!primitive.is_array() || primitive.empty() || !primitive[0].is_string()) {
        return false;
    }
    const auto type = primitive[0].get<std::string>();
    if (type == "P" || type == "LW") {
        return primitive.size() > 1 && common::semantic_contour::json_number(primitive[1], 0.0) != 0.0;
    }
    if (type == "C") {
        return true;
    }
    if (type == "E" && primitive.size() > 7) {
        const double sweep = std::abs(common::semantic_contour::json_number(primitive[7]) - common::semantic_contour::json_number(primitive[6]));
        const double fullTurn = 2.0 * kPi;
        return std::abs(std::fmod(sweep, fullTurn)) <= 1e-6 || std::abs(sweep - fullTurn) <= 1e-6;
    }
    return false;
}

double score_paths_against_bounding_box(const std::vector<ExportPath> &paths, const BoundingBox &boundingBox) {
    const auto bounds = bounds_for_paths(paths);
    if (!has_bounds(bounds) || boundingBox.width <= 0.0 || boundingBox.height <= 0.0) {
        return std::numeric_limits<double>::infinity();
    }
    const double width = std::max(bounds.maxX - bounds.minX, 1e-9);
    const double height = std::max(bounds.maxY - bounds.minY, 1e-9);
    return std::abs(width - boundingBox.width) / boundingBox.width +
           std::abs(height - boundingBox.height) / boundingBox.height;
}

std::optional<std::vector<ExportPath>> build_semantic_path_candidate(
    const Json &semanticGeometry,
    const BoundingBox &boundingBox,
    double lengthScale) {
    if (!semanticGeometry.is_object() || !semanticGeometry.contains("r") || !semanticGeometry["r"].is_array()) {
        return std::nullopt;
    }

    std::vector<ExportPath> paths;
    for (const auto &ring : semanticGeometry["r"]) {
        const bool isHole = ring.is_array()
            ? (ring.size() > 0 && common::semantic_contour::json_number(ring[0], 0.0) != 0.0)
            : ring.value("isHole", false);
        const Json primitives = ring.is_array()
            ? (ring.size() > 1 && ring[1].is_array() ? ring[1] : Json::array())
            : ring.value("primitives", Json::array());

        std::vector<contour::Point> ringPoints;
        bool inferredClosed = false;
        for (const auto &primitive : primitives) {
            std::string primitiveError;
            auto primitivePoints = common::semantic_contour::primitive_to_points(primitive, &primitiveError);
            if (!primitiveError.empty()) {
                return std::nullopt;
            }
            primitivePoints = scale_points(primitivePoints, lengthScale);
            for (const auto &point : primitivePoints) {
                common::semantic_contour::append_distinct_point(ringPoints, point);
            }
            inferredClosed = inferredClosed || is_closed_primitive(primitive);
        }

        if (ringPoints.empty()) {
            continue;
        }

        const std::optional<bool> explicitClosed = ring.is_object() && ring.contains("closed") && ring["closed"].is_boolean()
            ? std::optional<bool>{ring["closed"].get<bool>()}
            : std::nullopt;
        const bool closed = explicitClosed.has_value()
            ? *explicitClosed
            : (inferredClosed || (ringPoints.size() > 1 && common::semantic_contour::same_point(ringPoints.front(), ringPoints.back())));
        if (closed && ringPoints.size() > 2) {
            common::semantic_contour::close_ring(ringPoints);
        }
        paths.push_back({ringPoints, closed, isHole});
    }

    if (paths.empty()) {
        return std::nullopt;
    }
    if (boundingBox.width > 0.0 && boundingBox.height > 0.0 &&
        !std::isfinite(score_paths_against_bounding_box(paths, boundingBox))) {
        return std::nullopt;
    }
    return paths;
}

std::optional<std::vector<ExportPath>> decode_semantic_paths(const ContourGeometry &contourGeometry, bool preferTopology) {
    if (!contourGeometry.geometry.is_object()) {
        return std::nullopt;
    }

    Json geometry = contourGeometry.geometry;
    if (preferTopology && contourGeometry.geometry.contains("topology") && contourGeometry.geometry["topology"].is_object() &&
        contourGeometry.geometry["topology"].contains("r") && contourGeometry.geometry["topology"]["r"].is_array()) {
        for (auto it = contourGeometry.geometry["topology"].begin(); it != contourGeometry.geometry["topology"].end(); ++it) {
            geometry[it.key()] = it.value();
        }
    }

    const double quantizedLengthScale = std::pow(10.0, std::max(0.0, common::semantic_contour::json_number(geometry.value("q", Json{}), 3.0)));
    std::vector<double> candidates{quantizedLengthScale};
    if (std::abs(quantizedLengthScale - 1.0) > kGeometryTolerance) {
        candidates.push_back(1.0);
    }

    std::optional<std::vector<ExportPath>> bestPaths;
    double bestScore = std::numeric_limits<double>::infinity();
    for (const double candidateScale : candidates) {
        const auto candidate = build_semantic_path_candidate(geometry, contourGeometry.boundingBox, candidateScale);
        if (!candidate.has_value()) {
            continue;
        }
        const double score = score_paths_against_bounding_box(*candidate, contourGeometry.boundingBox);
        if (!bestPaths.has_value() || score < bestScore) {
            bestScore = score;
            bestPaths = candidate;
        }
    }
    return bestPaths;
}

std::vector<ExportPath> build_export_paths(const ContourGeometry &geometry, const Pose2D &pose, bool flipY = false) {
    std::vector<ExportPath> paths;

    if (const auto semanticPaths = decode_semantic_paths(geometry, true); semanticPaths.has_value()) {
        const auto datum = bounds_datum(bounds_for_paths(*semanticPaths));
        paths.reserve(semanticPaths->size());
        for (const auto &path : *semanticPaths) {
            paths.push_back(path);
        }

        if (const auto rawPaths = decode_semantic_paths(geometry, false); rawPaths.has_value()) {
            for (const auto &path : *rawPaths) {
                if (!path.closed && has_visible_path_extent(path) && !path_covered_by_topology_boundary(path, paths)) {
                    paths.push_back(path);
                }
            }
        }

        std::vector<ExportPath> transformed;
        transformed.reserve(paths.size());
        for (const auto &path : paths) {
            transformed.push_back({transform_source_points(path.points, pose, datum, flipY), path.closed, path.isHole});
        }
        return transformed;
    }

    if (!geometry.outerContours.empty()) {
        const auto datum = bounds_datum(bounds_for_loops(geometry.outerContours));
        for (const auto &loop : geometry.outerContours) {
            paths.push_back({transform_source_points(loop, pose, datum, flipY), true, false});
        }
        for (const auto &loop : geometry.holes) {
            paths.push_back({transform_source_points(loop, pose, datum, flipY), true, true});
        }
    }

    return paths;
}

std::filesystem::path artifact_root_for(const TaskContext &context, const SheetResult &sheet) {
    return std::filesystem::temp_directory_path() / "NestingAlgo" / "task_artifacts" / context.taskId / sheet.sheetNo;
}

bool write_text_file(const std::filesystem::path &path, const std::string &content, std::string *error) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        assign_error(error, "failed to create artifact directory: " + path.parent_path().string());
        return false;
    }

    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
        assign_error(error, "failed to open artifact file: " + path.string());
        return false;
    }
    output << content;
    if (!output.good()) {
        assign_error(error, "failed to write artifact file: " + path.string());
        return false;
    }
    return true;
}

void append_dxf_pair(std::ostringstream &dxf, int code, const char *value) {
    dxf << code << "\r\n" << value << "\r\n";
}

void append_dxf_pair(std::ostringstream &dxf, int code, int value) {
    dxf << code << "\r\n" << value << "\r\n";
}

void append_dxf_pair(std::ostringstream &dxf, int code, double value) {
    dxf << code << "\r\n" << value << "\r\n";
}

void append_dxf_header(std::ostringstream &dxf, double boardLength, double boardWidth, bool hasSourceCurves) {
    append_dxf_pair(dxf, 0, "SECTION");
    append_dxf_pair(dxf, 2, "HEADER");
    append_dxf_pair(dxf, 9, "$ACADVER");
    append_dxf_pair(dxf, 1, hasSourceCurves ? "AC1015" : "AC1009");
    append_dxf_pair(dxf, 9, "$INSUNITS");
    append_dxf_pair(dxf, 70, 4);
    append_dxf_pair(dxf, 9, "$EXTMIN");
    append_dxf_pair(dxf, 10, 0.0);
    append_dxf_pair(dxf, 20, 0.0);
    append_dxf_pair(dxf, 30, 0.0);
    append_dxf_pair(dxf, 9, "$EXTMAX");
    append_dxf_pair(dxf, 10, boardLength);
    append_dxf_pair(dxf, 20, boardWidth);
    append_dxf_pair(dxf, 30, 0.0);
    append_dxf_pair(dxf, 9, "$LIMMIN");
    append_dxf_pair(dxf, 10, 0.0);
    append_dxf_pair(dxf, 20, 0.0);
    append_dxf_pair(dxf, 9, "$LIMMAX");
    append_dxf_pair(dxf, 10, boardLength);
    append_dxf_pair(dxf, 20, boardWidth);
    append_dxf_pair(dxf, 0, "ENDSEC");
}

void append_ltype_record(std::ostringstream &dxf, const char *name, bool modern) {
    append_dxf_pair(dxf, 0, "LTYPE");
    if (modern) {
        append_dxf_pair(dxf, 100, "AcDbSymbolTableRecord");
        append_dxf_pair(dxf, 100, "AcDbLinetypeTableRecord");
    }
    append_dxf_pair(dxf, 2, name);
    append_dxf_pair(dxf, 70, 0);
    append_dxf_pair(dxf, 3, "Solid line");
    append_dxf_pair(dxf, 72, 65);
    append_dxf_pair(dxf, 73, 0);
    append_dxf_pair(dxf, 40, 0.0);
}

void append_layer_record(std::ostringstream &dxf, const char *name, int color, bool modern) {
    append_dxf_pair(dxf, 0, "LAYER");
    if (modern) {
        append_dxf_pair(dxf, 100, "AcDbSymbolTableRecord");
        append_dxf_pair(dxf, 100, "AcDbLayerTableRecord");
    }
    append_dxf_pair(dxf, 2, name);
    append_dxf_pair(dxf, 70, 0);
    append_dxf_pair(dxf, 62, color);
    append_dxf_pair(dxf, 6, "CONTINUOUS");
}

void append_dxf_tables(std::ostringstream &dxf, bool modern) {
    append_dxf_pair(dxf, 0, "SECTION");
    append_dxf_pair(dxf, 2, "TABLES");

    append_dxf_pair(dxf, 0, "TABLE");
    append_dxf_pair(dxf, 2, "LTYPE");
    if (modern) {
        append_dxf_pair(dxf, 5, "1");
        append_dxf_pair(dxf, 100, "AcDbSymbolTable");
    }
    append_dxf_pair(dxf, 70, 1);
    append_ltype_record(dxf, "CONTINUOUS", modern);
    append_dxf_pair(dxf, 0, "ENDTAB");

    append_dxf_pair(dxf, 0, "TABLE");
    append_dxf_pair(dxf, 2, "LAYER");
    if (modern) {
        append_dxf_pair(dxf, 5, "F0");
        append_dxf_pair(dxf, 100, "AcDbSymbolTable");
    }
    append_dxf_pair(dxf, 70, 6);
    append_layer_record(dxf, "0", 7, modern);
    append_layer_record(dxf, "BOARD", 5, modern);
    append_layer_record(dxf, "PART_FRONT", 3, modern);
    append_layer_record(dxf, "PART_BACK", 4, modern);
    append_layer_record(dxf, "HOLE_FRONT", 1, modern);
    append_layer_record(dxf, "HOLE_BACK", 2, modern);
    append_dxf_pair(dxf, 0, "ENDTAB");

    append_dxf_pair(dxf, 0, "ENDSEC");
}

void append_polyline(std::ostringstream &dxf, const ExportPath &path, const char *layer, bool modern) {
    const auto &loop = path.points;
    if (loop.empty()) {
        return;
    }
    const bool closed = path.closed ||
        (loop.size() > 1 && common::semantic_contour::same_point(loop.front(), loop.back()));
    const std::size_t pointCount = loop.size();
    if (modern) {
        append_dxf_pair(dxf, 0, "LWPOLYLINE");
        append_dxf_pair(dxf, 100, "AcDbEntity");
        append_dxf_pair(dxf, 8, layer);
        append_dxf_pair(dxf, 100, "AcDbPolyline");
        append_dxf_pair(dxf, 90, static_cast<int>(pointCount));
        append_dxf_pair(dxf, 70, closed ? 1 : 0);
        for (const auto &p : loop) {
            append_dxf_pair(dxf, 10, p.x);
            append_dxf_pair(dxf, 20, p.y);
        }
        return;
    }

    append_dxf_pair(dxf, 0, "POLYLINE");
    append_dxf_pair(dxf, 8, layer);
    append_dxf_pair(dxf, 66, 1);
    append_dxf_pair(dxf, 70, closed ? 1 : 0);
    append_dxf_pair(dxf, 10, 0.0);
    append_dxf_pair(dxf, 20, 0.0);
    append_dxf_pair(dxf, 30, 0.0);
    for (std::size_t index = 0; index < pointCount; ++index) {
        append_dxf_pair(dxf, 0, "VERTEX");
        append_dxf_pair(dxf, 8, layer);
        append_dxf_pair(dxf, 70, 32);
        append_dxf_pair(dxf, 10, loop[index].x);
        append_dxf_pair(dxf, 20, loop[index].y);
        append_dxf_pair(dxf, 30, 0.0);
    }
    append_dxf_pair(dxf, 0, "SEQEND");
    append_dxf_pair(dxf, 8, layer);
}

// Source rings are unquantized DXF coordinates. Only the placement is applied.
bool append_source_curves(std::ostringstream &dxf, const ContourGeometry &geometry,
                          const Pose2D &pose, bool back) {
    const auto topology = decode_semantic_paths(geometry, true);
    if (!topology) return false;
    const auto datum = bounds_datum(bounds_for_paths(*topology));
    auto placed = [&](double x, double y) { return transform_source_point({x, y}, pose, datum, back); };
    auto point = [&](int code, const contour::Point &p) {
        append_dxf_pair(dxf, code, p.x);
        append_dxf_pair(dxf, code + 10, p.y);
        append_dxf_pair(dxf, code + 20, 0.0);
    };
    for (const auto &ring : geometry.geometry.at("sourceRings")) {
        const char *layer = ring.at("isHole").get<bool>() ? (back ? "HOLE_BACK" : "HOLE_FRONT")
                                                          : (back ? "PART_BACK" : "PART_FRONT");
        auto entity = [&](const char *type, const char *subclass) {
            append_dxf_pair(dxf, 0, type);
            append_dxf_pair(dxf, 100, "AcDbEntity");
            append_dxf_pair(dxf, 8, layer);
            append_dxf_pair(dxf, 100, subclass);
        };
        for (const auto &p : ring.at("primitives")) {
            const auto tag = p.at(0).get<std::string>();
            if (tag == "L") {
                entity("LINE", "AcDbLine");
                point(10, placed(p.at(1), p.at(2)));
                point(11, placed(p.at(3), p.at(4)));
            } else if (tag == "C" || tag == "A") {
                entity(tag == "C" ? "CIRCLE" : "ARC", "AcDbCircle");
                point(10, placed(p.at(1), p.at(2)));
                append_dxf_pair(dxf, 40, p.at(3).get<double>());
                if (tag == "A") {
                    double start = p.at(4), end = p.at(5);
                    if (back) {
                        std::swap(start, end);
                        start = -start;
                        end = -end;
                    }
                    append_dxf_pair(dxf, 100, "AcDbArc");
                    append_dxf_pair(dxf, 50, normalize_rotation(start + pose.rotation));
                    append_dxf_pair(dxf, 51, normalize_rotation(end + pose.rotation));
                }
            } else if (tag == "E") {
                entity("ELLIPSE", "AcDbEllipse");
                point(10, placed(p.at(1), p.at(2)));
                const double axisY = p.at(4);
                point(11, rotate_point({p.at(3), back ? -axisY : axisY}, pose.rotation));
                append_dxf_pair(dxf, 40, p.at(5).get<double>());
                append_dxf_pair(dxf, 41, p.at(6).get<double>());
                append_dxf_pair(dxf, 42, p.at(7).get<double>());
                append_dxf_pair(dxf, 210, 0.0);
                append_dxf_pair(dxf, 220, 0.0);
                append_dxf_pair(dxf, 230, back ? -1.0 : 1.0);
            } else if (tag == "S") {
                entity("SPLINE", "AcDbSpline");
                const auto &control = p.at(3), &knots = p.at(4), &weights = p.at(5);
                append_dxf_pair(dxf, 70, p.at(6).get<int>());
                append_dxf_pair(dxf, 71, p.at(1).get<int>());
                append_dxf_pair(dxf, 72, static_cast<int>(knots.size()));
                append_dxf_pair(dxf, 73, static_cast<int>(control.size() / 2));
                append_dxf_pair(dxf, 74, 0);
                for (const auto &k : knots) append_dxf_pair(dxf, 40, k.get<double>());
                for (const auto &w : weights) append_dxf_pair(dxf, 41, w.get<double>());
                for (std::size_t i = 0; i < control.size(); i += 2) point(10, placed(control.at(i), control.at(i + 1)));
            } else if (tag == "LW" || tag == "P") {
                entity("LWPOLYLINE", "AcDbPolyline");
                const auto &vertices = p.at(2);
                const std::size_t stride = tag == "LW" ? 3 : 2;
                append_dxf_pair(dxf, 90, static_cast<int>(vertices.size() / stride));
                append_dxf_pair(dxf, 70, p.at(1).get<int>());
                for (std::size_t i = 0; i < vertices.size(); i += stride) {
                    const auto v = placed(vertices.at(i), vertices.at(i + 1));
                    append_dxf_pair(dxf, 10, v.x);
                    append_dxf_pair(dxf, 20, v.y);
                    if (stride == 3) append_dxf_pair(dxf, 42, vertices.at(i + 2).get<double>() * (back ? -1 : 1));
                }
            } else {
                return false;
            }
        }
    }
    return true;
}

std::string build_sheet_dxf(const TaskContext &context, const SheetResult &sheet, const char *side, std::string *error) {
    std::ostringstream dxf;
    const double boardLength = std::max(sheet.length, 1.0);
    const double boardWidth = std::max(sheet.width, 1.0);
    const bool hasSourceCurves = std::any_of(sheet.parts.begin(), sheet.parts.end(), [&](const auto &part) {
        const auto it = context.contourRecords.find(part.contour_id);
        return it != context.contourRecords.end() && it->second.geometry.contains("sourceRings");
    });
    if (hasSourceCurves) dxf << std::setprecision(std::numeric_limits<double>::max_digits10);
    append_dxf_header(dxf, boardLength, boardWidth, hasSourceCurves);
    append_dxf_tables(dxf, hasSourceCurves);
    append_dxf_pair(dxf, 0, "SECTION");
    append_dxf_pair(dxf, 2, "ENTITIES");

    std::vector<contour::Point> border = {
        {0.0, 0.0},
        {boardLength, 0.0},
        {boardLength, boardWidth},
        {0.0, boardWidth},
        {0.0, 0.0},
    };
    append_polyline(dxf, {border, true, false}, "BOARD", hasSourceCurves);

    const bool isBack = std::string(side) == "back";
    for (const auto &part : sheet.parts) {
        const auto geometryIt = context.contourRecords.find(part.contour_id);
        if (geometryIt == context.contourRecords.end()) {
            if (error != nullptr) {
                *error = "missing contour geometry for artifact export: " + part.contour_id;
            }
            return {};
        }

        const auto &geometry = geometryIt->second;
        const auto &pose = isBack ? part.back : part.front;
        if (geometry.geometry.contains("sourceRings")) {
            if (!append_source_curves(dxf, geometry, pose, isBack)) {
                assign_error(error, "cannot export source curves: " + part.contour_id);
                return {};
            }
            continue;
        }
        for (const auto &path : build_export_paths(geometry, pose, isBack)) {
            append_polyline(
                dxf,
                path,
                path.isHole ? (isBack ? "HOLE_BACK" : "HOLE_FRONT") : (isBack ? "PART_BACK" : "PART_FRONT"), hasSourceCurves);
        }
    }

    append_dxf_pair(dxf, 0, "ENDSEC");
    append_dxf_pair(dxf, 0, "EOF");
    return dxf.str();
}

void append_artifact_descriptor(
    const SheetResult &sheet,
    const char *side,
    const char *format,
    const char *contentType,
    const std::filesystem::path &path,
    std::vector<SheetArtifactDescriptor> *artifacts) {
    SheetArtifactDescriptor descriptor;
    descriptor.sheetId = sheet.sheetId;
    descriptor.sheetNo = sheet.sheetNo;
    descriptor.side = side;
    descriptor.format = format;
    descriptor.localPath = path.lexically_normal().string();
    descriptor.contentType = contentType;
    artifacts->push_back(std::move(descriptor));
}

}  // namespace

bool export_sheet_artifacts(
    const TaskContext &context,
    const SheetResult &sheet,
    const SheetPreviewSvg &preview,
    std::vector<SheetArtifactDescriptor> *artifacts,
    std::string *error) {
    if (artifacts == nullptr) {
        assign_error(error, "artifacts output is null");
        return false;
    }

    const auto artifactRoot = artifact_root_for(context, sheet);
    const auto frontSvgPath = artifactRoot / "front.svg";
    const auto backSvgPath = artifactRoot / "back.svg";
    const auto frontDxfPath = artifactRoot / "front.dxf";
    const auto backDxfPath = artifactRoot / "back.dxf";

    const auto frontDxf = build_sheet_dxf(context, sheet, "front", error);
    if (frontDxf.empty()) {
        return false;
    }
    const auto backDxf = build_sheet_dxf(context, sheet, "back", error);
    if (backDxf.empty()) {
        return false;
    }

    if (!write_text_file(frontSvgPath, preview.front, error) ||
        !write_text_file(backSvgPath, preview.back, error) ||
        !write_text_file(frontDxfPath, frontDxf, error) ||
        !write_text_file(backDxfPath, backDxf, error)) {
        return false;
    }

    append_artifact_descriptor(sheet, "front", "svg", "image/svg+xml", frontSvgPath, artifacts);
    append_artifact_descriptor(sheet, "back", "svg", "image/svg+xml", backSvgPath, artifacts);
    append_artifact_descriptor(sheet, "front", "dxf", "application/dxf", frontDxfPath, artifacts);
    append_artifact_descriptor(sheet, "back", "dxf", "application/dxf", backDxfPath, artifacts);
    return true;
}

}  // namespace projection