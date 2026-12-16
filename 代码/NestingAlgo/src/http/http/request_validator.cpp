#include "request_validator.h"

#include "request_normalizer.h"
#include "../../contour/crypto_hash.h"
#include "../../common/logging.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <regex>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

namespace http {

namespace {

using Json = nlohmann::json;
using OrderedJson = nlohmann::ordered_json;

constexpr int kDefaultTimeoutSeconds = 300;

bool is_network_source(const std::string &source) {
    return source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0;
}

bool is_task_id_valid(const std::string &task_id) {
    static const std::regex kPattern("^[A-Za-z0-9\\-_.]{1,128}$");
    return std::regex_match(task_id, kPattern);
}

double round_three_decimals(double value) {
    return std::round(value * 1000.0) / 1000.0;
}

std::string to_lower_copy(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return text;
}

bool has_header(const HttpRequest &request, const char *name) {
    return request.headers.find(name) != request.headers.end();
}

bool is_blank(const std::string &text) {
    return trim_copy(text).empty();
}

void set_error(
    RequestValidationError *error,
    std::string http_status,
    std::string code,
    std::string reason,
    std::string field = {},
    std::string value = {}) {
    if (error == nullptr) {
        return;
    }
    error->http_status = std::move(http_status);
    error->code = std::move(code);
    error->reason = std::move(reason);
    error->field = std::move(field);
    error->value = std::move(value);
}

template <typename Numeric>
bool read_required_number(const Json &json, const char *key, Numeric *value) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_number()) {
        return false;
    }
    *value = static_cast<Numeric>(it->get<double>());
    return true;
}

bool read_required_integer(const Json &json, const char *key, int *value) {
    const auto it = json.find(key);
    if (it == json.end() || (!it->is_number_integer() && !it->is_number_unsigned())) {
        return false;
    }
    *value = it->get<int>();
    return true;
}

bool read_required_string(const Json &json, const char *key, std::string *value) {
    const auto it = json.find(key);
    if (it == json.end() || !it->is_string()) {
        return false;
    }
    *value = trim_copy(it->get<std::string>());
    return true;
}

bool read_optional_number(const Json &json, const char *key, double *value) {
    const auto it = json.find(key);
    if (it == json.end()) {
        return true;
    }
    if (!it->is_number()) {
        return false;
    }
    *value = it->get<double>();
    return true;
}

bool read_optional_integer(const Json &json, const char *key, int *value) {
    const auto it = json.find(key);
    if (it == json.end()) {
        return true;
    }
    if (!it->is_number_integer() && !it->is_number_unsigned()) {
        return false;
    }
    *value = it->get<int>();
    return true;
}

bool read_optional_string(const Json &json, const char *key, std::string *value) {
    const auto it = json.find(key);
    if (it == json.end()) {
        return true;
    }
    if (!it->is_string()) {
        return false;
    }
    *value = trim_copy(it->get<std::string>());
    return true;
}

bool normalize_sheet(const Json &sheet_json, OrderedJson *normalized_sheet, RequestValidationError *error) {
    std::string sheet_id;
    std::string size_type;
    std::string material;
    double length = 0.0;
    double width = 0.0;
    double height = 0.0;
    double utilization = 0.0;
    double tail_sheet_utilization = 0.15;
    double part_spacing = 0.0;
    double margin_top = 0.0;
    double margin_bottom = 0.0;
    double margin_left = 0.0;
    double margin_right = 0.0;

    if (!read_required_string(sheet_json, "sheetId", &sheet_id) || is_blank(sheet_id)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].sheetId", "sheets[].sheetId");
        return false;
    }
    if (!read_required_string(sheet_json, "sizeType", &size_type) || is_blank(size_type)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].sizeType", "sheets[].sizeType");
        return false;
    }
    // utilization 是可选字段：未传时回填服务端默认最低利用率（按 http_design.md §5.1.3 与 §5.1.5）
    if (!read_optional_number(sheet_json, "utilization", &utilization)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "invalid sheets[].utilization", "sheets[].utilization");
        return false;
    }
    if (utilization < 0.0 || utilization > 1.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "utilization must be within [0, 1]", "sheets[].utilization", std::to_string(utilization));
        return false;
    }
    const bool utilization_provided = sheet_json.contains("utilization") && !sheet_json["utilization"].is_null();
    if (!read_optional_number(sheet_json, "tailSheetUtilization", &tail_sheet_utilization) || tail_sheet_utilization < 0.0 || tail_sheet_utilization > 1.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "tailSheetUtilization must be within [0, 1]", "sheets[].tailSheetUtilization");
        return false;
    }
    if (!read_required_number(sheet_json, "partSpacing", &part_spacing)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].partSpacing", "sheets[].partSpacing");
        return false;
    }
    if (part_spacing < 0.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "partSpacing must be >= 0", "sheets[].partSpacing", std::to_string(part_spacing));
        return false;
    }
    if (!read_required_number(sheet_json, "length", &length) || length <= 0.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].length", "sheets[].length");
        return false;
    }
    if (!read_required_number(sheet_json, "width", &width) || width <= 0.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].width", "sheets[].width");
        return false;
    }
    // height 按 http_design.md §5.1.3 要求 >= 0（允许 0）
    if (!read_required_number(sheet_json, "height", &height) || height < 0.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].height", "sheets[].height");
        return false;
    }
    if (!read_required_string(sheet_json, "material", &material) || is_blank(material)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].material", "sheets[].material");
        return false;
    }
    // marginTop/Bottom/Left/Right 按 http_design.md §5.1.3 为必填字段，必须 >= 0
    if (!read_required_number(sheet_json, "marginTop", &margin_top)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].marginTop", "sheets[].marginTop");
        return false;
    }
    if (!read_required_number(sheet_json, "marginBottom", &margin_bottom)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].marginBottom", "sheets[].marginBottom");
        return false;
    }
    if (!read_required_number(sheet_json, "marginLeft", &margin_left)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].marginLeft", "sheets[].marginLeft");
        return false;
    }
    if (!read_required_number(sheet_json, "marginRight", &margin_right)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid sheets[].marginRight", "sheets[].marginRight");
        return false;
    }
    if (margin_top < 0.0 || margin_bottom < 0.0 || margin_left < 0.0 || margin_right < 0.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "sheet margins must be >= 0", "sheets");
        return false;
    }

    *normalized_sheet = OrderedJson::object();
    (*normalized_sheet)["sheetId"] = sheet_id;
    (*normalized_sheet)["sizeType"] = size_type;
    if (utilization_provided) {
        (*normalized_sheet)["utilization"] = round_three_decimals(utilization);
    }
    (*normalized_sheet)["tailSheetUtilization"] = round_three_decimals(tail_sheet_utilization);
    (*normalized_sheet)["partSpacing"] = round_three_decimals(part_spacing);
    (*normalized_sheet)["length"] = round_three_decimals(length);
    (*normalized_sheet)["width"] = round_three_decimals(width);
    (*normalized_sheet)["height"] = round_three_decimals(height);
    (*normalized_sheet)["material"] = material;
    (*normalized_sheet)["marginTop"] = round_three_decimals(margin_top);
    (*normalized_sheet)["marginBottom"] = round_three_decimals(margin_bottom);
    (*normalized_sheet)["marginLeft"] = round_three_decimals(margin_left);
    (*normalized_sheet)["marginRight"] = round_three_decimals(margin_right);
    return true;
}

bool normalize_order(const Json &order_json, OrderedJson *normalized_order, RequestValidationError *error) {
    std::string morder_no;
    std::string material_specification;
    std::string planar_graph_key;
    std::string panel_material_code;
    int quantity = 0;
    double margin_x = 0.0;
    double margin_y = 0.0;

    if (!read_required_string(order_json, "morderNo", &morder_no) || is_blank(morder_no)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid productionOrders[].morderNo", "productionOrders[].morderNo");
        return false;
    }

    if (!read_required_string(order_json, "materialSpecification", &material_specification) || is_blank(material_specification)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid productionOrders[].materialSpecification", "productionOrders[].materialSpecification");
        return false;
    }

    if (!read_required_string(order_json, "planarGraphKey", &planar_graph_key) || is_blank(planar_graph_key)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid productionOrders[].planarGraphKey", "productionOrders[].planarGraphKey");
        return false;
    }

    // panelMaterialCode 按 http_design.md §5.1.3 为必填字段
    if (!read_required_string(order_json, "panelMaterialCode", &panel_material_code) || is_blank(panel_material_code)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid productionOrders[].panelMaterialCode", "productionOrders[].panelMaterialCode");
        return false;
    }

    if (!read_required_integer(order_json, "quantity", &quantity)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid productionOrders[].quantity", "productionOrders[].quantity");
        return false;
    }

    if (!read_required_number(order_json, "marginX", &margin_x)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid productionOrders[].marginX", "productionOrders[].marginX");
        return false;
    }

    if (!read_required_number(order_json, "marginY", &margin_y)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid productionOrders[].marginY", "productionOrders[].marginY");
        return false;
    }

    if (quantity < 0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "quantity must be non-negative", "productionOrders[].quantity", std::to_string(quantity));
        return false;
    }
    if (margin_x < 0.0 || margin_y < 0.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "marginX and marginY must be >= 0", "productionOrders[].marginX/Y");
        return false;
    }
    if (!is_network_source(planar_graph_key) && planar_graph_key.find("://") != std::string::npos && planar_graph_key.rfind("file://", 0) != 0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "planarGraphKey uses an unsupported scheme", "productionOrders[].planarGraphKey", planar_graph_key);
        return false;
    }

    std::vector<OrderedJson> normalized_tools;
    std::set<std::string> unique_tool_keys;
    if (order_json.contains("pbToolList")) {
        if (!order_json["pbToolList"].is_array()) {
            set_error(error, "400 Bad Request", "INVALID_REQUEST", "pbToolList must be an array", "productionOrders[].pbToolList");
            return false;
        }
        for (const auto &tool : order_json["pbToolList"]) {
            if (!tool.is_object()) {
                set_error(error, "400 Bad Request", "INVALID_REQUEST", "pbToolList entries must be objects", "productionOrders[].pbToolList");
                return false;
            }

            std::string equipment_no;
            std::string equipment_name;
            int serial = 0;
            std::string tool_name;
            std::string tool_holder_model;
            double overhang_length = 0.0;
            double effective_length = 0.0;
            double cutting_edge_length = 0.0;
            double overall_tool_length = 0.0;
            std::string fixed_knife_flag;
            int tool_change_priority = 0;

            {
                auto it = tool.find("equipmentNo");
                if (it != tool.end() && it->is_string()) {
                    equipment_no = trim_copy(it->get<std::string>());
                }
            }
            {
                auto it = tool.find("equipmentName");
                if (it != tool.end() && it->is_string()) {
                    equipment_name = trim_copy(it->get<std::string>());
                }
            }
            {
                auto it = tool.find("serial");
                if (it != tool.end() && it->is_number_integer()) {
                    serial = it->get<int>();
                }
            }
            if (!read_required_string(tool, "toolName", &tool_name) || is_blank(tool_name)) {
                set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid toolName in pbToolList", "productionOrders[].pbToolList[]");
                return false;
            }
            if (!read_required_string(tool, "toolHolderModel", &tool_holder_model) || is_blank(tool_holder_model)) {
                set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid toolHolderModel in pbToolList", "productionOrders[].pbToolList[]");
                return false;
            }
            if (!read_required_number(tool, "overhangLength", &overhang_length)) {
                set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid overhangLength in pbToolList", "productionOrders[].pbToolList[]");
                return false;
            }
            if (!read_required_number(tool, "effectiveLength", &effective_length)) {
                set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid effectiveLength in pbToolList", "productionOrders[].pbToolList[]");
                return false;
            }
            if (!read_required_number(tool, "cuttingEdgeLength", &cutting_edge_length)) {
                set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing or invalid cuttingEdgeLength in pbToolList", "productionOrders[].pbToolList[]");
                return false;
            }
            {
                auto it = tool.find("overallToolLength");
                if (it != tool.end() && it->is_number()) {
                    overall_tool_length = it->get<double>();
                }
            }
            {
                auto it = tool.find("fixedKnifeFlag");
                if (it != tool.end() && it->is_string()) {
                    fixed_knife_flag = trim_copy(it->get<std::string>());
                }
            }
            {
                auto it = tool.find("toolChangePriority");
                if (it != tool.end() && !it->is_null() && it->is_number_integer()) {
                    tool_change_priority = it->get<int>();
                }
            }

            const double rounded_overhang_length = round_three_decimals(overhang_length);
            const double rounded_effective_length = round_three_decimals(effective_length);
            const double rounded_cutting_edge_length = round_three_decimals(cutting_edge_length);
            const std::string tool_key = tool_name + "\n" + tool_holder_model + "\n" +
                std::to_string(rounded_overhang_length) + "\n" +
                std::to_string(rounded_effective_length) + "\n" +
                std::to_string(rounded_cutting_edge_length);
            if (!unique_tool_keys.insert(tool_key).second) {
                continue;
            }

            OrderedJson normalized_tool = OrderedJson::object();
            normalized_tool["equipmentNo"] = equipment_no;
            if (!equipment_name.empty()) {
                normalized_tool["equipmentName"] = equipment_name;
            }
            if (tool.contains("serial")) {
                normalized_tool["serial"] = serial;
            }
            normalized_tool["toolName"] = tool_name;
            normalized_tool["toolHolderModel"] = tool_holder_model;
            normalized_tool["overhangLength"] = rounded_overhang_length;
            normalized_tool["effectiveLength"] = rounded_effective_length;
            normalized_tool["cuttingEdgeLength"] = rounded_cutting_edge_length;
            if (tool.contains("overallToolLength")) {
                normalized_tool["overallToolLength"] = round_three_decimals(overall_tool_length);
            }
            if (!fixed_knife_flag.empty()) {
                normalized_tool["fixedKnifeFlag"] = fixed_knife_flag;
            }
            {
                auto it = tool.find("toolChangePriority");
                if (it != tool.end() && !it->is_null() && it->is_number_integer()) {
                    normalized_tool["toolChangePriority"] = tool_change_priority;
                }
            }
            normalized_tools.push_back(std::move(normalized_tool));
        }
    }

    std::sort(normalized_tools.begin(), normalized_tools.end(), [](const OrderedJson &lhs, const OrderedJson &rhs) {
        const auto &lhs_tool_name = lhs.at("toolName").get<std::string>();
        const auto &rhs_tool_name = rhs.at("toolName").get<std::string>();
        if (lhs_tool_name != rhs_tool_name) {
            return lhs_tool_name < rhs_tool_name;
        }
        const auto &lhs_holder = lhs.at("toolHolderModel").get<std::string>();
        const auto &rhs_holder = rhs.at("toolHolderModel").get<std::string>();
        if (lhs_holder != rhs_holder) {
            return lhs_holder < rhs_holder;
        }
        const auto lhs_overhang = lhs.at("overhangLength").get<double>();
        const auto rhs_overhang = rhs.at("overhangLength").get<double>();
        if (lhs_overhang != rhs_overhang) {
            return lhs_overhang < rhs_overhang;
        }
        const auto lhs_effective = lhs.at("effectiveLength").get<double>();
        const auto rhs_effective = rhs.at("effectiveLength").get<double>();
        if (lhs_effective != rhs_effective) {
            return lhs_effective < rhs_effective;
        }
        const auto lhs_cutting = lhs.at("cuttingEdgeLength").get<double>();
        const auto rhs_cutting = rhs.at("cuttingEdgeLength").get<double>();
        if (lhs_cutting != rhs_cutting) {
            return lhs_cutting < rhs_cutting;
        }
        const auto &lhs_equipment_no = lhs.at("equipmentNo").get<std::string>();
        const auto &rhs_equipment_no = rhs.at("equipmentNo").get<std::string>();
        if (lhs_equipment_no != rhs_equipment_no) {
            return lhs_equipment_no < rhs_equipment_no;
        }
        return lhs.dump() < rhs.dump();
    });

    *normalized_order = OrderedJson::object();
    (*normalized_order)["morderNo"] = morder_no;
    (*normalized_order)["materialSpecification"] = material_specification;
    (*normalized_order)["planarGraphKey"] = planar_graph_key;
    (*normalized_order)["panelMaterialCode"] = panel_material_code;
    (*normalized_order)["pbToolList"] = normalized_tools;
    (*normalized_order)["quantity"] = quantity;
    (*normalized_order)["marginX"] = round_three_decimals(margin_x);
    (*normalized_order)["marginY"] = round_three_decimals(margin_y);
    return true;
}

bool build_normalized_payload(
    const Json &body,
    NormalizedTaskSubmission *submission,
    RequestValidationError *error) {
    std::string task_id;
    std::string trigger_type;
    int timeout_seconds = kDefaultTimeoutSeconds;
    if (!read_required_string(body, "taskId", &task_id) || !is_task_id_valid(task_id)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "taskId must match [A-Za-z0-9-_.] and be <= 128 chars", "taskId");
        return false;
    }
    if (!read_required_string(body, "triggerType", &trigger_type)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "missing triggerType", "triggerType");
        return false;
    }
    if (trigger_type != "1" && trigger_type != "2") {
        set_error(error, "400 Bad Request", "UNSUPPORTED_TRIGGER_TYPE", "triggerType must be '1' or '2'", "triggerType", trigger_type);
        return false;
    }
    if (!read_optional_integer(body, "timeoutSeconds", &timeout_seconds)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "invalid timeoutSeconds", "timeoutSeconds");
        return false;
    }
    if (timeout_seconds < 1 || timeout_seconds > 3600) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "timeoutSeconds must be within [1, 3600]", "timeoutSeconds", std::to_string(timeout_seconds));
        return false;
    }

    int trimming = 0;
    if (body.contains("trimming")) {
        const auto &trim_it = body["trimming"];
        if (trim_it.is_string()) {
            const std::string trim_value = trim_copy(trim_it.get<std::string>());
            if (trim_value == "0") {
                trimming = 0;
            } else if (trim_value == "1") {
                trimming = 1;
            } else {
                set_error(error, "400 Bad Request", "INVALID_REQUEST", "trimming must be '0' or '1'", "trimming", trim_value);
                return false;
            }
        } else if (trim_it.is_number_integer() || trim_it.is_number_unsigned()) {
            trimming = trim_it.get<int>();
            if (trimming != 0 && trimming != 1) {
                set_error(error, "400 Bad Request", "INVALID_REQUEST", "trimming must be 0 or 1", "trimming", std::to_string(trimming));
                return false;
            }
        } else {
            set_error(error, "400 Bad Request", "INVALID_REQUEST", "trimming must be '0'/'1' or 0/1", "trimming");
            return false;
        }
    }

    double trimming_gap = 0.0;
    double trimming_min_width = 0.0;
    double trimming_min_length = 0.0;
    if (!read_optional_number(body, "trimming_gap", &trimming_gap)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "invalid trimming_gap", "trimming_gap");
        return false;
    }
    if (trimming_gap < 0.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "trimming_gap must be >= 0", "trimming_gap", std::to_string(trimming_gap));
        return false;
    }
    if (!read_optional_number(body, "trimming_min_width", &trimming_min_width)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "invalid trimming_min_width", "trimming_min_width");
        return false;
    }
    if (trimming_min_width < 0.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "trimming_min_width must be >= 0", "trimming_min_width", std::to_string(trimming_min_width));
        return false;
    }
    if (!read_optional_number(body, "trimming_min_length", &trimming_min_length)) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "invalid trimming_min_length", "trimming_min_length");
        return false;
    }
    if (trimming_min_length < 0.0) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "trimming_min_length must be >= 0", "trimming_min_length", std::to_string(trimming_min_length));
        return false;
    }

    const auto sheets_it = body.find("sheets");
    if (sheets_it == body.end() || !sheets_it->is_array() || sheets_it->empty()) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "sheets must be a non-empty array", "sheets");
        return false;
    }
    const auto orders_it = body.find("productionOrders");
    if (orders_it == body.end() || !orders_it->is_array() || orders_it->empty()) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "productionOrders must be a non-empty array", "productionOrders");
        return false;
    }

    std::vector<OrderedJson> normalized_sheets;
    normalized_sheets.reserve(sheets_it->size());
    for (const auto &sheet_json : *sheets_it) {
        if (!sheet_json.is_object()) {
            set_error(error, "400 Bad Request", "INVALID_REQUEST", "sheets[] entries must be objects", "sheets");
            return false;
        }
        OrderedJson normalized_sheet;
        if (!normalize_sheet(sheet_json, &normalized_sheet, error)) {
            return false;
        }
        normalized_sheets.push_back(std::move(normalized_sheet));
    }
    std::sort(normalized_sheets.begin(), normalized_sheets.end(), [](const OrderedJson &lhs, const OrderedJson &rhs) {
        if (lhs.at("sizeType") != rhs.at("sizeType")) {
            return lhs.at("sizeType").get<std::string>() < rhs.at("sizeType").get<std::string>();
        }
        return lhs.dump() < rhs.dump();
    });

    std::vector<OrderedJson> normalized_orders;
    normalized_orders.reserve(orders_it->size());
    std::set<std::string> morder_numbers;
    for (const auto &order_json : *orders_it) {
        if (!order_json.is_object()) {
            set_error(error, "400 Bad Request", "INVALID_REQUEST", "productionOrders[] entries must be objects", "productionOrders");
            return false;
        }
        OrderedJson normalized_order;
        if (!normalize_order(order_json, &normalized_order, error)) {
            return false;
        }
        const auto morder_no = normalized_order.at("morderNo").get<std::string>();
        if (!morder_numbers.insert(morder_no).second) {
            set_error(error, "400 Bad Request", "INVALID_REQUEST", "duplicate morderNo detected", "productionOrders[].morderNo", morder_no);
            common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                {"msg", common::json_string("request_validation_duplicate_morder")},
                {"field", common::json_string("productionOrders[].morderNo")},
                {"morderNo", common::json_string(morder_no)});
            return false;
        }
        if (normalized_order.at("quantity").get<int>() == 0) {
            continue;
        }
        normalized_orders.push_back(std::move(normalized_order));
    }
    if (normalized_orders.empty()) {
        set_error(error, "400 Bad Request", "NO_VALID_ORDERS", "no valid orders remain after filtering quantity = 0", "productionOrders");
        return false;
    }
    std::sort(normalized_orders.begin(), normalized_orders.end(), [](const OrderedJson &lhs, const OrderedJson &rhs) {
        return lhs.at("morderNo").get<std::string>() < rhs.at("morderNo").get<std::string>();
    });

    OrderedJson normalized_payload = OrderedJson::object();
    normalized_payload["taskId"] = task_id;
    normalized_payload["timeoutSeconds"] = timeout_seconds;
    normalized_payload["triggerType"] = trigger_type;
    normalized_payload["trimming"] = trimming;
    normalized_payload["trimming_gap"] = round_three_decimals(trimming_gap);
    normalized_payload["trimming_min_width"] = round_three_decimals(trimming_min_width);
    normalized_payload["trimming_min_length"] = round_three_decimals(trimming_min_length);
    normalized_payload["sheets"] = normalized_sheets;
    normalized_payload["productionOrders"] = normalized_orders;

    OrderedJson hash_payload = normalized_payload;
    hash_payload.erase("taskId");

    submission->task_id = task_id;
    submission->normalized_payload = normalized_payload.dump();
    submission->request_hash = contour::sha256_hex(hash_payload.dump());
    return true;
}

}  // namespace

HttpRequest parse_http_request(const std::string &raw) {
    HttpRequest request;
    std::istringstream input(normalize_http_request(raw));
    std::string line;
    bool in_body = false;
    std::ostringstream body;

    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (in_body) {
            if (!body.str().empty()) {
                body << '\n';
            }
            body << line;
            continue;
        }
        if (line.empty()) {
            in_body = true;
            continue;
        }
        if (request.method.empty()) {
            std::istringstream first_line(line);
            first_line >> request.method >> request.path >> request.version;
            request.method = to_lower_copy(request.method);
            continue;
        }
        const auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        auto key = trim_copy(line.substr(0, colon));
        auto value = trim_copy(line.substr(colon + 1));
        request.headers[to_lower_copy(key)] = value;
    }

    request.body = body.str();
    return request;
}

bool validate_request(const HttpRequest &request, const common::HttpServerConfig &config, std::string *error) {
    const auto fail = [&](const std::string &message) {
        if (error != nullptr) {
            *error = message;
        }
        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
            {"msg", common::json_string("request_validation_failed")},
            {"method", common::json_string(request.method)},
            {"path", common::json_string(request.path)},
            {"reason", common::json_string(message)});
        return false;
    };

    if (request.method.empty() || request.path.empty()) {
        return fail("missing request line");
    }
    if (request.version.empty()) {
        return fail("missing request version");
    }
    if (request.method == "options") {
        common::log_json(common::logger_or_default("http"), spdlog::level::debug,
            {"msg", common::json_string("request_validation_passed")},
            {"method", common::json_string(request.method)},
            {"path", common::json_string(request.path)});
        return true;
    }
    if (request.method != "post" && request.method != "get") {
        return fail("unsupported method");
    }
    if (common::server_api_key_auth_enabled(config)) {
        if (!has_header(request, "x-api-key")) {
            return fail("missing api key");
        }
        const auto provided = request.headers.find("x-api-key")->second;
        if (!common::server_api_key_matches(config, provided)) {
            return fail("invalid api key");
        }
    }
    if (request.path == "/nest") {
        if (request.method != "post") {
            return fail("nest requires POST");
        }
        const auto content_type_it = request.headers.find("content-type");
        if (content_type_it == request.headers.end() || content_type_it->second.find("application/json") == std::string::npos) {
            return fail("nest requires application/json content type");
        }
        if (trim_copy(request.body).empty()) {
            return fail("missing request body");
        }
    }
    if (request.path.rfind("/tasks/", 0) == 0) {
        if (request.path.find("/cancel") != std::string::npos && request.method != "post") {
            return fail("cancel requires POST");
        }
        if (request.method != "get" && request.method != "post") {
            return fail("invalid task method");
        }
    }
    common::log_json(common::logger_or_default("http"), spdlog::level::debug,
        {"msg", common::json_string("request_validation_passed")},
        {"method", common::json_string(request.method)},
        {"path", common::json_string(request.path)});
    return true;
}

bool normalize_task_submission_request(
    const HttpRequest &request,
    const common::HttpServerConfig &config,
    NormalizedTaskSubmission *submission,
    RequestValidationError *error) {
    if (submission == nullptr) {
        set_error(error, "500 Internal Server Error", "INTERNAL_ERROR", "submission output is null");
        return false;
    }

    std::string validation_error;
    if (!validate_request(request, config, &validation_error)) {
        const bool unauthorized = validation_error == "missing api key" || validation_error == "invalid api key";
        const std::string code = unauthorized ? "UNAUTHORIZED" : "INVALID_REQUEST";
        const std::string status = unauthorized ? "401 Unauthorized" : "400 Bad Request";
        set_error(error, status, code, validation_error);
        return false;
    }

    const auto body = Json::parse(request.body, nullptr, false);
    if (body.is_discarded() || !body.is_object()) {
        set_error(error, "400 Bad Request", "INVALID_REQUEST", "request body must be a valid JSON object");
        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
            {"msg", common::json_string("request_validation_invalid_json")},
            {"bodyBytes", common::json_value(request.body.size())});
        return false;
    }

    common::log_json(common::logger_or_default("http"), spdlog::level::debug,
        {"msg", common::json_string("request_validation_body_parsed")},
        {"bodyBytes", common::json_value(request.body.size())});

    return build_normalized_payload(body, submission, error);
}

bool validate_request(const HttpRequest &request, std::string *error) {
    const common::HttpServerConfig config;
    return validate_request(request, config, error);
}

std::string task_status_to_string(TaskStatus status) {
    switch (status) {
        case TaskStatus::Queued: return "QUEUED";
        case TaskStatus::Running: return "RUNNING";
        case TaskStatus::Cancelling: return "CANCELLING";
        case TaskStatus::Completed: return "SUCCESS";
        case TaskStatus::Failed: return "FAILED";
        case TaskStatus::Cancelled: return "CANCELLED";
        case TaskStatus::Superseded: return "SUPERSEDED";
    }
    return "FAILED";
}

TaskStatus task_status_from_string(const std::string &text) {
    const auto lowered = to_lower_copy(text);
    if (lowered == "queued") return TaskStatus::Queued;
    if (lowered == "running") return TaskStatus::Running;
    if (lowered == "cancelling") return TaskStatus::Cancelling;
    if (lowered == "success" || lowered == "completed") return TaskStatus::Completed;
    if (lowered == "cancelled") return TaskStatus::Cancelled;
    if (lowered == "superseded") return TaskStatus::Superseded;
    return TaskStatus::Failed;
}

}  // namespace http