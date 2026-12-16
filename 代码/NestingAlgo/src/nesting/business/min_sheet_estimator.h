#pragma once

#include "domain/nesting_model.h"

#include <cstddef>

namespace nesting {

std::size_t estimate_min_sheet_count(const TaskContext &context);
std::size_t estimate_order_min_sheet_count(const TaskContext &context, const OrderContext &order);
std::size_t estimate_order_max_placements_on_largest_sheet(const TaskContext &context, const OrderContext &order);

}  // namespace nesting
