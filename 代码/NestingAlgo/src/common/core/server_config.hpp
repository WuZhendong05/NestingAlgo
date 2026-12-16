#pragma once

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <system_error>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace common {

struct HttpSecurityConfig {
    std::string api_key;
};

struct ContourRuntimeConfig {
    std::size_t download_timeout_seconds = 5;
    std::vector<std::string> allowed_dxf_domains;
    bool https_download_enabled = false;
    std::string https_ca_cert_path;
    std::string aps_file_preview_url;
    std::size_t aps_file_preview_timeout_seconds = 10;
    std::string aps_file_preview_api_key;
    std::string cache_dir;
    std::string dxf_cache_dir;
    double cache_expire_hours = 72;
    double cleanup_interval_hours = 6;
    std::size_t max_dxf_file_size_mb = 50;
};

struct WorkerPoolConfig {
    std::size_t contour_worker_count = 2;
    std::size_t nesting_worker_count = 2;
    std::size_t projection_worker_count = 2;
};

struct FileUploadConfig {
    std::string file_commit_host;
    std::string url;
    std::string field_name = "multipartFiles";
    std::string response_file_key_field = "fileKey";
    std::string api_key_header;
    std::string api_key;
};

struct HttpServerConfig {
    bool gzip_enabled = false;
    bool debug_mode = false;
    HttpSecurityConfig security;
    ContourRuntimeConfig contour;
    WorkerPoolConfig workers;
    FileUploadConfig file_upload;
    std::map<std::string, std::string> error_descriptions;
};

struct HttpServerConfigLoadResult {
    HttpServerConfig config;
    std::string error;
};

namespace server_config_detail {

inline std::string trim_copy(std::string text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

inline std::string unescape_json_string(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char ch = value[i];
        if (ch != '\\' || i + 1 >= value.size()) {
            out.push_back(ch);
            continue;
        }
        const char next = value[++i];
        switch (next) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            default: out.push_back(next); break;
        }
    }
    return out;
}

struct JsonValueResult {
    bool found = false;
    bool valid = false;
    std::string value;
};

struct JsonNumberResult {
    bool found = false;
    bool valid = false;
    std::size_t value = 0;
};

struct JsonDoubleResult {
    bool found = false;
    bool valid = false;
    double value = 0.0;
};

struct JsonBoolResult {
    bool found = false;
    bool valid = false;
    bool value = false;
};

struct JsonStringArrayResult {
    bool found = false;
    bool valid = false;
    std::vector<std::string> value;
};

inline JsonValueResult extract_json_string_member(std::string_view text, std::string_view key) {
    JsonValueResult result;
    const std::string token = "\"" + std::string(key) + "\"";
    const auto key_pos = text.find(token);
    if (key_pos == std::string_view::npos) {
        return result;
    }
    result.found = true;
    auto pos = text.find(':', key_pos + token.size());
    if (pos == std::string_view::npos) {
        return result;
    }
    ++pos;
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    if (pos >= text.size()) {
        return result;
    }
    if (text.compare(pos, 4, "null") == 0) {
        result.valid = true;
        result.value.clear();
        return result;
    }
    if (text[pos] != '"') {
        return result;
    }
    ++pos;
    std::string value;
    bool escaped = false;
    for (; pos < text.size(); ++pos) {
        const char ch = text[pos];
        if (escaped) {
            value.push_back('\\');
            value.push_back(ch);
            escaped = false;
            continue;
        }
        if (ch == '\\') {
            escaped = true;
            continue;
        }
        if (ch == '"') {
            result.valid = true;
            result.value = unescape_json_string(value);
            return result;
        }
        value.push_back(ch);
    }
    return result;
}

inline JsonValueResult extract_json_object_member(std::string_view text, std::string_view key) {
    JsonValueResult result;
    const std::string token = "\"" + std::string(key) + "\"";
    const auto key_pos = text.find(token);
    if (key_pos == std::string_view::npos) {
        return result;
    }
    result.found = true;
    auto pos = text.find(':', key_pos + token.size());
    if (pos == std::string_view::npos) {
        return result;
    }
    ++pos;
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    if (pos >= text.size() || text[pos] != '{') {
        return result;
    }
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (std::size_t i = pos; i < text.size(); ++i) {
        const char ch = text[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                in_string = false;
            }
            continue;
        }
        if (ch == '"') {
            in_string = true;
            continue;
        }
        if (ch == '{') {
            ++depth;
            continue;
        }
        if (ch == '}') {
            --depth;
            if (depth == 0) {
                result.valid = true;
                result.value = std::string(text.substr(pos + 1, i - pos - 1));
                return result;
            }
        }
    }
    return result;
}

inline JsonNumberResult extract_json_unsigned_member(std::string_view text, std::string_view key) {
    JsonNumberResult result;
    const std::string token = "\"" + std::string(key) + "\"";
    const auto key_pos = text.find(token);
    if (key_pos == std::string_view::npos) {
        return result;
    }
    result.found = true;
    auto pos = text.find(':', key_pos + token.size());
    if (pos == std::string_view::npos) {
        return result;
    }
    ++pos;
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    const auto begin = pos;
    while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    if (begin == pos) {
        return result;
    }
    try {
        result.value = static_cast<std::size_t>(std::stoull(std::string(text.substr(begin, pos - begin))));
    } catch (...) {
        return result;
    }
    result.valid = true;
    return result;
}

/// Parse a positive JSON number that may be fractional (e.g. 0.083 for 5 minutes).
/// Accepts digits, an optional '.' fraction, and an optional exponent. A value is
/// only "valid" when at least one digit is present and std::stod succeeds.
inline JsonDoubleResult extract_json_double_member(std::string_view text, std::string_view key) {
    JsonDoubleResult result;
    const std::string token = "\"" + std::string(key) + "\"";
    const auto key_pos = text.find(token);
    if (key_pos == std::string_view::npos) {
        return result;
    }
    result.found = true;
    auto pos = text.find(':', key_pos + token.size());
    if (pos == std::string_view::npos) {
        return result;
    }
    ++pos;
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    const auto begin = pos;
    bool any_digit = false;
    while (pos < text.size()) {
        const char c = text[pos];
        if (std::isdigit(static_cast<unsigned char>(c))) {
            any_digit = true;
            ++pos;
        } else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
            ++pos;
        } else {
            break;
        }
    }
    if (!any_digit) {
        return result;
    }
    try {
        result.value = std::stod(std::string(text.substr(begin, pos - begin)));
    } catch (...) {
        return result;
    }
    result.valid = true;
    return result;
}

inline JsonBoolResult extract_json_bool_member(std::string_view text, std::string_view key) {
    JsonBoolResult result;
    const std::string token = "\"" + std::string(key) + "\"";
    const auto key_pos = text.find(token);
    if (key_pos == std::string_view::npos) {
        return result;
    }
    result.found = true;
    auto pos = text.find(':', key_pos + token.size());
    if (pos == std::string_view::npos) {
        return result;
    }
    ++pos;
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    if (pos >= text.size()) {
        return result;
    }
    if (text.compare(pos, 4, "true") == 0) {
        result.valid = true;
        result.value = true;
        return result;
    }
    if (text.compare(pos, 5, "false") == 0) {
        result.valid = true;
        result.value = false;
        return result;
    }
    return result;
}

inline JsonBoolResult extract_top_level_json_bool_member(std::string_view text, std::string_view key) {
    JsonBoolResult result;
    const std::string expected_key(key);
    int depth = 0;
    bool in_string = false;
    bool escaped = false;

    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                in_string = false;
            }
            continue;
        }

        if (ch == '"') {
            if (depth != 1) {
                in_string = true;
                continue;
            }

            const std::size_t key_begin = i + 1;
            std::size_t key_end = key_begin;
            bool key_escaped = false;
            for (; key_end < text.size(); ++key_end) {
                const char key_ch = text[key_end];
                if (key_escaped) {
                    key_escaped = false;
                    continue;
                }
                if (key_ch == '\\') {
                    key_escaped = true;
                    continue;
                }
                if (key_ch == '"') {
                    break;
                }
            }
            if (key_end >= text.size()) {
                return result;
            }

            const std::string parsed_key = unescape_json_string(text.substr(key_begin, key_end - key_begin));
            i = key_end;
            if (parsed_key != expected_key) {
                continue;
            }

            result.found = true;
            std::size_t pos = key_end + 1;
            while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
                ++pos;
            }
            if (pos >= text.size() || text[pos] != ':') {
                return result;
            }
            ++pos;
            while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
                ++pos;
            }
            if (pos >= text.size()) {
                return result;
            }
            if (text.compare(pos, 4, "true") == 0) {
                result.valid = true;
                result.value = true;
            } else if (text.compare(pos, 5, "false") == 0) {
                result.valid = true;
                result.value = false;
            }
            return result;
        }

        if (ch == '{' || ch == '[') {
            ++depth;
            continue;
        }
        if (ch == '}' || ch == ']') {
            --depth;
            continue;
        }
    }

    return result;
}

inline JsonStringArrayResult extract_json_string_array_member(std::string_view text, std::string_view key) {
    JsonStringArrayResult result;
    const std::string token = "\"" + std::string(key) + "\"";
    const auto key_pos = text.find(token);
    if (key_pos == std::string_view::npos) {
        return result;
    }
    result.found = true;

    auto pos = text.find(':', key_pos + token.size());
    if (pos == std::string_view::npos) {
        return result;
    }
    ++pos;
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    if (pos >= text.size() || text[pos] != '[') {
        return result;
    }

    ++pos;
    while (pos < text.size()) {
        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
            ++pos;
        }
        if (pos >= text.size()) {
            return result;
        }
        if (text[pos] == ']') {
            result.valid = true;
            return result;
        }
        if (text[pos] != '"') {
            return result;
        }

        ++pos;
        std::string raw_value;
        bool escaped = false;
        for (; pos < text.size(); ++pos) {
            const char ch = text[pos];
            if (escaped) {
                raw_value.push_back('\\');
                raw_value.push_back(ch);
                escaped = false;
                continue;
            }
            if (ch == '\\') {
                escaped = true;
                continue;
            }
            if (ch == '"') {
                result.value.push_back(unescape_json_string(raw_value));
                ++pos;
                break;
            }
            raw_value.push_back(ch);
        }
        if (pos > text.size()) {
            return result;
        }

        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
            ++pos;
        }
        if (pos >= text.size()) {
            return result;
        }
        if (text[pos] == ',') {
            ++pos;
            continue;
        }
        if (text[pos] == ']') {
            result.valid = true;
            return result;
        }
        return result;
    }

    return result;
}

inline std::vector<std::pair<std::string, std::string>> extract_json_string_object_entries(std::string_view text) {
    std::vector<std::pair<std::string, std::string>> entries;
    std::size_t pos = 0;
    while (pos < text.size()) {
        while (pos < text.size() && (std::isspace(static_cast<unsigned char>(text[pos])) || text[pos] == ',')) {
            ++pos;
        }
        if (pos >= text.size() || text[pos] != '"') {
            break;
        }
        ++pos;
        std::string raw_key;
        bool escaped = false;
        for (; pos < text.size(); ++pos) {
            const char ch = text[pos];
            if (escaped) {
                raw_key.push_back('\\');
                raw_key.push_back(ch);
                escaped = false;
                continue;
            }
            if (ch == '\\') {
                escaped = true;
                continue;
            }
            if (ch == '"') {
                ++pos;
                break;
            }
            raw_key.push_back(ch);
        }
        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
            ++pos;
        }
        if (pos >= text.size() || text[pos] != ':') {
            break;
        }
        ++pos;
        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
            ++pos;
        }
        if (pos >= text.size() || text[pos] != '"') {
            break;
        }
        ++pos;
        std::string raw_value;
        escaped = false;
        for (; pos < text.size(); ++pos) {
            const char ch = text[pos];
            if (escaped) {
                raw_value.push_back('\\');
                raw_value.push_back(ch);
                escaped = false;
                continue;
            }
            if (ch == '\\') {
                escaped = true;
                continue;
            }
            if (ch == '"') {
                ++pos;
                break;
            }
            raw_value.push_back(ch);
        }
        entries.emplace_back(unescape_json_string(raw_key), unescape_json_string(raw_value));
    }
    return entries;
}

inline std::filesystem::path current_executable_directory() {
#if defined(_WIN32)
    std::wstring buffer(32768, L'\0');
    const auto size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (size == 0 || size >= buffer.size()) {
        return {};
    }
    buffer.resize(size);
    return std::filesystem::path(buffer).parent_path();
#else
    std::vector<char> buffer(4096, '\0');
    while (true) {
        const auto size = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
        if (size < 0) {
            return {};
        }
        if (static_cast<std::size_t>(size) < buffer.size() - 1) {
            buffer[static_cast<std::size_t>(size)] = '\0';
            return std::filesystem::path(buffer.data()).parent_path();
        }
        buffer.resize(buffer.size() * 2, '\0');
    }
#endif
}

inline std::filesystem::path resolve_config_relative_path(const std::filesystem::path &config_path, std::string_view raw_path) {
    std::filesystem::path path(raw_path);
    if (path.is_absolute() || config_path.empty()) {
        return path;
    }
    return config_path.parent_path() / path;
}

inline bool is_wildcard_bypass(const std::string &api_key) {
    const auto trimmed = trim_copy(api_key);
    return trimmed.empty() || trimmed == "*";
}

}  // namespace server_config_detail

inline std::filesystem::path default_server_config_path() {
    return std::filesystem::current_path() / "config.json";
}

inline std::filesystem::path resolve_server_config_path(const std::filesystem::path &program_path) {
    if (program_path.empty()) {
        const auto executable_directory = server_config_detail::current_executable_directory();
        return executable_directory.empty() ? default_server_config_path() : executable_directory / "config.json";
    }

    std::filesystem::path path = program_path;
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec) && !ec) {
        const auto absolute_path = std::filesystem::absolute(path, ec);
        return (ec ? path : absolute_path) / "config.json";
    }
    const auto absolute_path = std::filesystem::absolute(path, ec);
    const auto base = ec ? path.parent_path() : absolute_path.parent_path();
    return base / "config.json";
}

inline HttpServerConfigLoadResult load_server_config(const std::filesystem::path &config_path) {
    HttpServerConfigLoadResult result;
    std::filesystem::path path = config_path;
    if (path.empty()) {
        path = default_server_config_path();
    }

    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        const auto exe_path = server_config_detail::current_executable_directory();
        if (!exe_path.empty()) {
            const auto fallback = exe_path / "config.json";
            if (fallback != path) {
                input.open(fallback, std::ios::binary);
                path = fallback;
            }
        }
    }

    if (!input.is_open()) {
        return result;
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    const auto text = buffer.str();

    const auto server = server_config_detail::extract_json_object_member(text, "server");
    if (server.found && !server.valid) {
        result.error = "invalid config: server must be an object";
        return result;
    }

    const auto &server_scope = server.valid ? server.value : text;
    const auto gzip_enabled = server_config_detail::extract_json_bool_member(server_scope, "gzipEnabled");
    if (gzip_enabled.found && !gzip_enabled.valid) {
        result.error = "invalid config: server.gzipEnabled must be a boolean";
        return result;
    }
    if (gzip_enabled.valid) {
        result.config.gzip_enabled = gzip_enabled.value;
    }

    const auto top_level_debug_mode = server_config_detail::extract_top_level_json_bool_member(text, "debugMode");
    if (top_level_debug_mode.found && !top_level_debug_mode.valid) {
        result.error = "invalid config: debugMode must be a boolean";
        return result;
    }
    if (top_level_debug_mode.valid) {
        result.config.debug_mode = top_level_debug_mode.value;
    }

    const auto legacy_server_debug_mode = server.valid
        ? server_config_detail::extract_json_bool_member(server.value, "debugMode")
        : server_config_detail::JsonBoolResult{};
    if (legacy_server_debug_mode.found) {
        if (!legacy_server_debug_mode.valid) {
            result.error = "invalid config: server.debugMode must be a boolean";
        } else {
            result.error = "invalid config: debugMode must be declared at the top level, not under server";
        }
        return result;
    }

    const auto security = server_config_detail::extract_json_object_member(text, "security");
    if (security.found && !security.valid) {
        result.error = "invalid config: security must be an object";
        return result;
    }

    const auto &scope = security.valid ? security.value : text;
    const auto api_key = server_config_detail::extract_json_string_member(scope, "apiKey");
    if (api_key.found && !api_key.valid) {
        result.error = "invalid config: security.apiKey must be a string";
        return result;
    }
    if (api_key.valid) {
        result.config.security.api_key = server_config_detail::trim_copy(api_key.value);
    }

    const auto contour = server_config_detail::extract_json_object_member(text, "contour");
    if (contour.found && !contour.valid) {
        result.error = "invalid config: contour must be an object";
        return result;
    }

    const auto &contour_scope = contour.valid ? contour.value : text;
    const auto download_timeout = server_config_detail::extract_json_unsigned_member(contour_scope, "downloadTimeoutSeconds");
    if (download_timeout.found && !download_timeout.valid) {
        result.error = "invalid config: contour.downloadTimeoutSeconds must be a positive integer";
        return result;
    }
    if (download_timeout.valid) {
        if (download_timeout.value == 0) {
            result.error = "invalid config: contour.downloadTimeoutSeconds must be a positive integer";
            return result;
        }
        result.config.contour.download_timeout_seconds = download_timeout.value;
    }

    const auto https_download_enabled = server_config_detail::extract_json_bool_member(contour_scope, "downloadHttpsEnabled");
    if (https_download_enabled.found && !https_download_enabled.valid) {
        result.error = "invalid config: contour.downloadHttpsEnabled must be a boolean";
        return result;
    }
    if (https_download_enabled.valid) {
        result.config.contour.https_download_enabled = https_download_enabled.value;
    }

    const auto legacy_contour_debug_mode = contour.valid
        ? server_config_detail::extract_json_bool_member(contour.value, "debugMode")
        : server_config_detail::JsonBoolResult{};
    if (legacy_contour_debug_mode.found) {
        if (!legacy_contour_debug_mode.valid) {
            result.error = "invalid config: contour.debugMode must be a boolean";
        } else {
            result.error = "invalid config: debugMode must be declared at the top level, not under contour";
        }
        return result;
    }

    const auto https_ca_cert_path = server_config_detail::extract_json_string_member(contour_scope, "downloadCaCertPath");
    if (https_ca_cert_path.found && !https_ca_cert_path.valid) {
        result.error = "invalid config: contour.downloadCaCertPath must be a string";
        return result;
    }
    if (https_ca_cert_path.valid) {
        const auto trimmed = server_config_detail::trim_copy(https_ca_cert_path.value);
        if (!trimmed.empty()) {
            const auto resolved = server_config_detail::resolve_config_relative_path(path, trimmed);
            result.config.contour.https_ca_cert_path = resolved.lexically_normal().string();
        } else {
            result.config.contour.https_ca_cert_path.clear();
        }
    }

    const auto allowed_dxf_domains = server_config_detail::extract_json_string_array_member(contour_scope, "allowedDxfDomains");
    if (allowed_dxf_domains.found && !allowed_dxf_domains.valid) {
        result.error = "invalid config: contour.allowedDxfDomains must be an array of strings";
        return result;
    }
    if (allowed_dxf_domains.valid) {
        result.config.contour.allowed_dxf_domains.clear();
        result.config.contour.allowed_dxf_domains.reserve(allowed_dxf_domains.value.size());
        for (const auto &domain : allowed_dxf_domains.value) {
            const auto trimmed = server_config_detail::trim_copy(domain);
            if (trimmed.empty()) {
                result.error = "invalid config: contour.allowedDxfDomains must not contain empty strings";
                return result;
            }
            std::string normalized;
            normalized.reserve(trimmed.size());
            for (const auto ch : trimmed) {
                normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            }
            result.config.contour.allowed_dxf_domains.push_back(std::move(normalized));
        }
    }

    if (result.config.contour.https_download_enabled && result.config.contour.https_ca_cert_path.empty()) {
        result.error = "invalid config: contour.downloadCaCertPath is required when contour.downloadHttpsEnabled is true";
        return result;
    }

    const auto aps_file_preview_url = server_config_detail::extract_json_string_member(contour_scope, "apsFilePreviewUrl");
    if (aps_file_preview_url.found && !aps_file_preview_url.valid) {
        result.error = "invalid config: contour.apsFilePreviewUrl must be a string";
        return result;
    }
    if (aps_file_preview_url.valid) {
        result.config.contour.aps_file_preview_url = server_config_detail::trim_copy(aps_file_preview_url.value);
    }

    const auto aps_file_preview_timeout = server_config_detail::extract_json_unsigned_member(contour_scope, "apsFilePreviewTimeoutSeconds");
    if (aps_file_preview_timeout.found && !aps_file_preview_timeout.valid) {
        result.error = "invalid config: contour.apsFilePreviewTimeoutSeconds must be a positive integer";
        return result;
    }
    if (aps_file_preview_timeout.valid) {
        result.config.contour.aps_file_preview_timeout_seconds = aps_file_preview_timeout.value;
    }

    const auto aps_file_preview_api_key = server_config_detail::extract_json_string_member(contour_scope, "apsFilePreviewApiKey");
    if (aps_file_preview_api_key.found && !aps_file_preview_api_key.valid) {
        result.error = "invalid config: contour.apsFilePreviewApiKey must be a string";
        return result;
    }
    if (aps_file_preview_api_key.valid) {
        result.config.contour.aps_file_preview_api_key = server_config_detail::trim_copy(aps_file_preview_api_key.value);
    }

    const auto cache_dir = server_config_detail::extract_json_string_member(contour_scope, "cacheDir");
    if (cache_dir.found && !cache_dir.valid) {
        result.error = "invalid config: contour.cacheDir must be a string";
        return result;
    }
    if (cache_dir.valid) {
        const auto trimmed = server_config_detail::trim_copy(cache_dir.value);
        if (!trimmed.empty()) {
            const auto resolved = server_config_detail::resolve_config_relative_path(path, trimmed);
            result.config.contour.cache_dir = resolved.lexically_normal().string();
        } else {
            result.config.contour.cache_dir.clear();
        }
    }

    const auto dxf_cache_dir = server_config_detail::extract_json_string_member(contour_scope, "dxfCacheDir");
    if (dxf_cache_dir.found && !dxf_cache_dir.valid) {
        result.error = "invalid config: contour.dxfCacheDir must be a string";
        return result;
    }
    if (dxf_cache_dir.valid) {
        const auto trimmed = server_config_detail::trim_copy(dxf_cache_dir.value);
        if (!trimmed.empty()) {
            const auto resolved = server_config_detail::resolve_config_relative_path(path, trimmed);
            result.config.contour.dxf_cache_dir = resolved.lexically_normal().string();
        } else {
            result.config.contour.dxf_cache_dir.clear();
        }
    }

    const auto cache_expire_hours = server_config_detail::extract_json_double_member(contour_scope, "cacheExpireHours");
    if (cache_expire_hours.found && (!cache_expire_hours.valid || cache_expire_hours.value <= 0)) {
        result.error = "invalid config: contour.cacheExpireHours must be a positive number";
        return result;
    }
    if (cache_expire_hours.valid) {
        result.config.contour.cache_expire_hours = cache_expire_hours.value;
    }

    const auto cleanup_interval_hours = server_config_detail::extract_json_double_member(contour_scope, "cleanupIntervalHours");
    if (cleanup_interval_hours.found && (!cleanup_interval_hours.valid || cleanup_interval_hours.value <= 0)) {
        result.error = "invalid config: contour.cleanupIntervalHours must be a positive number";
        return result;
    }
    if (cleanup_interval_hours.valid) {
        result.config.contour.cleanup_interval_hours = cleanup_interval_hours.value;
    }

    const auto max_dxf_file_size_mb = server_config_detail::extract_json_unsigned_member(contour_scope, "maxDxfFileSizeMB");
    if (max_dxf_file_size_mb.found && !max_dxf_file_size_mb.valid) {
        result.error = "invalid config: contour.maxDxfFileSizeMB must be a positive integer";
        return result;
    }
    if (max_dxf_file_size_mb.valid) {
        result.config.contour.max_dxf_file_size_mb = max_dxf_file_size_mb.value;
    }

    const auto workers = server_config_detail::extract_json_object_member(text, "workers");
    if (workers.found && !workers.valid) {
        result.error = "invalid config: workers must be an object";
        return result;
    }

    const auto &workers_scope = workers.valid ? workers.value : text;
    const auto contour_worker_count = server_config_detail::extract_json_unsigned_member(workers_scope, "contourWorkerCount");
    if (contour_worker_count.found && !contour_worker_count.valid) {
        result.error = "invalid config: workers.contourWorkerCount must be a positive integer";
        return result;
    }
    if (contour_worker_count.valid) {
        if (contour_worker_count.value == 0) {
            result.error = "invalid config: workers.contourWorkerCount must be a positive integer";
            return result;
        }
        result.config.workers.contour_worker_count = contour_worker_count.value;
    }

    const auto nesting_worker_count = server_config_detail::extract_json_unsigned_member(workers_scope, "nestingWorkerCount");
    if (nesting_worker_count.found && !nesting_worker_count.valid) {
        result.error = "invalid config: workers.nestingWorkerCount must be a positive integer";
        return result;
    }
    if (nesting_worker_count.valid) {
        if (nesting_worker_count.value == 0) {
            result.error = "invalid config: workers.nestingWorkerCount must be a positive integer";
            return result;
        }
        result.config.workers.nesting_worker_count = nesting_worker_count.value;
    }

    const auto projection_worker_count = server_config_detail::extract_json_unsigned_member(workers_scope, "projectionWorkerCount");
    if (projection_worker_count.found && !projection_worker_count.valid) {
        result.error = "invalid config: workers.projectionWorkerCount must be a positive integer";
        return result;
    }
    if (projection_worker_count.valid) {
        if (projection_worker_count.value == 0) {
            result.error = "invalid config: workers.projectionWorkerCount must be a positive integer";
            return result;
        }
        result.config.workers.projection_worker_count = projection_worker_count.value;
    }

    const auto file_upload = server_config_detail::extract_json_object_member(text, "fileUpload");
    if (file_upload.found && !file_upload.valid) {
        result.error = "invalid config: fileUpload must be an object";
        return result;
    }

    const auto &file_upload_scope = file_upload.valid ? file_upload.value : text;
    const auto upload_url = server_config_detail::extract_json_string_member(file_upload_scope, "url");
    if (upload_url.found && !upload_url.valid) {
        result.error = "invalid config: fileUpload.url must be a string";
        return result;
    }
    if (upload_url.valid) {
        result.config.file_upload.url = server_config_detail::trim_copy(upload_url.value);
    }

    const auto file_commit_host = server_config_detail::extract_json_string_member(file_upload_scope, "fileCommitHost");
    if (file_commit_host.found && !file_commit_host.valid) {
        result.error = "invalid config: fileUpload.fileCommitHost must be a string";
        return result;
    }
    if (file_commit_host.valid) {
        result.config.file_upload.file_commit_host = server_config_detail::trim_copy(file_commit_host.value);
    }

    const auto field_name = server_config_detail::extract_json_string_member(file_upload_scope, "fieldName");
    if (field_name.found && !field_name.valid) {
        result.error = "invalid config: fileUpload.fieldName must be a string";
        return result;
    }
    if (field_name.valid) {
        const auto trimmed = server_config_detail::trim_copy(field_name.value);
        if (!trimmed.empty()) {
            result.config.file_upload.field_name = trimmed;
        }
    }

    const auto response_field = server_config_detail::extract_json_string_member(file_upload_scope, "responseFileKeyField");
    if (response_field.found && !response_field.valid) {
        result.error = "invalid config: fileUpload.responseFileKeyField must be a string";
        return result;
    }
    if (response_field.valid) {
        const auto trimmed = server_config_detail::trim_copy(response_field.value);
        if (!trimmed.empty()) {
            result.config.file_upload.response_file_key_field = trimmed;
        }
    }

    const auto upload_api_key_header = server_config_detail::extract_json_string_member(file_upload_scope, "apiKeyHeader");
    if (upload_api_key_header.found && !upload_api_key_header.valid) {
        result.error = "invalid config: fileUpload.apiKeyHeader must be a string";
        return result;
    }
    if (upload_api_key_header.valid) {
        result.config.file_upload.api_key_header = server_config_detail::trim_copy(upload_api_key_header.value);
    }

    const auto upload_api_key = server_config_detail::extract_json_string_member(file_upload_scope, "apiKey");
    if (upload_api_key.found && !upload_api_key.valid) {
        result.error = "invalid config: fileUpload.apiKey must be a string";
        return result;
    }
    if (upload_api_key.valid) {
        result.config.file_upload.api_key = server_config_detail::trim_copy(upload_api_key.value);
    }

    const auto error_descriptions = server_config_detail::extract_json_object_member(text, "errorDescriptions");
    if (error_descriptions.found && !error_descriptions.valid) {
        result.error = "invalid config: errorDescriptions must be an object";
        return result;
    }
    if (error_descriptions.valid) {
        result.config.error_descriptions.clear();
        for (auto &entry : server_config_detail::extract_json_string_object_entries(error_descriptions.value)) {
            const auto key = server_config_detail::trim_copy(entry.first);
            if (key.empty()) {
                continue;
            }
            result.config.error_descriptions[key] = std::move(entry.second);
        }
    }

    return result;
}

inline bool server_api_key_auth_enabled(const HttpServerConfig &config) {
    return !server_config_detail::is_wildcard_bypass(config.security.api_key);
}

inline bool server_api_key_matches(const HttpServerConfig &config, const std::string &provided_key) {
    if (!server_api_key_auth_enabled(config)) {
        return true;
    }
    return server_config_detail::trim_copy(provided_key) == server_config_detail::trim_copy(config.security.api_key);
}

}  // namespace common