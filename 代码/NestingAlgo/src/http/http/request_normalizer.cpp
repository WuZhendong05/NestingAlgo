#include "request_normalizer.h"

#include "../../common/logging.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace http {

namespace {

std::string to_lower_copy(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return text;
}

std::string trim_left_copy(const std::string &text) {
    const auto pos = text.find_first_not_of(" \t\r\n");
    return pos == std::string::npos ? std::string() : text.substr(pos);
}

std::string trim_right_copy(const std::string &text) {
    const auto pos = text.find_last_not_of(" \t\r\n");
    return pos == std::string::npos ? std::string() : text.substr(0, pos + 1);
}

}  // namespace

std::string trim_copy(const std::string &text) {
    return trim_right_copy(trim_left_copy(text));
}

std::string normalize_http_request(const std::string &raw) {
    std::istringstream input(raw);
    std::ostringstream output;
    std::string line;
    bool first_line = true;
    bool in_headers = true;
    std::size_t line_count = 0;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (in_headers && line.empty()) {
            in_headers = false;
        }
        const auto colon = line.find(':');
        if (in_headers && colon != std::string::npos) {
            auto key = trim_copy(line.substr(0, colon));
            auto value = trim_copy(line.substr(colon + 1));
            line = to_lower_copy(key) + ": " + value;
        }
        if (!first_line) {
            output << '\n';
        }
        output << trim_right_copy(line);
        first_line = false;
        ++line_count;
    }
    common::log_json(common::logger_or_default("http"), spdlog::level::debug,
        {"msg", common::json_string("request_normalized")},
        {"lineCount", common::json_value(line_count)},
        {"rawBytes", common::json_value(raw.size())});
    return output.str();
}

}  // namespace http
