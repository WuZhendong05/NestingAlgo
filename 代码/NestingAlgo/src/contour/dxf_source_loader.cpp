#include "dxf_source_loader.h"

#include "../3rd/httplib.h"
#include "../common/logging.h"

#include <cstdlib>
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

namespace contour {

namespace {

struct ParsedUrl {
    std::string scheme;
    std::string host;
    int port = 0;
    std::string path;
};

struct AllowedHostRule {
    std::string host;
    std::optional<int> port;
    bool allow_subdomains = false;
};

std::optional<std::string> read_text_file(const std::filesystem::path &path, std::size_t max_bytes, std::string *error);

bool is_forbidden_path(const std::string &path) {
    return path.rfind("\\\\", 0) == 0 || path.find("..") != std::string::npos;
}

bool is_hex_digit(const char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f');
}

int hex_digit_value(const char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return 10 + (ch - 'a');
}

std::optional<std::string> percent_decode_utf8(std::string_view text) {
    std::string decoded;
    decoded.reserve(text.size());
    for (std::size_t index = 0; index < text.size(); ++index) {
        const char ch = text[index];
        if (ch != '%') {
            decoded.push_back(ch);
            continue;
        }
        if (index + 2 >= text.size() || !is_hex_digit(text[index + 1]) || !is_hex_digit(text[index + 2])) {
            return std::nullopt;
        }
        const auto value = static_cast<char>((hex_digit_value(text[index + 1]) << 4) | hex_digit_value(text[index + 2]));
        decoded.push_back(value);
        index += 2;
    }
    return decoded;
}

bool is_url_path_byte_safe(const unsigned char ch) {
    if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
        return true;
    }
    switch (ch) {
        case '-':
        case '.':
        case '_':
        case '~':
        case '/':
        case ':':
        case '?':
        case '#':
        case '[':
        case ']':
        case '@':
        case '!':
        case '$':
        case '&':
        case '\'':
        case '(':
        case ')':
        case '*':
        case '+':
        case ',':
        case ';':
        case '=':
        case '%':
            return true;
        default:
            return false;
    }
}

std::string normalize_url_path(std::string_view raw_path) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string normalized;
    normalized.reserve(raw_path.size() + 16);
    for (const unsigned char ch : raw_path) {
        if (is_url_path_byte_safe(ch)) {
            normalized.push_back(static_cast<char>(ch));
            continue;
        }
        normalized.push_back('%');
        normalized.push_back(kHex[(ch >> 4) & 0x0F]);
        normalized.push_back(kHex[ch & 0x0F]);
    }
    return normalized;
}

std::optional<std::string> parse_file_url_to_utf8_path(const std::string &source, std::string *error) {
    constexpr std::string_view kFileScheme = "file://";
    if (source.rfind(kFileScheme.data(), 0) != 0) {
        return source;
    }

    const auto remainder = source.substr(kFileScheme.size());
    const auto authority_end = remainder.find('/');
    const auto authority = authority_end == std::string::npos ? remainder : remainder.substr(0, authority_end);
    const auto raw_path = authority_end == std::string::npos ? std::string{} : remainder.substr(authority_end);
    std::string normalized_authority = authority;
    for (auto &ch : normalized_authority) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    if (!authority.empty() && normalized_authority != "localhost") {
        if (error != nullptr) {
            *error = "unsupported file url host";
        }
        return std::nullopt;
    }
    if (raw_path.empty()) {
        if (error != nullptr) {
            *error = "invalid file url";
        }
        return std::nullopt;
    }

    auto decoded = percent_decode_utf8(raw_path);
    if (!decoded.has_value()) {
        if (error != nullptr) {
            *error = "invalid file url";
        }
        return std::nullopt;
    }

#ifdef _WIN32
    if (decoded->size() >= 3 && (*decoded)[0] == '/' && std::isalpha(static_cast<unsigned char>((*decoded)[1])) && (*decoded)[2] == ':') {
        decoded->erase(decoded->begin());
    }
#endif
    return decoded;
}

std::string to_lower_copy(std::string text) {
    for (auto &ch : text) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return text;
}

std::string normalize_host_for_match(std::string host) {
    host = to_lower_copy(std::move(host));
    while (!host.empty() && host.back() == '.') {
        host.pop_back();
    }
    return host;
}

bool is_ip_like_host(const std::string &host) {
    if (host.find(':') != std::string::npos) {
        return true;
    }
    if (host.empty()) {
        return false;
    }
    for (const auto ch : host) {
        if (!(std::isdigit(static_cast<unsigned char>(ch)) || ch == '.')) {
            return false;
        }
    }
    return true;
}

std::optional<AllowedHostRule> parse_allowed_host_rule(const std::string &entry) {
    if (entry.empty()) {
        return std::nullopt;
    }

    AllowedHostRule rule;
    std::string host = entry;
    std::string port_text;
    if (host.front() == '[') {
        const auto closing = host.find(']');
        if (closing == std::string::npos) {
            return std::nullopt;
        }
        rule.host = host.substr(1, closing - 1);
        if (closing + 1 < host.size()) {
            if (host[closing + 1] != ':') {
                return std::nullopt;
            }
            port_text = host.substr(closing + 2);
            if (port_text.empty()) {
                return std::nullopt;
            }
        }
    } else {
        const auto last_colon = host.rfind(':');
        if (last_colon != std::string::npos && host.find(':') == last_colon) {
            port_text = host.substr(last_colon + 1);
            if (port_text.empty()) {
                return std::nullopt;
            }
            host = host.substr(0, last_colon);
        }
        rule.host = host;
    }

    rule.host = normalize_host_for_match(rule.host);
    if (rule.host.empty()) {
        return std::nullopt;
    }

    if (!port_text.empty()) {
        try {
            rule.port = std::stoi(port_text);
        } catch (...) {
            return std::nullopt;
        }
        if (*rule.port <= 0 || *rule.port > 65535) {
            return std::nullopt;
        }
    }

    rule.allow_subdomains = !is_ip_like_host(rule.host);
    return rule;
}

bool host_matches_rule(const std::string &host, const AllowedHostRule &rule) {
    if (host == rule.host) {
        return true;
    }
    if (!rule.allow_subdomains || host.size() <= rule.host.size()) {
        return false;
    }
    const auto suffix_pos = host.size() - rule.host.size();
    return host.compare(suffix_pos, rule.host.size(), rule.host) == 0 && host[suffix_pos - 1] == '.';
}

bool is_allowed_network_host(const DxfAccessDescriptor &descriptor, const std::string &host, int port) {
    if (descriptor.allowed_dxf_domains.empty()) {
        return false;
    }

    const auto normalized_host = normalize_host_for_match(host);
    for (const auto &domain : descriptor.allowed_dxf_domains) {
        const auto rule = parse_allowed_host_rule(domain);
        if (!rule.has_value()) {
            continue;
        }
        if (!host_matches_rule(normalized_host, *rule)) {
            continue;
        }
        if (rule->port.has_value() && *rule->port != port) {
            continue;
        }
            return true;
    }
    return false;
}

std::string effective_source(const DxfAccessDescriptor &descriptor) {
    if (descriptor.kind == SourceKind::Url) {
        if (!descriptor.authorized_url.empty()) {
            return descriptor.authorized_url;
        }
        return descriptor.location;
    }

    if (!descriptor.canonical_path.empty()) {
        return descriptor.canonical_path;
    }
    return descriptor.location;
}

bool is_network_url(const std::string &source) {
    return source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0;
}

std::string format_url(const ParsedUrl &parsed) {
    const auto host = parsed.host.find(':') != std::string::npos ? "[" + parsed.host + "]" : parsed.host;
    return parsed.scheme + "://" + host + ":" + std::to_string(parsed.port) + parsed.path;
}

#if defined(_WIN32)
std::wstring utf8_to_wide(const std::string &text) {
    if (text.empty()) {
        return {};
    }

    const auto required = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (required <= 0) {
        return {};
    }

    std::wstring wide(static_cast<std::size_t>(required), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), required);
    return wide;
}

std::wstring quote_command_argument(const std::wstring &value) {
    std::wstring quoted;
    quoted.reserve(value.size() + 2);
    quoted.push_back(L'"');
    for (const auto ch : value) {
        if (ch == L'"') {
            quoted.push_back(L'\\');
        }
        quoted.push_back(ch);
    }
    quoted.push_back(L'"');
    return quoted;
}

std::wstring get_curl_command_name() {
    return L"curl.exe";
}

std::optional<std::string> download_with_curl(
    const ParsedUrl &parsed,
    const DxfAccessDescriptor &descriptor,
    std::string *error) {
    const auto is_https = (parsed.scheme == "https");
    if (is_https && descriptor.https_ca_cert_path.empty()) {
        if (error != nullptr) {
            *error = "missing ca cert path";
        }
        return std::nullopt;
    }

    const auto timeout_seconds = std::max<std::size_t>(1, descriptor.download_timeout_seconds);
    const auto timeout_ms = static_cast<long long>(timeout_seconds) * 1000LL;
    const auto start = std::chrono::steady_clock::now();
    const auto temp_output = std::filesystem::temp_directory_path() /
        ("contour_curl_" + std::to_string(static_cast<long long>(start.time_since_epoch().count())) + ".dxf");

    std::wstring command = get_curl_command_name();
    command += L" --silent --show-error --fail --location --max-time ";
    command += std::to_wstring(timeout_seconds);
    if (is_https) {
        command += L" --cacert ";
        command += quote_command_argument(utf8_to_wide(descriptor.https_ca_cert_path));
    }
    command += L" --output ";
    command += quote_command_argument(temp_output.wstring());
    command += L" ";
    command += quote_command_argument(utf8_to_wide(format_url(parsed)));

    const auto exit_code = _wsystem(command.c_str());
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();

    if (exit_code != 0) {
        if (exit_code == 28 || elapsed_ms >= timeout_ms) {
            if (error != nullptr) {
                *error = "url download timed out";
            }
            common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
                {"msg", common::json_string("dxf_download_timeout")},
                {"morder_no", common::json_string(descriptor.morder_no)},
                {"url", common::json_string(format_url(parsed))},
                {"elapsed_ms", common::json_value(elapsed_ms)});
        } else {
            if (error != nullptr) {
                *error = "url download failed, curl exit code: " + std::to_string(exit_code);
            }
            common::log_json(common::logger_or_default("contour"), spdlog::level::err,
                {"msg", common::json_string("dxf_download_failed")},
                {"morder_no", common::json_string(descriptor.morder_no)},
                {"url", common::json_string(format_url(parsed))},
                {"curl_exit_code", common::json_value(exit_code)},
                {"elapsed_ms", common::json_value(elapsed_ms)});
        }

        std::error_code ec;
        std::filesystem::remove(temp_output, ec);
        return std::nullopt;
    }

    const auto text = read_text_file(temp_output, descriptor.max_bytes, error);
    std::error_code ec;
    std::filesystem::remove(temp_output, ec);
    return text;
}
#else
int normalize_system_exit_code(int status) {
    if (status < 0) {
        return status;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return status;
}

std::string quote_command_argument(const std::string &value) {
    std::string quoted;
    quoted.reserve(value.size() + 2);
    quoted.push_back('\'');
    for (const auto ch : value) {
        if (ch == '\'') {
            quoted += "'\\''";
            continue;
        }
        quoted.push_back(ch);
    }
    quoted.push_back('\'');
    return quoted;
}

std::string get_curl_command_name() {
    return "curl";
}

std::optional<std::string> download_with_curl(
    const ParsedUrl &parsed,
    const DxfAccessDescriptor &descriptor,
    std::string *error) {
    const auto is_https = (parsed.scheme == "https");
    if (is_https && descriptor.https_ca_cert_path.empty()) {
        if (error != nullptr) {
            *error = "missing ca cert path";
        }
        return std::nullopt;
    }

    const auto timeout_seconds = std::max<std::size_t>(1, descriptor.download_timeout_seconds);
    const auto timeout_ms = static_cast<long long>(timeout_seconds) * 1000LL;
    const auto start = std::chrono::steady_clock::now();
    const auto temp_output = std::filesystem::temp_directory_path() /
        ("contour_curl_" + std::to_string(static_cast<long long>(start.time_since_epoch().count())) + ".dxf");

    std::string command = get_curl_command_name();
    command += " --silent --show-error --fail --location --max-time ";
    command += std::to_string(timeout_seconds);
    if (is_https) {
        command += " --cacert ";
        command += quote_command_argument(descriptor.https_ca_cert_path);
    }
    command += " --output ";
    command += quote_command_argument(temp_output.string());
    command += " ";
    command += quote_command_argument(format_url(parsed));

    const auto exit_code = normalize_system_exit_code(std::system(command.c_str()));
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();

    if (exit_code != 0) {
        if (exit_code == 28 || elapsed_ms >= timeout_ms) {
            if (error != nullptr) {
                *error = "url download timed out";
            }
            common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
                {"msg", common::json_string("dxf_download_timeout")},
                {"morder_no", common::json_string(descriptor.morder_no)},
                {"url", common::json_string(format_url(parsed))},
                {"elapsed_ms", common::json_value(elapsed_ms)});
        } else {
            if (error != nullptr) {
                *error = "url download failed, curl exit code: " + std::to_string(exit_code);
            }
            common::log_json(common::logger_or_default("contour"), spdlog::level::err,
                {"msg", common::json_string("dxf_download_failed")},
                {"morder_no", common::json_string(descriptor.morder_no)},
                {"url", common::json_string(format_url(parsed))},
                {"curl_exit_code", common::json_value(exit_code)},
                {"elapsed_ms", common::json_value(elapsed_ms)});
        }

        std::error_code ec;
        std::filesystem::remove(temp_output, ec);
        return std::nullopt;
    }

    const auto text = read_text_file(temp_output, descriptor.max_bytes, error);
    std::error_code ec;
    std::filesystem::remove(temp_output, ec);
    return text;
}
#endif

std::optional<ParsedUrl> parse_network_url(const std::string &source, std::string *error) {
    const auto scheme_pos = source.find("://");
    if (scheme_pos == std::string::npos) {
        if (error != nullptr) {
            *error = "invalid url";
        }
        return std::nullopt;
    }

    ParsedUrl parsed;
    parsed.scheme = source.substr(0, scheme_pos);
    if (parsed.scheme != "http" && parsed.scheme != "https") {
        if (error != nullptr) {
            *error = "unsupported url scheme";
        }
        return std::nullopt;
    }

    const auto authority_begin = scheme_pos + 3;
    const auto path_begin = source.find_first_of("/?#", authority_begin);
    const auto authority = source.substr(
        authority_begin,
        path_begin == std::string::npos ? std::string::npos : path_begin - authority_begin);
    parsed.path = path_begin == std::string::npos ? "/" : source.substr(path_begin);
    if (parsed.path.empty() || parsed.path.front() != '/') {
        parsed.path.insert(parsed.path.begin(), '/');
    }
    parsed.path = normalize_url_path(parsed.path);

    if (authority.empty()) {
        if (error != nullptr) {
            *error = "invalid url";
        }
        return std::nullopt;
    }

    std::string host = authority;
    std::string port_text;
    if (host.front() == '[') {
        const auto closing = host.find(']');
        if (closing == std::string::npos) {
            if (error != nullptr) {
                *error = "invalid url";
            }
            return std::nullopt;
        }
        parsed.host = host.substr(1, closing - 1);
        if (closing + 1 < host.size()) {
            if (host[closing + 1] != ':') {
                if (error != nullptr) {
                    *error = "invalid url";
                }
                return std::nullopt;
            }
            port_text = host.substr(closing + 2);
            if (port_text.empty()) {
                if (error != nullptr) {
                    *error = "invalid url";
                }
                return std::nullopt;
            }
        }
    } else {
        const auto last_colon = host.rfind(':');
        if (last_colon != std::string::npos && host.find(':') == last_colon) {
            port_text = host.substr(last_colon + 1);
            if (port_text.empty()) {
                if (error != nullptr) {
                    *error = "invalid url";
                }
                return std::nullopt;
            }
            host = host.substr(0, last_colon);
        }
        parsed.host = host;
    }

    if (parsed.host.empty()) {
        if (error != nullptr) {
            *error = "invalid url";
        }
        return std::nullopt;
    }

    const int default_port = parsed.scheme == "https" ? 443 : 80;
    if (port_text.empty()) {
        parsed.port = default_port;
    } else {
        try {
            parsed.port = std::stoi(port_text);
        } catch (...) {
            if (error != nullptr) {
                *error = "invalid url";
            }
            return std::nullopt;
        }
        if (parsed.port <= 0 || parsed.port > 65535) {
            if (error != nullptr) {
                *error = "invalid url";
            }
            return std::nullopt;
        }
    }

    return parsed;
}

template <typename TClient>
std::optional<std::string> download_with_client(
    TClient &client,
    const ParsedUrl &parsed,
    const DxfAccessDescriptor &descriptor,
    std::string *error) {
    const auto timeout_seconds = std::max<std::size_t>(1, descriptor.download_timeout_seconds);
    const auto start = std::chrono::steady_clock::now();
    std::string body;
    body.reserve(std::min<std::size_t>(descriptor.max_bytes, 64U * 1024U));
    bool exceeded = false;

    client.set_connection_timeout(timeout_seconds, 0);
    client.set_read_timeout(timeout_seconds, 0);
    client.set_write_timeout(timeout_seconds, 0);
    client.set_follow_location(true);

    const auto result = client.Get(parsed.path.c_str(), [&](const char *data, std::size_t data_length) {
        if (body.size() > descriptor.max_bytes || data_length > descriptor.max_bytes - body.size()) {
            exceeded = true;
            return false;
        }
        body.append(data, data_length);
        return true;
    });

    if (exceeded) {
        if (error != nullptr) {
            *error = "file too large";
        }
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("dxf_size_exceeded")},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"url", common::json_string(format_url(parsed))},
            {"elapsed_ms", common::json_value(elapsed_ms)},
            {"limit_bytes", common::json_value(descriptor.max_bytes)});
        return std::nullopt;
    }

    if (!result) {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        const auto net_error = result.error();
        const auto timeout_ms = static_cast<long long>(timeout_seconds) * 1000LL;
        const bool timed_out =
            net_error == httplib::Error::ConnectionTimeout ||
            net_error == httplib::Error::Timeout ||
            elapsed_ms >= timeout_ms;
        if (timed_out) {
            if (error != nullptr) {
                *error = "url download timed out";
            }
            common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
                {"msg", common::json_string("dxf_download_timeout")},
                {"morder_no", common::json_string(descriptor.morder_no)},
                {"url", common::json_string(format_url(parsed))},
                {"elapsed_ms", common::json_value(elapsed_ms)});
        } else {
            const auto error_str = httplib::to_string(net_error);
            if (error != nullptr) {
                *error = "url download failed: " + error_str;
            }
            common::log_json(common::logger_or_default("contour"), spdlog::level::err,
                {"msg", common::json_string("dxf_download_failed")},
                {"morder_no", common::json_string(descriptor.morder_no)},
                {"url", common::json_string(format_url(parsed))},
                {"error", common::json_string(error_str)},
                {"elapsed_ms", common::json_value(elapsed_ms)});
        }
        return std::nullopt;
    }

    if (result->status < 200 || result->status >= 300) {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        const auto status_code = result->status;
        const auto body_preview = body.size() <= 1024 ? body : body.substr(0, 1024) + "... [truncated]";
        if (error != nullptr) {
            *error = "unexpected http status: " + std::to_string(status_code);
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::err,
            {"msg", common::json_string("dxf_unexpected_http_status")},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"url", common::json_string(format_url(parsed))},
            {"status", common::json_value(status_code)},
            {"elapsed_ms", common::json_value(elapsed_ms)},
            {"response_body", common::json_string(body_preview)});
        return std::nullopt;
    }

    return body;
}

std::optional<std::string> load_network_source(
    const DxfAccessDescriptor &descriptor,
    const std::string &source,
    std::string *error) {
    const auto parsed = parse_network_url(source, error);
    if (!parsed.has_value()) {
        return std::nullopt;
    }

    if (!is_allowed_network_host(descriptor, parsed->host, parsed->port)) {
        const auto reason = descriptor.allowed_dxf_domains.empty() ? "url downloads disabled by empty whitelist" : "url host not allowed";
        if (error != nullptr) {
            *error = reason;
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("dxf_access_denied")},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"reason", common::json_string(reason)},
            {"url", common::json_string(format_url(*parsed))});
        return std::nullopt;
    }

    if (parsed->scheme == "https") {
        if (!descriptor.https_download_enabled) {
            if (error != nullptr) {
                *error = "https download disabled";
            }
            return std::nullopt;
        }
    }

    // Use curl for all network downloads (both HTTP and HTTPS) because
    // httplib normalizes query strings by decoding and re-encoding
    // percent-encoded characters, which breaks S3 presigned URL signatures.
    // Curl preserves the URL exactly as-is.
    return download_with_curl(*parsed, descriptor, error);
}

std::optional<std::filesystem::path> resolve_local_path(const DxfAccessDescriptor &descriptor, const std::string &source, std::string *error) {
    const auto local_source = parse_file_url_to_utf8_path(source, error);
    if (!local_source.has_value()) {
        return std::nullopt;
    }

    if (is_forbidden_path(*local_source)) {
        if (error != nullptr) {
            *error = "forbidden path";
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("dxf_access_denied")},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"reason", common::json_string("forbidden path")});
        return std::nullopt;
    }

#if defined(_WIN32)
#if defined(__cpp_lib_char8_t)
    std::filesystem::path path(reinterpret_cast<const char8_t*>(local_source->c_str()));
#else
    std::filesystem::path path = std::filesystem::u8path(*local_source);
#endif
#else
    std::filesystem::path path(*local_source);
#endif
    if (!path.is_absolute()) {
        if (error != nullptr) {
            *error = "path must be absolute";
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("dxf_access_denied")},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"reason", common::json_string("path must be absolute")});
        return std::nullopt;
    }
    return path;
}

std::optional<std::string> read_text_file(const std::filesystem::path &path, std::size_t max_bytes, std::string *error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        int err = errno;
        unsigned long last_err = 0;
#ifdef _WIN32
        last_err = ::GetLastError();
#endif
        std::string err_msg = "unable to open file (path: " + path.string() + ", errno: " + std::to_string(err) + ", strerror: " + std::strerror(err) + ", GetLastError: " + std::to_string(last_err) + ")";
        if (error != nullptr) {
            *error = "unable to open file";
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("dxf_read_failed")},
            {"reason", common::json_string(err_msg)});
        return std::nullopt;
    }

    std::string text;
    text.reserve(std::min<std::size_t>(max_bytes, 64U * 1024U));
    std::array<char, 8192> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = static_cast<std::size_t>(input.gcount());
        if (count == 0) {
            break;
        }
        if (text.size() > max_bytes || count > max_bytes - text.size()) {
            if (error != nullptr) {
                *error = "file too large";
            }
            common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
                {"msg", common::json_string("dxf_size_exceeded")},
                {"byteSize", common::json_value(text.size())},
                {"limit_bytes", common::json_value(max_bytes)});
            return std::nullopt;
        }
        text.append(buffer.data(), count);
    }
    return text;
}

}  // namespace

std::optional<std::string> load_dxf_source(
    const DxfAccessDescriptor &descriptor,
    std::string *error) {
    const auto source = effective_source(descriptor);
    if (source.empty()) {
        if (error != nullptr) {
            *error = "missing dxf source";
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("dxf_access_denied")},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"reason", common::json_string("missing source")});
        return std::nullopt;
    }

    if (descriptor.kind == SourceKind::Url) {
        if (is_network_url(source)) {
            return load_network_source(descriptor, source, error);
        }
        if (error != nullptr) {
            *error = "invalid url";
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("dxf_access_denied")},
            {"morder_no", common::json_string(descriptor.morder_no)},
            {"reason", common::json_string("invalid url")});
        return std::nullopt;
    }

    const auto path = resolve_local_path(descriptor, source, error);
    if (!path.has_value()) {
        return std::nullopt;
    }

    const auto text = read_text_file(*path, descriptor.max_bytes, error);
    if (!text.has_value()) {
        return std::nullopt;
    }
    common::log_json(common::logger_or_default("contour"), spdlog::level::info,
        {"msg", common::json_string("dxf_source_loaded")},
        {"morder_no", common::json_string(descriptor.morder_no)},
        {"bytes", common::json_value(text->size())});
    return text;
}

}  // namespace contour
