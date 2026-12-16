#pragma once

#include "../common/core/nesting_contract.h"
#include "svg_preview.h"

namespace projection {
using namespace nesting;

BusinessResult assemble_result(const TaskContext &context, const PlacementPlan &plan, double nestingDurationSeconds,
                               int trimmingApplied = 0);

}  // namespace projection
