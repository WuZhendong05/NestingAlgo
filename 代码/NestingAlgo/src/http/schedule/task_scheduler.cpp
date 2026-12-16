#include "task_scheduler.h"

#include "../../common/logging.h"

#include <algorithm>

namespace http {

TaskScheduler::TaskScheduler(std::size_t queue_limit, std::size_t worker_slots)
    : queue_limit_(queue_limit), worker_slots_(worker_slots) {}

SubmissionResult TaskScheduler::submit(const NormalizedTaskSubmission &submission, std::string *error) {
    SubmissionResult result;
    if (submission.task_id.empty() || submission.request_hash.empty() || submission.normalized_payload.empty()) {
        if (error != nullptr) {
            *error = "invalid normalized submission";
        }
        return result;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    if (repository_.has_exact(submission.task_id, submission.request_hash)) {
        result.accepted = true;
        result.duplicate = true;
        const auto exact = repository_.exact(submission.task_id, submission.request_hash);
        if (exact.has_value()) {
            result.record = *exact;
        }
        result.message = "duplicate request";
        common::log_json(common::logger_or_default("http"), spdlog::level::info,
            {"msg", common::json_string("task_deduplicated")},
            {"taskId", common::json_string(submission.task_id)},
            {"version", common::json_value(result.record.version)},
            {"requestHash", common::json_string(submission.request_hash)});
        return result;
    }

    if (queue_.size() >= queue_limit_) {
        result.accepted = false;
        result.message = "queue full";
        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
            {"msg", common::json_string("task_queue_full")},
            {"taskId", common::json_string(submission.task_id)},
            {"requestHash", common::json_string(submission.request_hash)},
            {"queueSize", common::json_value(queue_.size())},
            {"queueLimit", common::json_value(queue_limit_)});
        return result;
    }

    const auto latest = repository_.latest(submission.task_id);
    if (latest.has_value() && (latest->status == TaskStatus::Queued || latest->status == TaskStatus::Running || latest->status == TaskStatus::Cancelling)) {
        for (auto &job : queue_) {
            if (job.record.task_id != latest->task_id || job.record.version != latest->version || job.completed) {
                continue;
            }
            if (job.started) {
                repository_.mark_status(job.record.task_id, job.record.version, TaskStatus::Cancelled);
                job.record = *repository_.get(job.record.task_id, job.record.version);
                job.completed = true;
                result.terminate_active_process = true;
            } else {
                repository_.mark_status(job.record.task_id, job.record.version, TaskStatus::Cancelled);
                job.record = *repository_.get(job.record.task_id, job.record.version);
                job.completed = true;
            }
            result.superseded = true;
            result.superseded_record = job.record;
            break;
        }
        cleanup_completed_locked();
    }

    auto record = repository_.upsert(submission.task_id, submission.request_hash, submission.normalized_payload);
    queue_.push_back({record, false, false});
    result.accepted = true;
    result.record = record;
    result.message = "accepted";
    common::log_json(common::logger_or_default("http"), spdlog::level::info,
        {"msg", common::json_string("task_queued")},
        {"taskId", common::json_string(submission.task_id)},
        {"version", common::json_value(record.version)},
        {"queueSize", common::json_value(queue_.size())});

    return result;
}

CancelResult TaskScheduler::cancel_latest(const std::string &task_id) {
    CancelResult result;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto latest = repository_.latest(task_id);
    if (!latest.has_value()) {
        return result;
    }
    result.found = true;

    for (auto &job : queue_) {
        if (job.record.task_id != task_id || job.record.version != latest->version || job.completed) {
            continue;
        }

        if (!job.started) {
            job.completed = true;
            repository_.mark_status(job.record.task_id, job.record.version, TaskStatus::Cancelled);
            job.record = *repository_.get(job.record.task_id, job.record.version);
            result.record = job.record;
            cleanup_completed_locked();
            if (auto started = start_next_locked(); started.has_value()) {
                result.next_started = started;
            }
            return result;
        }

        if (job.record.status == TaskStatus::Cancelling) {
            result.record = job.record;
            return result;
        }

        repository_.mark_status(job.record.task_id, job.record.version, TaskStatus::Cancelling);
        job.record = *repository_.get(job.record.task_id, job.record.version);
        result.record = job.record;
        result.terminate_active_process = true;
        return result;
    }

    result.record = *latest;
    return result;
}

bool TaskScheduler::finalize_cancel(const std::string &task_id, std::size_t version, TaskVersionRecord *next_started) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool finalized = false;
    for (auto &job : queue_) {
        if (job.record.task_id != task_id || job.record.version != version || job.completed) {
            continue;
        }
        job.completed = true;
        repository_.mark_status(job.record.task_id, job.record.version, TaskStatus::Cancelled);
        job.record = *repository_.get(job.record.task_id, job.record.version);
        finalized = true;
        break;
    }
    cleanup_completed_locked();
    if (finalized && next_started != nullptr) {
        const auto started = start_next_locked();
        if (started.has_value()) {
            *next_started = *started;
        }
    }
    return finalized;
}

bool TaskScheduler::fail(const std::string &task_id, std::size_t version, const std::string &reason, std::string result_json, bool expose_result, TaskVersionRecord *next_started) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool failed = false;
    const auto current = repository_.get(task_id, version);
    if (!current.has_value() || (current->status != TaskStatus::Queued && current->status != TaskStatus::Running && current->status != TaskStatus::Cancelling)) {
        return false;
    }
    for (auto &job : queue_) {
        if (job.record.task_id != task_id || job.record.version != version || job.completed) {
            continue;
        }
        job.completed = true;
        repository_.mark_status(job.record.task_id, job.record.version, TaskStatus::Failed, reason);
        if (!result_json.empty()) {
            repository_.set_result(job.record.task_id, job.record.version, std::move(result_json), expose_result);
        }
        job.record = *repository_.get(job.record.task_id, job.record.version);
        failed = true;
        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
            {"msg", common::json_string("task_finished")},
            {"taskId", common::json_string(task_id)},
            {"version", common::json_value(version)},
            {"status", common::json_string("FAILED")},
            {"failure_reason", common::json_string(reason)});
    }
    cleanup_completed_locked();
    if (failed && next_started != nullptr) {
        const auto started = start_next_locked();
        if (started.has_value()) {
            *next_started = *started;
        }
    }
    return failed;
}

bool TaskScheduler::complete(const std::string &task_id, std::size_t version, std::string result_json, TaskVersionRecord *next_started) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool completed = false;
    const auto current = repository_.get(task_id, version);
    if (!current.has_value() || current->status != TaskStatus::Running) {
        return false;
    }

    for (auto &job : queue_) {
        if (job.record.task_id != task_id || job.record.version != version || job.completed) {
            continue;
        }
        job.completed = true;
        repository_.mark_status(job.record.task_id, job.record.version, TaskStatus::Completed);
        if (!result_json.empty()) {
            repository_.set_result(job.record.task_id, job.record.version, std::move(result_json), true);
        }
        job.record = *repository_.get(job.record.task_id, job.record.version);
        completed = true;
        common::log_json(common::logger_or_default("http"), spdlog::level::info,
            {"msg", common::json_string("task_finished")},
            {"taskId", common::json_string(task_id)},
            {"version", common::json_value(version)},
            {"status", common::json_string("SUCCESS")});
    }

    cleanup_completed_locked();
    if (completed && next_started != nullptr) {
        const auto started = start_next_locked();
        if (started.has_value()) {
            *next_started = *started;
        }
    }
    return completed;
}

bool TaskScheduler::store_result(const std::string &task_id, std::size_t version, std::string result_json) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto current = repository_.get(task_id, version);
    if (!current.has_value()) {
        return false;
    }
    repository_.set_result(task_id, version, std::move(result_json), true);
    return true;
}

bool TaskScheduler::start_next(TaskVersionRecord *started_record) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto started = start_next_locked();
    if (!started.has_value()) {
        return false;
    }
    if (started_record != nullptr) {
        *started_record = *started;
    }
    return true;
}

void TaskScheduler::tick() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &job : queue_) {
        if (job.started && !job.completed) {
            job.completed = true;
            job.record.status = TaskStatus::Completed;
            repository_.mark_status(job.record.task_id, job.record.version, TaskStatus::Completed);
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string("task_finished")},
                {"taskId", common::json_string(job.record.task_id)},
                {"version", common::json_value(job.record.version)},
                {"status", common::json_string("SUCCESS")});
        }
    }
    cleanup_completed_locked();
    start_next_locked();
}

std::optional<TaskVersionRecord> TaskScheduler::get_latest(const std::string &task_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return repository_.latest(task_id);
}

std::optional<TaskVersionRecord> TaskScheduler::get(const std::string &task_id, std::size_t version) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return repository_.get(task_id, version);
}

std::vector<TaskVersionRecord> TaskScheduler::queued_or_running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<TaskVersionRecord> records;
    for (const auto &job : queue_) {
        if (!job.completed) {
            records.push_back(job.record);
        }
    }
    return records;
}

std::optional<std::size_t> TaskScheduler::queue_position(const std::string &task_id, std::size_t version) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t position = 0;
    for (const auto &job : queue_) {
        if (job.completed || job.started) {
            continue;
        }
        ++position;
        if (job.record.task_id == task_id && job.record.version == version) {
            return position;
        }
    }
    return std::nullopt;
}

std::size_t TaskScheduler::queue_limit() const {
    return queue_limit_;
}

std::size_t TaskScheduler::queue_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

std::size_t TaskScheduler::running_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_count_locked();
}

std::optional<TaskVersionRecord> TaskScheduler::start_next_locked() {
    if (running_count_locked() >= worker_slots_) {
        return std::nullopt;
    }

    for (auto &job : queue_) {
        if (!job.started && !job.completed) {
            job.started = true;
            repository_.mark_status(job.record.task_id, job.record.version, TaskStatus::Running);
            job.record = *repository_.get(job.record.task_id, job.record.version);
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string("task_started")},
                {"taskId", common::json_string(job.record.task_id)},
                {"version", common::json_value(job.record.version)});
            return job.record;
        }
    }

    return std::nullopt;
}

void TaskScheduler::cleanup_completed_locked() {
    queue_.erase(std::remove_if(queue_.begin(), queue_.end(), [](const ActiveJob &job) {
        return job.completed;
    }), queue_.end());
}

std::size_t TaskScheduler::running_count_locked() const {
    return std::count_if(queue_.begin(), queue_.end(), [](const ActiveJob &job) {
        return job.started && !job.completed;
    });
}

}  // namespace http
