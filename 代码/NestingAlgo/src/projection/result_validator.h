#pragma once

#include "../common/core/nesting_contract.h"

#include <string>

namespace projection {
using namespace nesting;

bool validate_result(const TaskContext &context, const BusinessResult &result, std::string *error = nullptr,
    std::string *errorId = nullptr);

}  // namespace projection
