#include "projection_worker_main.h"
#include "../common/core/business_result_json.h"
#include "../common/core/contour_cache_reader.h"
#include "../common/core/server_config.hpp"
#include "../common/core/svgnest_preprocessor.h"
#include "../common/logging.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <chrono>
#include <cstdlib>
#include <csignal>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using Json = nlohmann::ordered_json;

bool near_equal(double lhs, double rhs) {
    return std::abs(lhs - rhs) <= 1e-6;
}

int estimate_symmetry_fold(const nesting::ContourGeometry &geometry) {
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

bool load_contour_references(nesting::TaskContext &context, std::string *error) {
    for (auto &order : context.orderContexts) {
        if (order.contour_id.empty()) {
            if (order.status == nesting::OrderStatus::Failed) {
                continue;
            }
            if (error != nullptr) {
                *error = "missing contour reference for order " + order.morder_no;
            }
            common::log_json(common::logger_or_default("projection"), spdlog::level::err,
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
                common::log_json(common::logger_or_default("projection"), spdlog::level::err,
                    {"msg", common::json_string("contour_cache_missing")},
                    {"taskId", common::json_string(context.taskId)},
                    {"contour_id", common::json_string(order.contour_id)},
                    {"cacheDir", common::json_string(cacheDir.string())});
                return false;
            }

            nesting::ContourGeometry geometry;
            if (!common::preprocess_contour_with_svgnest(*document, order.contour_id, &geometry)) {
                if (error != nullptr) {
                    *error = "invalid contour geometry: " + order.contour_id;
                }
                common::log_json(common::logger_or_default("projection"), spdlog::level::warn,
                    {"msg", common::json_string("contour_preprocess_failed")},
                    {"taskId", common::json_string(context.taskId)},
                    {"contour_id", common::json_string(order.contour_id)});
                return false;
            }
            contourIt = context.contourRecords.emplace(order.contour_id, std::move(geometry)).first;
            common::log_json(common::logger_or_default("projection"), spdlog::level::info,
                {"msg", common::json_string("contour_ref_loaded")},
                {"taskId", common::json_string(context.taskId)},
                {"contour_id", common::json_string(order.contour_id)});
        }

        order.boundingBox = contourIt->second.boundingBox;
        order.outerArea = contourIt->second.outerArea;
        order.netArea = contourIt->second.netArea;
        order.symmetryFold = estimate_symmetry_fold(contourIt->second);
    }

    common::log_json(common::logger_or_default("projection"), spdlog::level::info,
        {"msg", common::json_string("contour_refs_loaded")},
        {"taskId", common::json_string(context.taskId)},
        {"refCount", common::json_value(context.contourRecords.size())});
    return true;
}

std::string trim_copy(const std::string &text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

bool write_optional_output(const std::filesystem::path &path, const std::string &text, std::string *error) {
    if (path.empty()) {
        return true;
    }
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        if (error != nullptr) {
            *error = "failed to open output file: " + path.string();
        }
        return false;
    }
    output << text;
    return true;
}

struct WorkerOptions {
    bool emit_json = false;
    std::filesystem::path input_path;
    std::filesystem::path output_path;
    std::filesystem::path error_output_path;
};

std::string read_all(std::istream &input) {
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

std::vector<std::string> split(const std::string &text, char delimiter) {
    std::vector<std::string> parts;
    std::string current;
    for (const char ch : text) {
        if (ch == delimiter) {
            parts.push_back(trim_copy(current));
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    parts.push_back(trim_copy(current));
    return parts;
}

bool parse_int(const std::string &text, int *value) {
    if (text.empty() || value == nullptr) {
        return false;
    }
    char *end = nullptr;
    const auto parsed = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0') {
        return false;
    }
    *value = static_cast<int>(parsed);
    return true;
}

bool parse_double(const std::string &text, double *value) {
    if (text.empty() || value == nullptr) {
        return false;
    }
    char *end = nullptr;
    const auto parsed = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0') {
        return false;
    }
    *value = parsed;
    return true;
}

bool read_string_field(const Json &json, const char *key, std::string *value, bool required, std::string *error, const char *label) {
    const auto it = json.find(key);
    if (it == json.end() || it->is_null()) {
        if (required && error != nullptr) {
            *error = std::string("missing ") + label;
        }
        return !required;
    }
    if (!it->is_string()) {
        if (error != nullptr) {
            *error = std::string("invalid ") + label;
        }
        return false;
    }
    if (value != nullptr) {
        *value = it->get<std::string>();
    }
    return true;
}

bool read_number_field(const Json &json, const char *key, double *value, bool required, std::string *error, const char *label) {
    const auto it = json.find(key);
    if (it == json.end() || it->is_null()) {
        if (required && error != nullptr) {
            *error = std::string("missing ") + label;
        }
        return !required;
    }
    if (!it->is_number()) {
        if (error != nullptr) {
            *error = std::string("invalid ") + label;
        }
        return false;
    }
    if (value != nullptr) {
        *value = it->get<double>();
    }
    return true;
}

bool read_bool_field(const Json &json, const char *key, bool *value, bool required, std::string *error, const char *label) {
    const auto it = json.find(key);
    if (it == json.end() || it->is_null()) {
        if (required && error != nullptr) {
            *error = std::string("missing ") + label;
        }
        return !required;
    }
    if (!it->is_boolean()) {
        if (error != nullptr) {
            *error = std::string("invalid ") + label;
        }
        return false;
    }
    if (value != nullptr) {
        *value = it->get<bool>();
    }
    return true;
}

std::string status_to_string(nesting::OrderStatus status) {
    return status == nesting::OrderStatus::Failed ? "Failed" : "Pending";
}

bool parse_order_status(const Json &json, nesting::OrderStatus *status) {
    if (status == nullptr) {
        return false;
    }
    const auto it = json.find("status");
    if (it == json.end() || it->is_null()) {
        *status = nesting::OrderStatus::Pending;
        return true;
    }
    if (!it->is_string()) {
        return false;
    }
    const auto value = it->get<std::string>();
    if (value == "Failed" || value == "failed") {
        *status = nesting::OrderStatus::Failed;
        return true;
    }
    *status = nesting::OrderStatus::Pending;
    return true;
}

Json serialize_failure_detail_json(const nesting::FailureDetail &detail) {
    return Json{{"errorId", detail.errorId}, {"message", detail.message}};
}

bool parse_failure_detail(const Json &json, nesting::FailureDetail *detail) {
    if (detail == nullptr) {
        return false;
    }
    if (!json.is_object()) {
        return false;
    }
    if (json.contains("errorId") && json["errorId"].is_string()) {
        detail->errorId = json["errorId"].get<std::string>();
    }
    if (json.contains("message") && json["message"].is_string()) {
        detail->message = json["message"].get<std::string>();
    }
    return true;
}

bool parse_blank_allowance(const Json &json, nesting::BlankAllowance *allowance, std::string *error, const char *label) {
    if (allowance == nullptr) {
        return false;
    }
    if (json.is_null()) {
        allowance->x = 0.0;
        allowance->y = 0.0;
        return true;
    }
    if (!json.is_object()) {
        if (error != nullptr) {
            *error = std::string("invalid ") + label;
        }
        return false;
    }
    double x = 0.0;
    double y = 0.0;
    if (!read_number_field(json, "x", &x, false, error, "blankAllowance.x") ||
        !read_number_field(json, "y", &y, false, error, "blankAllowance.y")) {
        return false;
    }
    allowance->x = x;
    allowance->y = y;
    return true;
}

bool parse_sheet_spec(const Json &json, nesting::SheetSpec *sheet, std::string *error) {
    if (sheet == nullptr || !json.is_object()) {
        if (error != nullptr) {
            *error = "invalid sheet specification";
        }
        return false;
    }

    std::string sheet_id;
    std::string size_type;
    double utilization = 0.0;
    double tail_sheet_utilization = 0.15;
    double part_spacing = 0.0;
    double width = 0.0;
    double height = 0.0;
    double thickness = 0.0;
    std::string material;
    double margin_top = 0.0;
    double margin_bottom = 0.0;
    double margin_left = 0.0;
    double margin_right = 0.0;

    if (!read_string_field(json, "sheetId", &sheet_id, true, error, "sheet.sheetId") ||
        !read_string_field(json, "sizeType", &size_type, true, error, "sheet.sizeType") ||
        !read_number_field(json, "utilization", &utilization, true, error, "sheet.utilization") ||
        !read_number_field(json, "tailSheetUtilization", &tail_sheet_utilization, false, error, "sheet.tailSheetUtilization") ||
        !read_number_field(json, "partSpacing", &part_spacing, true, error, "sheet.partSpacing")) {
        return false;
    }

    if (json.contains("spec") && json["spec"].is_object()) {
        const auto &spec = json["spec"];
        if (!read_number_field(spec, "length", &width, true, error, "sheet.spec.length") ||
            !read_number_field(spec, "width", &height, true, error, "sheet.spec.width") ||
            !read_number_field(spec, "height", &thickness, true, error, "sheet.spec.height") ||
            !read_string_field(spec, "materialCode", &material, true, error, "sheet.spec.materialCode")) {
            return false;
        }
        read_number_field(spec, "marginTop", &margin_top, false, error, "sheet.spec.marginTop");
        read_number_field(spec, "marginBottom", &margin_bottom, false, error, "sheet.spec.marginBottom");
        read_number_field(spec, "marginLeft", &margin_left, false, error, "sheet.spec.marginLeft");
        read_number_field(spec, "marginRight", &margin_right, false, error, "sheet.spec.marginRight");
    } else {
        if (!read_number_field(json, "width", &width, true, error, "sheet.width") ||
            !read_number_field(json, "height", &height, true, error, "sheet.height") ||
            !read_number_field(json, "thickness", &thickness, true, error, "sheet.thickness") ||
            !read_string_field(json, "material", &material, true, error, "sheet.material")) {
            return false;
        }
        read_number_field(json, "marginTop", &margin_top, false, error, "sheet.marginTop");
        read_number_field(json, "marginBottom", &margin_bottom, false, error, "sheet.marginBottom");
        read_number_field(json, "marginLeft", &margin_left, false, error, "sheet.marginLeft");
        read_number_field(json, "marginRight", &margin_right, false, error, "sheet.marginRight");
    }

    sheet->sheetId = std::move(sheet_id);
    sheet->sizeType = std::move(size_type);
    sheet->utilization = utilization;
    sheet->tailSheetUtilization = tail_sheet_utilization;
    sheet->partSpacing = part_spacing;
    sheet->width = width;
    sheet->height = height;
    sheet->thickness = thickness;
    sheet->material = std::move(material);
    sheet->marginTop = margin_top;
    sheet->marginBottom = margin_bottom;
    sheet->marginLeft = margin_left;
    sheet->marginRight = margin_right;
    return true;
}

bool parse_order_context(const Json &json, nesting::OrderContext *order, std::string *error) {
    if (order == nullptr || !json.is_object()) {
        if (error != nullptr) {
            *error = "invalid order context";
        }
        return false;
    }

    std::string morder_no;
    std::string model;
    double quantity_value = 0.0;
    std::string contour_id;
    double margin_x = 0.0;
    double margin_y = 0.0;

    if (!read_string_field(json, "morderNo", &morder_no, true, error, "orderContext.morderNo") ||
        !read_string_field(json, "model", &model, true, error, "orderContext.model") ||
        !read_number_field(json, "quantity", &quantity_value, true, error, "orderContext.quantity") ||
        !read_string_field(json, "contour_id", &contour_id, false, error, "orderContext.contour_id")) {
        return false;
    }

    if (json.contains("blankAllowance") && json["blankAllowance"].is_object()) {
        if (!read_number_field(json["blankAllowance"], "x", &margin_x, false, error, "orderContext.blankAllowance.x") ||
            !read_number_field(json["blankAllowance"], "y", &margin_y, false, error, "orderContext.blankAllowance.y")) {
            return false;
        }
    } else {
        read_number_field(json, "marginX", &margin_x, false, error, "orderContext.marginX");
        read_number_field(json, "marginY", &margin_y, false, error, "orderContext.marginY");
    }

    order->morder_no = std::move(morder_no);
    order->model = std::move(model);
    order->quantity = static_cast<int>(quantity_value);
    order->contour_id = std::move(contour_id);
    order->blankAllowance.x = margin_x;
    order->blankAllowance.y = margin_y;
    order->status = nesting::OrderStatus::Pending;
    parse_order_status(json, &order->status);

    if (json.contains("failureDetail") && json["failureDetail"].is_object()) {
        nesting::FailureDetail detail;
        if (parse_failure_detail(json["failureDetail"], &detail)) {
            order->failureDetail = std::move(detail);
        }
    }

    double min_sheet_count = 0.0;
    if (read_number_field(json, "minSheetCount", &min_sheet_count, false, error, "orderContext.minSheetCount") && min_sheet_count >= 0.0) {
        order->minSheetCount = static_cast<std::size_t>(min_sheet_count);
    }
    read_number_field(json, "outerArea", &order->outerArea, false, error, "orderContext.outerArea");
    read_number_field(json, "netArea", &order->netArea, false, error, "orderContext.netArea");
    double symmetry_fold = 0.0;
    if (read_number_field(json, "symmetryFold", &symmetry_fold, false, error, "orderContext.symmetryFold")) {
        order->symmetryFold = static_cast<int>(symmetry_fold);
    }
    return true;
}

bool parse_task_context(const Json &json, nesting::TaskContext *context, std::string *error) {
    if (context == nullptr || !json.is_object()) {
        if (error != nullptr) {
            *error = "invalid taskContext";
        }
        return false;
    }

    context->taskId.clear();
    context->requestHash.clear();
    context->sourcePath.clear();
    context->triggerType = "1";
    context->timeoutSeconds = 300;
    context->minUtilizationRate = 0.0;
    context->partGap = 0.0;
    context->sheetSpecs.clear();
    context->orderContexts.clear();
    context->prefailedMorders.clear();
    context->failureDetails.clear();
    context->contourRecords.clear();
    context->contourCacheDir.clear();

    double timeout_seconds = 0.0;
    double trimming_num = 0.0;

    if (!read_string_field(json, "taskId", &context->taskId, true, error, "taskContext.taskId") ||
        !read_string_field(json, "requestHash", &context->requestHash, false, error, "taskContext.requestHash") ||
        !read_string_field(json, "triggerType", &context->triggerType, false, error, "taskContext.triggerType") ||
        !read_number_field(json, "timeoutSeconds", &timeout_seconds, false, error, "taskContext.timeoutSeconds") ||
        !read_number_field(json, "minUtilizationRate", &context->minUtilizationRate, false, error, "taskContext.minUtilizationRate") ||
        !read_number_field(json, "partGap", &context->partGap, false, error, "taskContext.partGap") ||
        !read_number_field(json, "trimming", &trimming_num, false, error, "taskContext.trimming") ||
        !read_number_field(json, "trimmingGap", &context->trimmingGap, false, error, "taskContext.trimmingGap") ||
        !read_number_field(json, "trimmingMinWidth", &context->trimmingMinWidth, false, error, "taskContext.trimmingMinWidth") ||
        !read_number_field(json, "trimmingMinLength", &context->trimmingMinLength, false, error, "taskContext.trimmingMinLength") ||
        !read_string_field(json, "contourCacheDir", &context->contourCacheDir, false, error, "taskContext.contourCacheDir")) {
        return false;
    }
    if (timeout_seconds > 0.0) {
        context->timeoutSeconds = static_cast<int>(timeout_seconds);
    }
    context->trimming = static_cast<int>(trimming_num);

    const auto sheets_it = json.find("sheetSpecs");
    if (sheets_it != json.end() && sheets_it->is_array()) {
        for (const auto &sheet_json : *sheets_it) {
            nesting::SheetSpec sheet;
            if (!parse_sheet_spec(sheet_json, &sheet, error)) {
                return false;
            }
            context->sheetSpecs.push_back(std::move(sheet));
        }
    }

    const auto orders_it = json.find("orderContexts");
    if (orders_it != json.end() && orders_it->is_array()) {
        for (const auto &order_json : *orders_it) {
            nesting::OrderContext order;
            if (!parse_order_context(order_json, &order, error)) {
                return false;
            }
            context->orderContexts.push_back(std::move(order));
        }
    }

    const auto failure_details_it = json.find("failureDetails");
    if (failure_details_it != json.end() && failure_details_it->is_object()) {
        for (const auto &item : failure_details_it->items()) {
            if (!item.value().is_object()) {
                continue;
            }
            nesting::FailureDetail detail;
            if (!parse_failure_detail(item.value(), &detail)) {
                continue;
            }
            context->failureDetails[item.key()] = detail;
            context->prefailedMorders[item.key()] = detail;
        }
    }

    const auto prefailed_it = json.find("prefailedMorders");
    if (prefailed_it != json.end() && prefailed_it->is_object()) {
        for (const auto &item : prefailed_it->items()) {
            if (!item.value().is_object()) {
                continue;
            }
            nesting::FailureDetail detail;
            if (!parse_failure_detail(item.value(), &detail)) {
                continue;
            }
            context->prefailedMorders[item.key()] = detail;
            context->failureDetails[item.key()] = detail;
        }
    }

    return true;
}

bool parse_placement_runtime(const Json &json, nesting::PlacementRuntime *placement, std::string *error) {
    if (placement == nullptr || !json.is_object()) {
        if (error != nullptr) {
            *error = "invalid placement";
        }
        return false;
    }

    placement->placementId = json.value("placementId", std::string{});
    placement->instanceId = json.value("instanceId", std::string{});
    placement->morder_no = json.value("morderNo", json.value("morder_no", std::string{}));
    placement->model = json.value("model", std::string{});
    placement->contour_id = json.value("contour_id", std::string{});
    placement->sheetId = json.value("sheetId", std::string{});
    placement->sheetSeqNo = json.value("sheetSeqNo", 0ULL);
    placement->x = json.value("x", 0.0);
    placement->y = json.value("y", 0.0);
    placement->rotationDeg = json.value("rotationDeg", 0.0);
    placement->rotatedWidth = json.value("rotatedWidth", 0.0);
    placement->rotatedHeight = json.value("rotatedHeight", 0.0);
    placement->area = json.value("area", 0.0);
    placement->netArea = json.value("netArea", 0.0);
    placement->placedInsideHole = json.value("placedInsideHole", false);
    placement->parentPlacementId = json.value("parentPlacementId", std::string{});
    placement->holePath = json.value("holePath", std::string{});
    if (json.contains("blankAllowance")) {
        parse_blank_allowance(json["blankAllowance"], &placement->blankAllowance, error, "placement.blankAllowance");
    }

    const auto front_tools = json.find("frontToolList");
    if (front_tools != json.end() && front_tools->is_array()) {
        for (const auto &tool : *front_tools) {
            if (tool.is_string()) {
                placement->frontToolList.push_back(tool.get<std::string>());
            }
        }
    }
    const auto back_tools = json.find("backToolList");
    if (back_tools != json.end() && back_tools->is_array()) {
        for (const auto &tool : *back_tools) {
            if (tool.is_string()) {
                placement->backToolList.push_back(tool.get<std::string>());
            }
        }
    }
    return true;
}

bool parse_unplaced_instance(const Json &json, nesting::PartInstance *instance, std::string *error) {
    if (instance == nullptr || !json.is_object()) {
        if (error != nullptr) {
            *error = "invalid unplaced instance";
        }
        return false;
    }

    instance->instanceId = json.value("instanceId", std::string{});
    instance->morder_no = json.value("morderNo", json.value("morder_no", std::string{}));
    instance->model = json.value("model", std::string{});
    instance->contour_id = json.value("contour_id", std::string{});
    instance->instanceSeq = json.value("instanceSeq", 0);
    if (json.contains("blankAllowance")) {
        parse_blank_allowance(json["blankAllowance"], &instance->blankAllowance, error, "unplacedInstance.blankAllowance");
    }

    const auto front_tools = json.find("frontToolList");
    if (front_tools != json.end() && front_tools->is_array()) {
        for (const auto &tool : *front_tools) {
            if (tool.is_string()) {
                instance->frontToolList.push_back(tool.get<std::string>());
            }
        }
    }
    const auto back_tools = json.find("backToolList");
    if (back_tools != json.end() && back_tools->is_array()) {
        for (const auto &tool : *back_tools) {
            if (tool.is_string()) {
                instance->backToolList.push_back(tool.get<std::string>());
            }
        }
    }
    return true;
}

bool parse_sheet_runtime(const Json &json, nesting::SheetRuntime *sheet, std::string *error) {
    if (sheet == nullptr || !json.is_object()) {
        if (error != nullptr) {
            *error = "invalid sheet runtime";
        }
        return false;
    }

    sheet->sheetId = json.value("sheetId", std::string{});
    sheet->seqNo = json.value("seqNo", 0ULL);
    sheet->grossAreaUsed = json.value("grossAreaUsed", 0.0);
    sheet->netAreaUsed = json.value("netAreaUsed", 0.0);

    if (!json.contains("spec") || !json["spec"].is_object()) {
        if (error != nullptr) {
            *error = "missing sheet spec";
        }
        return false;
    }

    nesting::SheetSpec spec;
    const auto &spec_json = json["spec"];
    spec.sheetId = spec_json.value("sheetId", sheet->sheetId);
    spec.sizeType = spec_json.value("sizeType", json.value("sizeType", std::string{}));
    spec.utilization = spec_json.value("utilization", 0.0);
    spec.partSpacing = spec_json.value("partSpacing", 0.0);
    if (spec_json.contains("length")) {
        spec.width = spec_json.value("length", 0.0);
        spec.height = spec_json.value("width", 0.0);
        spec.thickness = spec_json.value("height", spec_json.value("thickness", 0.0));
    } else {
        spec.width = spec_json.value("width", 0.0);
        spec.height = spec_json.value("height", 0.0);
        spec.thickness = spec_json.value("thickness", 0.0);
    }
    spec.material = spec_json.value("materialCode", spec_json.value("material", std::string{}));
    spec.marginTop = spec_json.value("marginTop", 0.0);
    spec.marginBottom = spec_json.value("marginBottom", 0.0);
    spec.marginLeft = spec_json.value("marginLeft", 0.0);
    spec.marginRight = spec_json.value("marginRight", 0.0);
    sheet->spec = std::move(spec);

    const auto placements_it = json.find("placements");
    if (placements_it != json.end() && placements_it->is_array()) {
        for (const auto &placement_json : *placements_it) {
            nesting::PlacementRuntime placement;
            if (!parse_placement_runtime(placement_json, &placement, error)) {
                return false;
            }
            sheet->placements.push_back(std::move(placement));
        }
    }

    const auto front_tools = json.find("totalFrontToolList");
    if (front_tools != json.end() && front_tools->is_array()) {
        for (const auto &tool : *front_tools) {
            if (tool.is_string()) {
                sheet->totalFrontToolList.push_back(tool.get<std::string>());
            }
        }
    }
    const auto back_tools = json.find("totalBackToolList");
    if (back_tools != json.end() && back_tools->is_array()) {
        for (const auto &tool : *back_tools) {
            if (tool.is_string()) {
                sheet->totalBackToolList.push_back(tool.get<std::string>());
            }
        }
    }
    return true;
}

bool parse_placement_plan(const Json &json, nesting::PlacementPlan *plan, std::string *error) {
    if (plan == nullptr || !json.is_object()) {
        if (error != nullptr) {
            *error = "invalid placementPlan";
        }
        return false;
    }

    plan->sheets.clear();
    plan->unplacedInstances.clear();

    const auto sheets_it = json.find("sheets");
    if (sheets_it != json.end() && sheets_it->is_array()) {
        std::size_t index = 0;
        for (const auto &sheet_json : *sheets_it) {
            nesting::SheetRuntime sheet;
            if (!parse_sheet_runtime(sheet_json, &sheet, error)) {
                return false;
            }
            if (sheet.seqNo == 0) {
                sheet.seqNo = index + 1;
            }
            plan->sheets.push_back(std::move(sheet));
            ++index;
        }
    }

    const auto unplaced_it = json.find("unplacedInstances");
    if (unplaced_it != json.end() && unplaced_it->is_array()) {
        for (const auto &instance_json : *unplaced_it) {
            nesting::PartInstance instance;
            if (!parse_unplaced_instance(instance_json, &instance, error)) {
                return false;
            }
            plan->unplacedInstances.push_back(std::move(instance));
        }
    }
    return true;
}

Json serialize_task_context_json(const nesting::TaskContext &context) {
    Json json = Json::object();
    json["taskId"] = context.taskId;
    json["requestHash"] = context.requestHash;
    json["triggerType"] = context.triggerType;
    json["timeoutSeconds"] = context.timeoutSeconds;
    json["minUtilizationRate"] = context.minUtilizationRate;
    json["partGap"] = context.partGap;

    Json sheets = Json::array();
    for (const auto &sheet : context.sheetSpecs) {
        sheets.push_back(Json{{"sheetId", sheet.sheetId},
            {"sizeType", sheet.sizeType},
            {"utilization", sheet.utilization},
            {"tailSheetUtilization", sheet.tailSheetUtilization},
            {"partSpacing", sheet.partSpacing},
            {"width", sheet.width},
            {"height", sheet.height},
            {"thickness", sheet.thickness},
            {"material", sheet.material},
            {"marginTop", sheet.marginTop},
            {"marginBottom", sheet.marginBottom},
            {"marginLeft", sheet.marginLeft},
            {"marginRight", sheet.marginRight}});
    }
    json["sheetSpecs"] = std::move(sheets);

    Json orders = Json::array();
    for (const auto &order : context.orderContexts) {
        Json order_json = Json::object();
        order_json["morderNo"] = order.morder_no;
        order_json["model"] = order.model;
        order_json["quantity"] = order.quantity;
        order_json["contour_id"] = order.contour_id;
        order_json["status"] = status_to_string(order.status);
        order_json["minSheetCount"] = order.minSheetCount;
        order_json["outerArea"] = order.outerArea;
        order_json["netArea"] = order.netArea;
        order_json["symmetryFold"] = order.symmetryFold;
        order_json["blankAllowance"] = Json{{"x", order.blankAllowance.x}, {"y", order.blankAllowance.y}};
        order_json["frontToolList"] = order.frontToolList;
        order_json["backToolList"] = order.backToolList;
        if (order.failureDetail.has_value()) {
            order_json["failureDetail"] = serialize_failure_detail_json(*order.failureDetail);
        }
        orders.push_back(std::move(order_json));
    }
    json["orderContexts"] = std::move(orders);

    Json failure_details = Json::object();
    for (const auto &entry : context.failureDetails) {
        failure_details[entry.first] = serialize_failure_detail_json(entry.second);
    }
    json["failureDetails"] = std::move(failure_details);

    Json prefailed = Json::object();
    for (const auto &entry : context.prefailedMorders) {
        prefailed[entry.first] = serialize_failure_detail_json(entry.second);
    }
    json["prefailedMorders"] = std::move(prefailed);
    return json;
}

Json serialize_placement_plan_json(const nesting::PlacementPlan &plan) {
    Json json = Json::object();
    Json sheets = Json::array();
    for (const auto &sheet : plan.sheets) {
        Json spec = Json::object();
        spec["sheetId"] = sheet.spec.sheetId;
        spec["sizeType"] = sheet.spec.sizeType;
        spec["utilization"] = sheet.spec.utilization;
        spec["partSpacing"] = sheet.spec.partSpacing;
        spec["length"] = sheet.spec.width;
        spec["width"] = sheet.spec.height;
        spec["height"] = sheet.spec.thickness;
        spec["materialCode"] = sheet.spec.material;
        spec["marginTop"] = sheet.spec.marginTop;
        spec["marginBottom"] = sheet.spec.marginBottom;
        spec["marginLeft"] = sheet.spec.marginLeft;
        spec["marginRight"] = sheet.spec.marginRight;

        Json placements = Json::array();
        for (const auto &placement : sheet.placements) {
            placements.push_back(Json{{"placementId", placement.placementId},
                {"instanceId", placement.instanceId},
                {"morderNo", placement.morder_no},
                {"morder_no", placement.morder_no},
                {"model", placement.model},
                {"contour_id", placement.contour_id},
                {"sheetId", placement.sheetId},
                {"sheetSeqNo", placement.sheetSeqNo},
                {"x", placement.x},
                {"y", placement.y},
                {"rotationDeg", placement.rotationDeg},
                {"rotatedWidth", placement.rotatedWidth},
                {"rotatedHeight", placement.rotatedHeight},
                {"area", placement.area},
                {"netArea", placement.netArea},
                {"placedInsideHole", placement.placedInsideHole},
                {"parentPlacementId", placement.parentPlacementId},
                {"holePath", placement.holePath},
                {"blankAllowance", Json{{"x", placement.blankAllowance.x}, {"y", placement.blankAllowance.y}}},
                {"frontToolList", placement.frontToolList},
                {"backToolList", placement.backToolList}});
        }

        Json sheet_json = Json::object();
        sheet_json["sheetId"] = sheet.sheetId;
        sheet_json["seqNo"] = sheet.seqNo;
        sheet_json["sizeType"] = sheet.spec.sizeType;
        sheet_json["spec"] = std::move(spec);
        sheet_json["placements"] = std::move(placements);
        Json total_tools = Json::array();
        for (const auto &tool : sheet.totalFrontToolList) {
            total_tools.push_back(tool);
        }
        for (const auto &tool : sheet.totalBackToolList) {
            if (std::find(total_tools.begin(), total_tools.end(), tool) == total_tools.end()) {
                total_tools.push_back(tool);
            }
        }
        sheet_json["pbTotalToolList"] = std::move(total_tools);
        sheet_json["grossAreaUsed"] = sheet.grossAreaUsed;
        sheet_json["netAreaUsed"] = sheet.netAreaUsed;
        sheets.push_back(std::move(sheet_json));
    }
    json["sheets"] = std::move(sheets);

    Json unplaced = Json::array();
    for (const auto &instance : plan.unplacedInstances) {
        unplaced.push_back(Json{{"instanceId", instance.instanceId},
            {"morderNo", instance.morder_no},
            {"morder_no", instance.morder_no},
            {"model", instance.model},
            {"contour_id", instance.contour_id},
            {"instanceSeq", instance.instanceSeq},
            {"blankAllowance", Json{{"x", instance.blankAllowance.x}, {"y", instance.blankAllowance.y}}},
            {"frontToolList", instance.frontToolList},
            {"backToolList", instance.backToolList}});
    }
    json["unplacedInstances"] = std::move(unplaced);
    return json;
}

Json serialize_sheet_artifact_manifest_json(const std::vector<nesting::SheetArtifactDescriptor> &artifacts) {
    Json array = Json::array();
    for (const auto &artifact : artifacts) {
        array.push_back(Json{{"sheetId", artifact.sheetId},
            {"sheetNo", artifact.sheetNo},
            {"side", artifact.side},
            {"format", artifact.format},
            {"localPath", artifact.localPath},
            {"contentType", artifact.contentType},
            {"fileKey", artifact.fileKey}});
    }
    return array;
}

Json parse_json_text(const std::string &text) {
    if (text.empty()) {
        return Json(nullptr);
    }
    return Json::parse(text, nullptr, false);
}

std::filesystem::path current_executable_path() {
#if defined(_WIN32)
    std::wstring buffer(32768, L'\0');
    const auto size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (size == 0 || size >= buffer.size()) {
        return {};
    }
    buffer.resize(size);
    return std::filesystem::path(buffer);
#else
    std::vector<char> buffer(4096, '\0');
    while (true) {
        const auto size = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
        if (size < 0) {
            return {};
        }
        if (static_cast<std::size_t>(size) < buffer.size() - 1) {
            buffer[static_cast<std::size_t>(size)] = '\0';
            return std::filesystem::path(buffer.data());
        }
        buffer.resize(buffer.size() * 2, '\0');
    }
#endif
}

#ifndef _WIN32
bool wait_for_posix_process(pid_t pid, std::chrono::milliseconds timeout, int *exit_code, bool *timed_out) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        int status = 0;
        const auto wait_result = ::waitpid(pid, &status, WNOHANG);
        if (wait_result == pid) {
            if (WIFEXITED(status)) {
                *exit_code = WEXITSTATUS(status);
            } else if (WIFSIGNALED(status)) {
                *exit_code = 128 + WTERMSIG(status);
            } else {
                *exit_code = -1;
            }
            if (timed_out != nullptr) {
                *timed_out = false;
            }
            return true;
        }
        if (wait_result < 0) {
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            if (timed_out != nullptr) {
                *timed_out = true;
            }
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

bool run_posix_process(
    const std::filesystem::path &executable,
    const std::vector<std::string> &arguments,
    const std::filesystem::path &working_directory,
    std::chrono::milliseconds timeout,
    const std::function<void(void *)> &on_process_ready,
    int *exit_code,
    std::string *error) {
    const auto executable_text = executable.string();
    pid_t pid = ::fork();
    if (pid < 0) {
        if (error != nullptr) {
            *error = "failed to fork worker process";
        }
        return false;
    }

    if (pid == 0) {
        if (!working_directory.empty()) {
            const auto working_dir_text = working_directory.string();
            if (::chdir(working_dir_text.c_str()) != 0) {
                _exit(127);
            }
        }

        std::vector<std::string> child_arguments = arguments;
        std::vector<char *> argv;
        argv.reserve(child_arguments.size() + 1);
        for (auto &argument : child_arguments) {
            argv.push_back(argument.data());
        }
        argv.push_back(nullptr);
        ::execv(executable_text.c_str(), argv.data());
        _exit(127);
    }

    if (on_process_ready) {
        on_process_ready(reinterpret_cast<void *>(static_cast<std::intptr_t>(pid)));
    }

    bool timed_out = false;
    if (!wait_for_posix_process(pid, timeout, exit_code, &timed_out)) {
        if (timed_out) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, nullptr, 0);
            if (error != nullptr) {
                *error = "worker timed out";
            }
        } else if (error != nullptr) {
            *error = "failed to wait for worker process";
        }
        return false;
    }
    return true;
}
#endif

struct WorkerOptionsSummary {
    bool emit_json = false;
    std::filesystem::path input_path;
    std::filesystem::path output_path;
    std::filesystem::path error_output_path;
};

WorkerOptionsSummary parse_options(int argc, char **argv) {
    WorkerOptionsSummary options;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--persistent") {
            continue;
        }
        if (argument == "--json") {
            options.emit_json = true;
            continue;
        }
        if (argument == "--output") {
            if (index + 1 < argc) {
                options.output_path = argv[++index];
            }
            continue;
        }
        if (argument == "--error-output") {
            if (index + 1 < argc) {
                options.error_output_path = argv[++index];
            }
            continue;
        }
        options.input_path = argument;
    }
    return options;
}

bool parse_persistent_block(const std::vector<std::string> &lines, WorkerOptionsSummary *options, bool *shutdown_requested) {
    *options = WorkerOptionsSummary{};
    *shutdown_requested = false;
    for (const auto &raw_line : lines) {
        const auto line = trim_copy(raw_line);
        if (line.empty()) {
            continue;
        }
        const auto separator = line.find('=');
        if (separator == std::string::npos) {
            continue;
        }
        const auto key = trim_copy(line.substr(0, separator));
        const auto value = trim_copy(line.substr(separator + 1));
        if (key == "command") {
            if (value == "shutdown") {
                *shutdown_requested = true;
                return true;
            }
        } else if (key == "emit_json") {
            options->emit_json = (value == "1" || value == "true");
        } else if (key == "input_path") {
            options->input_path = value;
        } else if (key == "output_path") {
            options->output_path = value;
        } else if (key == "error_output_path") {
            options->error_output_path = value;
        }
    }
    return true;
}

bool run_single_task(const WorkerOptionsSummary &options) {
    std::string input_path = options.input_path.string();
    try {
        std::string input_text;
        if (!options.input_path.empty()) {
            std::ifstream input(options.input_path, std::ios::binary);
            if (!input) {
                const std::string message = "unable to open worker input file\n";
                std::cerr << message;
                common::log_json(common::logger_or_default("projection"), spdlog::level::err,
                    {"msg", common::json_string("projection_worker_input_open_failed")},
                    {"inputPath", common::json_string(input_path)},
                    {"path", common::json_string(options.input_path.string())});
                write_optional_output(options.error_output_path, message, nullptr);
                return false;
            }
            input_text = read_all(input);
        } else {
            input_text = read_all(std::cin);
        }

        const auto payload_json = parse_json_text(input_text);
        if (payload_json.is_discarded() || !payload_json.is_object()) {
            const std::string message = "invalid projection task payload\n";
            std::cerr << message;
            common::log_json(common::logger_or_default("projection"), spdlog::level::err,
                {"msg", common::json_string("projection_worker_input_parse_failed")},
                {"inputPath", common::json_string(input_path)},
                {"reason", common::json_string("invalid JSON payload")});
            write_optional_output(options.error_output_path, message, nullptr);
            return false;
        }

        nesting::TaskContext context;
        nesting::PlacementPlan plan;
        std::string error;
        double nesting_duration_seconds = 0.0;
        double trimming_applied_num = 0.0;
        if (!read_number_field(payload_json, "nestingDuration", &nesting_duration_seconds, true, &error, "nestingDuration") ||
            !payload_json.contains("taskContext") || !payload_json["taskContext"].is_object() ||
            !parse_task_context(payload_json["taskContext"], &context, &error) ||
            !payload_json.contains("placementPlan") || !payload_json["placementPlan"].is_object() ||
            !parse_placement_plan(payload_json["placementPlan"], &plan, &error)) {
            const std::string message = error + '\n';
            std::cerr << message;
            common::log_json(common::logger_or_default("projection"), spdlog::level::err,
                {"msg", common::json_string("projection_worker_input_parse_failed")},
                {"inputPath", common::json_string(input_path)},
                {"reason", common::json_string(error)});
            write_optional_output(options.error_output_path, message, nullptr);
            return false;
        }

        read_number_field(payload_json, "trimmingApplied", &trimming_applied_num, false, nullptr, "trimmingApplied");
        const int trimming_applied = trimming_applied_num != 0.0 ? 1 : 0;

        if (!load_contour_references(context, &error)) {
            const std::string message = error + '\n';
            std::cerr << message;
            common::log_json(common::logger_or_default("projection"), spdlog::level::err,
                {"msg", common::json_string("projection_worker_contour_load_failed")},
                {"taskId", common::json_string(context.taskId)},
                {"reason", common::json_string(error)});
            write_optional_output(options.error_output_path, message, nullptr);
            return false;
        }

        common::log_json(common::logger_or_default("projection"), spdlog::level::info,
            {"msg", common::json_string("projection_worker_starting")},
            {"taskId", common::json_string(context.taskId)},
            {"inputPath", common::json_string(input_path)},
            {"sheetCount", common::json_value(plan.sheets.size())},
            {"unplacedCount", common::json_value(plan.unplacedInstances.size())},
            {"trimmingApplied", common::json_value(trimming_applied)});

        const auto result = projection::run_projection_worker(context, plan, nesting_duration_seconds, trimming_applied, &error);
        Json wrapper = Json::object();
        wrapper["taskId"] = result.taskId;
        wrapper["status"] = "ok";
        wrapper["taskStatus"] = result.taskStatus;
        wrapper["trimmingApplied"] = result.trimmingApplied;
        Json data = Json::object();
        data["businessResult"] = parse_json_text(nesting::serialize_business_result_json(result));
        data["sheetArtifactManifest"] = serialize_sheet_artifact_manifest_json(result.sheetArtifacts);
        wrapper["data"] = std::move(data);

        const auto serialized = wrapper.dump();
        if (options.emit_json) {
            if (!options.output_path.empty()) {
                std::string output_error;
                if (!write_optional_output(options.output_path, serialized, &output_error)) {
                    std::cerr << output_error << '\n';
                    write_optional_output(options.error_output_path, output_error + '\n', nullptr);
                    return false;
                }
            } else {
                std::cout << serialized << '\n';
            }
        } else {
            std::ostringstream plain;
            plain << "task_status=" << result.taskStatus << '\n';
            plain << "sheet_count=" << result.sheets.size() << '\n';
            plain << "artifact_count=" << result.sheetArtifacts.size() << '\n';
            if (!options.output_path.empty()) {
                write_optional_output(options.output_path, plain.str(), nullptr);
            } else {
                std::cout << plain.str();
            }
        }

        common::log_json(common::logger_or_default("projection"), spdlog::level::info,
            {"msg", common::json_string("projection_worker_finished")},
            {"taskId", common::json_string(result.taskId)},
            {"inputPath", common::json_string(input_path)},
            {"status", common::json_string(result.taskStatus)},
            {"placed", common::json_value(result.placedPartCount)},
            {"unplaced", common::json_value(result.unplacedPartCount)},
            {"artifactCount", common::json_value(result.sheetArtifacts.size())});
        return true;
    } catch (const std::exception &ex) {
        const std::string message = std::string("projection_worker fatal exception: ") + ex.what() + '\n';
        std::cerr << message;
        common::log_json(common::logger_or_default("projection"), spdlog::level::critical,
            {"msg", common::json_string("projection_worker_process_exception")},
            {"inputPath", common::json_string(input_path)},
            {"reason", common::json_string(ex.what())});
        write_optional_output(options.error_output_path, message, nullptr);
        return false;
    } catch (...) {
        const std::string message = "projection_worker fatal exception: non-std exception\n";
        std::cerr << message;
        common::log_json(common::logger_or_default("projection"), spdlog::level::critical,
            {"msg", common::json_string("projection_worker_process_exception")},
            {"inputPath", common::json_string(input_path)},
            {"reason", common::json_string("non-std exception")});
        write_optional_output(options.error_output_path, message, nullptr);
        return false;
    }
}

int run_persistent_loop() {
    std::vector<std::string> block_lines;
    std::string raw_line;
    while (std::getline(std::cin, raw_line)) {
        const auto line = trim_copy(raw_line);
        if (line.empty()) {
            if (block_lines.empty()) {
                continue;
            }
            WorkerOptionsSummary options;
            bool shutdown_requested = false;
            parse_persistent_block(block_lines, &options, &shutdown_requested);
            block_lines.clear();
            if (shutdown_requested) {
                return 0;
            }
            const int exit_code = run_single_task(options);
            std::cout << "done=" << exit_code << '\n' << std::flush;
            continue;
        }
        block_lines.push_back(raw_line);
    }

    if (!block_lines.empty()) {
        WorkerOptionsSummary options;
        bool shutdown_requested = false;
        parse_persistent_block(block_lines, &options, &shutdown_requested);
        if (!shutdown_requested) {
            const int exit_code = run_single_task(options);
            std::cout << "done=" << exit_code << '\n' << std::flush;
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    try {
        common::init_process_logger("projection", "logs/projection.log");
        const auto options = parse_options(argc, argv);
        if (options.emit_json || !options.input_path.empty()) {
            return run_single_task(options);
        }
        return run_persistent_loop();
    } catch (const std::exception &ex) {
        std::cerr << "projection_worker fatal exception: " << ex.what() << '\n';
        return 2;
    } catch (...) {
        std::cerr << "projection_worker fatal exception: non-std exception\n";
        return 2;
    }
}
