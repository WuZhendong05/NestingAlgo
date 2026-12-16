#include "compact_contour_serializer.h"
#include "contour_cache_store.h"
#include "contour_normalizer.h"
#include "crypto_hash.h"
#include "dxf_parser_adapter.h"
#include "dxf_source_loader.h"
#include "entity_dedup.h"
#include "entity_gap_close.h"
#include "entity_intersect_truncate.h"
#include "semantic_contour_utils.h"
#include "topology_builder.h"
#include "../common/core/server_config.hpp"
#include "../common/core/svgnest_preprocessor.h"
#include "../common/logging.h"

#ifdef ZK_DEBUG_VIEW
#include "../common/core/nesting_debug_view.h"
#endif

#include <algorithm>
#include <cmath>
#include <limits>
#include <iostream>
#include <unordered_map>

namespace contour {

namespace {

// Bump when parsing/preprocessing changes make existing source-hash caches stale.
constexpr int kGeometryRevision = 2;

nlohmann::ordered_json build_raw_geometry(
    const std::vector<ParsedContourPath> &paths,
    const nlohmann::ordered_json &topology_geometry) {
    using Json = nlohmann::ordered_json;

    // Build lookup from topology rings: first-point key → isHole
    // The topology builder correctly classifies holes via half-edge containment analysis.
    // We use its classification to set isHole in the raw geometry.
    std::unordered_map<std::string, bool> topology_hole_map;
    if (topology_geometry.is_object() && topology_geometry.contains("r") && topology_geometry["r"].is_array()) {
        for (const auto &tRing : topology_geometry["r"]) {
            if (!tRing.is_object() || !tRing.contains("primitives") || !tRing["primitives"].is_array()) {
                continue;
            }
            const bool tIsHole = tRing.value("isHole", false);
            // Extract first point from the "P" primitive
            for (const auto &prim : tRing["primitives"]) {
                if (prim.is_array() && prim.size() >= 3 && prim[0].is_string() && prim[0].get<std::string>() == "P"
                    && prim[2].is_array() && prim[2].size() >= 2) {
                    const double fx = prim[2][0].get<double>();
                    const double fy = prim[2][1].get<double>();
                    // Use rounded key for floating-point matching
                    auto roundKey = [](double v) -> std::string {
                        return std::to_string(std::llround(v * 1000.0));
                    };
                    topology_hole_map[roundKey(fx) + "," + roundKey(fy)] = tIsHole;
                    break;
                }
            }
        }
    }

    auto roundKey = [](double v) -> std::string {
        return std::to_string(std::llround(v * 1000.0));
    };

    Json geometry = Json::object();
    geometry["v"] = 1;
    geometry["processingRevision"] = kGeometryRevision;
    geometry["q"] = 3;
    geometry["qa"] = 3;
    geometry["r"] = Json::array();

    for (const auto &path : paths) {
        if (!path.primitives.is_array() || path.primitives.empty()) {
            continue;
        }
        Json ring = Json::object();

        // Determine isHole from topology classification
        bool isHole = false;
        if (!path.polyline.vertices.empty()) {
            const auto &firstPt = path.polyline.vertices.front();
            auto it = topology_hole_map.find(roundKey(firstPt.x) + "," + roundKey(firstPt.y));
            if (it != topology_hole_map.end()) {
                isHole = it->second;
            }
        }
        ring["isHole"] = isHole;

        ring["closed"] = path.polyline.vertices.size() > 1 &&
            semantic_contour::same_point(path.polyline.vertices.front(), path.polyline.vertices.back());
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

// A source arc can begin anywhere on a traced ring, including between sampled vertices.
double distance_to_rings(const Point &p, const std::vector<Polyline> &rings) {
    double best = std::numeric_limits<double>::infinity();
    for (const auto &ring : rings) {
        for (std::size_t i = 1; i < ring.vertices.size(); ++i) {
            const auto &a = ring.vertices[i-1], &b = ring.vertices[i];
            const double dx = b.x-a.x, dy = b.y-a.y, length2 = dx*dx + dy*dy;
            const double t = length2 > 0 ? std::clamp(((p.x-a.x)*dx + (p.y-a.y)*dy)/length2, 0.0, 1.0) : 0;
            best = std::min(best, std::hypot(p.x-a.x-t*dx, p.y-a.y-t*dy));
        }
    }
    return best;
}

}  // namespace

int run_contour_worker(const DxfAccessDescriptor &descriptor, bool debug_mode, std::string *contour_id_output, std::string *error_output);
int run_contour_worker(const DxfAccessDescriptor &descriptor, bool debug_mode, const std::string &cache_dir, std::string *contour_id_output, std::string *error_output);

int run_contour_worker(const DxfAccessDescriptor &descriptor) {
    return run_contour_worker(descriptor, false, "", nullptr, nullptr);
}

int run_contour_worker(const DxfAccessDescriptor &descriptor, std::string *contour_id_output, std::string *error_output) {
    return run_contour_worker(descriptor, false, "", contour_id_output, error_output);
}

int run_contour_worker(const DxfAccessDescriptor &descriptor, bool debug_mode, std::string *contour_id_output, std::string *error_output) {
    return run_contour_worker(descriptor, debug_mode, "", contour_id_output, error_output);
}

int run_contour_worker(const DxfAccessDescriptor &descriptor, bool debug_mode, const std::string &cache_dir, std::string *contour_id_output, std::string *error_output) {
    std::string error;
    std::filesystem::path effective_cache_dir;
    if (!cache_dir.empty()) {
        effective_cache_dir = std::filesystem::path(cache_dir);
    } else {
        // Default: ../cache/contour relative to the executable directory (peers with logs/)
        effective_cache_dir = common::server_config_detail::current_executable_directory() / ".." / "cache" / "contour";
    }
    ContourCacheStore store(std::move(effective_cache_dir), debug_mode);
    common::log_json(common::logger_or_default("contour"), spdlog::level::info,
        {"msg", common::json_string("contour_task_received")},
        {"taskId", common::json_string(descriptor.task_id)},
        {"requestHash", common::json_string(descriptor.request_hash)},
        {"morder_no", common::json_string(descriptor.morder_no)});
    const auto source = load_dxf_source(descriptor, &error);
    if (!source.has_value()) {
        if (error_output != nullptr) {
            *error_output = error;
        } else {
            std::cerr << error << '\n';
        }
        if (error != "url download timed out") {
            common::log_json(common::logger_or_default("contour"), spdlog::level::err,
                {"msg", common::json_string("dxf_source_load_failed")},
                {"taskId", common::json_string(descriptor.task_id)},
                {"morder_no", common::json_string(descriptor.morder_no)},
                {"reason", common::json_string(error)});
        }
        return 1;
    }
    const auto contour_id = sha256_hex(*source);
    if (store.contains_by_id(contour_id)) {
        const auto cached = store.load_by_id(contour_id);
        if (cached.has_value() && cached->geometry.value("processingRevision", 0) == kGeometryRevision) {
            common::ContourGeometry cached_geometry;
            if (common::preprocess_contour_with_svgnest(*cached, contour_id, &cached_geometry)) {
                common::log_json(common::logger_or_default("contour"), spdlog::level::info,
                    {"msg", common::json_string("contour_cache_hit")},
                    {"taskId", common::json_string(descriptor.task_id)},
                    {"morder_no", common::json_string(descriptor.morder_no)},
                    {"contour_id", common::json_string(contour_id)},
                    {"dxfHash", common::json_string(contour_id)});
                if (contour_id_output != nullptr) {
                    *contour_id_output = contour_id;
                } else {
                    std::cout << contour_id << '\n';
                }
                return 0;
            }
            common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
                {"msg", common::json_string("contour_cache_invalid")},
                {"taskId", common::json_string(descriptor.task_id)},
                {"morder_no", common::json_string(descriptor.morder_no)},
                {"contour_id", common::json_string(contour_id)});
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("contour_cache_corrupt")},
            {"taskId", common::json_string(descriptor.task_id)},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"contour_id", common::json_string(contour_id)});
    }
    auto paths = parse_dxf(*source, &error);
    if (!error.empty()) {
        if (error_output != nullptr) {
            *error_output = error;
        } else {
            std::cerr << error << '\n';
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("dxf_parse_failed")},
            {"taskId", common::json_string(descriptor.task_id)},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"reason", common::json_string(error)});
        return 1;
    }
    if (paths.empty()) {
        error = "no contour geometry extracted from dxf source";
        if (error_output != nullptr) {
            *error_output = error;
        } else {
            std::cerr << error << '\n';
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("dxf_parse_failed")},
            {"taskId", common::json_string(descriptor.task_id)},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"reason", common::json_string(error)});
        return 1;
    }
    common::log_json(common::logger_or_default("contour"), spdlog::level::info,
        {"msg", common::json_string("dxf_parse_completed")},
        {"taskId", common::json_string(descriptor.task_id)},
        {"morder_no", common::json_string(descriptor.morder_no)},
        {"polylineCount", common::json_value(paths.size())});
    /*-- 端点吸附必须先执行，避免其在相交清理后制造新的局部重叠。 --*/
    paths = contour::close_gaps_in_paths(paths);
    contour::EntityDedupConfig initial_dedup_config;
    initial_dedup_config.merge_collinear_overlap = false;
    paths = contour::dedup_contour_paths(paths, initial_dedup_config);
    paths = contour::intersect_truncate_paths(paths);
    paths = contour::dedup_contour_paths(paths);
    ContourDocument topologyResult;
    try {
        topologyResult = build_topology(paths);
    } catch (const std::exception &ex) {
        error = std::string("topology build failed: ") + ex.what();
        if (error_output != nullptr) *error_output = error;
        else std::cerr << error << '\n';
        common::log_json(common::logger_or_default("contour"), spdlog::level::err,
            {"msg", common::json_string("topology_build_crashed")},
            {"taskId", common::json_string(descriptor.task_id)},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"reason", common::json_string(error)});
        return 1;
    } catch (...) {
        error = "topology build failed: unknown error";
        if (error_output != nullptr) *error_output = error;
        else std::cerr << error << '\n';
        common::log_json(common::logger_or_default("contour"), spdlog::level::err,
            {"msg", common::json_string("topology_build_crashed")},
            {"taskId", common::json_string(descriptor.task_id)},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"reason", common::json_string(error)});
        return 1;
    }
    auto document = normalize_document(std::move(topologyResult));

#ifdef ZK_DEBUG_VIEW
    {
        using namespace nesting::debug_view;
        BgMultiPolygon _dbg_document;
        for (const auto &outer : document.outer_contours) {
            BgPolygon poly;
            for (const auto &pt : outer.vertices)
                bg::append(poly.outer(), BgPoint(pt.x, pt.y));
            bg::correct(poly);
            _dbg_document.push_back(std::move(poly));
        }
    }
#endif
    document.geometry = build_raw_geometry(paths, document.geometry);
    if (document.geometry["topology"].contains("endpointJoins")) {
        // Export from source curves. The accepted joins belong solely to the nesting topology.
        auto source_paths = parse_dxf(*source, &error, true);
        auto &rings = document.geometry["sourceRings"] = nlohmann::ordered_json::array();
        for (const auto &path : source_paths) {
            const auto &points = path.polyline.vertices;
            if (points.empty()) continue;
            const auto &middle = points[points.size() / 2];
            const double holeDistance = distance_to_rings(middle, document.holes);
            bool isHole = holeDistance <= 0.002 && holeDistance < distance_to_rings(middle, document.outer_contours);
            // Circle samples need not share angular subdivisions with the cached ring.
            const auto &primitive = path.primitives.front();
            if (primitive[0] == "C") {
                const double cx = primitive[1], cy = primitive[2], radius = primitive[3];
                isHole = std::any_of(document.holes.begin(), document.holes.end(), [&](const Polyline &hole) {
                    return !hole.vertices.empty() && std::all_of(hole.vertices.begin(), hole.vertices.end(), [&](const Point &v) {
                        return std::abs(std::hypot(v.x - cx, v.y - cy) - radius) <= 0.002;
                    });
                });
            }
            rings.push_back({{"isHole", isHole}, {"primitives", path.primitives}});
        }
    }
    common::ContourGeometry geometry;
    if (!common::preprocess_contour_with_svgnest(document, contour_id, &geometry)) {
        error = "invalid contour geometry extracted from dxf source";
        if (error_output != nullptr) {
            *error_output = error;
        } else {
            std::cerr << error << '\n';
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("contour_preprocess_failed")},
            {"taskId", common::json_string(descriptor.task_id)},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"contour_id", common::json_string(contour_id)},
            {"reason", common::json_string(error)});
        return 1;
    }
    const auto stored_id = store.put(*source, document, &paths);
    if (stored_id.empty()) {
        if (error_output != nullptr) {
            *error_output = "failed to persist contour cache";
        } else {
            std::cerr << "failed to persist contour cache\n";
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::err,
            {"msg", common::json_string("contour_cache_persist_failed")},
            {"taskId", common::json_string(descriptor.task_id)},
            {"morder_no", common::json_string(descriptor.morder_no)});
        return 1;
    }
    common::log_json(common::logger_or_default("contour"), spdlog::level::info,
        {"msg", common::json_string("contour_serialized")},
        {"taskId", common::json_string(descriptor.task_id)},
        {"morder_no", common::json_string(descriptor.morder_no)},
        {"contour_id", common::json_string(stored_id)},
        {"outerCount", common::json_value(document.outer_contours.size())},
        {"holeCount", common::json_value(document.holes.size())});
    if (contour_id_output != nullptr) {
        *contour_id_output = contour_id;
    } else {
        std::cout << contour_id << '\n';
    }
    common::log_json(common::logger_or_default("contour"), spdlog::level::info,
        {"msg", common::json_string("contour_result_sent")},
        {"taskId", common::json_string(descriptor.task_id)},
        {"morder_no", common::json_string(descriptor.morder_no)},
        {"contour_id", common::json_string(stored_id)});
    return 0;
}

}  // namespace contour
