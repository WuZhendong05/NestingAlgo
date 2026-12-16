#include "cancel_coordinator.h"

#include "../../common/logging.h"

namespace http {

bool cancel_task(TaskScheduler &scheduler, const std::string &task_id) {
    const auto cancelled = scheduler.cancel_latest(task_id).found;
    common::log_json(common::logger_or_default("http"), spdlog::level::info,
        {"msg", common::json_string(cancelled ? "task_cancel_accepted" : "task_cancel_not_found")},
        {"taskId", common::json_string(task_id)});
    return cancelled;
}

}  // namespace http
