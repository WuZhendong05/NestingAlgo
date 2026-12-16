#pragma once

#include <string>

namespace http {

std::string trim_copy(const std::string &text);
std::string normalize_http_request(const std::string &raw);

}  // namespace http