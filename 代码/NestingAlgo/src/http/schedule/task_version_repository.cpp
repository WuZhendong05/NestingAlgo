#include "task_version_repository.h"

#include "../../common/logging.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace http {

namespace {

bool is_terminal_status(TaskStatus status) {
    return status == TaskStatus::Completed || status == TaskStatus::Failed || status == TaskStatus::Cancelled;
}

std::string current_timestamp_iso8601() {
    const auto now = std::chrono::system_clock::now();
    const auto time = std::chrono::system_clock::to_time_t(now);
    std::tm utc_time{};
#if defined(_WIN32)
    gmtime_s(&utc_time, &time);
#else
    gmtime_r(&time, &utc_time);
#endif
    std::ostringstream output;
    output << std::put_time(&utc_time, "%Y-%m-%dT%H:%M:%SZ");
    return output.str();
}

}

TaskVersionRecord TaskVersionRepository::upsert(const std::string &task_id, const std::string &request_hash, const std::string &payload) {
    auto &versions = records_[task_id];
    auto &requests = request_index_[task_id];
    const auto request_it = requests.find(request_hash);
    if (request_it != requests.end() && request_it->second < versions.size()) {
        common::log_json(common::logger_or_default("http"), spdlog::level::debug,
            {"msg", common::json_string("task_version_exact_hit")},
            {"taskId", common::json_string(task_id)},
            {"requestHash", common::json_string(request_hash)},
            {"version", common::json_value(versions.at(request_it->second).version)});
        return versions.at(request_it->second);
    }

    TaskVersionRecord record;
    record.task_id = task_id;
    record.request_hash = request_hash;
    record.payload = payload;
    record.version = versions.size() + 1;
    record.status = TaskStatus::Queued;
    record.submitted_at = current_timestamp_iso8601();
    versions.push_back(record);
    requests[request_hash] = versions.size() - 1;
    latest_index_[task_id] = versions.size() - 1;
    common::log_json(common::logger_or_default("http"), spdlog::level::debug,
        {"msg", common::json_string("task_version_upserted")},
        {"taskId", common::json_string(task_id)},
        {"version", common::json_value(record.version)},
        {"requestHash", common::json_string(request_hash)});
    return record;
}

std::optional<TaskVersionRecord> TaskVersionRepository::latest(const std::string &task_id) const {
    const auto latest_it = latest_index_.find(task_id);
    const auto it = records_.find(task_id);
    if (it == records_.end() || it->second.empty()) {
        return std::nullopt;
    }
    if (latest_it == latest_index_.end() || latest_it->second >= it->second.size()) {
        return it->second.back();
    }
    return it->second[latest_it->second];
}

std::optional<TaskVersionRecord> TaskVersionRepository::get(const std::string &task_id, std::size_t version) const {
    const auto it = records_.find(task_id);
    if (it == records_.end() || version == 0 || version > it->second.size()) {
        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
            {"msg", common::json_string("task_version_missing")},
            {"taskId", common::json_string(task_id)},
            {"version", common::json_value(version)});
        return std::nullopt;
    }
    return it->second[version - 1];
}

std::optional<TaskVersionRecord> TaskVersionRepository::exact(const std::string &task_id, const std::string &request_hash) const {
    const auto task_it = request_index_.find(task_id);
    if (task_it == request_index_.end()) {
        return std::nullopt;
    }
    const auto request_it = task_it->second.find(request_hash);
    if (request_it == task_it->second.end()) {
        common::log_json(common::logger_or_default("http"), spdlog::level::debug,
            {"msg", common::json_string("task_version_exact_miss")},
            {"taskId", common::json_string(task_id)},
            {"requestHash", common::json_string(request_hash)});
        return std::nullopt;
    }
    const auto record_it = records_.find(task_id);
    if (record_it == records_.end() || request_it->second >= record_it->second.size()) {
        return std::nullopt;
    }
    return record_it->second[request_it->second];
}

std::vector<TaskVersionRecord> TaskVersionRepository::all_versions(const std::string &task_id) const {
    const auto it = records_.find(task_id);
    if (it == records_.end()) {
        return {};
    }
    return it->second;
}

bool TaskVersionRepository::has_exact(const std::string &task_id, const std::string &request_hash) const {
    return exact(task_id, request_hash).has_value();
}

void TaskVersionRepository::mark_status(const std::string &task_id, std::size_t version, TaskStatus status, std::string failure_summary) {
    const auto it = records_.find(task_id);
    if (it == records_.end() || version == 0 || version > it->second.size()) {
        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
            {"msg", common::json_string("task_version_status_update_failed")},
            {"taskId", common::json_string(task_id)},
            {"version", common::json_value(version)},
            {"status", common::json_string(task_status_to_string(status))});
        return;
    }
    auto &record = it->second[version - 1];
    record.status = status;
    if (status == TaskStatus::Running && record.started_at.empty()) {
        record.started_at = current_timestamp_iso8601();
    }
    if (status == TaskStatus::Cancelling && record.started_at.empty()) {
        record.started_at = current_timestamp_iso8601();
    }
    if (is_terminal_status(status) && record.finished_at.empty()) {
        record.finished_at = current_timestamp_iso8601();
    }
    if (!failure_summary.empty()) {
        record.failure_summary = std::move(failure_summary);
    } else if (status != TaskStatus::Failed) {
        record.failure_summary.clear();
    }
    common::log_json(common::logger_or_default("http"), spdlog::level::info,
        {"msg", common::json_string("task_version_status_updated")},
        {"taskId", common::json_string(task_id)},
        {"version", common::json_value(version)},
        {"status", common::json_string(task_status_to_string(status))});
}

void TaskVersionRepository::set_result(const std::string &task_id, std::size_t version, std::string result_json, bool expose_result) {
    const auto it = records_.find(task_id);
    if (it == records_.end() || version == 0 || version > it->second.size()) {
        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
            {"msg", common::json_string("task_version_result_update_failed")},
            {"taskId", common::json_string(task_id)},
            {"version", common::json_value(version)});
        return;
    }
    it->second[version - 1].result_json = std::move(result_json);
    it->second[version - 1].expose_result = expose_result;
    common::log_json(common::logger_or_default("http"), spdlog::level::info,
        {"msg", common::json_string("task_version_result_updated")},
        {"taskId", common::json_string(task_id)},
        {"version", common::json_value(version)},
        {"resultBytes", common::json_value(it->second[version - 1].result_json.size())});
}

}  // namespace http
