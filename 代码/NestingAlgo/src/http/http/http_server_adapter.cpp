#include "http_server_adapter.h"
#include "tool_enrichment.h"
#include "../../3rd/httplib.h"
#include "../../common/logging.h"
#include "../../common/core/contour_types.h"

#include <cstdlib>
#include <chrono>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <locale>
#include <mutex>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <string_view>

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace http {

using Json = nlohmann::ordered_json;

namespace {

std::string join_allowed_domains(const std::vector<std::string> &domains) {
    std::string joined;
    for (std::size_t index = 0; index < domains.size(); ++index) {
        if (index != 0) {
            joined.push_back(',');
        }
        joined += domains[index];
    }
    return joined;
}

struct WorkerFailureDetail {
    std::string errorId;
    std::string message;
};

struct WorkerSheetSpec {
    std::string sheetId;
    std::string sizeType;
    double width = 0.0;
    double height = 0.0;
    double thickness = 0.0;
    std::string material;
    double marginTop = 0.0;
    double marginBottom = 0.0;
    double marginLeft = 0.0;
    double marginRight = 0.0;
    double utilization = 0.0;
    double tailSheetUtilization = 0.15;
    double partSpacing = 0.0;
};

struct WorkerProductionOrderInput {
    std::string morderNo;
    std::string materialSpecification;
    std::string panelMaterialCode;
    int quantity = 0;
    std::string contour_id;
    double marginX = 0.0;
    double marginY = 0.0;
    std::vector<std::string> frontToolList;
    std::vector<std::string> backToolList;
    std::vector<std::string> frontToolIdentityList;
    std::vector<std::string> backToolIdentityList;
};

struct WorkerNormalizedRequest {
    std::string taskId;
    std::string triggerType = "1";
    int timeoutSeconds = 300;
    int trimming = 0;
    double trimmingGap = 0.0;
    double trimmingMinWidth = 0.0;
    double trimmingMinLength = 0.0;
    std::vector<WorkerSheetSpec> sheets;
    std::vector<WorkerProductionOrderInput> productionOrders;
};

struct WorkerTaskContext {
    std::string taskId;
    std::string requestHash;
    std::string triggerType = "1";
    int timeoutSeconds = 300;
    int trimming = 0;
    double trimmingGap = 0.0;
    double trimmingMinWidth = 0.0;
    double trimmingMinLength = 0.0;
    std::vector<WorkerSheetSpec> sheetSpecs;
    std::vector<WorkerProductionOrderInput> orders;
    std::unordered_map<std::string, WorkerFailureDetail> prefailedMorders;
};

struct ParsedOrderRequest {
    WorkerProductionOrderInput order;
    std::string drawing_url;
};

struct ParsedTaskPayload {
    WorkerNormalizedRequest request;
    std::vector<ParsedOrderRequest> orders;
};

template <typename Values, typename Serializer>
Json serialize_json_array(const Values &values, Serializer serializer) {
    Json array = Json::array();
    for (const auto &value : values) {
        array.push_back(serializer(value));
    }
    return array;
}

Json parse_json_text(const std::string &text) {
    if (text.empty()) {
        return Json(nullptr);
    }
    return Json::parse(text, nullptr, false);
}

std::string json_string_field_or_default(const Json &json, const char *key, std::string default_value);

struct ParsedUploadUrl {
    bool https = false;
    std::string host;
    int port = 80;
    std::string path = "/";
};

bool parse_upload_url(const std::string &url, ParsedUploadUrl *parsed, std::string *error) {
    if (parsed == nullptr) {
        if (error != nullptr) {
            *error = "upload url output is null";
        }
        return false;
    }

    const auto scheme_pos = url.find("://");
    if (scheme_pos == std::string::npos) {
        if (error != nullptr) {
            *error = "upload url must include scheme";
        }
        return false;
    }

    const auto scheme = url.substr(0, scheme_pos);
    if (scheme != "http" && scheme != "https") {
        if (error != nullptr) {
            *error = "upload url scheme must be http or https";
        }
        return false;
    }

    const auto authority_start = scheme_pos + 3;
    const auto path_pos = url.find('/', authority_start);
    const auto authority = path_pos == std::string::npos
        ? url.substr(authority_start)
        : url.substr(authority_start, path_pos - authority_start);
    if (authority.empty()) {
        if (error != nullptr) {
            *error = "upload url host is empty";
        }
        return false;
    }

    parsed->https = (scheme == "https");
    parsed->path = path_pos == std::string::npos ? "/" : url.substr(path_pos);
    parsed->port = parsed->https ? 443 : 80;

    const auto colon_pos = authority.rfind(':');
    if (colon_pos != std::string::npos && authority.find(']') == std::string::npos) {
        parsed->host = authority.substr(0, colon_pos);
        const auto port_text = authority.substr(colon_pos + 1);
        try {
            parsed->port = std::stoi(port_text);
        } catch (const std::exception &) {
            if (error != nullptr) {
                *error = "upload url port is invalid";
            }
            return false;
        }
    } else {
        parsed->host = authority;
    }

    if (parsed->host.empty()) {
        if (error != nullptr) {
            *error = "upload url host is empty";
        }
        return false;
    }
    return true;
}

const Json *find_json_path(const Json &json, const std::string &path) {
    const Json *current = &json;
    std::size_t start = 0;
    while (start < path.size()) {
        const auto dot = path.find('.', start);
        const auto token = path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (current->is_array()) {
            try {
                const auto index = static_cast<std::size_t>(std::stoull(token));
                if (index >= current->size()) {
                    return nullptr;
                }
                current = &(*current)[index];
            } catch (const std::exception &) {
                return nullptr;
            }
        } else {
            if (!current->is_object()) {
                return nullptr;
            }
            const auto it = current->find(token);
            if (it == current->end()) {
                return nullptr;
            }
            current = &(*it);
        }
        if (dot == std::string::npos) {
            break;
        }
        start = dot + 1;
    }
    return current;
}

std::string json_path_string_or_empty(const Json &json, const std::string &path) {
    const auto *value = find_json_path(json, path);
    return value != nullptr && value->is_string() ? value->get<std::string>() : std::string();
}

bool read_file_binary(const std::string &path, std::string *content, std::string *error) {
    if (content == nullptr) {
        if (error != nullptr) {
            *error = "content output is null";
        }
        return false;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        if (error != nullptr) {
            *error = "failed to open artifact file: " + path;
        }
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (!input.good() && !input.eof()) {
        if (error != nullptr) {
            *error = "failed to read artifact file: " + path;
        }
        return false;
    }
    *content = buffer.str();
    return true;
}

std::string sheet_file_key_field(const std::string &side, const std::string &format) {
    if (side == "front" && format == "svg") {
        return "panelFrontSvgFileKey";
    }
    if (side == "back" && format == "svg") {
        return "panelBackSvgFileKey";
    }
    if (side == "front" && format == "dxf") {
        return "panelFrontDxfFileKey";
    }
    if (side == "back" && format == "dxf") {
        return "panelBackDxfFileKey";
    }
    return {};
}

void collect_sheet_artifact_paths(const Json &artifacts_json, std::vector<std::string> *local_paths) {
    if (local_paths == nullptr || !artifacts_json.is_array()) {
        return;
    }
    for (const auto &artifact_json : artifacts_json) {
        if (!artifact_json.is_object()) {
            continue;
        }
        const auto local_path = json_string_field_or_default(artifact_json, "localPath", "");
        if (!local_path.empty()) {
            local_paths->push_back(local_path);
        }
    }
}

std::size_t strip_sheet_artifact_manifest(Json *result_json, std::vector<std::string> *local_paths) {
    if (result_json == nullptr || !result_json->is_object()) {
        return 0;
    }
    auto artifact_it = result_json->find("_sheetArtifacts");
    if (artifact_it == result_json->end()) {
        return 0;
    }
    const auto artifact_count = artifact_it->is_array() ? artifact_it->size() : static_cast<std::size_t>(0);
    collect_sheet_artifact_paths(*artifact_it, local_paths);
    result_json->erase(artifact_it);
    return artifact_count;
}

void cleanup_sheet_artifacts(const std::vector<std::string> &local_paths) {
    std::unordered_set<std::string> sheet_dirs;
    std::unordered_set<std::string> task_dirs;
    for (const auto &local_path : local_paths) {
        if (local_path.empty()) {
            continue;
        }
        const auto artifact_path = std::filesystem::path(local_path).lexically_normal();
        const auto sheet_dir = artifact_path.parent_path();
        if (!sheet_dir.empty()) {
            sheet_dirs.insert(sheet_dir.string());
            const auto task_dir = sheet_dir.parent_path();
            if (!task_dir.empty()) {
                task_dirs.insert(task_dir.string());
            }
        }
    }

    for (const auto &sheet_dir : sheet_dirs) {
        std::error_code ignored;
        std::filesystem::remove_all(sheet_dir, ignored);
    }
    for (const auto &task_dir : task_dirs) {
        std::error_code ignored;
        if (std::filesystem::exists(task_dir, ignored) && std::filesystem::is_empty(task_dir, ignored)) {
            std::filesystem::remove(task_dir, ignored);
        }
    }
}

void log_timing(const char *category, const std::string &task_id, const char *stage, long long elapsed_ms, bool success) {
    common::logger_or_default("timing")->info("{} | {} | {} | {} | {}", category, task_id, stage, elapsed_ms, success ? "OK" : "FAIL");
}

bool upload_sheet_artifacts(
    const common::FileUploadConfig &config,
    bool debug_mode,
    const std::string &task_id,
    Json *result_json,
    std::vector<std::string> *local_paths,
    std::string *error) {
    if (result_json == nullptr || !result_json->is_object()) {
        if (error != nullptr) {
            *error = "result json is invalid";
        }
        return false;
    }

    auto artifact_it = result_json->find("_sheetArtifacts");
    if (artifact_it == result_json->end()) {
        return true;
    }

    if (!artifact_it->is_array()) {
        if (error != nullptr) {
            *error = "_sheetArtifacts must be an array";
        }
        return false;
    }

    if (debug_mode) {
        strip_sheet_artifact_manifest(result_json, local_paths);
        return true;
    }

    if (config.url.empty() && config.file_commit_host.empty()) {
        strip_sheet_artifact_manifest(result_json, local_paths);
        return true;
    }

    std::string upload_url = config.url;
    if (!config.file_commit_host.empty()) {
        upload_url = config.file_commit_host + "/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload";
    }

    ParsedUploadUrl parsed_url;
    if (!parse_upload_url(upload_url, &parsed_url, error)) {
        return false;
    }

    std::unordered_map<std::string, Json *> sheets_by_no;
    auto sheets_it = result_json->find("sheets");
    if (sheets_it == result_json->end() || !sheets_it->is_array()) {
        if (error != nullptr) {
            *error = "result sheets array is missing";
        }
        return false;
    }
    for (auto &sheet_json : *sheets_it) {
        if (!sheet_json.is_object()) {
            continue;
        }
        const auto sheet_no = json_string_field_or_default(sheet_json, "sheetNo", "");
        if (!sheet_no.empty()) {
            sheets_by_no[sheet_no] = &sheet_json;
        }
    }

    httplib::Headers headers;
    if (!config.api_key_header.empty() && !config.api_key.empty()) {
        headers.emplace(config.api_key_header, config.api_key);
    }

    for (auto &artifact_json : *artifact_it) {
        if (!artifact_json.is_object()) {
            if (error != nullptr) {
                *error = "sheet artifact entry must be an object";
            }
            return false;
        }

        const auto sheet_id = json_string_field_or_default(artifact_json, "sheetId", "");
        const auto sheet_no = json_string_field_or_default(artifact_json, "sheetNo", "");
        const auto side = json_string_field_or_default(artifact_json, "side", "");
        const auto format = json_string_field_or_default(artifact_json, "format", "");
        const auto local_path = json_string_field_or_default(artifact_json, "localPath", "");
        const auto content_type = json_string_field_or_default(artifact_json, "contentType", "application/octet-stream");
        const auto field_name = config.field_name.empty() ? std::string("file") : config.field_name;
        const auto key_field = sheet_file_key_field(side, format);

        if (sheet_no.empty() || local_path.empty() || key_field.empty()) {
            if (error != nullptr) {
                *error = "sheet artifact entry is incomplete";
            }
            return false;
        }

        auto sheet_found = sheets_by_no.find(sheet_no);
        if (sheet_found == sheets_by_no.end()) {
            if (error != nullptr) {
                *error = "artifact sheet not found in result: " + sheet_no;
            }
            return false;
        }

        const auto file_upload_started_at = std::chrono::steady_clock::now();
        std::string content;
        if (!read_file_binary(local_path, &content, error)) {
            return false;
        }

        httplib::UploadFormDataItems items;
        items.push_back({field_name, content, std::filesystem::path(local_path).filename().string(), content_type});

        if (parsed_url.https) {
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
            if (error != nullptr) {
                *error = "https file upload requires CPPHTTPLIB_OPENSSL_SUPPORT";
            }
            return false;
#endif
    }
        httplib::Client client(std::string(parsed_url.https ? "https://" : "http://") + parsed_url.host + ":" + std::to_string(parsed_url.port));
        client.set_connection_timeout(5, 0);
        client.set_read_timeout(30, 0);
        client.set_write_timeout(30, 0);

        auto response = client.Post(parsed_url.path, headers, items);
        if (!response) {
            const auto error_str = httplib::to_string(response.error());
            if (error != nullptr) {
                *error = "artifact upload failed for task " + task_id + ": " + error_str;
            }
            common::log_json(common::logger_or_default("http"), spdlog::level::err,
                {"msg", common::json_string("artifact_upload_failed")},
                {"task_id", common::json_string(task_id)},
                {"error", common::json_string(error_str)});
            return false;
        }
        if (response->status < 200 || response->status >= 300) {
            const auto status_code = response->status;
            const auto body_preview = response->body.size() <= 1024 ? response->body : response->body.substr(0, 1024) + "... [truncated]";
            if (error != nullptr) {
                *error = "artifact upload returned http status " + std::to_string(status_code);
            }
            common::log_json(common::logger_or_default("http"), spdlog::level::err,
                {"msg", common::json_string("artifact_upload_unexpected_status")},
                {"task_id", common::json_string(task_id)},
                {"status", common::json_value(status_code)},
                {"response_body", common::json_string(body_preview)});
            return false;
        }

        Json upload_json = Json::parse(response->body, nullptr, false);
        if (upload_json.is_discarded()) {
            if (error != nullptr) {
                *error = "artifact upload response is not valid json";
            }
            return false;
        }

        auto file_key = json_path_string_or_empty(upload_json, config.response_file_key_field);
        if (file_key.empty() && upload_json.is_object() && upload_json.contains("data")) {
            file_key = json_path_string_or_empty(upload_json, "data." + config.response_file_key_field);
        }
        if (file_key.empty()) {
            if (error != nullptr) {
                *error = "artifact upload response missing file key field: " + config.response_file_key_field;
            }
            return false;
        }

        log_timing("FILE", task_id, "output_file_upload", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - file_upload_started_at).count(), true);
        artifact_json["fileKey"] = file_key;
        (*sheet_found->second)[key_field] = file_key;

        common::log_json(common::logger_or_default("http"), spdlog::level::info,
            {"msg", common::json_string("sheet_artifact_uploaded")},
            {"taskId", common::json_string(task_id)},
            {"sheetId", common::json_string(sheet_id)},
            {"sheetNo", common::json_string(sheet_no)},
            {"side", common::json_string(side)},
            {"format", common::json_string(format)},
            {"fileKey", common::json_string(file_key)},
            {"localPath", common::json_string(local_path)},
            {"contentType", common::json_string(content_type)});
    }

    log_timing("TASK", task_id, "output_file_upload", 0, true);
    const auto uploaded_count = artifact_it->size();
    strip_sheet_artifact_manifest(result_json, local_paths);
    common::log_json(common::logger_or_default("http"), spdlog::level::info,
        {"msg", common::json_string("sheet_artifact_upload_completed")},
        {"taskId", common::json_string(task_id)},
        {"uploadedCount", common::json_value(uploaded_count)});
    return true;
}

double round_tool_length(double value) {
    return std::round(value * 1000.0) / 1000.0;
}

std::string format_tool_length(double value) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss.setf(std::ios::fixed);
    oss << std::setprecision(3) << round_tool_length(value);
    return oss.str();
}

bool read_tool_string(const Json &tool, const char *key, std::string *value) {
    if (value == nullptr || !tool.is_object()) {
        return false;
    }
    const auto it = tool.find(key);
    if (it == tool.end() || !it->is_string()) {
        return false;
    }
    *value = it->get<std::string>();
    return true;
}

bool read_tool_length(const Json &tool, const char *key, double *value) {
    if (value == nullptr || !tool.is_object()) {
        return false;
    }
    const auto it = tool.find(key);
    if (it == tool.end() || !it->is_number()) {
        return false;
    }
    *value = round_tool_length(it->get<double>());
    return true;
}

// Internal constraint key. Not a frontToolList value.
// Identity is toolName + toolHolderModel + overhangLength + effectiveLength + cuttingEdgeLength.
// Field separator is ASCII unit separator so the key stays one token on the tool_identity protocol line.
std::string tool_identity_key(const Json &tool) {
    std::string tool_name;
    if (!read_tool_string(tool, "toolName", &tool_name) || tool_name.empty()) {
        return {};
    }
    std::string tool_holder_model;
    read_tool_string(tool, "toolHolderModel", &tool_holder_model);
    double overhang_length = 0.0;
    double effective_length = 0.0;
    double cutting_edge_length = 0.0;
    read_tool_length(tool, "overhangLength", &overhang_length);
    read_tool_length(tool, "effectiveLength", &effective_length);
    read_tool_length(tool, "cuttingEdgeLength", &cutting_edge_length);
    return tool_name + '\x1f' + tool_holder_model + '\x1f' +
        format_tool_length(overhang_length) + '\x1f' +
        format_tool_length(effective_length) + '\x1f' +
        format_tool_length(cutting_edge_length);
}

bool tool_identity_less(const Json &lhs, const Json &rhs) {
    const auto lhs_key = tool_identity_key(lhs);
    const auto rhs_key = tool_identity_key(rhs);
    if (lhs_key != rhs_key) {
        std::string lhs_name;
        std::string rhs_name;
        read_tool_string(lhs, "toolName", &lhs_name);
        read_tool_string(rhs, "toolName", &rhs_name);
        if (lhs_name != rhs_name) {
            return lhs_name < rhs_name;
        }
        std::string lhs_holder;
        std::string rhs_holder;
        read_tool_string(lhs, "toolHolderModel", &lhs_holder);
        read_tool_string(rhs, "toolHolderModel", &rhs_holder);
        if (lhs_holder != rhs_holder) {
            return lhs_holder < rhs_holder;
        }
        double lhs_overhang = 0.0;
        double rhs_overhang = 0.0;
        read_tool_length(lhs, "overhangLength", &lhs_overhang);
        read_tool_length(rhs, "overhangLength", &rhs_overhang);
        if (lhs_overhang != rhs_overhang) {
            return lhs_overhang < rhs_overhang;
        }
        double lhs_effective = 0.0;
        double rhs_effective = 0.0;
        read_tool_length(lhs, "effectiveLength", &lhs_effective);
        read_tool_length(rhs, "effectiveLength", &rhs_effective);
        if (lhs_effective != rhs_effective) {
            return lhs_effective < rhs_effective;
        }
        double lhs_cutting = 0.0;
        double rhs_cutting = 0.0;
        read_tool_length(lhs, "cuttingEdgeLength", &lhs_cutting);
        read_tool_length(rhs, "cuttingEdgeLength", &rhs_cutting);
        return lhs_cutting < rhs_cutting;
    }
    return false;
}

std::string tool_list_identifier(const Json &tool) {
    std::string tool_no;
    if (read_tool_string(tool, "toolNo", &tool_no) && !tool_no.empty()) {
        return tool_no;
    }
    std::string tool_name;
    read_tool_string(tool, "toolName", &tool_name);
    return tool_name;
}

}  // namespace

// Defined at http scope (not anonymous) so tests can call it directly; see tool_enrichment.h.
void enrich_tool_lists(const std::string &request_payload, Json *result_json) {
    if (result_json == nullptr || !result_json->is_object()) {
        return;
    }
    const auto req = Json::parse(request_payload, nullptr, false);
    if (req.is_discarded() || !req.is_object()) {
        return;
    }
    const auto orders_it = req.find("productionOrders");
    if (orders_it == req.end() || !orders_it->is_array()) {
        return;
    }

    // Build a map of morderNo -> pbToolList
    std::unordered_map<std::string, std::vector<Json>> order_tools_map;
    for (const auto &order : *orders_it) {
        if (!order.is_object()) {
            continue;
        }
        std::string morder_no;
        if (order.contains("morderNo") && order["morderNo"].is_string()) {
            morder_no = order["morderNo"].get<std::string>();
        }
        if (morder_no.empty()) {
            continue;
        }
        if (order.contains("pbToolList") && order["pbToolList"].is_array()) {
            std::vector<Json> tools;
            for (const auto &tool : order["pbToolList"]) {
                if (tool.is_object()) {
                    tools.push_back(tool);
                }
            }
            order_tools_map[morder_no] = std::move(tools);
        }
    }

    // Enrich sheets[].pbTotalToolList
    const auto sheets_it = result_json->find("sheets");
    if (sheets_it != result_json->end() && sheets_it->is_array()) {
        for (auto &sheet : *sheets_it) {
            if (!sheet.is_object()) {
                continue;
            }
            std::vector<Json> union_tools;
            std::set<std::string> seen_tool_keys;
            const auto parts_it = sheet.find("parts");
            if (parts_it != sheet.end() && parts_it->is_array()) {
                for (const auto &part : *parts_it) {
                    if (!part.is_object()) {
                        continue;
                    }
                    std::string part_morder;
                    if (part.contains("morderNo") && part["morderNo"].is_string()) {
                        part_morder = part["morderNo"].get<std::string>();
                    } else if (part.contains("morder_no") && part["morder_no"].is_string()) {
                        part_morder = part["morder_no"].get<std::string>();
                    }
                    if (part_morder.empty()) {
                        continue;
                    }
                    const auto tools_it = order_tools_map.find(part_morder);
                    if (tools_it != order_tools_map.end()) {
                        for (const auto &tool : tools_it->second) {
                            if (!tool.is_object()) {
                                continue;
                            }
                            const std::string tool_key = tool_identity_key(tool);
                            if (!tool_key.empty() && seen_tool_keys.insert(tool_key).second) {
                                union_tools.push_back(tool);
                            }
                        }
                    }
                }
            }
            std::sort(union_tools.begin(), union_tools.end(), tool_identity_less);
            // Only overwrite pbTotalToolList if enrichment produced tool objects;
            // otherwise keep the string-based tool list from serialization.
            if (!union_tools.empty()) {
                sheet["pbTotalToolList"] = union_tools;
            }
        }
    }

    // Enrich unplacedParts[].pbToolList
    const auto unplaced_it = result_json->find("unplacedParts");
    if (unplaced_it != result_json->end() && unplaced_it->is_array()) {
        for (auto &part : *unplaced_it) {
            if (!part.is_object()) {
                continue;
            }
            std::string part_morder;
            if (part.contains("morderNo") && part["morderNo"].is_string()) {
                part_morder = part["morderNo"].get<std::string>();
            } else if (part.contains("morder_no") && part["morder_no"].is_string()) {
                part_morder = part["morder_no"].get<std::string>();
            }
            if (part_morder.empty()) {
                continue;
            }
            const auto tools_it = order_tools_map.find(part_morder);
            if (tools_it != order_tools_map.end()) {
                part["pbToolList"] = tools_it->second;
            } else {
                part["pbToolList"] = Json::array();
            }
        }
    }
}

namespace {

bool is_present_string_field(const Json &json, const char *key) {
    if (!json.is_object()) {
        return false;
    }
    const auto it = json.find(key);
    if (it == json.end() || !it->is_string()) {
        return false;
    }
    const auto value = it->get<std::string>();
    return value.find_first_not_of(" \t\r\n") != std::string::npos;
}

bool is_present_number_field(const Json &json, const char *key) {
    if (!json.is_object()) {
        return false;
    }
    const auto it = json.find(key);
    return it != json.end() && it->is_number();
}

bool is_present_object_field(const Json &json, const char *key) {
    if (!json.is_object()) {
        return false;
    }
    const auto it = json.find(key);
    return it != json.end() && it->is_object();
}

bool is_present_non_empty_array_field(const Json &json, const char *key) {
    if (!json.is_object()) {
        return false;
    }
    const auto it = json.find(key);
    return it != json.end() && it->is_array() && !it->empty();
}

void require_string_field(const Json &json, const std::string &path, const char *key, std::vector<std::string> *missing_fields) {
    if (!is_present_string_field(json, key) && missing_fields != nullptr) {
        missing_fields->push_back(path + "." + key);
    }
}

void require_number_field(const Json &json, const std::string &path, const char *key, std::vector<std::string> *missing_fields) {
    if (!is_present_number_field(json, key) && missing_fields != nullptr) {
        missing_fields->push_back(path + "." + key);
    }
}

void require_object_field(const Json &json, const std::string &path, const char *key, std::vector<std::string> *missing_fields) {
    if (!is_present_object_field(json, key) && missing_fields != nullptr) {
        missing_fields->push_back(path + "." + key);
    }
}

void require_non_empty_array_field(const Json &json, const std::string &path, const char *key, std::vector<std::string> *missing_fields) {
    if (!is_present_non_empty_array_field(json, key) && missing_fields != nullptr) {
        missing_fields->push_back(path + "." + key);
    }
}

std::string join_required_field_paths(const std::vector<std::string> &paths) {
    std::ostringstream oss;
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (i > 0) {
            oss << ", ";
        }
        oss << paths[i];
    }
    return oss.str();
}

bool validate_required_business_result_fields(const Json &result_json, std::vector<std::string> *missing_fields) {
    if (missing_fields != nullptr) {
        missing_fields->clear();
    }
    if (!result_json.is_object()) {
        if (missing_fields != nullptr) {
            missing_fields->push_back("result");
        }
        return false;
    }

    const auto sheets_it = result_json.find("sheets");
    if (sheets_it == result_json.end() || !sheets_it->is_array() || sheets_it->empty()) {
        if (missing_fields != nullptr) {
            missing_fields->push_back("sheets");
        }
        return false;
    }

    for (std::size_t sheet_index = 0; sheet_index < sheets_it->size(); ++sheet_index) {
        const auto &sheet = (*sheets_it)[sheet_index];
        const auto sheet_path = "sheets[" + std::to_string(sheet_index) + "]";
        if (!sheet.is_object()) {
            if (missing_fields != nullptr) {
                missing_fields->push_back(sheet_path);
            }
            continue;
        }

        require_string_field(sheet, sheet_path, "panelFrontSvgFileKey", missing_fields);
        require_string_field(sheet, sheet_path, "panelBackSvgFileKey", missing_fields);
        require_number_field(sheet, sheet_path, "length", missing_fields);
        require_number_field(sheet, sheet_path, "width", missing_fields);
        require_number_field(sheet, sheet_path, "height", missing_fields);
        require_number_field(sheet, sheet_path, "thickness", missing_fields);
        require_number_field(sheet, sheet_path, "utilization", missing_fields);
        require_non_empty_array_field(sheet, sheet_path, "pbTotalToolList", missing_fields);
        require_non_empty_array_field(sheet, sheet_path, "parts", missing_fields);

        const auto parts_it = sheet.find("parts");
        if (parts_it == sheet.end() || !parts_it->is_array()) {
            continue;
        }
        for (std::size_t part_index = 0; part_index < parts_it->size(); ++part_index) {
            const auto &part = (*parts_it)[part_index];
            const auto part_path = sheet_path + ".parts[" + std::to_string(part_index) + "]";
            if (!part.is_object()) {
                if (missing_fields != nullptr) {
                    missing_fields->push_back(part_path);
                }
                continue;
            }

            require_string_field(part, part_path, "morderNo", missing_fields);
            require_number_field(part, part_path, "sortNumber", missing_fields);
            require_number_field(part, part_path, "processingSequence", missing_fields);
            require_object_field(part, part_path, "front", missing_fields);
            require_object_field(part, part_path, "back", missing_fields);

            const auto front_it = part.find("front");
            if (front_it != part.end() && front_it->is_object()) {
                require_number_field(*front_it, part_path + ".front", "x", missing_fields);
                require_number_field(*front_it, part_path + ".front", "y", missing_fields);
                require_number_field(*front_it, part_path + ".front", "rotation", missing_fields);
            }

            const auto back_it = part.find("back");
            if (back_it != part.end() && back_it->is_object()) {
                require_number_field(*back_it, part_path + ".back", "x", missing_fields);
                require_number_field(*back_it, part_path + ".back", "y", missing_fields);
                require_number_field(*back_it, part_path + ".back", "rotation", missing_fields);
            }
        }
    }

    return missing_fields == nullptr || missing_fields->empty();
}

bool is_terminal_status(TaskStatus status) {
    return status == TaskStatus::Completed || status == TaskStatus::Failed || status == TaskStatus::Cancelled;
}

bool has_exposed_business_result(const TaskVersionRecord &record) {
    return (record.status == TaskStatus::Completed || record.status == TaskStatus::Failed) &&
        record.expose_result && !record.result_json.empty();
}

Json serialize_task_projection(const TaskVersionRecord &record, const std::optional<std::size_t> &queue_position) {
    Json json = Json::object();
    json["taskId"] = record.task_id;
    json["requestHash"] = record.request_hash;
    json["taskStatus"] = task_status_to_string(record.status);
    json["queuePosition"] = queue_position.has_value() ? Json(*queue_position) : Json(nullptr);
    json["submittedAt"] = record.submitted_at.empty() ? Json(nullptr) : Json(record.submitted_at);
    json["startedAt"] = record.started_at.empty() ? Json(nullptr) : Json(record.started_at);
    json["finishedAt"] = record.finished_at.empty() ? Json(nullptr) : Json(record.finished_at);
    json["failureSummary"] = record.failure_summary.empty() ? Json(nullptr) : Json(record.failure_summary);
    if (has_exposed_business_result(record)) {
        json["result"] = parse_json_text(record.result_json);
    }
    return json;
}

Json serialize_string_array(const std::vector<std::string> &values) {
    Json array = Json::array();
    for (const auto &value : values) {
        array.push_back(value);
    }
    return array;
}

Json serialize_failure_detail_json(const WorkerFailureDetail &detail) {
    return Json{{"errorId", detail.errorId}, {"message", detail.message}};
}

std::string serialize_failed_business_result_json(
    const std::string &task_id,
    const std::string &failure_key,
    const WorkerFailureDetail &detail) {
    Json failure_details = Json::object();
    failure_details[failure_key] = serialize_failure_detail_json(detail);

    Json json = Json::object();
    json["taskId"] = task_id;
    json["trimmingApplied"] = 0;
    json["nestingDuration"] = 0.0;
    json["coordinateOrigin"] = "bottom-left";
    json["totalPartsInput"] = 0;
    json["placedPartCount"] = 0;
    json["unplacedPartCount"] = 0;
    json["successfulMorders"] = Json::array();
    json["failedMorders"] = Json::array();
    json["failureDetails"] = std::move(failure_details);
    json["contours"] = Json::array();
    json["unplacedParts"] = Json::array();
    json["sheets"] = Json::array();
    return json.dump();
}

std::string serialize_failed_business_result_json(
    const std::string &task_id,
    const std::unordered_map<std::string, WorkerFailureDetail> &prefailed) {
    std::vector<std::string> keys;
    keys.reserve(prefailed.size());
    for (const auto &entry : prefailed) {
        keys.push_back(entry.first);
    }
    std::sort(keys.begin(), keys.end());

    Json failed_morders = Json::array();
    Json failure_details = Json::object();
    for (const auto &key : keys) {
        failed_morders.push_back(key);
        failure_details[key] = serialize_failure_detail_json(prefailed.at(key));
    }

    Json json = Json::object();
    json["taskId"] = task_id;
    json["trimmingApplied"] = 0;
    json["nestingDuration"] = 0.0;
    json["coordinateOrigin"] = "bottom-left";
    json["totalPartsInput"] = 0;
    json["placedPartCount"] = 0;
    json["unplacedPartCount"] = 0;
    json["successfulMorders"] = Json::array();
    json["failedMorders"] = std::move(failed_morders);
    json["failureDetails"] = std::move(failure_details);
    json["contours"] = Json::array();
    json["unplacedParts"] = Json::array();
    json["sheets"] = Json::array();
    return json.dump();
}

std::string format_failure_reason(const WorkerFailureDetail &detail) {
    return detail.errorId + ": " + detail.message;
}

bool is_auth_error(const std::string &message) {
    return message == "missing api key" || message == "invalid api key";
}

std::string join_pipe(const std::vector<std::string> &values) {
    std::string joined;
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index > 0) {
            joined.push_back('|');
        }
        joined += values[index];
    }
    return joined;
}

std::string sanitize_filename_component(std::string_view value) {
    std::string sanitized;
    sanitized.reserve(value.size());
    for (const char ch : value) {
        if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '-' || ch == '_') {
            sanitized.push_back(ch);
        } else {
            sanitized.push_back('_');
        }
    }
    if (sanitized.empty()) {
        sanitized = "task";
    }
    return sanitized;
}

std::string getenv_copy(const char *name) {
    const char *value = std::getenv(name);
    return value == nullptr ? std::string{} : std::string(value);
}

void append_nesting_test_hook(const WorkerTaskContext &context, std::ostringstream *output) {
    const auto hook_task_id = getenv_copy("NESTING_WORKER_TEST_SLOW_TASK_ID");
    if (hook_task_id.empty() || hook_task_id != context.taskId) {
        return;
    }

    const auto sleep_ms_text = getenv_copy("NESTING_WORKER_TEST_SLOW_SLEEP_MS");
    if (!sleep_ms_text.empty()) {
        char *end = nullptr;
        const auto parsed = std::strtol(sleep_ms_text.c_str(), &end, 10);
        if (end != sleep_ms_text.c_str() && *end == '\0' && parsed > 0) {
            *output << "test_hook_sleep_ms=" << parsed << '\n';
        }
    }

    const auto marker_path = getenv_copy("NESTING_WORKER_TEST_SLOW_MARKER_PATH");
    if (!marker_path.empty()) {
        *output << "test_hook_marker_path=" << marker_path << '\n';
    }
}

std::string serialize_task_context_input(const WorkerTaskContext &context) {
    std::ostringstream output;
    output << "task_id=" << context.taskId << '\n';
    output << "request_hash=" << context.requestHash << '\n';
    output << "trigger_type=" << context.triggerType << '\n';
    output << "timeout_seconds=" << context.timeoutSeconds << '\n';
    output << "trimming=" << context.trimming << '\n';
    output << "trimming_gap=" << context.trimmingGap << '\n';
    output << "trimming_min_width=" << context.trimmingMinWidth << '\n';
    output << "trimming_min_length=" << context.trimmingMinLength << '\n';
    for (const auto &sheet : context.sheetSpecs) {
        output << "sheet="
               << sheet.sheetId << ','
               << sheet.sizeType << ','
               << sheet.utilization << ','
               << sheet.partSpacing << ','
               << sheet.width << ','
               << sheet.height << ','
               << sheet.thickness << ','
               << sheet.material << ','
               << sheet.marginTop << ','
               << sheet.marginBottom << ','
               << sheet.marginLeft << ','
               << sheet.marginRight << '\n';
    }
    for (const auto &order : context.orders) {
        output << "order="
               << order.morderNo << ','
               << order.materialSpecification << ','
               << order.quantity << ','
               << order.marginX << ','
               << order.marginY << ','
               << join_pipe(order.frontToolList) << ','
               << join_pipe(order.backToolList) << ','
               << order.contour_id << '\n';
        if (!order.frontToolIdentityList.empty() || !order.backToolIdentityList.empty()) {
            output << "tool_identity="
                   << order.morderNo << ','
                   << join_pipe(order.frontToolIdentityList) << ','
                   << join_pipe(order.backToolIdentityList) << '\n';
        }
    }
    std::vector<std::string> prefailedKeys;
    prefailedKeys.reserve(context.prefailedMorders.size());
    for (const auto &entry : context.prefailedMorders) {
        prefailedKeys.push_back(entry.first);
    }
    std::sort(prefailedKeys.begin(), prefailedKeys.end());
    for (const auto &key : prefailedKeys) {
        const auto &detail = context.prefailedMorders.at(key);
        output << "prefailed=" << key << ',' << detail.errorId << ',' << detail.message << '\n';
    }
    append_nesting_test_hook(context, &output);
    return output.str();
}

Json serialize_projection_task_context_json(const WorkerTaskContext &context) {
    Json json = Json::object();
    json["taskId"] = context.taskId;
    json["requestHash"] = context.requestHash;
    json["triggerType"] = context.triggerType;
    json["timeoutSeconds"] = context.timeoutSeconds;
    json["trimming"] = context.trimming;
    json["trimmingGap"] = context.trimmingGap;
    json["trimmingMinWidth"] = context.trimmingMinWidth;
    json["trimmingMinLength"] = context.trimmingMinLength;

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
    for (const auto &order : context.orders) {
        orders.push_back(Json{{"morderNo", order.morderNo},
            {"model", order.materialSpecification},
            {"quantity", order.quantity},
            {"contour_id", order.contour_id},
            {"blankAllowance", Json{{"x", order.marginX}, {"y", order.marginY}}},
            {"frontToolList", order.frontToolList},
            {"backToolList", order.backToolList}});
    }
    json["orderContexts"] = std::move(orders);

    Json failure_details = Json::object();
    for (const auto &entry : context.prefailedMorders) {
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

std::filesystem::path current_process_path() {
#ifdef _WIN32
    std::wstring buffer(MAX_PATH, L'\0');
    while (true) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            return {};
        }
        if (length < buffer.size() - 1) {
            buffer.resize(length);
            return std::filesystem::path(buffer);
        }
        buffer.resize(buffer.size() * 2);
    }
#else
    std::vector<char> buffer(4096, '\0');
    while (true) {
        const auto length = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
        if (length < 0) {
            return {};
        }
        if (static_cast<std::size_t>(length) < buffer.size() - 1) {
            buffer[static_cast<std::size_t>(length)] = '\0';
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

std::filesystem::path resolve_nesting_worker_path() {
    const auto processPath = current_process_path();
    if (processPath.empty()) {
        return {};
    }
    const auto executableDir = processPath.parent_path();
#ifdef _WIN32
    const auto workerName = std::filesystem::path("nesting_worker.exe");
#else
    const auto workerName = std::filesystem::path("nesting_worker");
#endif

    const std::vector<std::filesystem::path> candidates = {
        executableDir / workerName,
        executableDir.parent_path() / workerName,
        executableDir.parent_path().parent_path() / "src" / "bin" / executableDir.filename() / workerName,
    };
    for (const auto &candidate : candidates) {
        if (!candidate.empty() && std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
    return candidates.front();
}

std::filesystem::path resolve_contour_worker_path() {
    const auto processPath = current_process_path();
    if (processPath.empty()) {
        return {};
    }
    const auto executableDir = processPath.parent_path();
#ifdef _WIN32
    const auto workerName = std::filesystem::path("contour_worker.exe");
#else
    const auto workerName = std::filesystem::path("contour_worker");
#endif

    const std::vector<std::filesystem::path> candidates = {
        executableDir / workerName,
        executableDir.parent_path() / workerName,
        executableDir.parent_path().parent_path() / "src" / "bin" / executableDir.filename() / workerName,
    };
    for (const auto &candidate : candidates) {
        if (!candidate.empty() && std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
    return candidates.front();
}

#ifdef _WIN32
std::wstring quote_windows_argument(const std::wstring &argument) {
    if (argument.empty()) {
        return L"\"\"";
    }
    if (argument.find_first_of(L" \t\"") == std::wstring::npos) {
        return argument;
    }

    std::wstring quoted = L"\"";
    std::size_t backslashCount = 0;
    for (const wchar_t ch : argument) {
        if (ch == L'\\') {
            ++backslashCount;
            continue;
        }
        if (ch == L'\"') {
            quoted.append(backslashCount * 2 + 1, L'\\');
            quoted.push_back(L'\"');
            backslashCount = 0;
            continue;
        }
        if (backslashCount > 0) {
            quoted.append(backslashCount, L'\\');
            backslashCount = 0;
        }
        quoted.push_back(ch);
    }
    if (backslashCount > 0) {
        quoted.append(backslashCount * 2, L'\\');
    }
    quoted.push_back(L'\"');
    return quoted;
}
#endif

std::string trim_text(const std::string &text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

std::string summarize_request_line(std::string_view raw_request) {
    const auto line_end = raw_request.find_first_of("\r\n");
    if (line_end == std::string_view::npos) {
        return std::string(raw_request);
    }
    return std::string(raw_request.substr(0, line_end));
}

Json build_request_exception_context_json(std::string_view raw_request, const std::string &reason) {
    return {
        {"stage", "handle_request"},
        {"rawBytes", common::json_value(raw_request.size())},
        {"requestLine", common::json_string(summarize_request_line(raw_request))},
        {"reason", common::json_string(reason)},
    };
}

Json build_task_execution_exception_context_json(
    const TaskVersionRecord &record,
    const std::string &stage,
    const std::string &reason,
    const WorkerTaskContext *context = nullptr) {
    Json json = {
        {"taskId", record.task_id},
        {"requestHash", record.request_hash},
        {"version", common::json_value(record.version)},
        {"taskStatus", task_status_to_string(record.status)},
        {"stage", stage},
        {"reason", reason},
    };
    if (context != nullptr) {
        json["sheetCount"] = common::json_value(context->sheetSpecs.size());
        json["readyOrderCount"] = common::json_value(context->orders.size());
        json["prefailedCount"] = common::json_value(context->prefailedMorders.size());
    }
    return json;
}

std::string json_string_field_or_default(const Json &json, const char *key, std::string default_value);
std::size_t json_size_field_or_default(const Json &json, const char *key, std::size_t default_value);
int json_trimming_applied(const Json &json);
void copy_trimming_applied(const Json &source, Json *target);

std::string first_failure_reason_from_json(const Json &json) {
    const auto failureDetails = json.find("failureDetails");
    if (failureDetails == json.end() || !failureDetails->is_object() || failureDetails->empty()) {
        return {};
    }
    const auto first = failureDetails->begin();
    if (!first.value().is_object()) {
        return first.key();
    }
    const auto message = json_string_field_or_default(first.value(), "message", std::string{});
    if (message.empty()) {
        return first.key();
    }
    return first.key() + ": " + message;
}

std::string json_string_field_or_default(const Json &json, const char *key, std::string default_value) {
    if (!json.is_object()) {
        return default_value;
    }
    const auto it = json.find(key);
    if (it == json.end() || it->is_null() || !it->is_string()) {
        return default_value;
    }
    return it->get<std::string>();
}

std::size_t json_size_field_or_default(const Json &json, const char *key, std::size_t default_value) {
    if (!json.is_object()) {
        return default_value;
    }
    const auto it = json.find(key);
    if (it == json.end() || it->is_null()) {
        return default_value;
    }
    if (it->is_number_unsigned()) {
        return it->get<std::size_t>();
    }
    if (it->is_number_integer()) {
        const auto value = it->get<long long>();
        return value >= 0 ? static_cast<std::size_t>(value) : default_value;
    }
    return default_value;
}

int json_trimming_applied(const Json &json) {
    if (!json.is_object()) {
        return 0;
    }
    const auto it = json.find("trimmingApplied");
    if (it == json.end() || it->is_null()) {
        return 0;
    }
    if (it->is_boolean()) {
        return it->get<bool>() ? 1 : 0;
    }
    if (it->is_number_integer()) {
        return it->get<int>() != 0 ? 1 : 0;
    }
    if (it->is_number()) {
        return it->get<double>() != 0.0 ? 1 : 0;
    }
    return 0;
}

void copy_trimming_applied(const Json &source, Json *target) {
    if (target == nullptr || !target->is_object()) {
        return;
    }
    (*target)["trimmingApplied"] = json_trimming_applied(source);
}

std::string format_failure_reason_from_json(const Json &json, const WorkerTaskContext &context) {
    const auto taskFailure = json.find("taskFailureDetail");
    if (taskFailure != json.end() && taskFailure->is_object()) {
        const auto errorId = json_string_field_or_default(*taskFailure, "errorId", std::string{});
        const auto message = json_string_field_or_default(*taskFailure, "message", std::string{});
        if (errorId.empty()) {
            return message;
        }
        if (message.empty()) {
            return errorId;
        }
        return errorId + ": " + message;
    }
    const auto firstFailure = first_failure_reason_from_json(json);
    if (!firstFailure.empty()) {
        return firstFailure;
    }
    if (!context.prefailedMorders.empty()) {
        const auto first = context.prefailedMorders.begin();
        return first->first + ": " + first->second.message;
    }
    return "nesting execution failed";
}

std::string chinese_failure_summary(const std::map<std::string, std::string> &error_descriptions,
                                    const Json &result_json,
                                    const std::string &fallback_reason) {
    auto description_for = [&](const std::string &error_id) -> std::string {
        const auto it = error_descriptions.find(error_id);
        return it != error_descriptions.end() && !it->second.empty() ? it->second : std::string{};
    };
    auto description_from = [&](const Json &detail) -> std::string {
        return detail.is_object()
            ? description_for(json_string_field_or_default(detail, "errorId", std::string{}))
            : std::string{};
    };

    const auto task_failure = result_json.find("taskFailureDetail");
    if (task_failure != result_json.end()) {
        if (const auto description = description_from(*task_failure); !description.empty()) {
            return description;
        }
    }
    const auto failure_details = result_json.find("failureDetails");
    if (failure_details != result_json.end() && failure_details->is_object() && !failure_details->empty()) {
        if (const auto description = description_from(failure_details->begin().value()); !description.empty()) {
            return description;
        }
    }

    if (fallback_reason == "all_orders_contour_failed") return "所有制令的轮廓提取均失败";
    if (fallback_reason == "missing placement plan from nesting worker") return "套料工作进程未返回排样方案";
    if (fallback_reason == "invalid projection worker result") return "投影工作进程返回结果无效";
    if (fallback_reason == "missing business result from projection worker") return "投影工作进程未返回业务结果";
    return "套料任务执行失败";
}
// Inject a Chinese error description (errorDesc) into the result's taskFailureDetail object.
// The description is looked up from config errorDescriptions by errorId; when the errorId is
// not configured, it falls back to the English message text. Returns true if the result JSON
// was modified.
bool enrich_task_failure_error_desc(
    const std::map<std::string, std::string> &error_descriptions,
    Json *result_json) {
    if (result_json == nullptr || !result_json->is_object()) {
        return false;
    }
    const auto detail_it = result_json->find("taskFailureDetail");
    if (detail_it == result_json->end() || !detail_it->is_object()) {
        return false;
    }
    Json &detail = *detail_it;
    const auto error_id = json_string_field_or_default(detail, "errorId", std::string{});
    const auto message = json_string_field_or_default(detail, "message", std::string{});
    std::string error_desc = message;  // fallback: English message text
    const auto map_it = error_descriptions.find(error_id);
    if (map_it != error_descriptions.end() && !map_it->second.empty()) {
        error_desc = map_it->second;
    }
    detail["errorDesc"] = error_desc;
    return true;
}

bool run_nesting_worker_process(
    const WorkerTaskContext &context,
    std::string *serialized_result,
    Json *parsed_result,
    std::string *error,
    std::function<void(void *)> on_process_ready = nullptr) {
    const auto workerPath = resolve_nesting_worker_path();
    if (workerPath.empty() || !std::filesystem::exists(workerPath)) {
        if (error != nullptr) {
            *error = "nesting worker executable not found: " + workerPath.string();
        }
        return false;
    }

    const auto tempDir = std::filesystem::temp_directory_path();
    const auto uniqueStem = sanitize_filename_component(context.taskId) + "-" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto inputPath = tempDir / ("nesting-worker-input-" + uniqueStem + ".txt");
    const auto outputPath = tempDir / ("nesting-worker-output-" + uniqueStem + ".json");
    const auto errorPath = tempDir / ("nesting-worker-error-" + uniqueStem + ".txt");

    auto cleanup = [&]() {
        std::error_code ignored;
        std::filesystem::remove(inputPath, ignored);
        std::filesystem::remove(outputPath, ignored);
        std::filesystem::remove(errorPath, ignored);
    };

    {
        std::ofstream input(inputPath, std::ios::binary);
        if (!input) {
            cleanup();
            if (error != nullptr) {
                *error = "unable to create nesting worker input file";
            }
            return false;
        }
        input << serialize_task_context_input(context);
    }

    int exitCode = -1;
#ifdef _WIN32
    const std::wstring command = quote_windows_argument(workerPath.wstring()) + L" --json --output " +
        quote_windows_argument(outputPath.wstring()) + L" " + quote_windows_argument(inputPath.wstring());
    std::wstring mutableCommand = command;
    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo{};
    const auto created = CreateProcessW(
        nullptr,
        mutableCommand.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        workerPath.parent_path().wstring().c_str(),
        &startupInfo,
        &processInfo);
    if (!created) {
        cleanup();
        if (error != nullptr) {
            *error = "failed to start nesting worker process";
        }
        return false;
    }

    if (on_process_ready) {
        on_process_ready(processInfo.hProcess);
    }

    const DWORD waitMs = static_cast<DWORD>(std::max(context.timeoutSeconds, 1) * 1000 + 5000);
    const auto waitResult = WaitForSingleObject(processInfo.hProcess, waitMs);
    if (waitResult == WAIT_TIMEOUT) {
        TerminateProcess(processInfo.hProcess, 1);
        WaitForSingleObject(processInfo.hProcess, 5000);
        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);
        cleanup();
        if (error != nullptr) {
            *error = "nesting worker timed out";
        }
        return false;
    }
    DWORD rawExitCode = 1;
    GetExitCodeProcess(processInfo.hProcess, &rawExitCode);
    exitCode = static_cast<int>(rawExitCode);
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
#else
    const std::vector<std::string> arguments = {
        workerPath.string(),
        "--json",
        "--output",
        outputPath.string(),
        "--error-output",
        errorPath.string(),
        inputPath.string(),
    };
    if (!run_posix_process(
            workerPath,
            arguments,
            workerPath.parent_path(),
            std::chrono::milliseconds(static_cast<long long>(std::max(context.timeoutSeconds, 1) * 1000 + 5000)),
            on_process_ready,
            &exitCode,
            error)) {
        cleanup();
        if (error != nullptr && error->empty()) {
            *error = "failed to start nesting worker process";
        }
        return false;
    }
#endif

    std::ifstream output(outputPath, std::ios::binary);
    std::ifstream errorInput(errorPath, std::ios::binary);
    std::string outputText((std::istreambuf_iterator<char>(output)), std::istreambuf_iterator<char>());
    const std::string errorText((std::istreambuf_iterator<char>(errorInput)), std::istreambuf_iterator<char>());
    cleanup();

    if (exitCode != 0 && trim_text(outputText).empty()) {
        if (error != nullptr) {
            *error = trim_text(errorText).empty() ? "nesting worker process failed" : trim_text(errorText);
        }
        common::log_json(common::logger_or_default("http"), spdlog::level::err,
            {"msg", common::json_string("nesting_worker_process_failed")},
            {"taskId", common::json_string(context.taskId)},
            {"exitCode", common::json_value(exitCode)},
            {"stderrSize", common::json_value(errorText.size())},
            {"reason", common::json_string(error != nullptr ? *error : "unknown")});
        return false;
    }

    const auto parsed = Json::parse(outputText, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        if (error != nullptr) {
            *error = "invalid nesting worker response";
        }
        common::log_json(common::logger_or_default("http"), spdlog::level::err,
            {"msg", common::json_string("nesting_worker_invalid_response")},
            {"taskId", common::json_string(context.taskId)},
            {"exitCode", common::json_value(exitCode)},
            {"outputSize", common::json_value(outputText.size())});
        return false;
    }

    if (serialized_result != nullptr) {
        *serialized_result = outputText;
    }
    if (parsed_result != nullptr) {
        *parsed_result = parsed;
    }
    return true;
}

bool is_network_source(const std::string &source) {
    return source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0;
}

bool is_absolute_path(const std::string &source) {
    if (source.empty()) {
        return false;
    }
#ifdef _WIN32
    if (source.size() >= 2 && std::isalpha(static_cast<unsigned char>(source[0])) && source[1] == ':') {
        return true;
    }
    if (source[0] == '\\' || source[0] == '/') {
        return true;
    }
    return false;
#else
    return source[0] == '/';
#endif
}

bool resolve_file_key_to_url(
    const common::ContourRuntimeConfig &contour_config,
    const std::string &file_key,
    std::string *resolved_url,
    std::string *error) {
    if (resolved_url == nullptr) {
        if (error != nullptr) {
            *error = "resolved_url output is null";
        }
        return false;
    }

    if (contour_config.aps_file_preview_url.empty()) {
        if (error != nullptr) {
            *error = "file key resolution is not configured (missing contour.apsFilePreviewUrl)";
        }
        return false;
    }
    const std::string preview_url = contour_config.aps_file_preview_url;

    const auto scheme_pos = preview_url.find("://");
    if (scheme_pos == std::string::npos) {
        if (error != nullptr) {
            *error = "invalid file preview url: " + preview_url;
        }
        return false;
    }

    const auto scheme = preview_url.substr(0, scheme_pos);
    const auto authority_start = scheme_pos + 3;
    const auto path_pos = preview_url.find('/', authority_start);
    const auto host = path_pos == std::string::npos
        ? preview_url.substr(authority_start)
        : preview_url.substr(authority_start, path_pos - authority_start);
    const auto path = path_pos == std::string::npos
        ? "/"
        : preview_url.substr(path_pos);

    const auto colon_pos = host.rfind(':');
    auto host_part = host;
    int port = (scheme == "https") ? 443 : 80;
    if (colon_pos != std::string::npos && host.find(']') == std::string::npos) {
        host_part = host.substr(0, colon_pos);
        try {
            port = std::stoi(host.substr(colon_pos + 1));
        } catch (...) {
            if (error != nullptr) {
                *error = "invalid file preview url port";
            }
            return false;
        }
    }

    httplib::Headers headers;
    if (!contour_config.aps_file_preview_api_key.empty()) {
        headers.emplace("Authorization", "Bearer " + contour_config.aps_file_preview_api_key);
    }
    headers.emplace("Content-Type", "application/json");

    httplib::Client client(std::string(scheme == "https" ? "https://" : "http://") + host_part + ":" + std::to_string(port));
    const auto timeout_sec = std::max<std::size_t>(contour_config.aps_file_preview_timeout_seconds, 1U);
    client.set_connection_timeout(static_cast<long>(timeout_sec), 0);
    client.set_read_timeout(static_cast<long>(timeout_sec), 0);

    const auto body = Json::array({file_key}).dump();
    auto response = client.Post(path, headers, body, "application/json");
    if (!response) {
        const auto error_str = httplib::to_string(response.error());
        if (error != nullptr) {
            *error = "file preview api request failed: " + error_str;
        }
        common::log_json(common::logger_or_default("http"), spdlog::level::err,
            {"msg", common::json_string("file_preview_api_failed")},
            {"file_key", common::json_string(file_key)},
            {"error", common::json_string(error_str)});
        return false;
    }
    if (response->status < 200 || response->status >= 300) {
        const auto status_code = response->status;
        const auto body_preview = response->body.size() <= 1024 ? response->body : response->body.substr(0, 1024) + "... [truncated]";
        if (error != nullptr) {
            *error = "file preview api returned http status " + std::to_string(status_code);
        }
        common::log_json(common::logger_or_default("http"), spdlog::level::err,
            {"msg", common::json_string("file_preview_api_unexpected_status")},
            {"file_key", common::json_string(file_key)},
            {"status", common::json_value(status_code)},
            {"response_body", common::json_string(body_preview)});
        return false;
    }

    const auto response_json = Json::parse(response->body, nullptr, false);
    if (response_json.is_discarded() || !response_json.is_object()) {
        if (error != nullptr) {
            *error = "file preview api response is not valid json";
        }
        return false;
    }

    const auto data_it = response_json.find("data");
    if (data_it == response_json.end() || !data_it->is_array() || data_it->empty()) {
        if (error != nullptr) {
            *error = "file preview api response missing or empty data array";
        }
        return false;
    }

    const auto &first_item = (*data_it)[0];
    if (!first_item.is_object()) {
        if (error != nullptr) {
            *error = "file preview api response data[0] is not an object";
        }
        return false;
    }

    const auto url_field = json_string_field_or_default(first_item, "url", std::string{});
    if (url_field.empty()) {
        if (error != nullptr) {
            *error = "file preview api response missing url field";
        }
        return false;
    }

    *resolved_url = url_field;
    return true;
}

std::string summarize_source(std::string_view source) {
    constexpr std::size_t max_length = 160;
    if (source.size() <= max_length) {
        return std::string(source);
    }
    return std::string(source.substr(0, max_length - 3)) + "...";
}

bool has_started_task(const TaskVersionRecord &record) {
    return record.version != 0;
}

bool run_contour_worker_process(
    const contour::DxfAccessDescriptor &descriptor,
    std::string *contour_id,
    std::string *error,
    std::function<void(void *)> on_process_ready = nullptr) {
    const auto workerPath = resolve_contour_worker_path();
    if (workerPath.empty() || !std::filesystem::exists(workerPath)) {
        if (error != nullptr) {
            *error = "contour worker executable not found: " + workerPath.string();
        }
        return false;
    }

    const auto tempDir = std::filesystem::temp_directory_path();
    const auto uniqueStem = sanitize_filename_component(descriptor.task_id.empty() ? descriptor.morder_no : descriptor.task_id) +
        "-" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto outputPath = tempDir / ("contour-worker-output-" + uniqueStem + ".txt");
    const auto errorPath = tempDir / ("contour-worker-error-" + uniqueStem + ".txt");

    auto cleanup = [&]() {
        std::error_code ignored;
        std::filesystem::remove(outputPath, ignored);
        std::filesystem::remove(errorPath, ignored);
    };

    int exitCode = -1;
#ifdef _WIN32
    const auto waitGraceMs = descriptor.kind == contour::SourceKind::Url ? 1000ULL : 10000ULL;
    std::wstring command = quote_windows_argument(workerPath.wstring()) +
        L" --output " + quote_windows_argument(outputPath.wstring()) +
        L" --error-output " + quote_windows_argument(errorPath.wstring()) +
        L" kind=" + std::wstring(descriptor.kind == contour::SourceKind::Url ? L"url" : L"local") +
        L" location=" + quote_windows_argument(std::filesystem::path(descriptor.location).wstring()) +
        L" task_id=" + quote_windows_argument(std::filesystem::path(descriptor.task_id).wstring()) +
        L" request_hash=" + quote_windows_argument(std::filesystem::path(descriptor.request_hash).wstring()) +
        L" morder_no=" + quote_windows_argument(std::filesystem::path(descriptor.morder_no).wstring()) +
        L" max_bytes=" + std::to_wstring(descriptor.max_bytes) +
        L" download_timeout_seconds=" + std::to_wstring(descriptor.download_timeout_seconds);
    if (descriptor.kind == contour::SourceKind::Url && !descriptor.authorized_url.empty()) {
        command += L" authorized_url=" + quote_windows_argument(std::filesystem::path(descriptor.authorized_url).wstring());
    }
    if (descriptor.kind == contour::SourceKind::LocalPath && !descriptor.canonical_path.empty()) {
        command += L" canonical_path=" + quote_windows_argument(std::filesystem::path(descriptor.canonical_path).wstring());
    }
    if (!descriptor.allowed_dxf_domains.empty()) {
        command += L" allowed_dxf_domains=" + quote_windows_argument(std::filesystem::path(join_allowed_domains(descriptor.allowed_dxf_domains)).wstring());
    }

    std::wstring mutableCommand = std::move(command);
    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo{};
    const auto created = CreateProcessW(
        nullptr,
        mutableCommand.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        workerPath.parent_path().wstring().c_str(),
        &startupInfo,
        &processInfo);
    if (!created) {
        cleanup();
        if (error != nullptr) {
            *error = "failed to start contour worker process";
        }
        return false;
    }
    if (on_process_ready) {
        on_process_ready(processInfo.hProcess);
    }
    const DWORD waitMs = static_cast<DWORD>(std::max<std::size_t>(descriptor.download_timeout_seconds, 1U) * 1000 + waitGraceMs);
    const auto waitResult = WaitForSingleObject(processInfo.hProcess, waitMs);
    if (waitResult == WAIT_TIMEOUT) {
        TerminateProcess(processInfo.hProcess, 1);
        WaitForSingleObject(processInfo.hProcess, 5000);
        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);
        cleanup();
        if (error != nullptr) {
            *error = "contour worker timed out";
        }
        return false;
    }
    DWORD rawExitCode = 1;
    GetExitCodeProcess(processInfo.hProcess, &rawExitCode);
    exitCode = static_cast<int>(rawExitCode);
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
#else
    std::vector<std::string> arguments = {
        workerPath.string(),
        "--output",
        outputPath.string(),
        "--error-output",
        errorPath.string(),
        std::string("kind=") + (descriptor.kind == contour::SourceKind::Url ? "url" : "local"),
        "location=" + descriptor.location,
        "task_id=" + descriptor.task_id,
        "request_hash=" + descriptor.request_hash,
        "morder_no=" + descriptor.morder_no,
        "max_bytes=" + std::to_string(descriptor.max_bytes),
        "download_timeout_seconds=" + std::to_string(descriptor.download_timeout_seconds),
    };
    if (descriptor.kind == contour::SourceKind::Url && !descriptor.authorized_url.empty()) {
        arguments.push_back("authorized_url=" + descriptor.authorized_url);
    }
    if (descriptor.kind == contour::SourceKind::LocalPath && !descriptor.canonical_path.empty()) {
        arguments.push_back("canonical_path=" + descriptor.canonical_path);
    }
    if (!descriptor.allowed_dxf_domains.empty()) {
        arguments.push_back("allowed_dxf_domains=" + join_allowed_domains(descriptor.allowed_dxf_domains));
    }

    if (!run_posix_process(
            workerPath,
            arguments,
            workerPath.parent_path(),
            std::chrono::milliseconds(static_cast<long long>(std::max<std::size_t>(descriptor.download_timeout_seconds, 1U) * 1000 +
                (descriptor.kind == contour::SourceKind::Url ? 1000ULL : 10000ULL))),
            on_process_ready,
            &exitCode,
            error)) {
        cleanup();
        if (error != nullptr && error->empty()) {
            *error = "failed to start contour worker process";
        }
        return false;
    }
#endif

    std::ifstream output(outputPath, std::ios::binary);
    std::ifstream errorInput(errorPath, std::ios::binary);
    const std::string outputText((std::istreambuf_iterator<char>(output)), std::istreambuf_iterator<char>());
    const std::string errorText((std::istreambuf_iterator<char>(errorInput)), std::istreambuf_iterator<char>());
    cleanup();

    if (exitCode != 0) {
        if (error != nullptr) {
            *error = trim_text(errorText).empty() ? "contour worker process failed" : trim_text(errorText);
        }
        common::log_json(common::logger_or_default("http"), spdlog::level::err,
            {"msg", common::json_string("contour_worker_process_failed")},
            {"taskId", common::json_string(descriptor.task_id)},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"exitCode", common::json_value(exitCode)},
            {"stderrSize", common::json_value(errorText.size())},
            {"reason", common::json_string(error != nullptr ? *error : "unknown")});
        return false;
    }

    const auto trimmedOutput = trim_text(outputText);
    if (trimmedOutput.empty()) {
        if (error != nullptr) {
            *error = "empty contour worker response";
        }
        common::log_json(common::logger_or_default("http"), spdlog::level::err,
            {"msg", common::json_string("contour_worker_empty_response")},
            {"taskId", common::json_string(descriptor.task_id)},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"exitCode", common::json_value(exitCode)});
        return false;
    }
    if (contour_id != nullptr) {
        *contour_id = trimmedOutput;
    }
    return true;
}

const Json *find_member(const Json &json, std::string_view key) {
    if (!json.is_object()) {
        return nullptr;
    }
    const auto key_text = std::string(key);
    if (!json.contains(key_text)) {
        return nullptr;
    }
    return &json[key_text];
}

bool read_string_field(const Json &json, std::string_view key, std::string *value, bool required, std::string *error, std::string_view label) {
    const auto member = find_member(json, key);
    if (member == nullptr) {
        if (required && error != nullptr) {
            *error = "missing " + std::string(label);
        }
        return !required;
    }
    if (!member->is_string()) {
        if (required && error != nullptr) {
            *error = "invalid " + std::string(label);
        }
        return !required;
    }
    *value = member->get<std::string>();
    return true;
}

bool read_number_field(const Json &json, std::string_view key, double *value, bool required, std::string *error, std::string_view label) {
    const auto member = find_member(json, key);
    if (member == nullptr) {
        if (required && error != nullptr) {
            *error = "missing " + std::string(label);
        }
        return !required;
    }
    if (!member->is_number()) {
        if (required && error != nullptr) {
            *error = "invalid " + std::string(label);
        }
        return !required;
    }
    *value = member->get<double>();
    return true;
}

bool read_integer_field(const Json &json, std::string_view key, int *value, bool required, std::string *error, std::string_view label) {
    double numeric = 0.0;
    if (!read_number_field(json, key, &numeric, required, error, label)) {
        return false;
    }
    if (find_member(json, key) == nullptr) {
        return true;
    }
    *value = static_cast<int>(numeric);
    return true;
}

bool read_string_array_field(const Json &json, std::string_view key, std::vector<std::string> *values, bool required, std::string *error, std::string_view label) {
    const auto member = find_member(json, key);
    if (member == nullptr) {
        values->clear();
        if (required && error != nullptr) {
            *error = "missing " + std::string(label);
        }
        return !required;
    }
    if (!member->is_array()) {
        if (error != nullptr) {
            *error = "invalid " + std::string(label);
        }
        return false;
    }
    values->clear();
    for (const auto &entry : *member) {
        if (!entry.is_string()) {
            if (error != nullptr) {
                *error = "invalid string array entry in " + std::string(label);
            }
            return false;
        }
        values->push_back(entry.get<std::string>());
    }
    return true;
}

bool read_object_field(const Json &json, std::string_view key, const Json **value, bool required, std::string *error, std::string_view label) {
    const auto member = find_member(json, key);
    if (member == nullptr) {
        if (required && error != nullptr) {
            *error = "missing " + std::string(label);
        }
        return !required;
    }
    if (!member->is_object()) {
        if (error != nullptr) {
            *error = "invalid " + std::string(label);
        }
        return false;
    }
    *value = member;
    return true;
}

std::string error_response(const std::string &status_line, const std::string &code, const std::string &message, const Json &details = Json(nullptr)) {
    Json json = Json::object();
    json["code"] = code;
    json["reason"] = message;
    if (!details.is_null()) {
        json["details"] = details;
    }
    return status_line + "\n" + json.dump();
}

bool parse_sheet_spec(const Json &json, WorkerSheetSpec *sheet, std::string *error) {
    std::string sheet_id;
    std::string size_type;
    double length = 0.0;
    double width = 0.0;
    double height = 0.0;
    std::string material;
    double margin_top = 0.0;
    double margin_bottom = 0.0;
    double margin_left = 0.0;
    double margin_right = 0.0;
    double utilization = 0.0;
    double tail_sheet_utilization = 0.15;
    double part_spacing = 0.0;
    if (!read_string_field(json, "sheetId", &sheet_id, true, error, "sheet.sheetId") ||
        !read_string_field(json, "sizeType", &size_type, true, error, "sheet.sizeType") ||
        !read_number_field(json, "length", &length, true, error, "sheet.length") ||
        !read_number_field(json, "width", &width, true, error, "sheet.width") ||
        !read_number_field(json, "height", &height, true, error, "sheet.height") ||
        !read_string_field(json, "material", &material, true, error, "sheet.material") ||
        !read_number_field(json, "marginTop", &margin_top, false, error, "sheet.marginTop") ||
        !read_number_field(json, "marginBottom", &margin_bottom, false, error, "sheet.marginBottom") ||
        !read_number_field(json, "marginLeft", &margin_left, false, error, "sheet.marginLeft") ||
        !read_number_field(json, "marginRight", &margin_right, false, error, "sheet.marginRight") ||
        !read_number_field(json, "utilization", &utilization, true, error, "sheet.utilization") ||
        !read_number_field(json, "tailSheetUtilization", &tail_sheet_utilization, false, error, "sheet.tailSheetUtilization") ||
        !read_number_field(json, "partSpacing", &part_spacing, true, error, "sheet.partSpacing")) {
        return false;
    }

    sheet->sheetId = std::move(sheet_id);
    sheet->sizeType = std::move(size_type);
    sheet->width = length;
    sheet->height = width;
    sheet->thickness = height;
    sheet->material = std::move(material);
    sheet->marginTop = margin_top;
    sheet->marginBottom = margin_bottom;
    sheet->marginLeft = margin_left;
    sheet->marginRight = margin_right;
    sheet->utilization = utilization;
    sheet->tailSheetUtilization = tail_sheet_utilization;
    sheet->partSpacing = part_spacing;
    return true;
}

bool parse_order_request(const Json &json, ParsedOrderRequest *parsed_order, std::string *error) {
    std::string morder_no;
    std::string model;
    std::string drawing_url;
    std::string panel_material_code;
    double quantity = 0.0;
    double margin_x = 0.0;
    double margin_y = 0.0;

    if (json.contains("morderNo")) {
        if (!read_string_field(json, "morderNo", &morder_no, true, error, "productionOrder.morderNo")) return false;
    } else {
        if (error != nullptr) *error = "missing productionOrder.morderNo";
        return false;
    }

    if (json.contains("materialSpecification")) {
        if (!read_string_field(json, "materialSpecification", &model, true, error, "productionOrder.materialSpecification")) return false;
    } else {
        if (error != nullptr) *error = "missing productionOrder.materialSpecification";
        return false;
    }

    if (json.contains("planarGraphKey")) {
        if (!read_string_field(json, "planarGraphKey", &drawing_url, true, error, "productionOrder.planarGraphKey")) return false;
    } else {
        if (error != nullptr) *error = "missing productionOrder.planarGraphKey";
        return false;
    }

    if (!read_number_field(json, "quantity", &quantity, true, error, "productionOrder.quantity") ||
        !read_number_field(json, "marginX", &margin_x, true, error, "productionOrder.marginX") ||
        !read_number_field(json, "marginY", &margin_y, true, error, "productionOrder.marginY")) {
        return false;
    }

    // panelMaterialCode is optional
    read_string_field(json, "panelMaterialCode", &panel_material_code, false, error, "productionOrder.panelMaterialCode");

    parsed_order->order.morderNo = morder_no;
    parsed_order->order.materialSpecification = std::move(model);
    parsed_order->order.quantity = static_cast<int>(quantity);
    parsed_order->order.panelMaterialCode = std::move(panel_material_code);
    parsed_order->order.marginX = margin_x;
    parsed_order->order.marginY = margin_y;
    parsed_order->order.contour_id.clear();
    parsed_order->drawing_url = std::move(drawing_url);

    // frontToolList keeps toolNo/toolName. Identical tools collapse by the full
    // identity, and that identity travels separately so the solver can still
    // tell apart tools that share a name but differ in holder or length.
    std::set<std::string> seen_identities;
    std::vector<std::string> tool_ids;
    std::vector<std::string> tool_identities;
    if (json.contains("pbToolList") && json["pbToolList"].is_array()) {
        for (const auto &tool : json["pbToolList"]) {
            if (!tool.is_object()) continue;
            const std::string identity = tool_identity_key(tool);
            if (identity.empty() || !seen_identities.insert(identity).second) {
                continue;
            }
            const std::string tool_id = tool_list_identifier(tool);
            if (tool_id.empty()) {
                continue;
            }
            tool_ids.push_back(tool_id);
            tool_identities.push_back(identity);
        }
    }
    parsed_order->order.frontToolList = std::move(tool_ids);
    parsed_order->order.frontToolIdentityList = std::move(tool_identities);
    parsed_order->order.backToolList.clear();
    parsed_order->order.backToolIdentityList.clear();

    return true;
}

bool parse_task_payload(const TaskVersionRecord &record, ParsedTaskPayload *payload, std::string *error) {
    const auto body = Json::parse(record.payload, nullptr, false);
    if (body.is_discarded() || !body.is_object()) {
        if (error != nullptr) {
            *error = "invalid JSON payload";
        }
        return false;
    }

    payload->request.taskId = record.task_id;

    if (const auto task_id = find_member(body, "taskId"); task_id != nullptr && task_id->is_string()) {
        const auto task_id_value = task_id->get<std::string>();
        if (!task_id_value.empty() && task_id_value != record.task_id) {
            common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                {"msg", common::json_string("task_payload_taskid_mismatch")},
                {"taskId", common::json_string(record.task_id)},
                {"payloadTaskId", common::json_string(task_id_value)},
                {"version", common::json_value(record.version)});
        }
    }

    if (const auto trigger_type = find_member(body, "triggerType"); trigger_type != nullptr && trigger_type->is_string()) {
        payload->request.triggerType = trigger_type->get<std::string>();
    }

    if (!read_integer_field(body, "timeoutSeconds", &payload->request.timeoutSeconds, false, error, "timeoutSeconds")) {
        return false;
    }

    if (!read_integer_field(body, "trimming", &payload->request.trimming, false, error, "trimming")) {
        return false;
    }
    if (!read_number_field(body, "trimming_gap", &payload->request.trimmingGap, false, error, "trimming_gap")) {
        return false;
    }
    if (!read_number_field(body, "trimming_min_width", &payload->request.trimmingMinWidth, false, error, "trimming_min_width")) {
        return false;
    }
    if (!read_number_field(body, "trimming_min_length", &payload->request.trimmingMinLength, false, error, "trimming_min_length")) {
        return false;
    }

    const auto sheets = find_member(body, "sheets");
    if (sheets == nullptr || !sheets->is_array()) {
        if (error != nullptr) {
            *error = "invalid sheets array";
        }
        return false;
    }
    for (const auto &sheet_json : *sheets) {
        if (!sheet_json.is_object()) {
            if (error != nullptr) {
                *error = "invalid sheet specification";
            }
            return false;
        }
            WorkerSheetSpec sheet;
        if (!parse_sheet_spec(sheet_json, &sheet, error)) {
            return false;
        }
        payload->request.sheets.push_back(std::move(sheet));
    }

    const auto orders = find_member(body, "productionOrders");
    if (orders == nullptr || !orders->is_array()) {
        if (error != nullptr) {
            *error = "invalid productionOrders array";
        }
        return false;
    }
    for (const auto &order_json : *orders) {
        if (!order_json.is_object()) {
            if (error != nullptr) {
                *error = "invalid production order";
            }
            return false;
        }
        ParsedOrderRequest order;
        if (!parse_order_request(order_json, &order, error)) {
            return false;
        }
        payload->request.productionOrders.push_back(order.order);
        payload->orders.push_back(std::move(order));
    }

    if (payload->request.sheets.empty() || payload->orders.empty()) {
        if (error != nullptr) {
            *error = "payload missing sheets or productionOrders";
        }
        return false;
    }

    return true;
}

}

HttpServerAdapter::HttpServerAdapter(common::HttpServerConfig config)
    : config_(std::move(config)),
      scheduler_(16,
          std::max<std::size_t>(
              static_cast<std::size_t>(1),
              std::max<std::size_t>(static_cast<std::size_t>(config_.workers.contour_worker_count), static_cast<std::size_t>(1)) +
                  std::max<std::size_t>(static_cast<std::size_t>(config_.workers.nesting_worker_count), static_cast<std::size_t>(1)) +
                  std::max<std::size_t>(static_cast<std::size_t>(config_.workers.projection_worker_count), static_cast<std::size_t>(1)))),
      pool_(config_) {
    pool_.warm_up();
}

void HttpServerAdapter::set_cache_cleaner(ContourCacheCleaner *cleaner) {
    cache_cleaner_ = cleaner;
}

void HttpServerAdapter::set_task_execution_hook(std::function<void(const std::string &)> hook) {
    std::lock_guard<std::mutex> lock(task_execution_hook_mutex_);
    task_execution_hook_ = std::move(hook);
}

void HttpServerAdapter::invoke_task_execution_hook(const std::string &stage) {
    std::function<void(const std::string &)> hook;
    {
        std::lock_guard<std::mutex> lock(task_execution_hook_mutex_);
        hook = task_execution_hook_;
    }
    if (hook) {
        hook(stage);
    }
}

void HttpServerAdapter::terminate_active_process(const std::string &task_id) {
    common::log_json(common::logger_or_default("http"), spdlog::level::info,
        {"msg", common::json_string("task_cancel_process_terminated")},
        {"taskId", common::json_string(task_id)});
    pool_.cancel_task(task_id);
}

HttpServerAdapter::~HttpServerAdapter() {
    std::vector<std::thread> background_jobs;
    {
        std::lock_guard<std::mutex> lock(background_jobs_mutex_);
        background_jobs = std::move(background_jobs_);
    }
    for (auto &job : background_jobs) {
        if (job.joinable()) {
            job.join();
        }
    }
}

void HttpServerAdapter::dispatch_task_execution(const TaskVersionRecord &record) {
    try {
        invoke_task_execution_hook("before_background_job_start");
        std::thread worker([this, record]() mutable {
            run_task_execution(std::move(record));
        });
        std::lock_guard<std::mutex> lock(background_jobs_mutex_);
        background_jobs_.push_back(std::move(worker));
    } catch (const std::exception &ex) {
        const auto reason = ex.what();
        common::log_json(common::logger_or_default("http"), spdlog::level::critical,
            {"msg", common::json_string("http_task_dispatch_exception")},
            {"context", build_task_execution_exception_context_json(record, "before_background_job_start", reason).dump()});

        TaskVersionRecord next_started;
        try {
            const auto serialized_result = serialize_failed_business_result_json(
                record.task_id,
                "worker",
                {"HTTP_TASK_DISPATCH_FAILED", reason});
            scheduler_.fail(record.task_id, record.version, reason, serialized_result, false, &next_started);
        } catch (const std::exception &finalize_ex) {
            common::log_json(common::logger_or_default("http"), spdlog::level::critical,
                {"msg", common::json_string("http_task_dispatch_finalize_exception")},
                {"context", build_task_execution_exception_context_json(record, "dispatch_finalize", finalize_ex.what()).dump()});
        } catch (...) {
            common::log_json(common::logger_or_default("http"), spdlog::level::critical,
                {"msg", common::json_string("http_task_dispatch_finalize_exception")},
                {"context", build_task_execution_exception_context_json(record, "dispatch_finalize", "non-std exception").dump()});
        }

        if (has_started_task(next_started)) {
            dispatch_task_execution(next_started);
        }
    } catch (...) {
        common::log_json(common::logger_or_default("http"), spdlog::level::critical,
            {"msg", common::json_string("http_task_dispatch_exception")},
            {"context", build_task_execution_exception_context_json(record, "before_background_job_start", "non-std exception").dump()});

        TaskVersionRecord next_started;
        try {
            const auto serialized_result = serialize_failed_business_result_json(
                record.task_id,
                "worker",
                {"HTTP_TASK_DISPATCH_FAILED", "non-std exception"});
            scheduler_.fail(record.task_id, record.version, "non-std exception", serialized_result, false, &next_started);
        } catch (const std::exception &finalize_ex) {
            common::log_json(common::logger_or_default("http"), spdlog::level::critical,
                {"msg", common::json_string("http_task_dispatch_finalize_exception")},
                {"context", build_task_execution_exception_context_json(record, "dispatch_finalize", finalize_ex.what()).dump()});
        } catch (...) {
            common::log_json(common::logger_or_default("http"), spdlog::level::critical,
                {"msg", common::json_string("http_task_dispatch_finalize_exception")},
                {"context", build_task_execution_exception_context_json(record, "dispatch_finalize", "non-std exception").dump()});
        }

        if (has_started_task(next_started)) {
            dispatch_task_execution(next_started);
        }
    }
}

void HttpServerAdapter::run_task_execution(TaskVersionRecord record) {
    const auto started_at = std::chrono::steady_clock::now();
    TaskVersionRecord next_started;
    ParsedTaskPayload payload;
    WorkerTaskContext context;
    std::string serialized_result;
    std::string final_status = "SUCCESS";
    std::string failure_reason;
    std::string execution_stage = "task_execution_start";
    bool expose_result = false;
    std::vector<std::string> uploaded_artifact_paths;
    std::vector<std::string> pinned_contour_ids;  // Track pinned contours for cleanup

    // RAII helper: unpin all contours on any exit path (success, failure, exception)
    struct ContourUnpinGuard {
        ContourCacheCleaner *cleaner;
        std::vector<std::string> &ids;
        ~ContourUnpinGuard() {
            if (cleaner) {
                for (const auto &id : ids) {
                    cleaner->unpin_contour(id);
                }
            }
        }
    } unpin_guard{cache_cleaner_, pinned_contour_ids};

    try {
        common::log_json(common::logger_or_default("http"), spdlog::level::info,
            {"msg", common::json_string("task_execution_dispatched")},
            {"taskId", common::json_string(record.task_id)},
            {"version", common::json_value(record.version)});

        std::string request_reason;
        execution_stage = "parse_payload";
        if (!parse_task_payload(record, &payload, &request_reason)) {
            final_status = "FAILED";
            failure_reason = request_reason;
            serialized_result = serialize_failed_business_result_json(
                record.task_id,
                "request",
                {"INVALID_REQUEST", failure_reason});
            common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                {"msg", common::json_string("task_execution_parse_failed")},
                {"taskId", common::json_string(record.task_id)},
                {"version", common::json_value(record.version)},
                {"reason", common::json_string(failure_reason)});
        } else {
            const auto parse_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started_at).count();
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string("task_execution_payload_parsed")},
                {"taskId", common::json_string(record.task_id)},
                {"version", common::json_value(record.version)},
                {"sheetCount", common::json_value(payload.request.sheets.size())},
                {"orderCount", common::json_value(payload.orders.size())},
                {"parseElapsedMs", common::json_value(parse_elapsed)});

            std::unordered_map<std::string, WorkerFailureDetail> prefailed_orders;
            struct ContourExecutionResult {
                bool completed = false;
                bool success = false;
                bool tool_limit_exceeded = false;
                std::string contour_id;
                WorkerFailureDetail failure;
            };

            auto classify_contour_error = [](const std::string &contour_error) {
                std::string error_id = "DXF_PARSE_FAILED";
                if (contour_error.find("contour_cache_missing") != std::string::npos ||
                    contour_error.find("CONTOUR_CACHE_MISSING") != std::string::npos) {
                    error_id = "CONTOUR_CACHE_MISSING";
                } else if (contour_error.find("timed out") != std::string::npos) {
                    error_id = "TASK_TIMEOUT";
                } else if (contour_error.find("access denied") != std::string::npos ||
                           contour_error.find("unauthorized") != std::string::npos) {
                    error_id = "DXF_ACCESS_DENIED";
                } else if (contour_error.find("size") != std::string::npos &&
                           contour_error.find("exceed") != std::string::npos) {
                    error_id = "DXF_SIZE_EXCEEDED";
                }
                return WorkerFailureDetail{std::move(error_id), contour_error.empty() ? "dxf source load failed" : contour_error};
            };

            const auto is_task_cancelling = [&]() {
                const auto current = scheduler_.get(record.task_id, record.version);
                return current.has_value() && (current->status == TaskStatus::Cancelled || current->status == TaskStatus::Cancelling);
            };

            std::vector<ContourExecutionResult> contour_results(payload.orders.size());
            std::atomic<std::size_t> next_order_index{0};
            std::atomic<bool> contour_loop_cancelled{false};
            const auto contour_worker_count = std::max<std::size_t>(1U, std::min(pool_.contour_total_slots(), payload.orders.size()));
            std::vector<std::thread> contour_threads;
            contour_threads.reserve(contour_worker_count);

            for (std::size_t worker_index = 0; worker_index < contour_worker_count; ++worker_index) {
                contour_threads.emplace_back([&, worker_index]() {
                    for (;;) {
                        const auto index = next_order_index.fetch_add(1);
                        if (index >= payload.orders.size()) {
                            return;
                        }
                        if (is_task_cancelling()) {
                            contour_loop_cancelled = true;
                            return;
                        }

                        const auto &order_request = payload.orders[index];
                        auto &result = contour_results[index];

                        const auto &front_tool_ids = order_request.order.frontToolIdentityList.empty()
                            ? order_request.order.frontToolList
                            : order_request.order.frontToolIdentityList;
                        const auto &back_tool_ids = order_request.order.backToolIdentityList.empty()
                            ? order_request.order.backToolList
                            : order_request.order.backToolIdentityList;
                        std::unordered_set<std::string> tool_union(front_tool_ids.begin(), front_tool_ids.end());
                        tool_union.insert(back_tool_ids.begin(), back_tool_ids.end());
                        result.tool_limit_exceeded = tool_union.size() > 24U;
                        if (result.tool_limit_exceeded) {
                            result.failure = {
                                "TOOL_LIMIT_EXCEEDED",
                                "union(frontToolList, backToolList) exceeds 24 tools"};
                        }

                        std::string drawing_url = order_request.drawing_url;
                        contour::DxfAccessDescriptor descriptor;
                        descriptor.allowed_dxf_domains = config_.contour.allowed_dxf_domains;
                        descriptor.https_download_enabled = config_.contour.https_download_enabled;
                        descriptor.https_ca_cert_path = config_.contour.https_ca_cert_path;
                        descriptor.download_timeout_seconds = config_.contour.download_timeout_seconds;
                        descriptor.task_id = record.task_id;
                        descriptor.request_hash = record.request_hash;
                        descriptor.morder_no = order_request.order.morderNo;

                        if (is_network_source(drawing_url)) {
                            descriptor.kind = contour::SourceKind::Url;
                            descriptor.authorized_url = drawing_url;
                            descriptor.location = drawing_url;
                        } else if (is_absolute_path(drawing_url)) {
                            descriptor.kind = contour::SourceKind::LocalPath;
                            descriptor.canonical_path = drawing_url;
                            descriptor.location = drawing_url;
                        } else {
                            std::string resolved_draw_url;
                            std::string file_key_error;
                            if (!resolve_file_key_to_url(config_.contour, drawing_url, &resolved_draw_url, &file_key_error)) {
                                result.completed = true;
                                result.failure = {"DXF_PARSE_FAILED", file_key_error};
                                common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                                    {"msg", common::json_string("task_execution_file_key_resolve_failed")},
                                    {"taskId", common::json_string(record.task_id)},
                                    {"version", common::json_value(record.version)},
                                    {"sourceIndex", common::json_value(index + 1)},
                                    {"morder_no", common::json_string(order_request.order.morderNo)},
                                    {"fileKey", common::json_string(drawing_url)},
                                    {"reason", common::json_string(file_key_error)});
                                continue;
                            }
                            drawing_url = resolved_draw_url;
                            descriptor.kind = contour::SourceKind::Url;
                            descriptor.authorized_url = resolved_draw_url;
                            descriptor.location = resolved_draw_url;
                            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                                {"msg", common::json_string("task_execution_file_key_resolved")},
                                {"taskId", common::json_string(record.task_id)},
                                {"version", common::json_value(record.version)},
                                {"sourceIndex", common::json_value(index + 1)},
                                {"morder_no", common::json_string(order_request.order.morderNo)},
                                {"fileKey", common::json_string(order_request.drawing_url)},
                                {"resolvedUrl", common::json_string(drawing_url)});
                        }

                        common::log_json(common::logger_or_default("http"), spdlog::level::info,
                            {"msg", common::json_string("task_execution_source_started")},
                            {"taskId", common::json_string(record.task_id)},
                            {"version", common::json_value(record.version)},
                            {"sourceIndex", common::json_value(index + 1)},
                            {"morder_no", common::json_string(order_request.order.morderNo)},
                            {"sourceKind", common::json_string(descriptor.kind == contour::SourceKind::Url ? "url" : "local")},
                            {"source", common::json_string(summarize_source(order_request.drawing_url))},
                            {"dispatchWorker", common::json_value(worker_index)});

                        std::string contour_id;
                        std::string contour_error;
                        const auto contour_started_at = std::chrono::steady_clock::now();
                        const bool contour_ok = pool_.run_contour_task(descriptor, &contour_id, &contour_error);
                        log_timing("FILE", record.task_id, "file_import_and_contour", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - contour_started_at).count(), contour_ok);
                        result.completed = true;
                        if (!contour_ok) {
                            result.success = false;
                            if (!(is_task_cancelling() && contour_error == "worker command timed out")) {
                                result.failure = classify_contour_error(contour_error);
                            }
                            common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                                {"msg", common::json_string("task_execution_source_failed")},
                                {"taskId", common::json_string(record.task_id)},
                                {"version", common::json_value(record.version)},
                                {"sourceIndex", common::json_value(index + 1)},
                                {"morder_no", common::json_string(order_request.order.morderNo)},
                                {"source", common::json_string(summarize_source(order_request.drawing_url))},
                                {"errorId", common::json_string(result.failure.errorId)},
                                {"reason", common::json_string(result.failure.message)});
                            continue;
                        }

                        result.success = true;
                        result.contour_id = std::move(contour_id);
                        // Pin the contour in the cache cleaner so it won't be
                        // deleted by the periodic cleanup while this task is active.
                        if (cache_cleaner_) {
                            cache_cleaner_->pin_contour(result.contour_id);
                            pinned_contour_ids.push_back(result.contour_id);
                        }
                        common::log_json(common::logger_or_default("http"), spdlog::level::info,
                            {"msg", common::json_string("task_execution_source_completed")},
                            {"taskId", common::json_string(record.task_id)},
                            {"version", common::json_value(record.version)},
                            {"sourceIndex", common::json_value(index + 1)},
                            {"morder_no", common::json_string(order_request.order.morderNo)},
                            {"contourId", common::json_string(result.contour_id)},
                            {"prefailed", common::json_value(result.tool_limit_exceeded)});
                    }
                });
            }

            for (auto &thread : contour_threads) {
                if (thread.joinable()) {
                    thread.join();
                }
            }

            {
                const auto contour_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started_at).count();
                std::size_t success_count = 0;
                for (const auto &cr : contour_results) {
                    if (cr.success) ++success_count;
                }
                common::log_json(common::logger_or_default("http"), spdlog::level::info,
                    {"msg", common::json_string("task_execution_contour_completed")},
                    {"taskId", common::json_string(record.task_id)},
                    {"version", common::json_value(record.version)},
                    {"totalOrders", common::json_value(payload.orders.size())},
                    {"successCount", common::json_value(success_count)},
                    {"failedCount", common::json_value(payload.orders.size() - success_count)},
                    {"contourElapsedMs", common::json_value(contour_elapsed)});
            }

            for (std::size_t index = 0; index < payload.orders.size(); ++index) {
                const auto &order_request = payload.orders[index];
                const auto &result = contour_results[index];
                if (result.success) {
                    payload.orders[index].order.contour_id = result.contour_id;
                }
                if (!result.failure.errorId.empty()) {
                    prefailed_orders[order_request.order.morderNo] = result.failure;
                }
            }

            // If the task was superseded or cancelled mid-loop, stop here and let
            // the scheduler finalize the status; do not call the nesting worker.
            if (contour_loop_cancelled || is_task_cancelling()) {
                common::log_json(common::logger_or_default("http"), spdlog::level::info,
                    {"msg", common::json_string("task_execution_cancelled_mid_contour")},
                    {"taskId", common::json_string(record.task_id)},
                    {"version", common::json_value(record.version)});
                return;
            }

            execution_stage = "build_task_context";
            context.taskId = payload.request.taskId;
            context.requestHash = record.request_hash;
            context.triggerType = payload.request.triggerType;
            context.timeoutSeconds = payload.request.timeoutSeconds;
            context.trimming = payload.request.trimming;
            context.trimmingGap = payload.request.trimmingGap;
            context.trimmingMinWidth = payload.request.trimmingMinWidth;
            context.trimmingMinLength = payload.request.trimmingMinLength;
            context.sheetSpecs = std::move(payload.request.sheets);
            context.prefailedMorders = std::move(prefailed_orders);
            context.orders.reserve(payload.orders.size());
            for (auto &order_request : payload.orders) {
                if (!order_request.order.contour_id.empty()) {
                    context.orders.push_back(std::move(order_request.order));
                }
            }

            // §9.2 rule 4: if every order failed contour extraction, skip the
            // nesting worker entirely and write a task-level FAILED result.
            if (context.orders.empty() && !context.prefailedMorders.empty()) {
                final_status = "FAILED";
                failure_reason = "all_orders_contour_failed";
                expose_result = true;
                serialized_result = serialize_failed_business_result_json(
                    record.task_id,
                    context.prefailedMorders);
                common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                    {"msg", common::json_string("task_execution_all_contour_failed")},
                    {"taskId", common::json_string(record.task_id)},
                    {"version", common::json_value(record.version)},
                    {"prefailedCount", common::json_value(context.prefailedMorders.size())});
            } else {
                common::log_json(common::logger_or_default("http"), spdlog::level::info,
                    {"msg", common::json_string("task_execution_nesting_started")},
                    {"taskId", common::json_string(record.task_id)},
                    {"version", common::json_value(record.version)},
                    {"readyOrderCount", common::json_value(context.orders.size())},
                    {"prefailedCount", common::json_value(context.prefailedMorders.size())});

                invoke_task_execution_hook("before_nesting_worker");
                execution_stage = "run_nesting_worker";

                Json resultJson;
                Json nestingResultJson;
                Json projectionWrapperJson;
                auto workerInput = serialize_task_context_input(context);
                {
                    std::string contourCacheDir = config_.contour.cache_dir;
                    if (contourCacheDir.empty()) {
                        contourCacheDir = (common::server_config_detail::current_executable_directory() / ".." / "cache" / "contour").string();
                    }
                    workerInput += "contour_cache_dir=" + contourCacheDir + "\n";
                }
                const auto nesting_started_at = std::chrono::steady_clock::now();
                const bool nesting_ok = pool_.run_nesting_task(
                    record.task_id,
                    context.timeoutSeconds,
                    workerInput,
                    &serialized_result,
                    &failure_reason);
                log_timing("TASK", record.task_id, "nesting_algorithm", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - nesting_started_at).count(), nesting_ok);
                if (!nesting_ok) {
                    final_status = "FAILED";
                    expose_result = false;
                    serialized_result = serialize_failed_business_result_json(
                        record.task_id,
                        "worker",
                        {"NESTING_WORKER_IPC_FAILED", failure_reason});
                    resultJson = Json::parse(serialized_result, nullptr, false);
                    if (resultJson.is_discarded()) {
                        resultJson = Json::object();
                    }
                } else {
                    nestingResultJson = Json::parse(serialized_result, nullptr, false);
                    if (nestingResultJson.is_discarded()) {
                        nestingResultJson = Json::object();
                    }
                }
                if (nesting_ok && !nestingResultJson.is_object()) {
                    final_status = "FAILED";
                    failure_reason = "invalid nesting worker result";
                    expose_result = false;
                    serialized_result = serialize_failed_business_result_json(
                        record.task_id,
                        "worker",
                        {"NESTING_WORKER_INVALID_RESULT", failure_reason});
                    resultJson = Json::parse(serialized_result, nullptr, false);
                    if (resultJson.is_discarded()) {
                        resultJson = Json::object();
                    }
                    common::log_json(common::logger_or_default("http"), spdlog::level::err,
                        {"msg", common::json_string("task_execution_nesting_invalid_result")},
                        {"taskId", common::json_string(record.task_id)},
                        {"version", common::json_value(record.version)},
                        {"reason", common::json_string(failure_reason)});
                } else if (nesting_ok) {
                    final_status = json_string_field_or_default(nestingResultJson, "taskStatus", "FAILED");
                    if (final_status != "SUCCESS") {
                        expose_result = (final_status == "FAILED");
                        failure_reason = format_failure_reason_from_json(nestingResultJson, context);
                        if (failure_reason.empty()) {
                            failure_reason = "invalid nesting worker result";
                            expose_result = false;
                            serialized_result = serialize_failed_business_result_json(
                                record.task_id,
                                "worker",
                                {"NESTING_WORKER_INVALID_RESULT", failure_reason});
                            resultJson = Json::parse(serialized_result, nullptr, false);
                            if (resultJson.is_discarded()) {
                                resultJson = Json::object();
                            }
                        } else {
                            resultJson = std::move(nestingResultJson);
                            serialized_result = resultJson.dump();

                            // Partial failure: nesting failed but has valid placementPlan.sheets
                            // -> still run projection to produce SVG/DXF artifacts
                            const auto pp_it = resultJson.find("placementPlan");
                            if (pp_it != resultJson.end() && pp_it->is_object()
                                && pp_it->contains("sheets") && (*pp_it)["sheets"].is_array()
                                && !(*pp_it)["sheets"].empty()) {

                                const std::string nesting_failure_reason = failure_reason;
                                // Projection rebuilds the business result. Preserve the nesting
                                // task-level cause (for example NESTING_PARTIAL_FAILURE) across it.
                                Json nesting_task_failure_detail = Json();
                                const auto nesting_failure_detail_it = resultJson.find("taskFailureDetail");
                                if (nesting_failure_detail_it != resultJson.end() &&
                                    nesting_failure_detail_it->is_object()) {
                                    nesting_task_failure_detail = *nesting_failure_detail_it;
                                }

                                Json projectionPayload = Json::object();
                                auto taskContextJson = serialize_projection_task_context_json(context);
                                {
                                    std::string contourCacheDir = config_.contour.cache_dir;
                                    if (contourCacheDir.empty()) {
                                        contourCacheDir = (common::server_config_detail::current_executable_directory() / ".." / "cache" / "contour").string();
                                    }
                                    taskContextJson["contourCacheDir"] = std::move(contourCacheDir);
                                }
                                projectionPayload["taskContext"] = std::move(taskContextJson);
                                projectionPayload["placementPlan"] = *pp_it;
                                projectionPayload["nestingDuration"] = resultJson.value("nestingDuration", 0.0);
                                const int nesting_trimming_applied = json_trimming_applied(resultJson);
                                projectionPayload["trimmingApplied"] = nesting_trimming_applied;

                                common::log_json(common::logger_or_default("http"), spdlog::level::info,
                                    {"msg", common::json_string("task_execution_partial_failure_projection_started")},
                                    {"taskId", common::json_string(record.task_id)},
                                    {"version", common::json_value(record.version)});

                                execution_stage = "run_projection_worker_partial_failure";
                                std::string proj_serialized;
                                std::string proj_failure_reason;
                                const bool projection_ok = pool_.run_projection_task(
                                    record.task_id,
                                    context.timeoutSeconds,
                                    projectionPayload.dump(),
                                    &proj_serialized,
                                    &proj_failure_reason);

                                if (!projection_ok) {
                                    // Projection also failed; fall back to original failure result
                                    failure_reason = nesting_failure_reason;
                                    common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                                        {"msg", common::json_string("task_execution_partial_failure_projection_failed")},
                                        {"taskId", common::json_string(record.task_id)},
                                        {"version", common::json_value(record.version)},
                                        {"projectionReason", common::json_string(proj_failure_reason)});
                                } else {
                                    Json projectionWrapperJson = Json::parse(proj_serialized, nullptr, false);
                                    if (projectionWrapperJson.is_discarded()) {
                                        projectionWrapperJson = Json::object();
                                    }

                                    if (!projectionWrapperJson.is_object()) {
                                        failure_reason = nesting_failure_reason;
                                        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                                            {"msg", common::json_string("task_execution_partial_failure_projection_invalid")},
                                            {"taskId", common::json_string(record.task_id)},
                                            {"version", common::json_value(record.version)});
                                    } else {
                                        Json projectionData = Json::object();
                                        const auto data_it = projectionWrapperJson.find("data");
                                        if (data_it != projectionWrapperJson.end() && data_it->is_object()) {
                                            projectionData = *data_it;
                                        }

                                        if (projectionData.contains("businessResult") && projectionData["businessResult"].is_object()) {
                                            resultJson = projectionData["businessResult"];
                                        } else if (projectionWrapperJson.contains("businessResult") && projectionWrapperJson["businessResult"].is_object()) {
                                            resultJson = projectionWrapperJson["businessResult"];
                                        }

                                        if (projectionData.contains("sheetArtifactManifest") && projectionData["sheetArtifactManifest"].is_array()) {
                                            resultJson["_sheetArtifacts"] = projectionData["sheetArtifactManifest"];
                                        } else if (projectionWrapperJson.contains("sheetArtifactManifest") && projectionWrapperJson["sheetArtifactManifest"].is_array()) {
                                            resultJson["_sheetArtifacts"] = projectionWrapperJson["sheetArtifactManifest"];
                                        }

                                        if (resultJson.is_object()) {
                                            // Keep FAILED status and original nesting failure reason
                                            resultJson["taskStatus"] = final_status;
                                            resultJson["trimmingApplied"] = nesting_trimming_applied;
                                            if (!nesting_task_failure_detail.is_null() &&
                                                !resultJson.contains("taskFailureDetail")) {
                                                resultJson["taskFailureDetail"] = nesting_task_failure_detail;
                                            }
                                            enrich_tool_lists(record.payload, &resultJson);
                                            execution_stage = "upload_sheet_artifacts_partial_failure";
                                            std::string upload_error;
                                            if (!upload_sheet_artifacts(config_.file_upload, config_.debug_mode, record.task_id, &resultJson, &uploaded_artifact_paths, &upload_error)) {
                                                common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                                                    {"msg", common::json_string("task_execution_partial_failure_artifact_upload_failed")},
                                                    {"taskId", common::json_string(record.task_id)},
                                                    {"version", common::json_value(record.version)},
                                                    {"uploadError", common::json_string(upload_error)});
                                            } else {
                                                std::vector<std::string> missing_required_fields;
                                                if (!validate_required_business_result_fields(resultJson, &missing_required_fields)) {
                                                    common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                                                        {"msg", common::json_string("business_result_required_fields_missing_existing_failure")},
                                                        {"taskId", common::json_string(record.task_id)},
                                                        {"version", common::json_value(record.version)},
                                                        {"missingFields", common::json_string(join_required_field_paths(missing_required_fields))});
                                                }
                                            }
                                        }

                                        failure_reason = nesting_failure_reason;
                                        serialized_result = resultJson.dump();
                                        common::log_json(common::logger_or_default("http"), spdlog::level::info,
                                            {"msg", common::json_string("task_execution_partial_failure_projection_completed")},
                                            {"taskId", common::json_string(record.task_id)},
                                            {"version", common::json_value(record.version)});
                                    }
                                }
                            }
                        }
                    } else {
                        const auto placement_plan_it = nestingResultJson.find("placementPlan");
                        if (placement_plan_it == nestingResultJson.end() || !placement_plan_it->is_object()) {
                            final_status = "FAILED";
                            failure_reason = "missing placement plan from nesting worker";
                            expose_result = false;
                            serialized_result = serialize_failed_business_result_json(
                                record.task_id,
                                "worker",
                                {"NESTING_WORKER_INVALID_RESULT", failure_reason});
                            resultJson = Json::parse(serialized_result, nullptr, false);
                            if (resultJson.is_discarded()) {
                                resultJson = Json::object();
                            }
                            common::log_json(common::logger_or_default("http"), spdlog::level::err,
                                {"msg", common::json_string("task_execution_nesting_invalid_result")},
                                {"taskId", common::json_string(record.task_id)},
                                {"version", common::json_value(record.version)},
                                {"reason", common::json_string(failure_reason)});
                        } else {
                            Json projectionPayload = Json::object();
                            auto taskContextJson = serialize_projection_task_context_json(context);
                            {
                                std::string contourCacheDir = config_.contour.cache_dir;
                                if (contourCacheDir.empty()) {
                                    contourCacheDir = (common::server_config_detail::current_executable_directory() / ".." / "cache" / "contour").string();
                                }
                                taskContextJson["contourCacheDir"] = std::move(contourCacheDir);
                            }
                            projectionPayload["taskContext"] = std::move(taskContextJson);
                            projectionPayload["placementPlan"] = *placement_plan_it;
                            projectionPayload["nestingDuration"] = nestingResultJson.value("nestingDuration", 0.0);
                            projectionPayload["trimmingApplied"] = json_trimming_applied(nestingResultJson);

                            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                                {"msg", common::json_string("task_execution_projection_started")},
                                {"taskId", common::json_string(record.task_id)},
                                {"version", common::json_value(record.version)},
                                {"readyOrderCount", common::json_value(context.orders.size())},
                                {"prefailedCount", common::json_value(context.prefailedMorders.size())});

                            execution_stage = "run_projection_worker";
                            const bool projection_ok = pool_.run_projection_task(
                                record.task_id,
                                context.timeoutSeconds,
                                projectionPayload.dump(),
                                &serialized_result,
                                &failure_reason);
                            if (!projection_ok) {
                                final_status = "FAILED";
                                expose_result = false;
                                serialized_result = serialize_failed_business_result_json(
                                    record.task_id,
                                    "worker",
                                    {"PROJECTION_WORKER_IPC_FAILED", failure_reason});
                                resultJson = Json::parse(serialized_result, nullptr, false);
                                if (resultJson.is_discarded()) {
                                    resultJson = Json::object();
                                }
                            } else {
                                projectionWrapperJson = Json::parse(serialized_result, nullptr, false);
                                if (projectionWrapperJson.is_discarded()) {
                                    projectionWrapperJson = Json::object();
                                }

                                if (!projectionWrapperJson.is_object()) {
                                    final_status = "FAILED";
                                    failure_reason = "invalid projection worker result";
                                    expose_result = false;
                                    serialized_result = serialize_failed_business_result_json(
                                        record.task_id,
                                        "worker",
                                        {"PROJECTION_WORKER_INVALID_RESULT", failure_reason});
                                    resultJson = Json::parse(serialized_result, nullptr, false);
                                    if (resultJson.is_discarded()) {
                                        resultJson = Json::object();
                                    }
                                    common::log_json(common::logger_or_default("http"), spdlog::level::err,
                                        {"msg", common::json_string("task_execution_projection_invalid_result")},
                                        {"taskId", common::json_string(record.task_id)},
                                        {"version", common::json_value(record.version)},
                                        {"reason", common::json_string(failure_reason)});
                                } else {
                                    Json projectionData = Json::object();
                                    const auto data_it = projectionWrapperJson.find("data");
                                    if (data_it != projectionWrapperJson.end() && data_it->is_object()) {
                                        projectionData = *data_it;
                                    }

                                    if (projectionData.contains("businessResult") && projectionData["businessResult"].is_object()) {
                                        resultJson = projectionData["businessResult"];
                                    } else if (projectionWrapperJson.contains("businessResult") && projectionWrapperJson["businessResult"].is_object()) {
                                        resultJson = projectionWrapperJson["businessResult"];
                                    } else {
                                        final_status = "FAILED";
                                        failure_reason = "missing business result from projection worker";
                                        expose_result = false;
                                        serialized_result = serialize_failed_business_result_json(
                                            record.task_id,
                                            "worker",
                                            {"PROJECTION_WORKER_INVALID_RESULT", failure_reason});
                                        resultJson = Json::parse(serialized_result, nullptr, false);
                                        if (resultJson.is_discarded()) {
                                            resultJson = Json::object();
                                        }
                                        common::log_json(common::logger_or_default("http"), spdlog::level::err,
                                            {"msg", common::json_string("task_execution_projection_invalid_result")},
                                            {"taskId", common::json_string(record.task_id)},
                                            {"version", common::json_value(record.version)},
                                            {"reason", common::json_string(failure_reason)});
                                    }

                                    if (projectionData.contains("sheetArtifactManifest") && projectionData["sheetArtifactManifest"].is_array()) {
                                        resultJson["_sheetArtifacts"] = projectionData["sheetArtifactManifest"];
                                    } else if (projectionWrapperJson.contains("sheetArtifactManifest") && projectionWrapperJson["sheetArtifactManifest"].is_array()) {
                                        resultJson["_sheetArtifacts"] = projectionWrapperJson["sheetArtifactManifest"];
                                    }

                                    if (resultJson.is_object()) {
                                        final_status = json_string_field_or_default(projectionWrapperJson, "taskStatus", "FAILED");
                                        expose_result = (final_status == "SUCCESS" || final_status == "FAILED");
                                        resultJson["taskStatus"] = final_status;
                                        copy_trimming_applied(nestingResultJson, &resultJson);
                                        if (final_status == "FAILED") {
                                            failure_reason = format_failure_reason_from_json(resultJson, context);
                                            if (failure_reason.empty()) {
                                                failure_reason = "invalid projection worker result";
                                                expose_result = false;
                                                serialized_result = serialize_failed_business_result_json(
                                                    record.task_id,
                                                    "worker",
                                                    {"PROJECTION_WORKER_INVALID_RESULT", failure_reason});
                                                resultJson = Json::parse(serialized_result, nullptr, false);
                                                if (resultJson.is_discarded()) {
                                                    resultJson = Json::object();
                                                }
                                            } else {
                                                // A validation failure can still have complete sheet artifacts.
                                                // Publish them without replacing the business failure reason.
                                                enrich_tool_lists(record.payload, &resultJson);
                                                execution_stage = "upload_sheet_artifacts_failed_projection";
                                                std::string upload_error;
                                                if (!upload_sheet_artifacts(config_.file_upload, config_.debug_mode, record.task_id, &resultJson, &uploaded_artifact_paths, &upload_error)) {
                                                    common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                                                        {"msg", common::json_string("task_execution_failed_projection_artifact_upload_failed")},
                                                        {"taskId", common::json_string(record.task_id)},
                                                        {"version", common::json_value(record.version)},
                                                        {"uploadError", common::json_string(upload_error)});
                                                } else {
                                                    std::vector<std::string> missing_required_fields;
                                                    if (!validate_required_business_result_fields(resultJson, &missing_required_fields)) {
                                                        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                                                            {"msg", common::json_string("business_result_required_fields_missing_existing_failure")},
                                                            {"taskId", common::json_string(record.task_id)},
                                                            {"version", common::json_value(record.version)},
                                                            {"missingFields", common::json_string(join_required_field_paths(missing_required_fields))});
                                                    }
                                                }
                                                serialized_result = resultJson.dump();
                                            }
                                        } else {
                                            failure_reason.clear();
                                            enrich_tool_lists(record.payload, &resultJson);
                                            execution_stage = "upload_sheet_artifacts";
                                            std::string upload_error;
                                            if (!upload_sheet_artifacts(config_.file_upload, config_.debug_mode, record.task_id, &resultJson, &uploaded_artifact_paths, &upload_error)) {
                                                final_status = "FAILED";
                                                failure_reason = upload_error;
                                                expose_result = false;
                                                serialized_result = serialize_failed_business_result_json(
                                                    record.task_id,
                                                    "upload",
                                                    {"RESULT_FILE_UPLOAD_FAILED", upload_error});
                                                resultJson = Json::parse(serialized_result, nullptr, false);
                                                if (resultJson.is_discarded()) {
                                                    resultJson = Json::object();
                                                }
                                            } else {
                                                std::vector<std::string> missing_required_fields;
                                                if (!validate_required_business_result_fields(resultJson, &missing_required_fields)) {
                                                    const auto missing_fields_text = join_required_field_paths(missing_required_fields);
                                                    const auto missing_message = std::string(reinterpret_cast<const char *>(u8"最终业务结果缺少必填字段：")) + missing_fields_text;
                                                    final_status = "FAILED";
                                                    failure_reason = missing_message;
                                                    expose_result = true;
                                                    resultJson["taskStatus"] = final_status;
                                                    resultJson["taskFailureDetail"] = Json{
                                                        {"errorId", "RESULT_REQUIRED_FIELD_MISSING"},
                                                        {"message", missing_message},
                                                        {"errorDesc", missing_message}};
                                                    common::log_json(common::logger_or_default("http"), spdlog::level::err,
                                                        {"msg", common::json_string("business_result_required_fields_missing")},
                                                        {"taskId", common::json_string(record.task_id)},
                                                        {"version", common::json_value(record.version)},
                                                        {"missingFields", common::json_string(missing_fields_text)});
                                                }
                                                serialized_result = resultJson.dump();
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                const auto pipeline_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started_at).count();
                common::log_json(common::logger_or_default("http"), spdlog::level::info,
                    {"msg", common::json_string("task_execution_projection_completed")},
                    {"taskId", common::json_string(record.task_id)},
                    {"version", common::json_value(record.version)},
                    {"status", common::json_string(final_status)},
                    {"pipelineElapsedMs", common::json_value(pipeline_elapsed)},
                    {"placed", common::json_value(json_size_field_or_default(resultJson, "placedPartCount", 0))},
                    {"unplaced", common::json_value(json_size_field_or_default(resultJson, "unplacedPartCount", 0))},
                    {"successfulMorders", common::json_value(resultJson.contains("successfulMorders") && resultJson["successfulMorders"].is_array() ? resultJson["successfulMorders"].size() : 0)},
                    {"failedMorders", common::json_value(resultJson.contains("failedMorders") && resultJson["failedMorders"].is_array() ? resultJson["failedMorders"].size() : 0)});
            }
        }

        // Inject Chinese errorDesc into taskFailureDetail before persisting/exposing the result.
        // Cheap substring guard avoids re-parsing large SUCCESS results that carry no failure detail.
        if (!serialized_result.empty() &&
            serialized_result.find("\"taskFailureDetail\"") != std::string::npos) {
            Json finalize_json = Json::parse(serialized_result, nullptr, false);
            if (!finalize_json.is_discarded() &&
                enrich_task_failure_error_desc(config_.error_descriptions, &finalize_json)) {
                serialized_result = finalize_json.dump();
            }
        }

        if (final_status == "FAILED") {
            const Json summary_json = Json::parse(serialized_result, nullptr, false);
            failure_reason = chinese_failure_summary(config_.error_descriptions, summary_json, failure_reason);
        }
        execution_stage = "finalize_task";
        bool finalized = false;
        if (final_status == "FAILED") {
            finalized = scheduler_.fail(record.task_id, record.version, failure_reason, serialized_result, expose_result, &next_started);
        } else {
            finalized = scheduler_.complete(record.task_id, record.version, serialized_result, &next_started);
        }

        if (!finalized) {
            const auto current = scheduler_.get(record.task_id, record.version);
            final_status = current.has_value() ? task_status_to_string(current->status) : "UNKNOWN";
            common::log_json(common::logger_or_default("http"), spdlog::level::debug,
                {"msg", common::json_string("task_execution_finalize_skipped")},
                {"taskId", common::json_string(record.task_id)},
                {"version", common::json_value(record.version)},
                {"status", common::json_string(final_status)});
        } else if (!config_.debug_mode && !uploaded_artifact_paths.empty()) {
            cleanup_sheet_artifacts(uploaded_artifact_paths);
        }

        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started_at).count();
        common::log_json(common::logger_or_default("http"), spdlog::level::info,
            {"msg", common::json_string("task_execution_finished")},
            {"taskId", common::json_string(record.task_id)},
            {"version", common::json_value(record.version)},
            {"status", common::json_string(final_status)},
            {"elapsedMs", common::json_value(elapsed_ms)},
            {"failureReason", common::json_string(failure_reason)});

        if (has_started_task(next_started)) {
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string("task_execution_chained")},
                {"taskId", common::json_string(next_started.task_id)},
                {"version", common::json_value(next_started.version)});
            dispatch_task_execution(next_started);
        }
    } catch (const std::exception &ex) {
        failure_reason = ex.what();
        final_status = "FAILED";
        common::log_json(common::logger_or_default("http"), spdlog::level::critical,
            {"msg", common::json_string("http_task_execution_exception")},
            {"context", build_task_execution_exception_context_json(record, execution_stage, failure_reason, &context).dump()});

        try {
            serialized_result = serialize_failed_business_result_json(
                record.task_id,
                "worker",
                {"HTTP_UNHANDLED_EXCEPTION", failure_reason});
            scheduler_.fail(record.task_id, record.version, "套料任务执行异常", serialized_result, false, &next_started);
        } catch (const std::exception &finalize_ex) {
            common::log_json(common::logger_or_default("http"), spdlog::level::critical,
                {"msg", common::json_string("http_task_execution_finalize_exception")},
                {"context", build_task_execution_exception_context_json(record, "finalize_task", finalize_ex.what(), &context).dump()});
        } catch (...) {
            common::log_json(common::logger_or_default("http"), spdlog::level::critical,
                {"msg", common::json_string("http_task_execution_finalize_exception")},
                {"context", build_task_execution_exception_context_json(record, "finalize_task", "non-std exception", &context).dump()});
        }
        if (has_started_task(next_started)) {
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string("task_execution_chained")},
                {"taskId", common::json_string(next_started.task_id)},
                {"version", common::json_value(next_started.version)});
            dispatch_task_execution(next_started);
        }
    } catch (...) {
        failure_reason = "non-std exception";
        final_status = "FAILED";
        common::log_json(common::logger_or_default("http"), spdlog::level::critical,
            {"msg", common::json_string("http_task_execution_exception")},
            {"context", build_task_execution_exception_context_json(record, execution_stage, failure_reason, &context).dump()});

        try {
            serialized_result = serialize_failed_business_result_json(
                record.task_id,
                "worker",
                {"HTTP_UNHANDLED_EXCEPTION", failure_reason});
            scheduler_.fail(record.task_id, record.version, "套料任务执行异常", serialized_result, false, &next_started);
        } catch (const std::exception &finalize_ex) {
            common::log_json(common::logger_or_default("http"), spdlog::level::critical,
                {"msg", common::json_string("http_task_execution_finalize_exception")},
                {"context", build_task_execution_exception_context_json(record, "finalize_task", finalize_ex.what(), &context).dump()});
        } catch (...) {
            common::log_json(common::logger_or_default("http"), spdlog::level::critical,
                {"msg", common::json_string("http_task_execution_finalize_exception")},
                {"context", build_task_execution_exception_context_json(record, "finalize_task", "non-std exception", &context).dump()});
        }

        if (has_started_task(next_started)) {
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string("task_execution_chained")},
                {"taskId", common::json_string(next_started.task_id)},
                {"version", common::json_value(next_started.version)});
            dispatch_task_execution(next_started);
        }
    }
}

std::string HttpServerAdapter::handle_request(const std::string &raw_request) {
    try {
        const auto request = parse_http_request(raw_request);
        common::log_json(common::logger_or_default("http"), spdlog::level::debug,
            {"msg", common::json_string("request_received")},
            {"method", common::json_string(request.method)},
            {"path", common::json_string(request.path)});

        if (request.method == "options" &&
            (request.path == "/nest" || request.path.rfind("/tasks/", 0) == 0)) {
            return "204 No Content\n";
        }

        if (request.method == "post" && request.path == "/nest") {
            RequestValidationError validation_error;
            NormalizedTaskSubmission submission;
            if (!normalize_task_submission_request(request, config_, &submission, &validation_error)) {
                metrics_.increment("rejected");
                common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                    {"msg", common::json_string("task_submit_rejected")},
                    {"path", common::json_string(request.path)},
                    {"reason", common::json_string(validation_error.reason)},
                    {"code", common::json_string(validation_error.code)});
                Json details = Json::object();
                if (!validation_error.field.empty()) {
                    details["field"] = validation_error.field;
                }
                if (!validation_error.value.empty()) {
                    details["value"] = validation_error.value;
                }
                return error_response(
                    validation_error.http_status,
                    validation_error.code,
                    validation_error.reason,
                    details.empty() ? Json(nullptr) : details);
            }

            std::string submit_error;
            auto result = scheduler_.submit(submission, &submit_error);
            if (!result.accepted) {
                metrics_.increment("rejected");
                Json details = Json::object();
                details["maxQueueSize"] = scheduler_.queue_limit();
                details["currentQueueSize"] = scheduler_.queue_size();
                common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                    {"msg", common::json_string("task_submit_rejected")},
                    {"taskId", common::json_string(submission.task_id)},
                    {"requestHash", common::json_string(submission.request_hash)},
                    {"reason", common::json_string(result.message)});
                return error_response("429 Too Many Requests", "QUEUE_FULL", "任务队列已满，请稍后重试", details);
            }

            if (result.superseded && result.terminate_active_process && result.superseded_record.has_value()) {
                terminate_active_process(result.superseded_record->task_id);
            }

            snapshot_store_.save(result.record.task_id, result.record.payload);
            metrics_.increment("submitted");
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string(result.duplicate ? "task_deduplicated" : "task_submission_accepted")},
                {"taskId", common::json_string(result.record.task_id)},
                {"version", common::json_value(result.record.version)},
                {"requestHash", common::json_string(result.record.request_hash)},
                {"status", common::json_string(task_status_to_string(result.record.status))},
                {"supersededPrevious", common::json_value(result.superseded)});

            if (result.duplicate) {
                if (has_exposed_business_result(result.record)) {
                    return std::string("200 OK\n") + result.record.result_json;
                }
                return std::string("200 OK\n") + serialize_task_projection(
                    result.record,
                    scheduler_.queue_position(result.record.task_id, result.record.version)).dump();
            }

            TaskVersionRecord started_record;
            if (scheduler_.start_next(&started_record)) {
                dispatch_task_execution(started_record);
            }

            const auto response_record = scheduler_.get(result.record.task_id, result.record.version).value_or(result.record);

            return std::string("202 Accepted\n") + serialize_task_projection(
                response_record,
                scheduler_.queue_position(response_record.task_id, response_record.version)).dump();
        }

        std::string error;
        if (!validate_request(request, config_, &error)) {
            metrics_.increment("rejected");
            const std::string status_line = is_auth_error(error) ? "401 Unauthorized" : "400 Bad Request";
            common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                {"msg", common::json_string("request_rejected")},
                {"path", common::json_string(request.path)},
                {"reason", common::json_string(error)},
                {"status", common::json_string(status_line.substr(0, 3))});
            return error_response(status_line, is_auth_error(error) ? "UNAUTHORIZED" : "INVALID_REQUEST", error);
        }

        if (request.method == "get" && request.path.rfind("/tasks/", 0) == 0) {
            const auto task_id = request.path.substr(std::string("/tasks/").size());
            const auto record = scheduler_.get_latest(task_id);
            if (!record.has_value()) {
                common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                    {"msg", common::json_string("task_lookup_miss")},
                    {"taskId", common::json_string(task_id)});
                return error_response("404 Not Found", "TASK_NOT_FOUND", "任务不存在或已被清理");
            }
            metrics_.increment("lookup");
            if (record->status == TaskStatus::Failed && !record->failure_summary.empty()) {
                common::log_json(common::logger_or_default("http"), spdlog::level::info,
                    {"msg", common::json_string("task_lookup_hit")},
                    {"taskId", common::json_string(task_id)},
                    {"version", common::json_value(record->version)},
                    {"status", common::json_string(task_status_to_string(record->status))},
                    {"failureReason", common::json_string(record->failure_summary)});
            } else {
                common::log_json(common::logger_or_default("http"), spdlog::level::info,
                    {"msg", common::json_string("task_lookup_hit")},
                    {"taskId", common::json_string(task_id)},
                    {"version", common::json_value(record->version)},
                    {"status", common::json_string(task_status_to_string(record->status))});
            }
            return std::string("200 OK\n") + serialize_task_projection(
                *record,
                scheduler_.queue_position(record->task_id, record->version)).dump();
        }

        if (request.method == "post" && request.path.rfind("/tasks/", 0) == 0 && request.path.find("/cancel") != std::string::npos) {
            const auto task_id = request.path.substr(std::string("/tasks/").size(), request.path.find("/cancel") - std::string("/tasks/").size());
            auto cancel_result = scheduler_.cancel_latest(task_id);
            if (!cancel_result.found) {
                metrics_.increment("rejected");
                common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                    {"msg", common::json_string("task_cancel_rejected")},
                    {"taskId", common::json_string(task_id)},
                    {"reason", common::json_string("missing task")});
                return error_response("404 Not Found", "TASK_NOT_FOUND", "任务不存在或已被清理");
            }
            metrics_.increment("cancelled");
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string("task_cancel_requested")},
                {"taskId", common::json_string(task_id)});

            const auto response_body = serialize_task_projection(
                cancel_result.record,
                scheduler_.queue_position(cancel_result.record.task_id, cancel_result.record.version)).dump();
            const bool accepted_cancellation = cancel_result.record.status == TaskStatus::Cancelling;

            if (cancel_result.terminate_active_process) {
                terminate_active_process(task_id);
                TaskVersionRecord next_started;
                scheduler_.finalize_cancel(task_id, cancel_result.record.version, &next_started);
                if (has_started_task(next_started)) {
                    dispatch_task_execution(next_started);
                }
                return std::string("202 Accepted\n") + response_body;
            }

            if (cancel_result.next_started.has_value() && has_started_task(*cancel_result.next_started)) {
                dispatch_task_execution(*cancel_result.next_started);
            }

            return std::string(accepted_cancellation ? "202 Accepted\n" : "200 OK\n") + response_body;
        }

        metrics_.increment("rejected");
        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
            {"msg", common::json_string("unsupported_route")},
            {"method", common::json_string(request.method)},
            {"path", common::json_string(request.path)});
        return error_response("404 Not Found", "ROUTE_NOT_FOUND", "unsupported route");
    } catch (const std::exception &ex) {
        common::log_json(common::logger_or_default("http"), spdlog::level::critical,
            {"msg", common::json_string("http_request_exception")},
            {"context", build_request_exception_context_json(raw_request, ex.what()).dump()});
        return error_response("500 Internal Server Error", "INTERNAL_ERROR", "internal server error");
    } catch (...) {
        common::log_json(common::logger_or_default("http"), spdlog::level::critical,
            {"msg", common::json_string("http_request_exception")},
            {"context", build_request_exception_context_json(raw_request, "non-std exception").dump()});
        return error_response("500 Internal Server Error", "INTERNAL_ERROR", "internal server error");
    }
}

TaskScheduler &HttpServerAdapter::scheduler() {
    return scheduler_;
}

SnapshotStore &HttpServerAdapter::snapshots() {
    return snapshot_store_;
}

MetricsCollector &HttpServerAdapter::metrics() {
    return metrics_;
}

}  // namespace http
