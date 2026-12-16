#pragma once

#include <string>

#include "../../3rd/nlohmann/json.hpp"

namespace http {

// Enrich tool lists (sheets[].pbTotalToolList, unplacedParts[].pbToolList) in a
// business result JSON from the raw request payload. Exported for testing.
void enrich_tool_lists(const std::string &request_payload, nlohmann::ordered_json *result_json);

}  // namespace http
