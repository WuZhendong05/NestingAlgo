#pragma once

#include "../../common/core/server_config.hpp"

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace http {

using HttpSecurityConfig = common::HttpSecurityConfig;
using ContourRuntimeConfig = common::ContourRuntimeConfig;
using HttpServerConfig = common::HttpServerConfig;
using HttpServerConfigLoadResult = common::HttpServerConfigLoadResult;

enum class TaskStatus {
    Queued,
    Running,
    Cancelling,
    Completed,
    Failed,
    Cancelled,
    Superseded
};

struct HttpRequest {
    std::string method;
    std::string path;
    std::string version;
    std::map<std::string, std::string> headers;
    std::string body;
};

struct TaskVersionRecord {
    std::string task_id;
    std::string request_hash;
    std::string payload;
    std::string result_json;
    std::string submitted_at;
    std::string started_at;
    std::string finished_at;
    std::string failure_summary;
    std::size_t version = 0;
    TaskStatus status = TaskStatus::Queued;
    bool expose_result = false;
};

struct NormalizedTaskSubmission {
    std::string task_id;
    std::string request_hash;
    std::string normalized_payload;
};

struct SubmissionResult {
    bool accepted = false;
    bool duplicate = false;
    bool superseded = false;
    bool terminate_active_process = false;
    std::string message;
    TaskVersionRecord record;
    std::optional<TaskVersionRecord> superseded_record;
};

std::string trim_copy(const std::string &text);
std::string normalize_http_request(const std::string &raw);
HttpRequest parse_http_request(const std::string &raw);
bool validate_request(const HttpRequest &request, std::string *error = nullptr);
bool validate_request(const HttpRequest &request, const common::HttpServerConfig &config, std::string *error = nullptr);
std::string task_status_to_string(TaskStatus status);
TaskStatus task_status_from_string(const std::string &text);

}  // namespace http
