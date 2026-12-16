#pragma once

#include "../common/core/nesting_contract.h"

#include <string>

namespace projection {

using namespace nesting;

BusinessResult run_projection_worker(
    const TaskContext &context,
    const PlacementPlan &plan,
    double nestingDurationSeconds,
    int trimmingApplied = 0,
    std::string *validationError = nullptr);

}  // namespace projection