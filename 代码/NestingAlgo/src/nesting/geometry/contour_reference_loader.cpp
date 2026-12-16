#include "contour_reference_loader.h"

#include "../../common/core/contour_cache_reader.h"
#include "../../common/core/server_config.hpp"
#include "../../common/core/svgnest_preprocessor.h"
#include "../../common/logging.h"

#include <algorithm>
#include <cmath>

namespace nesting {

namespace {

bool near_equal(double lhs, double rhs) {
    return std::abs(lhs - rhs) <= 1e-6;
}

int estimate_symmetry_fold(const ContourGeometry &geometry) {
    if (geometry.outerContours.size() != 1 || !geometry.holes.empty()) {
        return 1;
    }

    const auto &outer = geometry.outerContours.front();
    if (outer.size() != 4 && outer.size() != 5) {
        return 1;
    }

    const bool closed = outer.size() == 5 && near_equal(outer.front().x, outer.back().x) && near_equal(outer.front().y, outer.back().y);
    const std::size_t pointCount = closed ? 4 : outer.size();
    if (pointCount != 4) {
        return 1;
    }

    std::vector<double> xs;
    std::vector<double> ys;
    xs.reserve(pointCount);
    ys.reserve(pointCount);
    for (std::size_t index = 0; index < pointCount; ++index) {
        xs.push_back(outer[index].x);
        ys.push_back(outer[index].y);
    }
    std::sort(xs.begin(), xs.end());
    std::sort(ys.begin(), ys.end());
    xs.erase(std::unique(xs.begin(), xs.end(), near_equal), xs.end());
    ys.erase(std::unique(ys.begin(), ys.end(), near_equal), ys.end());
    if (xs.size() != 2 || ys.size() != 2) {
        return 1;
    }

    return near_equal(geometry.boundingBox.width, geometry.boundingBox.height) ? 4 : 2;
}

}  // namespace

bool load_contour_reference(TaskContext &context, std::string *error) {
    for (auto &order : context.orderContexts) {
        if (order.contour_id.empty()) {
            if (order.status == OrderStatus::Failed) {
                continue;
            }
            if (error != nullptr) {
                *error = "missing contour reference for order " + order.morder_no;
            }
            common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                {"msg", common::json_string("contour_ref_missing")},
                {"taskId", common::json_string(context.taskId)},
                {"morder_no", common::json_string(order.morder_no)});
            return false;
        }

        auto contourIt = context.contourRecords.find(order.contour_id);
        if (contourIt == context.contourRecords.end()) {
            // Determine cache directory: use configured path, or default to {executable_dir}/../cache/contour
            const auto cacheDir = context.contourCacheDir.empty()
                ? (common::server_config_detail::current_executable_directory() / ".." / "cache" / "contour")
                : std::filesystem::path(context.contourCacheDir);
            const auto document = common::load_cached_contour_document_by_id(order.contour_id, cacheDir);
            if (!document.has_value()) {
                if (error != nullptr) {
                    *error = "missing contour reference: " + order.contour_id;
                }
                common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                    {"msg", common::json_string("contour_cache_missing")},
                    {"taskId", common::json_string(context.taskId)},
                    {"contour_id", common::json_string(order.contour_id)});
                return false;
            }

            ContourGeometry geometry;
            if (!common::preprocess_contour_with_svgnest(*document, order.contour_id, &geometry)) {
                if (error != nullptr) {
                    *error = "invalid contour geometry: " + order.contour_id;
                }
                common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
                    {"msg", common::json_string("contour_preprocess_failed")},
                    {"taskId", common::json_string(context.taskId)},
                    {"contour_id", common::json_string(order.contour_id)});
                return false;
            }
            contourIt = context.contourRecords.emplace(order.contour_id, std::move(geometry)).first;
            common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                {"msg", common::json_string("contour_ref_loaded")},
                {"taskId", common::json_string(context.taskId)},
                {"contour_id", common::json_string(order.contour_id)});
        }

        order.boundingBox = contourIt->second.boundingBox;
        order.outerArea = contourIt->second.outerArea;
        order.netArea = contourIt->second.netArea;
        order.symmetryFold = estimate_symmetry_fold(contourIt->second);
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("contour_refs_loaded")},
        {"taskId", common::json_string(context.taskId)},
        {"refCount", common::json_value(context.contourRecords.size())});
    return true;
}

}  // namespace nesting
