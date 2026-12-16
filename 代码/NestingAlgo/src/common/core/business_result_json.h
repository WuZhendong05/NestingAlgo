#pragma once

#include "nesting_contract.h"

#include <string>

namespace nesting {

std::string serialize_business_result_json(const BusinessResult &result, const PlacementPlan *plan = nullptr);

}  // namespace nesting