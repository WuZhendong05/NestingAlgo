#pragma once

#include "http_model.h"
#include "task_version_repository.h"

#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace http {

struct CancelResult {
    bool found = false;
    bool terminate_active_process = false;
    TaskVersionRecord record;
    std::optional<TaskVersionRecord> next_started;
};

class TaskScheduler {
public:
    TaskScheduler(std::size_t queue_limit = 16, std::size_t worker_slots = 1);

    SubmissionResult submit(const NormalizedTaskSubmission &submission, std::string *error = nullptr);
    CancelResult cancel_latest(const std::string &task_id);
    bool finalize_cancel(const std::string &task_id, std::size_t version, TaskVersionRecord *next_started = nullptr);
    bool fail(const std::string &task_id, std::size_t version, const std::string &reason, std::string result_json = {}, bool expose_result = false, TaskVersionRecord *next_started = nullptr);
    bool complete(const std::string &task_id, std::size_t version, std::string result_json = {}, TaskVersionRecord *next_started = nullptr);
    bool store_result(const std::string &task_id, std::size_t version, std::string result_json);
    bool start_next(TaskVersionRecord *started_record = nullptr);
    void tick();
    std::optional<TaskVersionRecord> get_latest(const std::string &task_id) const;
    std::optional<TaskVersionRecord> get(const std::string &task_id, std::size_t version) const;
    std::vector<TaskVersionRecord> queued_or_running() const;
    std::optional<std::size_t> queue_position(const std::string &task_id, std::size_t version) const;
    std::size_t queue_limit() const;
    std::size_t queue_size() const;
    std::size_t running_count() const;

private:
    struct ActiveJob {
        TaskVersionRecord record;
        bool started = false;
        bool completed = false;
    };

    std::size_t queue_limit_ = 0;
    std::size_t worker_slots_ = 0;
    TaskVersionRepository repository_;
    std::vector<ActiveJob> queue_;
    mutable std::mutex mutex_;

    std::optional<TaskVersionRecord> start_next_locked();
    void cleanup_completed_locked();
    std::size_t running_count_locked() const;
};

}  // namespace http