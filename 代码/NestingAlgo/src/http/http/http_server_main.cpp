#include "http_server_adapter.h"
#include "../schedule/contour_cache_cleaner.h"
#include "../../common/core/server_config.hpp"
#include "../../common/logging.h"

#include <httplib.h>

#include <chrono>
#include <exception>
#include <filesystem>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <WinSock2.h>
#include <Windows.h>
#endif

namespace {

using Json = nlohmann::ordered_json;

std::mutex &console_log_mutex() {
    static std::mutex mutex;
    return mutex;
}

#if defined(_WIN32)
std::wstring utf8_to_wide(std::string_view text) {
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

void init_console_utf8() {
    static const bool initialized = []() {
        SetConsoleOutputCP(CP_UTF8);
        SetConsoleCP(CP_UTF8);
        _setmode(_fileno(stdout), _O_BINARY);
        _setmode(_fileno(stderr), _O_BINARY);
        return true;
    }();
    (void)initialized;
}

void write_stream_utf8(FILE *stream, HANDLE handle, std::string_view text) {
    init_console_utf8();
    DWORD console_mode = 0;
    if (handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &console_mode) != 0) {
        const auto wide = utf8_to_wide(text);
        if (!wide.empty()) {
            DWORD written = 0;
            WriteConsoleW(handle, wide.data(), static_cast<DWORD>(wide.size()), &written, nullptr);
            return;
        }
    }
    std::fwrite(text.data(), 1, text.size(), stream);
    std::fflush(stream);
}

void write_stdout_utf8(std::string_view text) {
    write_stream_utf8(stdout, GetStdHandle(STD_OUTPUT_HANDLE), text);
}

void write_stderr_utf8(std::string_view text) {
    write_stream_utf8(stderr, GetStdHandle(STD_ERROR_HANDLE), text);
}
#else
void write_stdout_utf8(std::string_view text) {
    std::cout << text;
    std::cout.flush();
}

void write_stderr_utf8(std::string_view text) {
    std::cerr << text;
    std::cerr.flush();
}
#endif

void add_cors_headers(httplib::Response &response) {
    response.set_header("Access-Control-Allow-Origin", "*");
    response.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    response.set_header("Access-Control-Allow-Headers", "Content-Type, X-Api-Key, Authorization, Accept, Origin, X-Requested-With");
    response.set_header("Access-Control-Max-Age", "86400");
}

std::string build_raw_request(const httplib::Request &request) {
    std::ostringstream raw;
    raw << request.method << ' ' << request.path << " HTTP/1.1\r\n";
    for (const auto &header : request.headers) {
        raw << header.first << ": " << header.second << "\r\n";
    }
    raw << "\r\n" << request.body;
    return raw.str();
}

void apply_adapter_response(const std::string &raw_response, httplib::Response &response) {
    const auto separator = raw_response.find('\n');
    const auto status_line = raw_response.substr(0, separator);
    std::istringstream status_stream(status_line);
    status_stream >> response.status;
    if (response.status <= 0) {
        response.status = 500;
    }

    const auto body = separator == std::string::npos ? std::string{} : raw_response.substr(separator + 1);
    const auto content_type = !body.empty() && (body.front() == '{' || body.front() == '[') ? "application/json" : "text/plain";
    response.set_content(body, content_type);
    add_cors_headers(response);
}

std::string to_lower_ascii(std::string text) {
    for (char &ch : text) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return text;
}

std::string serialize_headers_for_log(const httplib::Headers &headers) {
    Json json = Json::object();
    for (const auto &header : headers) {
        const auto key = to_lower_ascii(header.first);
        if (key == "authorization" || key == "x-api-key") {
            json[header.first] = "<redacted>";
            continue;
        }
        if (key == "content-type" || key == "content-length" || key == "origin" || key == "accept" ||
            key == "user-agent" || key == "host" || key == "x-requested-with") {
            json[header.first] = header.second;
        }
    }
    return json.dump();
}

std::string serialize_params_for_log(const httplib::Params &params) {
    Json json = Json::object();
    for (const auto &param : params) {
        if (json.contains(param.first)) {
            if (!json[param.first].is_array()) {
                Json values = Json::array();
                values.push_back(json[param.first]);
                json[param.first] = std::move(values);
            }
            json[param.first].push_back(param.second);
            continue;
        }
        json[param.first] = param.second;
    }
    return json.dump();
}

std::string serialize_path_params_for_log(const std::unordered_map<std::string, std::string> &path_params) {
    Json json = Json::object();
    for (const auto &param : path_params) {
        json[param.first] = param.second;
    }
    return json.dump();
}

std::string serialize_body_for_log(const std::string &body) {
    if (body.empty()) {
        return "null";
    }
    const auto parsed = Json::parse(body, nullptr, false);
    if (!parsed.is_discarded()) {
        return parsed.dump();
    }
    return Json(body).dump();
}

void write_console_log(std::initializer_list<std::pair<std::string, std::string>> fields) {
    std::lock_guard<std::mutex> lock(console_log_mutex());
    const auto message = std::string("---------------------------------\n") + common::json_object(fields) + "\n";
    write_stdout_utf8(message);
}

void install_http_console_log_mirror() {
    common::set_log_mirror("http", [](spdlog::level::level_enum, std::string_view payload) {
        std::lock_guard<std::mutex> lock(console_log_mutex());
        const auto message = std::string("---------------------------------\n") + std::string(payload) + "\n";
        write_stdout_utf8(message);
    });
}

std::string describe_startup_error(httplib::Error error, int port) {
    switch (error) {
    case httplib::Error::BindIPAddress:
    case httplib::Error::Listen:
        return "端口 " + std::to_string(port) + " 已被占用，启动失败";
    default:
        return "http_server 启动失败";
    }
}

std::string format_startup_error_reason(httplib::Error error, int port) {
    std::ostringstream reason;
    reason << describe_startup_error(error, port)
           << ", httplib_error=" << static_cast<int>(error)
           << "(" << httplib::to_string(error) << ")";
#if defined(_WIN32)
    reason << ", wsa_error=" << WSAGetLastError();
#endif
    return reason.str();
}

}  // namespace

int main(int argc, char **argv) {
    std::filesystem::path config_path;
    int port = 8080;
    try {
        write_stdout_utf8("");
        {
            const auto logPath = (common::server_config_detail::current_executable_directory() / ".." / "logs" / "http.log").lexically_normal().string();
            common::init_process_logger("http", logPath, spdlog::level::info, false, spdlog::level::info);
            const auto timingLogPath = (common::server_config_detail::current_executable_directory() / ".." / "logs" / "timing.log").lexically_normal().string();
            common::init_logger("timing", timingLogPath, spdlog::level::info, false, spdlog::level::info);
            common::logger_or_default("timing")->set_pattern("%Y-%m-%dT%H:%M:%S.%f%z | %v");
        }
        install_http_console_log_mirror();
        const auto program_path = argc > 0 ? std::filesystem::path(argv[0]) : std::filesystem::path{};
        config_path = common::resolve_server_config_path(program_path);
        const auto config_load = common::load_server_config(config_path);
        if (!config_load.error.empty()) {
            write_stderr_utf8("failed to load http config: " + config_load.error + "\n");
            common::log_json(common::logger_or_default("http"), spdlog::level::err,
                {"msg", common::json_string("http_config_load_failed")},
                {"path", common::json_string(config_path.string())},
                {"reason", common::json_string(config_load.error)});
            return 1;
        }

        http::HttpServerAdapter adapter(config_load.config);
        http::ContourCacheCleaner cache_cleaner(config_load.config.contour);
        adapter.set_cache_cleaner(&cache_cleaner);
        cache_cleaner.start();
        httplib::Server server;
        server.set_compress(config_load.config.gzip_enabled);
        server.set_socket_options([](socket_t sock) {
            httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 0);
    #ifdef SO_REUSEPORT
            httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEPORT, 0);
    #endif
    #if defined(_WIN32) && defined(SO_EXCLUSIVEADDRUSE)
            httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
    #endif
        });
        server.new_task_queue = [] {
            return new httplib::ThreadPool(8, 32);
        };
        httplib::Error startup_error = httplib::Error::Success;
        server.set_error_logger([&startup_error](const httplib::Error &error, const httplib::Request *) {
            startup_error = error;
        });
        server.set_logger([](const httplib::Request &request, const httplib::Response &response) {
            const auto body_size = request.body.size();
            constexpr std::size_t kLargeBodyWarningBytes = 10UL * 1024 * 1024;
            if (body_size > kLargeBodyWarningBytes) {
                common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                    {"msg", common::json_string("http_request_large_body")},
                    {"method", common::json_string(request.method)},
                    {"path", common::json_string(request.path)},
                    {"requestBodyBytes", common::json_value(body_size)},
                    {"maxAllowedBytes", common::json_value(kLargeBodyWarningBytes)});
            }
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string("http_request_completed")},
                {"method", common::json_string(request.method)},
                {"path", common::json_string(request.path)},
                {"pathParams", serialize_path_params_for_log(request.path_params)},
                {"queryParams", serialize_params_for_log(request.params)},
                {"requestHeaders", serialize_headers_for_log(request.headers)},
                {"requestBody", body_size <= 10240 ? serialize_body_for_log(request.body) : common::json_string("[truncated:>" + std::to_string(body_size) + " bytes]")},
                {"requestBodyBytes", common::json_value(body_size)},
                {"responseBodyBytes", common::json_value(response.body.size())},
                {"status", common::json_value(response.status)},
                {"remoteAddr", common::json_string(request.remote_addr)},
                {"userAgent", common::json_string(request.get_header_value("User-Agent"))});
        });

        thread_local std::chrono::steady_clock::time_point tls_request_started;

        const auto handle_request = [&](const httplib::Request &request, httplib::Response &response) {
            tls_request_started = std::chrono::steady_clock::now();
            const auto body_size = request.body.size();
            constexpr std::size_t kMaxRequestBodyBytes = 50UL * 1024 * 1024;
            if (body_size > kMaxRequestBodyBytes) {
                common::log_json(common::logger_or_default("http"), spdlog::level::err,
                    {"msg", common::json_string("http_request_body_too_large")},
                    {"method", common::json_string(request.method)},
                    {"path", common::json_string(request.path)},
                    {"requestBodyBytes", common::json_value(body_size)},
                    {"maxAllowedBytes", common::json_value(kMaxRequestBodyBytes)});
                response.status = 413;
                response.set_content("{\"error\":\"request body too large\"}", "application/json");
                add_cors_headers(response);
                return;
            }
            try {
                apply_adapter_response(adapter.handle_request(build_raw_request(request)), response);
                const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - tls_request_started).count();
                if (elapsed_ms > 5000) {
                    common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                        {"msg", common::json_string("http_request_slow")},
                        {"method", common::json_string(request.method)},
                        {"path", common::json_string(request.path)},
                        {"elapsedMs", common::json_value(elapsed_ms)},
                        {"status", common::json_value(response.status)});
                }
            } catch (const std::exception &ex) {
                common::log_json(common::logger_or_default("http"), spdlog::level::critical,
                    {"msg", common::json_string("http_request_handler_exception")},
                    {"method", common::json_string(request.method)},
                    {"path", common::json_string(request.path)},
                    {"reason", common::json_string(ex.what())});
                response.status = 500;
                response.set_content("{\"error\":\"internal server error\"}", "application/json");
                add_cors_headers(response);
            } catch (...) {
                common::log_json(common::logger_or_default("http"), spdlog::level::critical,
                    {"msg", common::json_string("http_request_handler_exception")},
                    {"method", common::json_string(request.method)},
                    {"path", common::json_string(request.path)},
                    {"reason", common::json_string("non-std exception")});
                response.status = 500;
                response.set_content("{\"error\":\"internal server error\"}", "application/json");
                add_cors_headers(response);
            }
        };

        server.Options("/nest", handle_request);
        server.Post("/nest", handle_request);
        server.Options("/tasks/:taskId", handle_request);
        server.Get("/tasks/:taskId", handle_request);
        server.Options("/tasks/:taskId/cancel", handle_request);
        server.Post("/tasks/:taskId/cancel", handle_request);

        port = argc > 1 ? std::atoi(argv[1]) : 8080;
        common::log_json(common::logger_or_default("http"), spdlog::level::info,
            {"msg", common::json_string("http_server_starting")},
            {"port", common::json_value(port)},
            {"apiKeyAuth", common::json_string(common::server_api_key_auth_enabled(config_load.config) ? "enabled" : "disabled")},
            {"debugMode", common::json_value(config_load.config.debug_mode)},
            {"responseCompression", common::json_string(config_load.config.gzip_enabled ? "enabled" : "disabled")},
            {"resultUpload", common::json_string((config_load.config.file_upload.file_commit_host.empty() && config_load.config.file_upload.url.empty()) ? "disabled_no_url" : "enabled")},
            {"configPath", common::json_string(config_path.string())});
        if (!server.bind_to_port("0.0.0.0", port)) {
            const auto reason = format_startup_error_reason(startup_error, port);
            write_stderr_utf8(reason + "\n");
            common::log_json(common::logger_or_default("http"), spdlog::level::err,
                {"msg", common::json_string("http_server_start_failed")},
                {"port", common::json_value(port)},
                {"reason", common::json_string(reason)});
            return 1;
        }
        write_stdout_utf8("Listening on http://0.0.0.0:" + std::to_string(port) + "\n");
        common::log_json(common::logger_or_default("http"), spdlog::level::info,
            {"msg", common::json_string("http_server_listening")},
            {"port", common::json_value(port)});
        if (!server.listen_after_bind()) {
            const auto reason = format_startup_error_reason(startup_error, port);
            write_stderr_utf8(reason + "\n");
            common::log_json(common::logger_or_default("http"), spdlog::level::err,
                {"msg", common::json_string("http_server_listen_failed")},
                {"port", common::json_value(port)},
                {"reason", common::json_string(reason)});
            return 1;
        }
        common::log_json(common::logger_or_default("http"), spdlog::level::info,
            {"msg", common::json_string("http_server_stopped")},
            {"port", common::json_value(port)});
        cache_cleaner.stop();
        return 0;
    } catch (const std::exception &ex) {
        write_stderr_utf8("http_server fatal exception: " + std::string(ex.what()) + "\n");
        common::log_json(common::logger_or_default("http"), spdlog::level::critical,
            {"msg", common::json_string("http_server_process_exception")},
            {"configPath", common::json_string(config_path.string())},
            {"port", common::json_value(port)},
            {"reason", common::json_string(ex.what())});
        return 2;
    } catch (...) {
        write_stderr_utf8("http_server fatal exception: non-std exception\n");
        common::log_json(common::logger_or_default("http"), spdlog::level::critical,
            {"msg", common::json_string("http_server_process_exception")},
            {"configPath", common::json_string(config_path.string())},
            {"port", common::json_value(port)},
            {"reason", common::json_string("non-std exception")});
        return 2;
    }
}
