#pragma once

#include <optional>
#include <string>
#include <unordered_map>

namespace http {

class SnapshotStore {
public:
    void save(const std::string &task_id, const std::string &snapshot);
    std::optional<std::string> load(const std::string &task_id) const;
    bool contains(const std::string &task_id) const;

private:
    std::unordered_map<std::string, std::string> snapshots_;
};

}  // namespace http