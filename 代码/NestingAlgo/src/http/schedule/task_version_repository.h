#pragma once

#include "http_model.h"

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace http {

class TaskVersionRepository {
public:
    TaskVersionRecord upsert(const std::string &task_id, const std::string &request_hash, const std::string &payload);
    std::optional<TaskVersionRecord> latest(const std::string &task_id) const;
    std::optional<TaskVersionRecord> get(const std::string &task_id, std::size_t version) const;
    std::optional<TaskVersionRecord> exact(const std::string &task_id, const std::string &request_hash) const;
    std::vector<TaskVersionRecord> all_versions(const std::string &task_id) const;
    bool has_exact(const std::string &task_id, const std::string &request_hash) const;
    void mark_status(const std::string &task_id, std::size_t version, TaskStatus status, std::string failure_summary = {});
    void set_result(const std::string &task_id, std::size_t version, std::string result_json, bool expose_result = true);

private:
    std::unordered_map<std::string, std::vector<TaskVersionRecord>> records_;
    std::unordered_map<std::string, std::size_t> latest_index_;
    std::unordered_map<std::string, std::unordered_map<std::string, std::size_t>> request_index_;
};

}  // namespace http