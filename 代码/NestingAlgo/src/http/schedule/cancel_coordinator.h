#pragma once

#include "task_scheduler.h"

#include <string>

namespace http {

bool cancel_task(TaskScheduler &scheduler, const std::string &task_id);

}  // namespace http