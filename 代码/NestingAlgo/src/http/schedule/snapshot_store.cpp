#include "snapshot_store.h"

#include "../../common/logging.h"

namespace http {

void SnapshotStore::save(const std::string &task_id, const std::string &snapshot) {
    snapshots_[task_id] = snapshot;
    common::log_json(common::logger_or_default("http"), spdlog::level::debug,
        {"msg", common::json_string("snapshot_saved")},
        {"taskId", common::json_string(task_id)},
        {"bytes", common::json_value(snapshot.size())});
}

std::optional<std::string> SnapshotStore::load(const std::string &task_id) const {
    const auto it = snapshots_.find(task_id);
    if (it == snapshots_.end()) {
        common::log_json(common::logger_or_default("http"), spdlog::level::debug,
            {"msg", common::json_string("snapshot_miss")},
            {"taskId", common::json_string(task_id)});
        return std::nullopt;
    }
    common::log_json(common::logger_or_default("http"), spdlog::level::debug,
        {"msg", common::json_string("snapshot_hit")},
        {"taskId", common::json_string(task_id)});
    return it->second;
}

bool SnapshotStore::contains(const std::string &task_id) const {
    return snapshots_.find(task_id) != snapshots_.end();
}

}  // namespace http
