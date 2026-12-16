#include "contour_normalizer.h"
#include "dxf_parser_adapter.h"
#include "entity_dedup.h"
#include "entity_gap_close.h"
#include "entity_intersect_truncate.h"
#include "semantic_contour_utils.h"
#include "topology_builder.h"

#include "../common/core/svgnest_preprocessor.h"
#include "../projection/sheet_artifact_export.h"
#include "../projection/svg_preview.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using Json = nlohmann::ordered_json;

struct RoundtripPath {
    std::vector<contour::Point> points;
    bool closed = false;
    bool is_hole = false;
    std::string layer;
    std::string source;
};

struct Bounds {
    double min_x = std::numeric_limits<double>::max();
    double min_y = std::numeric_limits<double>::max();
    double max_x = std::numeric_limits<double>::lowest();
    double max_y = std::numeric_limits<double>::lowest();
};

std::filesystem::path path_from_utf8(const std::string &text) {
#ifdef _WIN32
#if defined(__cpp_lib_char8_t)
    return std::filesystem::path(reinterpret_cast<const char8_t *>(text.c_str()));
#else
    return std::filesystem::u8path(text);
#endif
#else
    return std::filesystem::path(text);
#endif
}

std::string read_text_file(const std::filesystem::path &path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

void append_dxf_pair(std::ostringstream &dxf, int code, const char *value) {
    dxf << code << "\r\n" << value << "\r\n";
}

void append_dxf_pair(std::ostringstream &dxf, int code, const std::string &value) {
    dxf << code << "\r\n" << value << "\r\n";
}

void append_dxf_pair(std::ostringstream &dxf, int code, int value) {
    dxf << code << "\r\n" << value << "\r\n";
}

void append_dxf_pair(std::ostringstream &dxf, int code, double value) {
    dxf << code << "\r\n" << value << "\r\n";
}

void append_dxf_header(std::ostringstream &dxf) {
    append_dxf_pair(dxf, 0, "SECTION");
    append_dxf_pair(dxf, 2, "HEADER");
    append_dxf_pair(dxf, 9, "$ACADVER");
    append_dxf_pair(dxf, 1, "AC1009");
    append_dxf_pair(dxf, 0, "ENDSEC");
}

void append_layer_record(std::ostringstream &dxf, const std::string &name, int color) {
    append_dxf_pair(dxf, 0, "LAYER");
    append_dxf_pair(dxf, 2, name);
    append_dxf_pair(dxf, 70, 0);
    append_dxf_pair(dxf, 62, color);
    append_dxf_pair(dxf, 6, "CONTINUOUS");
}

void append_dxf_tables(std::ostringstream &dxf, const std::vector<std::string> &layers) {
    append_dxf_pair(dxf, 0, "SECTION");
    append_dxf_pair(dxf, 2, "TABLES");
    append_dxf_pair(dxf, 0, "TABLE");
    append_dxf_pair(dxf, 2, "LTYPE");
    append_dxf_pair(dxf, 70, 1);
    append_dxf_pair(dxf, 0, "LTYPE");
    append_dxf_pair(dxf, 2, "CONTINUOUS");
    append_dxf_pair(dxf, 70, 0);
    append_dxf_pair(dxf, 3, "Solid line");
    append_dxf_pair(dxf, 72, 65);
    append_dxf_pair(dxf, 73, 0);
    append_dxf_pair(dxf, 40, 0.0);
    append_dxf_pair(dxf, 0, "ENDTAB");

    append_dxf_pair(dxf, 0, "TABLE");
    append_dxf_pair(dxf, 2, "LAYER");
    append_dxf_pair(dxf, 70, static_cast<int>(layers.size()));
    int color = 1;
    for (const auto &layer : layers) {
        append_layer_record(dxf, layer, color);
        color = color % 7 + 1;
    }
    append_dxf_pair(dxf, 0, "ENDTAB");
    append_dxf_pair(dxf, 0, "ENDSEC");
}

void append_polyline(std::ostringstream &dxf, const std::vector<contour::Point> &vertices, bool closed, const std::string &layer) {
    if (vertices.empty()) {
        return;
    }
    append_dxf_pair(dxf, 0, "POLYLINE");
    append_dxf_pair(dxf, 8, layer.empty() ? "0" : layer);
    append_dxf_pair(dxf, 66, 1);
    append_dxf_pair(dxf, 70, closed ? 1 : 0);
    append_dxf_pair(dxf, 10, 0.0);
    append_dxf_pair(dxf, 20, 0.0);
    append_dxf_pair(dxf, 30, 0.0);
    for (const auto &pt : vertices) {
        append_dxf_pair(dxf, 0, "VERTEX");
        append_dxf_pair(dxf, 8, layer.empty() ? "0" : layer);
        append_dxf_pair(dxf, 70, 32);
        append_dxf_pair(dxf, 10, pt.x);
        append_dxf_pair(dxf, 20, pt.y);
        append_dxf_pair(dxf, 30, 0.0);
    }
    append_dxf_pair(dxf, 0, "SEQEND");
    append_dxf_pair(dxf, 8, layer.empty() ? "0" : layer);
}

bool write_direct_dxf(const std::filesystem::path &path, const std::vector<contour::ParsedContourPath> &paths) {
    std::vector<std::string> layers;
    for (const auto &entry : paths) {
        const auto layer = entry.polyline.layer.empty() ? std::string("0") : entry.polyline.layer;
        if (std::find(layers.begin(), layers.end(), layer) == layers.end()) {
            layers.push_back(layer);
        }
    }
    if (layers.empty()) {
        layers.push_back("0");
    }

    std::ostringstream dxf;
    append_dxf_header(dxf);
    append_dxf_tables(dxf, layers);
    append_dxf_pair(dxf, 0, "SECTION");
    append_dxf_pair(dxf, 2, "ENTITIES");
    for (const auto &entry : paths) {
        const auto &vertices = entry.polyline.vertices;
        const bool closed = vertices.size() > 1 && common::semantic_contour::same_point(vertices.front(), vertices.back());
        append_polyline(dxf, vertices, closed, entry.polyline.layer.empty() ? "0" : entry.polyline.layer);
    }
    append_dxf_pair(dxf, 0, "ENDSEC");
    append_dxf_pair(dxf, 0, "EOF");

    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << dxf.str();
    return output.good();
}

void extend_bounds(Bounds *bounds, const contour::Point &point) {
    bounds->min_x = std::min(bounds->min_x, point.x);
    bounds->min_y = std::min(bounds->min_y, point.y);
    bounds->max_x = std::max(bounds->max_x, point.x);
    bounds->max_y = std::max(bounds->max_y, point.y);
}

bool has_bounds(const Bounds &bounds) {
    return bounds.min_x <= bounds.max_x && bounds.min_y <= bounds.max_y;
}

Bounds bounds_for_paths(const std::vector<RoundtripPath> &paths) {
    Bounds bounds;
    for (const auto &path : paths) {
        for (const auto &point : path.points) {
            extend_bounds(&bounds, point);
        }
    }
    return bounds;
}

double path_length(const std::vector<contour::Point> &points) {
    double length = 0.0;
    for (std::size_t index = 1; index < points.size(); ++index) {
        length += std::hypot(points[index].x - points[index - 1].x, points[index].y - points[index - 1].y);
    }
    return length;
}

double distance_point_to_segment(const contour::Point &point, const contour::Point &start, const contour::Point &end) {
    const double dx = end.x - start.x;
    const double dy = end.y - start.y;
    const double length_sq = dx * dx + dy * dy;
    if (length_sq <= 1e-18) {
        return std::hypot(point.x - start.x, point.y - start.y);
    }
    const double t = std::max(0.0, std::min(1.0, ((point.x - start.x) * dx + (point.y - start.y) * dy) / length_sq));
    return std::hypot(point.x - (start.x + dx * t), point.y - (start.y + dy * t));
}

bool path_covered_by_topology_boundary(const RoundtripPath &path, const std::vector<RoundtripPath> &topology_paths) {
    if (path.closed || path.points.size() < 2) {
        return false;
    }
    std::vector<std::pair<contour::Point, contour::Point>> segments;
    for (const auto &topology_path : topology_paths) {
        if (!topology_path.closed || topology_path.points.size() < 2) {
            continue;
        }
        for (std::size_t index = 1; index < topology_path.points.size(); ++index) {
            segments.push_back({topology_path.points[index - 1], topology_path.points[index]});
        }
    }
    if (segments.empty()) {
        return false;
    }

    const auto bounds = bounds_for_paths(topology_paths);
    const double min_dimension = has_bounds(bounds) ? std::min(bounds.max_x - bounds.min_x, bounds.max_y - bounds.min_y) : 0.0;
    const double boundary_tolerance = std::max(0.15, std::min(0.35, std::max(min_dimension * 0.01, 0.15)));
    const double endpoint_tolerance = std::max(0.15, boundary_tolerance * 0.75);
    const double relaxed_duplicate_tolerance = std::max(0.9, std::min(1.1, boundary_tolerance * 3.5));

    auto min_distance_to_boundary = [&](const contour::Point &point) {
        double distance = std::numeric_limits<double>::infinity();
        for (const auto &segment : segments) {
            distance = std::min(distance, distance_point_to_segment(point, segment.first, segment.second));
        }
        return distance;
    };

    std::vector<double> probe_distances;
    for (std::size_t index = 0; index < path.points.size(); ++index) {
        probe_distances.push_back(min_distance_to_boundary(path.points[index]));
        if (index > 0) {
            probe_distances.push_back(min_distance_to_boundary({
                (path.points[index - 1].x + path.points[index].x) / 2.0,
                (path.points[index - 1].y + path.points[index].y) / 2.0,
            }));
        }
    }
    if (!probe_distances.empty() && std::all_of(probe_distances.begin(), probe_distances.end(), [&](double distance) {
            return distance <= boundary_tolerance;
        })) {
        return true;
    }

    Bounds path_bounds;
    for (const auto &point : path.points) {
        extend_bounds(&path_bounds, point);
    }
    return min_distance_to_boundary(path.points.front()) <= endpoint_tolerance &&
           min_distance_to_boundary(path.points.back()) <= endpoint_tolerance &&
           std::all_of(probe_distances.begin(), probe_distances.end(), [&](double distance) {
               return distance <= relaxed_duplicate_tolerance;
           }) &&
           std::max(path_bounds.max_x - path_bounds.min_x, path_bounds.max_y - path_bounds.min_y) <= relaxed_duplicate_tolerance * 3.0 &&
           path_length(path.points) <= relaxed_duplicate_tolerance * 5.0;
}

Json build_raw_geometry(const std::vector<contour::ParsedContourPath> &paths, const Json &topology_geometry) {
    std::unordered_map<std::string, bool> topology_hole_map;
    auto round_key = [](double value) { return std::to_string(std::llround(value * 1000.0)); };

    if (topology_geometry.is_object() && topology_geometry.contains("r") && topology_geometry["r"].is_array()) {
        for (const auto &ring : topology_geometry["r"]) {
            if (!ring.is_object() || !ring.contains("primitives") || !ring["primitives"].is_array()) {
                continue;
            }
            const bool is_hole = ring.value("isHole", false);
            for (const auto &primitive : ring["primitives"]) {
                if (primitive.is_array() && primitive.size() >= 3 && primitive[0].is_string() &&
                    primitive[0].get<std::string>() == "P" && primitive[2].is_array() && primitive[2].size() >= 2) {
                    topology_hole_map[round_key(primitive[2][0].get<double>()) + "," + round_key(primitive[2][1].get<double>())] = is_hole;
                    break;
                }
            }
        }
    }

    Json geometry = Json::object();
    geometry["v"] = 1;
    geometry["q"] = 3;
    geometry["qa"] = 3;
    geometry["r"] = Json::array();
    for (const auto &path : paths) {
        if (!path.primitives.is_array() || path.primitives.empty()) {
            continue;
        }
        Json ring = Json::object();
        bool is_hole = false;
        if (!path.polyline.vertices.empty()) {
            const auto &first = path.polyline.vertices.front();
            const auto it = topology_hole_map.find(round_key(first.x) + "," + round_key(first.y));
            if (it != topology_hole_map.end()) {
                is_hole = it->second;
            }
        }
        ring["isHole"] = is_hole;
        ring["closed"] = path.polyline.vertices.size() > 1 &&
                         common::semantic_contour::same_point(path.polyline.vertices.front(), path.polyline.vertices.back());
        if (!path.polyline.layer.empty()) {
            ring["layer"] = path.polyline.layer;
        }
        ring["primitives"] = path.primitives;
        geometry["r"].push_back(std::move(ring));
    }
    if (topology_geometry.is_object()) {
        geometry["topology"] = topology_geometry;
    }
    return geometry;
}

std::vector<RoundtripPath> decode_paths_from_geometry(Json geometry) {
    std::vector<RoundtripPath> paths;
    if (!geometry.is_object() || !geometry.contains("r") || !geometry["r"].is_array()) {
        return paths;
    }
    for (const auto &ring : geometry["r"]) {
        const bool is_hole = ring.is_array() ? (ring.size() > 0 && common::semantic_contour::json_number(ring[0]) != 0.0) : ring.value("isHole", false);
        const Json primitives = ring.is_array() ? (ring.size() > 1 && ring[1].is_array() ? ring[1] : Json::array()) : ring.value("primitives", Json::array());
        std::vector<contour::Point> points;
        for (const auto &primitive : primitives) {
            std::string primitive_error;
            const auto primitive_points = common::semantic_contour::primitive_to_points(primitive, &primitive_error);
            if (!primitive_error.empty()) {
                std::cerr << "primitive decode warning: " << primitive_error << '\n';
                continue;
            }
            for (const auto &point : primitive_points) {
                common::semantic_contour::append_distinct_point(points, point);
            }
        }
        if (points.empty()) {
            continue;
        }
        const bool explicit_closed = ring.is_object() && ring.contains("closed") && ring["closed"].is_boolean()
            ? ring["closed"].get<bool>()
            : (points.size() > 1 && common::semantic_contour::same_point(points.front(), points.back()));
        if (explicit_closed) {
            common::semantic_contour::close_ring(points);
        }
        RoundtripPath path;
        path.points = std::move(points);
        path.closed = explicit_closed;
        path.is_hole = is_hole;
        path.layer = ring.is_object() ? ring.value("layer", std::string{}) : std::string{};
        paths.push_back(std::move(path));
    }
    return paths;
}

std::vector<RoundtripPath> decode_current_export_paths(const Json &geometry, std::size_t *raw_open_added, std::size_t *raw_open_suppressed) {
    Json topology_geometry = geometry;
    if (geometry.is_object() && geometry.contains("topology") && geometry["topology"].is_object() &&
        geometry["topology"].contains("r") && geometry["topology"]["r"].is_array()) {
        for (auto it = geometry["topology"].begin(); it != geometry["topology"].end(); ++it) {
            topology_geometry[it.key()] = it.value();
        }
    }

    auto topology_paths = decode_paths_from_geometry(topology_geometry);
    for (auto &path : topology_paths) {
        path.source = "topology";
    }

    auto raw_paths = decode_paths_from_geometry(geometry);
    for (const auto &path : raw_paths) {
        if (path.closed || path.points.size() < 2 || path_length(path.points) <= 1e-9) {
            continue;
        }
        if (path_covered_by_topology_boundary(path, topology_paths)) {
            if (raw_open_suppressed != nullptr) {
                ++*raw_open_suppressed;
            }
            continue;
        }
        auto copy = path;
        copy.source = "raw_open";
        topology_paths.push_back(std::move(copy));
        if (raw_open_added != nullptr) {
            ++*raw_open_added;
        }
    }
    return topology_paths;
}

bool write_roundtrip_dxf(const std::filesystem::path &path, const std::vector<RoundtripPath> &paths) {
    std::vector<std::string> layers{"TOPOLOGY", "TOPOLOGY_HOLE", "RAW_OPEN"};
    std::ostringstream dxf;
    append_dxf_header(dxf);
    append_dxf_tables(dxf, layers);
    append_dxf_pair(dxf, 0, "SECTION");
    append_dxf_pair(dxf, 2, "ENTITIES");
    for (const auto &path_entry : paths) {
        std::string layer = path_entry.source == "raw_open" ? "RAW_OPEN" : (path_entry.is_hole ? "TOPOLOGY_HOLE" : "TOPOLOGY");
        append_polyline(dxf, path_entry.points, path_entry.closed, layer);
    }
    append_dxf_pair(dxf, 0, "ENDSEC");
    append_dxf_pair(dxf, 0, "EOF");

    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << dxf.str();
    return output.good();
}

bool copy_file_to(const std::filesystem::path &source, const std::filesystem::path &target) {
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
        return false;
    }
    std::filesystem::copy_file(source, target, std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}

bool export_production_artifacts(
    const std::string &contour_id,
    const common::ContourGeometry &geometry,
    const std::filesystem::path &output_dir,
    std::vector<nesting::SheetArtifactDescriptor> *artifacts,
    std::string *error) {
    nesting::TaskContext context;
    context.taskId = "semantic_roundtrip_2607030037_production";
    context.contourRecords.emplace(contour_id, geometry);

    nesting::SheetResult sheet;
    sheet.sheetId = "semantic-roundtrip-sheet";
    sheet.sheetNo = "S001";
    sheet.sizeType = "debug";
    sheet.materialCode = "debug";
    sheet.length = std::max(geometry.boundingBox.width + 40.0, 100.0);
    sheet.width = std::max(geometry.boundingBox.height + 40.0, 100.0);
    sheet.height = 1.0;
    sheet.thickness = 1.0;
    sheet.partCount = 1;

    nesting::PartPlacement part;
    part.sheetNo = sheet.sheetNo;
    part.morder_no = "2607030037";
    part.sortnumber = 1;
    part.processing_sequence = 1;
    part.contour_id = contour_id;
    part.front = {20.0, 20.0, 0.0};
    part.back = {20.0, sheet.width - 20.0, 0.0};
    sheet.parts.push_back(std::move(part));

    auto preview = projection::build_sheet_preview_svg_pair(context, sheet);
    std::vector<nesting::SheetArtifactDescriptor> generated;
    if (!projection::export_sheet_artifacts(context, sheet, preview, &generated, error)) {
        return false;
    }

    for (auto artifact : generated) {
        const auto source = std::filesystem::path(artifact.localPath);
        const auto target = output_dir / ("production_" + artifact.side + "." + artifact.format);
        if (!copy_file_to(source, target)) {
            if (error != nullptr) {
                *error = "failed to copy production artifact: " + source.string();
            }
            return false;
        }
        artifact.localPath = target.lexically_normal().string();
        if (artifacts != nullptr) {
            artifacts->push_back(std::move(artifact));
        }
    }
    return true;
}

}  // namespace

int main(int argc, char *argv[]) {
    const auto input_path = argc >= 2 ? path_from_utf8(argv[1]) : path_from_utf8("dxf/2607030037.dxf");
    const auto output_dir = argc >= 3 ? path_from_utf8(argv[2]) : path_from_utf8("dxf/temp/semantic_roundtrip_2607030037");

    const auto source = read_text_file(input_path);
    if (source.empty()) {
        std::cerr << "failed to read input dxf: " << input_path << '\n';
        return 1;
    }

    std::string error;
    auto paths = contour::parse_dxf(source, &error);
    if (!error.empty() || paths.empty()) {
        std::cerr << "parse_dxf failed: " << error << '\n';
        return 1;
    }
    const auto parsed_count = paths.size();

    contour::EntityDedupStats dedup1;
    contour::EntityIntersectStats intersect;
    contour::EntityDedupStats dedup2;
    contour::GapCloseStats gap;
    paths = contour::close_gaps_in_paths(paths, {}, &gap);
    contour::EntityDedupConfig initial_dedup_config;
    initial_dedup_config.merge_collinear_overlap = false;
    paths = contour::dedup_contour_paths(paths, initial_dedup_config, &dedup1);
    paths = contour::intersect_truncate_paths(paths, {}, &intersect);
    paths = contour::dedup_contour_paths(paths, {}, &dedup2);

    auto topology = contour::build_topology(paths);
    auto document = contour::normalize_document(std::move(topology));
    document.geometry = build_raw_geometry(paths, document.geometry);

    common::ContourGeometry contour_geometry;
    const std::string contour_id = "2607030037";
    if (!common::preprocess_contour_with_svgnest(document, contour_id, &contour_geometry)) {
        std::cerr << "preprocess_contour_with_svgnest failed for production artifact test\n";
        return 1;
    }

    std::size_t raw_open_added = 0;
    std::size_t raw_open_suppressed = 0;
    const auto roundtrip_paths = decode_current_export_paths(document.geometry, &raw_open_added, &raw_open_suppressed);

    const auto direct_path = output_dir / "2607030037_preprocessed_direct.dxf";
    const auto roundtrip_path = output_dir / "2607030037_semantic_roundtrip.dxf";
    const auto geometry_path = output_dir / "2607030037_geometry.json";
    if (!write_direct_dxf(direct_path, paths) || !write_roundtrip_dxf(roundtrip_path, roundtrip_paths)) {
        std::cerr << "failed to write output dxf files\n";
        return 1;
    }
    std::vector<nesting::SheetArtifactDescriptor> production_artifacts;
    std::string production_error;
    if (!export_production_artifacts(contour_id, contour_geometry, output_dir, &production_artifacts, &production_error)) {
        std::cerr << "production export failed: " << production_error << '\n';
        return 1;
    }
    {
        std::filesystem::create_directories(geometry_path.parent_path());
        std::ofstream output(geometry_path, std::ios::binary | std::ios::trunc);
        output << document.geometry.dump(2);
    }

    std::cout << "Input: " << input_path << '\n';
    std::cout << "parsed_paths: " << parsed_count << '\n';
    std::cout << "after_preprocess_paths: " << paths.size() << '\n';
    std::cout << "intersects: " << intersect.intersects << '\n';
    std::cout << "gaps_closed: " << gap.gaps_closed << '\n';
    std::cout << "topology_outer: " << document.outer_contours.size() << '\n';
    std::cout << "topology_holes: " << document.holes.size() << '\n';
    std::cout << "roundtrip_paths: " << roundtrip_paths.size() << '\n';
    std::cout << "raw_open_added: " << raw_open_added << '\n';
    std::cout << "raw_open_suppressed: " << raw_open_suppressed << '\n';
    std::cout << "direct_dxf: " << direct_path << '\n';
    std::cout << "roundtrip_dxf: " << roundtrip_path << '\n';
    std::cout << "geometry_json: " << geometry_path << '\n';
    for (const auto &artifact : production_artifacts) {
        std::cout << "production_" << artifact.side << "_" << artifact.format << ": " << artifact.localPath << '\n';
    }
    return 0;
}
