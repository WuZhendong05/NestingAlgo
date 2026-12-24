#include "../common/logging.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <Windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#else
#include <csignal>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using Json = nlohmann::ordered_json;
using Clock = std::chrono::system_clock;

struct HttpServerProcessConfig {
    std::filesystem::path executable;
    std::filesystem::path working_directory;
    std::vector<std::string> arguments;
    std::string process_name;
    std::filesystem::path log_output_path;
    std::size_t log_max_size_bytes = 30UL * 1024 * 1024;
    std::size_t log_max_files = 3;
};

struct DaemonConfig {
    std::string service_name = "NestingAlgoDaemon";
    std::chrono::seconds check_interval{3};
    std::size_t restart_log_retain_count = 30;
    std::filesystem::path daemon_directory;
    HttpServerProcessConfig http_server;
    std::filesystem::path config_path;
};

struct ProgramOptions {
    std::filesystem::path program_path;
    std::filesystem::path config_path;
    bool service_mode = false;
    bool daemonize = false;
};

struct ProcessInfo {
    std::uint64_t pid = 0;
    std::filesystem::path executable_path;
    std::string process_name;
};

struct LaunchResult {
    std::uint64_t pid = 0;
    std::string error;
#if defined(_WIN32)
    HANDLE output_read_handle = INVALID_HANDLE_VALUE;
#else
    int output_read_fd = -1;
#endif
};

constexpr auto kStartupProbeTimeout = std::chrono::milliseconds(1000);

std::atomic_bool &global_stop_requested() {
    static std::atomic_bool value{false};
    return value;
}

std::string trim_copy(const std::string &text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

bool iequals_ascii(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        const auto lhs = static_cast<unsigned char>(left[index]);
        const auto rhs = static_cast<unsigned char>(right[index]);
        if (std::tolower(lhs) != std::tolower(rhs)) {
            return false;
        }
    }
    return true;
}

std::string utf8_string_from_path(const std::filesystem::path &path) {
#if defined(__cpp_lib_char8_t)
    const auto text = path.generic_u8string();
    return std::string(text.begin(), text.end());
#else
    return path.generic_u8string();
#endif
}

#if defined(_WIN32)
std::wstring wide_from_utf8(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const auto required = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (required <= 0) {
        return {};
    }
    std::wstring converted(static_cast<std::size_t>(required), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), converted.data(), required);
    return converted;
}

std::string utf8_from_wide(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const auto required = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (required <= 0) {
        return {};
    }
    std::string converted(static_cast<std::size_t>(required), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), converted.data(), required, nullptr, nullptr);
    return converted;
}

std::filesystem::path path_from_utf8(const std::string &text) {
#if defined(__cpp_lib_char8_t)
    return std::filesystem::path(reinterpret_cast<const char8_t*>(text.c_str()));
#else
    return std::filesystem::path(std::filesystem::u8path(text));
#endif
}

std::vector<std::string> current_process_args_utf8() {
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr || argc <= 0) {
        return {};
    }
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int index = 0; index < argc; ++index) {
        args.push_back(utf8_from_wide(argv[index]));
    }
    LocalFree(argv);
    return args;
}

std::string last_os_error_string() {
    const auto error = GetLastError();
    if (error == ERROR_SUCCESS) {
        return {};
    }
    LPWSTR buffer = nullptr;
    const auto flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const auto length = FormatMessageW(flags, nullptr, error, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    std::wstring message;
    if (length > 0 && buffer != nullptr) {
        message.assign(buffer, buffer + length);
        LocalFree(buffer);
    }
    return trim_copy(utf8_from_wide(message)) + " (" + std::to_string(static_cast<unsigned long>(error)) + ")";
}

std::wstring quote_windows_argument(const std::wstring &argument) {
    if (argument.empty()) {
        return L"\"\"";
    }
    const bool needs_quotes = argument.find_first_of(L" \t\n\v\"") != std::wstring::npos;
    if (!needs_quotes) {
        return argument;
    }
    std::wstring quoted;
    quoted.push_back(L'"');
    std::size_t backslash_count = 0;
    for (wchar_t ch : argument) {
        if (ch == L'\\') {
            ++backslash_count;
            continue;
        }
        if (ch == L'"') {
            quoted.append(backslash_count * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslash_count = 0;
            continue;
        }
        if (backslash_count > 0) {
            quoted.append(backslash_count, L'\\');
            backslash_count = 0;
        }
        quoted.push_back(ch);
    }
    if (backslash_count > 0) {
        quoted.append(backslash_count * 2, L'\\');
    }
    quoted.push_back(L'"');
    return quoted;
}
#else
std::filesystem::path path_from_utf8(const std::string &text) {
    return std::filesystem::path(text);
}

std::vector<std::string> current_process_args_utf8(int argc, char **argv) {
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int index = 0; index < argc; ++index) {
        args.emplace_back(argv[index] == nullptr ? "" : argv[index]);
    }
    return args;
}

std::string last_os_error_string() {
    return trim_copy(std::strerror(errno));
}
#endif

std::filesystem::path normalize_path_for_compare(const std::filesystem::path &path) {
    if (path.empty()) {
        return {};
    }
    std::error_code ec;
    auto normalized = path;
    if (normalized.is_relative()) {
        normalized = std::filesystem::absolute(normalized, ec);
        if (ec) {
            normalized = path;
            ec.clear();
        }
    }
    if (std::filesystem::exists(normalized, ec)) {
        const auto canonical = std::filesystem::weakly_canonical(normalized, ec);
        if (!ec) {
            normalized = canonical;
        }
        ec.clear();
    }
    return normalized.lexically_normal();
}

bool paths_equal(const std::filesystem::path &left, const std::filesystem::path &right) {
    const auto lhs = utf8_string_from_path(normalize_path_for_compare(left));
    const auto rhs = utf8_string_from_path(normalize_path_for_compare(right));
#if defined(_WIN32)
    return iequals_ascii(lhs, rhs);
#else
    return lhs == rhs;
#endif
}

std::string iso8601_now_local() {
    const auto now = Clock::now();
    const auto time = Clock::to_time_t(now);
    std::tm local_tm{};
#if defined(_WIN32)
    localtime_s(&local_tm, &time);
#else
    localtime_r(&time, &local_tm);
#endif
    char datetime[64] = {};
    std::strftime(datetime, sizeof(datetime), "%Y-%m-%dT%H:%M:%S", &local_tm);

    std::tm utc_tm{};
#if defined(_WIN32)
    gmtime_s(&utc_tm, &time);
#else
    gmtime_r(&time, &utc_tm);
#endif
    const auto local_epoch = std::mktime(&local_tm);
    const auto utc_epoch = std::mktime(&utc_tm);
    long offset_seconds = 0;
    if (local_epoch != static_cast<std::time_t>(-1) && utc_epoch != static_cast<std::time_t>(-1)) {
        offset_seconds = static_cast<long>(std::difftime(local_epoch, utc_epoch));
    }
    const long offset_minutes = offset_seconds / 60;
    const long hours = offset_minutes / 60;
    const long minutes = std::labs(offset_minutes % 60);
    std::ostringstream output;
    output << datetime << (offset_minutes >= 0 ? '+' : '-')
           << (std::labs(hours) < 10 ? "0" : "") << std::labs(hours)
           << ':' << (minutes < 10 ? "0" : "") << minutes;
    return output.str();
}

std::filesystem::path resolve_config_relative_path(const std::filesystem::path &config_path, const std::string &value) {
    auto path = path_from_utf8(value);
    if (path.is_relative()) {
        path = config_path.parent_path() / path;
    }
    return path.lexically_normal();
}

std::filesystem::path default_daemon_config_path(const std::filesystem::path &program_path) {
    std::vector<std::filesystem::path> candidates;
    if (!program_path.empty()) {
        const auto exe_path = normalize_path_for_compare(program_path);
        const auto exe_dir = exe_path.parent_path();
        if (!exe_dir.empty()) {
            candidates.push_back(exe_dir.parent_path() / "daemon" / "daemon.json");
            candidates.push_back(exe_dir / "daemon.json");
        }
    }
    candidates.push_back(std::filesystem::current_path() / "daemon" / "daemon.json");
    candidates.push_back(std::filesystem::current_path() / "daemon.json");
    for (const auto &candidate : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return candidates.empty() ? std::filesystem::path("daemon/daemon.json") : candidates.front();
}

bool read_file_text(const std::filesystem::path &path, std::string *text, std::string *error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (error != nullptr) {
            *error = "failed to open file: " + utf8_string_from_path(path);
        }
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    *text = buffer.str();
    return true;
}

std::optional<std::string> json_required_string(const Json &scope, const char *name, std::string *error) {
    const auto found = scope.find(name);
    if (found == scope.end() || !found->is_string()) {
        if (error != nullptr) {
            *error = std::string("missing or invalid string field: ") + name;
        }
        return std::nullopt;
    }
    const auto value = trim_copy(found->get<std::string>());
    if (value.empty()) {
        if (error != nullptr) {
            *error = std::string("empty string field: ") + name;
        }
        return std::nullopt;
    }
    return value;
}

bool parse_program_options(const std::vector<std::string> &args, ProgramOptions *options, std::string *error) {
    if (args.empty()) {
        return true;
    }
    options->program_path = path_from_utf8(args.front());
    for (std::size_t index = 1; index < args.size(); ++index) {
        const auto &argument = args[index];
        if (argument == "--config") {
            if (index + 1 >= args.size()) {
                *error = "missing value after --config";
                return false;
            }
            options->config_path = path_from_utf8(args[++index]);
            continue;
        }
#if defined(_WIN32)
        if (argument == "--service") {
            options->service_mode = true;
            continue;
        }
#else
        if (argument == "--daemonize") {
            options->daemonize = true;
            continue;
        }
#endif
        if (argument == "--help" || argument == "-h") {
            *error = "help";
            return false;
        }
        *error = "unknown argument: " + argument;
        return false;
    }
    if (options->config_path.empty()) {
        options->config_path = default_daemon_config_path(options->program_path);
    }
    return true;
}

bool load_daemon_config(const std::filesystem::path &config_path, DaemonConfig *config, std::string *error) {
    std::string text;
    if (!read_file_text(config_path, &text, error)) {
        return false;
    }
    const auto root = Json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        *error = "failed to parse daemon json";
        return false;
    }

    DaemonConfig loaded;
    loaded.config_path = config_path;

    if (const auto found = root.find("serviceName"); found != root.end()) {
        if (!found->is_string()) {
            *error = "serviceName must be string";
            return false;
        }
        loaded.service_name = trim_copy(found->get<std::string>());
        if (loaded.service_name.empty()) {
            *error = "serviceName must not be empty";
            return false;
        }
    }

    if (const auto found = root.find("checkIntervalSeconds"); found != root.end()) {
        if (!found->is_number_integer()) {
            *error = "checkIntervalSeconds must be integer";
            return false;
        }
        const auto interval = found->get<int>();
        if (interval <= 0) {
            *error = "checkIntervalSeconds must be > 0";
            return false;
        }
        loaded.check_interval = std::chrono::seconds(interval);
    }

    if (const auto found = root.find("restartLogRetainCount"); found != root.end()) {
        if (!found->is_number_unsigned()) {
            *error = "restartLogRetainCount must be unsigned integer";
            return false;
        }
        loaded.restart_log_retain_count = found->get<std::size_t>();
        if (loaded.restart_log_retain_count == 0) {
            *error = "restartLogRetainCount must be > 0";
            return false;
        }
    }

    const auto daemon_directory = json_required_string(root, "daemonDirectory", error);
    if (!daemon_directory) {
        return false;
    }
    loaded.daemon_directory = resolve_config_relative_path(config_path, *daemon_directory);

    const auto http = root.find("httpServer");
    if (http == root.end() || !http->is_object()) {
        *error = "missing or invalid object field: httpServer";
        return false;
    }
    const auto executable = json_required_string(*http, "executable", error);
    if (!executable) {
        return false;
    }
    const auto working_directory = json_required_string(*http, "workingDirectory", error);
    if (!working_directory) {
        return false;
    }
    loaded.http_server.executable = resolve_config_relative_path(config_path, *executable);
    loaded.http_server.working_directory = resolve_config_relative_path(config_path, *working_directory);

    if (const auto arguments = http->find("arguments"); arguments != http->end()) {
        if (!arguments->is_array()) {
            *error = "httpServer.arguments must be array";
            return false;
        }
        for (const auto &argument : *arguments) {
            if (!argument.is_string()) {
                *error = "httpServer.arguments must contain strings only";
                return false;
            }
            loaded.http_server.arguments.push_back(argument.get<std::string>());
        }
    }

    if (const auto process_name = http->find("processName"); process_name != http->end()) {
        if (!process_name->is_string()) {
            *error = "httpServer.processName must be string";
            return false;
        }
        loaded.http_server.process_name = trim_copy(process_name->get<std::string>());
    }
    if (loaded.http_server.process_name.empty()) {
        loaded.http_server.process_name = loaded.http_server.executable.filename().string();
    }
    if (loaded.http_server.process_name.empty()) {
        *error = "httpServer.processName resolved empty";
        return false;
    }

    // httpServer.logMaxSizeMb / httpServer.logMaxFiles are optional. When
    // omitted, defaults from HttpServerProcessConfig are used (30 MB per
    // file, 3 files). These control the spdlog rotating file sink that
    // captures the http_server stdout/stderr pipe.
    if (const auto size_it = http->find("logMaxSizeMb"); size_it != http->end()) {
        if (!size_it->is_number_integer() || size_it->get<int>() <= 0) {
            *error = "httpServer.logMaxSizeMb must be a positive integer";
            return false;
        }
        const auto megabytes = static_cast<std::uint64_t>(size_it->get<int>());
        loaded.http_server.log_max_size_bytes = megabytes * 1024UL * 1024UL;
    }
    if (const auto files_it = http->find("logMaxFiles"); files_it != http->end()) {
        if (!files_it->is_number_integer() || files_it->get<int>() <= 0) {
            *error = "httpServer.logMaxFiles must be a positive integer";
            return false;
        }
        loaded.http_server.log_max_files = static_cast<std::size_t>(files_it->get<int>());
    }

    *config = std::move(loaded);
    return true;
}

std::filesystem::path pid_file_path(const DaemonConfig &config) {
    return config.daemon_directory / "http_server.pid";
}

std::filesystem::path restart_log_path(const DaemonConfig &config) {
    return config.daemon_directory / "restart.log";
}

std::string logger_name() {
    return "daemon";
}

void log_event(spdlog::level::level_enum level, std::initializer_list<std::pair<std::string, std::string>> fields) {
    common::log_json_impl(common::logger_or_default(logger_name().c_str()), level, fields);
}

bool ensure_daemon_directory(const DaemonConfig &config, std::string *error) {
    std::error_code ec;
    std::filesystem::create_directories(config.daemon_directory, ec);
    if (ec) {
        if (error != nullptr) {
            *error = "failed to create daemon directory: " + utf8_string_from_path(config.daemon_directory) + ": " + ec.message();
        }
        return false;
    }
    return true;
}

bool write_text_file(const std::filesystem::path &path, const std::string &text, std::string *error) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        if (error != nullptr) {
            *error = "failed to open file for write: " + utf8_string_from_path(path);
        }
        return false;
    }
    output << text;
    if (!output.good()) {
        if (error != nullptr) {
            *error = "failed to write file: " + utf8_string_from_path(path);
        }
        return false;
    }
    return true;
}

bool update_pid_file(const DaemonConfig &config, std::uint64_t pid, std::string *error) {
    return write_text_file(pid_file_path(config), std::to_string(pid) + "\n", error);
}

void remove_pid_file(const DaemonConfig &config) {
    std::error_code ec;
    std::filesystem::remove(pid_file_path(config), ec);
}

std::optional<std::uint64_t> read_pid_file(const DaemonConfig &config, std::string *error) {
    std::string text;
    if (!read_file_text(pid_file_path(config), &text, error)) {
        return std::nullopt;
    }
    const auto trimmed = trim_copy(text);
    if (trimmed.empty()) {
        if (error != nullptr) {
            *error = "pid file is empty";
        }
        return std::nullopt;
    }
    char *end = nullptr;
    const auto parsed = std::strtoull(trimmed.c_str(), &end, 10);
    if (end == trimmed.c_str() || *end != '\0' || parsed == 0) {
        if (error != nullptr) {
            *error = "pid file contains invalid pid";
        }
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(parsed);
}

bool append_restart_log_record(const DaemonConfig &config, const Json &record, std::string *error) {
    const auto path = restart_log_path(config);
    std::deque<std::string> lines;
    {
        std::ifstream input(path, std::ios::binary);
        std::string line;
        while (std::getline(input, line)) {
            const auto trimmed = trim_copy(line);
            if (!trimmed.empty()) {
                lines.push_back(trimmed);
            }
        }
    }
    lines.push_back(record.dump());
    while (lines.size() > config.restart_log_retain_count) {
        lines.pop_front();
    }
    std::ostringstream content;
    for (const auto &line : lines) {
        content << line << '\n';
    }
    const auto temp_path = path.string() + ".tmp";
    if (!write_text_file(temp_path, content.str(), error)) {
        return false;
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    ec.clear();
    std::filesystem::rename(temp_path, path, ec);
    if (ec) {
        if (error != nullptr) {
            *error = "failed to replace restart log: " + ec.message();
        }
        std::filesystem::remove(temp_path, ec);
        return false;
    }
    return true;
}

#if defined(_WIN32)
std::optional<ProcessInfo> query_process(std::uint64_t pid) {
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (handle == nullptr) {
        return std::nullopt;
    }
    DWORD wait_result = WaitForSingleObject(handle, 0);
    if (wait_result == WAIT_OBJECT_0) {
        CloseHandle(handle);
        return std::nullopt;
    }
    DWORD size = 32768;
    std::wstring buffer(static_cast<std::size_t>(size), L'\0');
    if (QueryFullProcessImageNameW(handle, 0, buffer.data(), &size) == 0) {
        CloseHandle(handle);
        return std::nullopt;
    }
    buffer.resize(size);
    CloseHandle(handle);
    ProcessInfo info;
    info.pid = pid;
    info.executable_path = std::filesystem::path(buffer);
    info.process_name = info.executable_path.filename().string();
    return info;
}

std::optional<ProcessInfo> find_process_by_name_and_path(const std::string &process_name, const std::filesystem::path &expected_path) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot, &entry)) {
        CloseHandle(snapshot);
        return std::nullopt;
    }
    const auto expected_name = wide_from_utf8(process_name);
    do {
        if (!iequals_ascii(utf8_from_wide(entry.szExeFile), process_name)) {
            continue;
        }
        const auto process = query_process(entry.th32ProcessID);
        if (process && paths_equal(process->executable_path, expected_path)) {
            CloseHandle(snapshot);
            return process;
        }
    } while (Process32NextW(snapshot, &entry));
    CloseHandle(snapshot);
    return std::nullopt;
}

LaunchResult launch_process(const HttpServerProcessConfig &config) {
    std::wstring command_line = quote_windows_argument(config.executable.wstring());
    for (const auto &argument : config.arguments) {
        command_line.push_back(L' ');
        command_line += quote_windows_argument(wide_from_utf8(argument));
    }
    std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
    mutable_command.push_back(L'\0');

    // Create an anonymous pipe to capture the child process's stdout/stderr.
    // The daemon will read from the pipe via HttpOutputReader and forward
    // lines into a spdlog rotating file sink so the log file stays bounded.
    HANDLE read_handle = INVALID_HANDLE_VALUE;
    HANDLE write_handle = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&read_handle, &write_handle, nullptr, 0)) {
        return {0, last_os_error_string(), INVALID_HANDLE_VALUE};
    }
    if (!SetHandleInformation(write_handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
        const auto err = last_os_error_string();
        CloseHandle(read_handle);
        CloseHandle(write_handle);
        return {0, err, INVALID_HANDLE_VALUE};
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.hStdOutput = write_handle;
    startup.hStdError = write_handle;
    startup.dwFlags |= STARTF_USESTDHANDLES;
    PROCESS_INFORMATION process{};
    const auto working_directory = config.working_directory.wstring();
    const BOOL created = CreateProcessW(
        config.executable.wstring().c_str(),
        mutable_command.data(),
        nullptr,
        nullptr,
        TRUE,  // bInheritHandles: child must inherit the pipe write end
        CREATE_NO_WINDOW,
        nullptr,
        working_directory.empty() ? nullptr : working_directory.c_str(),
        &startup,
        &process);
    // Always close the parent's copy of the write end, regardless of outcome.
    CloseHandle(write_handle);
    write_handle = INVALID_HANDLE_VALUE;
    if (!created) {
        const auto err = last_os_error_string();
        CloseHandle(read_handle);
        return {0, err, INVALID_HANDLE_VALUE};
    }
    const auto wait_result = WaitForSingleObject(process.hProcess, static_cast<DWORD>(kStartupProbeTimeout.count()));
    if (wait_result == WAIT_OBJECT_0) {
        DWORD exit_code = 0;
        GetExitCodeProcess(process.hProcess, &exit_code);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(read_handle);
        std::ostringstream error;
        error << "process exited during startup, exit_code=" << exit_code;
        return {0, error.str(), INVALID_HANDLE_VALUE};
    }
    if (wait_result == WAIT_FAILED) {
        const auto error = last_os_error_string();
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(read_handle);
        return {0, "failed to probe startup status: " + error, INVALID_HANDLE_VALUE};
    }
    const auto pid = static_cast<std::uint64_t>(process.dwProcessId);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return {pid, {}, read_handle};
}

bool stop_process(std::uint64_t pid, std::chrono::seconds timeout, std::string *error) {
    HANDLE handle = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (handle == nullptr) {
        if (!query_process(pid)) {
            return true;
        }
        if (error != nullptr) {
            *error = last_os_error_string();
        }
        return false;
    }
    if (!TerminateProcess(handle, 0)) {
        if (error != nullptr) {
            *error = last_os_error_string();
        }
        CloseHandle(handle);
        return false;
    }
    const auto wait_ms = timeout.count() <= 0 ? 0 : static_cast<DWORD>(timeout.count() * 1000);
    const auto wait_result = WaitForSingleObject(handle, wait_ms);
    CloseHandle(handle);
    if (wait_result == WAIT_TIMEOUT) {
        if (error != nullptr) {
            *error = "terminate timeout";
        }
        return false;
    }
    return true;
}
#else
std::optional<ProcessInfo> query_process(std::uint64_t pid) {
    if (pid == 0) {
        return std::nullopt;
    }
    if (kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) {
        return std::nullopt;
    }
    std::error_code ec;
    const auto exe_path = std::filesystem::read_symlink("/proc" / std::filesystem::path(std::to_string(pid)) / "exe", ec);
    if (ec) {
        return std::nullopt;
    }
    std::string process_name;
    std::ifstream comm("/proc/" + std::to_string(pid) + "/comm");
    std::getline(comm, process_name);
    ProcessInfo info;
    info.pid = pid;
    info.executable_path = exe_path;
    info.process_name = trim_copy(process_name);
    return info;
}

bool is_numeric_directory_name(const std::string &name) {
    if (name.empty()) {
        return false;
    }
    for (unsigned char ch : name) {
        if (!std::isdigit(ch)) {
            return false;
        }
    }
    return true;
}

std::optional<ProcessInfo> find_process_by_name_and_path(const std::string &process_name, const std::filesystem::path &expected_path) {
    for (const auto &entry : std::filesystem::directory_iterator("/proc")) {
        if (!entry.is_directory()) {
            continue;
        }
        const auto pid_text = entry.path().filename().string();
        if (!is_numeric_directory_name(pid_text)) {
            continue;
        }
        const auto process = query_process(static_cast<std::uint64_t>(std::strtoull(pid_text.c_str(), nullptr, 10)));
        if (!process) {
            continue;
        }
        if (!process->process_name.empty() && process->process_name != process_name && process->executable_path.filename() != process_name) {
            continue;
        }
        if (paths_equal(process->executable_path, expected_path)) {
            return process;
        }
    }
    return std::nullopt;
}

LaunchResult launch_process(const HttpServerProcessConfig &config) {
    // Create an anonymous pipe to capture the child process's stdout/stderr.
    // The daemon will read from the pipe via HttpOutputReader and forward
    // lines into a spdlog rotating file sink so the log file stays bounded.
    int pipefd[2] = {-1, -1};
    if (pipe(pipefd) != 0) {
        return {0, last_os_error_string(), -1};
    }

    const pid_t pid = fork();
    if (pid < 0) {
        const auto err = last_os_error_string();
        close(pipefd[0]);
        close(pipefd[1]);
        return {0, err, -1};
    }
    if (pid == 0) {
        // Child: close the read end and redirect stdout/stderr to the pipe
        // write end so the daemon can capture the child's output through
        // HttpOutputReader (spdlog rotating sink, size-bounded).
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        if (pipefd[1] > STDERR_FILENO) {
            close(pipefd[1]);
        }
        if (!config.working_directory.empty()) {
            std::error_code ec;
            std::filesystem::current_path(config.working_directory, ec);
        }
        std::vector<std::string> argv_storage;
        argv_storage.reserve(config.arguments.size() + 1);
        argv_storage.push_back(config.executable.string());
        for (const auto &argument : config.arguments) {
            argv_storage.push_back(argument);
        }
        std::vector<char *> argv;
        argv.reserve(argv_storage.size() + 1);
        for (auto &argument : argv_storage) {
            argv.push_back(argument.data());
        }
        argv.push_back(nullptr);
        execv(config.executable.c_str(), argv.data());
        _exit(127);
    }
    // Parent: close the write end and retain the read end for HttpOutputReader.
    close(pipefd[1]);
    const int read_fd = pipefd[0];

    const auto deadline = std::chrono::steady_clock::now() + kStartupProbeTimeout;
    while (std::chrono::steady_clock::now() < deadline) {
        int status = 0;
        const auto wait_result = waitpid(pid, &status, WNOHANG);
        if (wait_result == pid) {
            std::ostringstream error;
            if (WIFEXITED(status)) {
                error << "process exited during startup, exit_code=" << WEXITSTATUS(status);
            } else if (WIFSIGNALED(status)) {
                error << "process exited during startup, signal=" << WTERMSIG(status);
            } else {
                error << "process exited during startup";
            }
            close(read_fd);
            return {0, error.str(), -1};
        }
        if (wait_result < 0) {
            const auto err = last_os_error_string();
            close(read_fd);
            return {0, "failed to probe startup status: " + err, -1};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return {static_cast<std::uint64_t>(pid), {}, read_fd};
}

bool stop_process(std::uint64_t pid, std::chrono::seconds timeout, std::string *error) {
    if (pid == 0) {
        return true;
    }
    if (kill(static_cast<pid_t>(pid), SIGTERM) != 0 && errno != ESRCH) {
        if (error != nullptr) {
            *error = last_os_error_string();
        }
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!query_process(pid)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (kill(static_cast<pid_t>(pid), SIGKILL) != 0 && errno != ESRCH) {
        if (error != nullptr) {
            *error = last_os_error_string();
        }
        return false;
    }
    return true;
}

bool daemonize_current_process(std::string *error) {
    const pid_t first = fork();
    if (first < 0) {
        if (error != nullptr) {
            *error = last_os_error_string();
        }
        return false;
    }
    if (first > 0) {
        std::exit(0);
    }
    if (setsid() < 0) {
        if (error != nullptr) {
            *error = last_os_error_string();
        }
        return false;
    }
    const pid_t second = fork();
    if (second < 0) {
        if (error != nullptr) {
            *error = last_os_error_string();
        }
        return false;
    }
    if (second > 0) {
        std::exit(0);
    }
    const int null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
        dup2(null_fd, STDIN_FILENO);
        dup2(null_fd, STDOUT_FILENO);
        dup2(null_fd, STDERR_FILENO);
        if (null_fd > STDERR_FILENO) {
            close(null_fd);
        }
    }
    return true;
}

void signal_handler(int) {
    global_stop_requested().store(true);
}

void install_signal_handlers() {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
}
#endif

// HttpOutputReader
// ----------------
// Reads a child process's stdout/stderr from a pipe (the read end is
// inherited from launch_process) and forwards each line to a spdlog
// rotating file sink. This replaces the previous "redirect to a raw
// file" approach, which let http_server_output.log grow unbounded.
//
// The sink keeps `log_max_files` rotated files of at most
// `log_max_size_bytes` each (e.g. 3 files x 30MB). The sink is named
// "http_server_output" and uses a simple `%v` pattern so the on-disk
// log preserves the child's original message text.
class HttpOutputReader {
public:
    HttpOutputReader() = default;
    ~HttpOutputReader() { stop(); }

    HttpOutputReader(const HttpOutputReader &) = delete;
    HttpOutputReader &operator=(const HttpOutputReader &) = delete;
    HttpOutputReader(HttpOutputReader &&) = delete;
    HttpOutputReader &operator=(HttpOutputReader &&) = delete;

#if defined(_WIN32)
    bool start(HANDLE read_handle,
               const std::filesystem::path &log_base,
               std::size_t max_size,
               std::size_t max_files,
               std::string *error) {
        if (thread_.joinable()) {
            if (error != nullptr) {
                *error = "http output reader already running";
            }
            if (read_handle != nullptr && read_handle != INVALID_HANDLE_VALUE) {
                CloseHandle(read_handle);
            }
            return false;
        }
        if (read_handle == nullptr || read_handle == INVALID_HANDLE_VALUE) {
            if (error != nullptr) {
                *error = "invalid pipe read handle";
            }
            return false;
        }
        const auto log_dir = log_base.parent_path();
        if (!log_dir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(log_dir, ec);
        }
        std::shared_ptr<spdlog::sinks::rotating_file_sink_mt> sink;
        try {
            sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                log_base.string(), max_size, max_files);
        } catch (const std::exception &ex) {
            if (error != nullptr) {
                *error = std::string("failed to create rotating log sink: ") + ex.what();
            }
            CloseHandle(read_handle);
            return false;
        }
        logger_ = std::make_shared<spdlog::logger>("http_server_output", sink);
        logger_->set_level(spdlog::level::info);
        logger_->flush_on(spdlog::level::warn);
        // Preserve the child's original text without extra JSON formatting.
        logger_->set_pattern("%v");

        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stop_event_ == nullptr) {
            if (error != nullptr) {
                *error = last_os_error_string();
            }
            logger_.reset();
            CloseHandle(read_handle);
            return false;
        }
        read_handle_ = read_handle;
        stop_requested_.store(false);
        thread_ = std::thread([this]() { run_loop(); });
        return true;
    }
#else
    bool start(int read_fd,
               const std::filesystem::path &log_base,
               std::size_t max_size,
               std::size_t max_files,
               std::string *error) {
        if (thread_.joinable()) {
            if (error != nullptr) {
                *error = "http output reader already running";
            }
            if (read_fd >= 0) {
                ::close(read_fd);
            }
            return false;
        }
        if (read_fd < 0) {
            if (error != nullptr) {
                *error = "invalid pipe read fd";
            }
            return false;
        }
        const auto log_dir = log_base.parent_path();
        if (!log_dir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(log_dir, ec);
        }
        std::shared_ptr<spdlog::sinks::rotating_file_sink_mt> sink;
        try {
            sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                log_base.string(), max_size, max_files);
        } catch (const std::exception &ex) {
            if (error != nullptr) {
                *error = std::string("failed to create rotating log sink: ") + ex.what();
            }
            ::close(read_fd);
            return false;
        }
        logger_ = std::make_shared<spdlog::logger>("http_server_output", sink);
        logger_->set_level(spdlog::level::info);
        logger_->flush_on(spdlog::level::warn);
        // Preserve the child's original text without extra JSON formatting.
        logger_->set_pattern("%v");

        if (pipe(stop_pipe_) != 0) {
            if (error != nullptr) {
                *error = last_os_error_string();
            }
            logger_.reset();
            ::close(read_fd);
            return false;
        }
        read_fd_ = read_fd;
        stop_requested_.store(false);
        thread_ = std::thread([this]() { run_loop(); });
        return true;
    }
#endif

    void stop() {
        if (!thread_.joinable()) {
            return;
        }
        stop_requested_.store(true);
#if defined(_WIN32)
        if (stop_event_ != nullptr && stop_event_ != INVALID_HANDLE_VALUE) {
            SetEvent(stop_event_);
        }
#else
        if (stop_pipe_[1] >= 0) {
            const char byte = 0;
            ssize_t n = ::write(stop_pipe_[1], &byte, 1);
            (void)n;
        }
#endif
        if (thread_.joinable()) {
            thread_.join();
        }
#if defined(_WIN32)
        if (read_handle_ != nullptr && read_handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(read_handle_);
        }
        read_handle_ = INVALID_HANDLE_VALUE;
        if (stop_event_ != nullptr && stop_event_ != INVALID_HANDLE_VALUE) {
            CloseHandle(stop_event_);
        }
        stop_event_ = INVALID_HANDLE_VALUE;
#else
        if (read_fd_ >= 0) {
            ::close(read_fd_);
        }
        read_fd_ = -1;
        if (stop_pipe_[0] >= 0) {
            ::close(stop_pipe_[0]);
        }
        if (stop_pipe_[1] >= 0) {
            ::close(stop_pipe_[1]);
        }
        stop_pipe_[0] = -1;
        stop_pipe_[1] = -1;
#endif
        logger_.reset();
    }

    bool is_running() const { return thread_.joinable(); }

private:
    void run_loop() {
        std::string line_buffer;
        char chunk[4096];
#if defined(_WIN32)
        HANDLE handles[2] = {read_handle_, stop_event_};
        while (!stop_requested_.load()) {
            const DWORD wait_result = WaitForMultipleObjects(2, handles, FALSE, 200);
            if (wait_result == WAIT_FAILED) {
                break;
            }
            if (wait_result == WAIT_TIMEOUT) {
                continue;
            }
            if (wait_result == WAIT_OBJECT_0 + 1) {
                break;
            }
            if (wait_result == WAIT_OBJECT_0) {
                DWORD bytes_read = 0;
                const BOOL ok = ReadFile(read_handle_, chunk, sizeof(chunk), &bytes_read, nullptr);
                if (!ok || bytes_read == 0) {
                    if (!line_buffer.empty() && logger_ != nullptr) {
                        logger_->info("{}", line_buffer);
                        line_buffer.clear();
                    }
                    break;
                }
                line_buffer.append(chunk, bytes_read);
                flush_lines(line_buffer);
            }
        }
#else
        struct pollfd pfds[2];
        pfds[0].fd = read_fd_;
        pfds[0].events = POLLIN;
        pfds[1].fd = stop_pipe_[0];
        pfds[1].events = POLLIN;
        while (!stop_requested_.load()) {
            const int poll_result = ::poll(pfds, 2, 200);
            if (poll_result < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (poll_result == 0) {
                continue;
            }
            if ((pfds[1].revents & POLLIN) != 0) {
                char drain;
                while (::read(stop_pipe_[0], &drain, 1) > 0) {
                }
                break;
            }
            if ((pfds[0].revents & (POLLIN | POLLHUP)) != 0) {
                const ssize_t n = ::read(read_fd_, chunk, sizeof(chunk));
                if (n > 0) {
                    line_buffer.append(chunk, static_cast<std::size_t>(n));
                    flush_lines(line_buffer);
                } else if (n == 0) {
                    if (!line_buffer.empty() && logger_ != nullptr) {
                        logger_->info("{}", line_buffer);
                        line_buffer.clear();
                    }
                    break;
                } else {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                        continue;
                    }
                    break;
                }
            }
            if ((pfds[0].revents & (POLLERR | POLLNVAL)) != 0) {
                break;
            }
        }
#endif
        if (logger_ != nullptr && !line_buffer.empty()) {
            logger_->info("{}", line_buffer);
        }
    }

    void flush_lines(std::string &line_buffer) {
        if (logger_ == nullptr) {
            line_buffer.clear();
            return;
        }
        while (true) {
            const auto nl = line_buffer.find('\n');
            if (nl == std::string::npos) {
                break;
            }
            std::string line = line_buffer.substr(0, nl);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            logger_->info("{}", line);
            line_buffer.erase(0, nl + 1);
        }
    }

    std::thread thread_;
    std::shared_ptr<spdlog::logger> logger_;
    std::atomic_bool stop_requested_{false};
#if defined(_WIN32)
    HANDLE read_handle_ = INVALID_HANDLE_VALUE;
    HANDLE stop_event_ = INVALID_HANDLE_VALUE;
#else
    int read_fd_ = -1;
    int stop_pipe_[2] = {-1, -1};
#endif
};

class DaemonRuntime {
public:
    explicit DaemonRuntime(DaemonConfig config)
        : config_(std::move(config)) {}

    ~DaemonRuntime() {
        // Ensure the output reader thread is joined and its pipe handle
        // closed even on abnormal shutdown paths.
        if (output_reader_) {
            output_reader_->stop();
            output_reader_.reset();
        }
    }

    int run(const std::function<bool()> &stop_requested) {
        std::string error;
        if (!ensure_daemon_directory(config_, &error)) {
            std::cerr << error << '\n';
            return 1;
        }
        common::init_process_logger(logger_name(), (config_.daemon_directory / "daemon.log").string());

        if (!std::filesystem::exists(config_.http_server.executable)) {
            log_event(spdlog::level::err,
                {
                    {"msg", common::json_string("http_server_executable_missing")},
                    {"path", common::json_string(utf8_string_from_path(config_.http_server.executable))}
                });
            return 1;
        }
        if (!std::filesystem::exists(config_.http_server.working_directory)) {
            log_event(spdlog::level::err,
                {
                    {"msg", common::json_string("http_server_working_directory_missing")},
                    {"path", common::json_string(utf8_string_from_path(config_.http_server.working_directory))}
                });
            return 1;
        }

        log_event(spdlog::level::info,
            {
                {"msg", common::json_string("daemon_started")},
                {"configPath", common::json_string(utf8_string_from_path(config_.config_path))},
                {"daemonDirectory", common::json_string(utf8_string_from_path(config_.daemon_directory))},
                {"httpExecutable", common::json_string(utf8_string_from_path(config_.http_server.executable))},
                {"checkIntervalSeconds", common::json_value(config_.check_interval.count())},
                {"restartLogRetainCount", common::json_value(config_.restart_log_retain_count)}
            });

        std::size_t monitor_cycle = 0;
        while (!stop_requested()) {
            try {
                ++monitor_cycle;
                monitor_once();
                if (wait_for_stop(stop_requested)) {
                    break;
                }
            } catch (const std::exception &ex) {
                log_event(spdlog::level::err,
                    {
                        {"msg", common::json_string("daemon_monitor_exception")},
                        {"cycle", common::json_value(monitor_cycle)},
                        {"reason", common::json_string(ex.what())}
                    });
                if (wait_for_stop(stop_requested)) {
                    break;
                }
            } catch (...) {
                log_event(spdlog::level::err,
                    {
                        {"msg", common::json_string("daemon_monitor_exception")},
                        {"cycle", common::json_value(monitor_cycle)},
                        {"reason", common::json_string("non-std exception")}
                    });
                if (wait_for_stop(stop_requested)) {
                    break;
                }
            }
        }

        shutdown_managed_process();
        log_event(spdlog::level::info, {{"msg", common::json_string("daemon_stopped")}});
        return 0;
    }

private:
    std::optional<ProcessInfo> locate_running_http_process() {
        std::string pid_error;
        const auto pid = read_pid_file(config_, &pid_error);
        if (pid.has_value()) {
            const auto process = query_process(*pid);
            if (process && paths_equal(process->executable_path, config_.http_server.executable)) {
                return process;
            }
            log_event(spdlog::level::warn,
                {
                    {"msg", common::json_string("stale_pid_detected")},
                    {"pid", common::json_value(*pid)}
                });
            remove_pid_file(config_);
        } else if (!pid_error.empty() && std::filesystem::exists(pid_file_path(config_))) {
            log_event(spdlog::level::warn,
                {
                    {"msg", common::json_string("invalid_pid_file")},
                    {"path", common::json_string(utf8_string_from_path(pid_file_path(config_)))},
                    {"reason", common::json_string(pid_error)}
                });
            remove_pid_file(config_);
        }

        const auto scanned = find_process_by_name_and_path(config_.http_server.process_name, config_.http_server.executable);
        if (scanned) {
            std::string error;
            if (!update_pid_file(config_, scanned->pid, &error)) {
                log_event(spdlog::level::warn,
                    {
                        {"msg", common::json_string("pid_file_repair_failed")},
                        {"pid", common::json_value(scanned->pid)},
                        {"reason", common::json_string(error)}
                    });
            } else {
                log_event(spdlog::level::info,
                    {
                        {"msg", common::json_string("pid_file_repaired")},
                        {"pid", common::json_value(scanned->pid)}
                    });
            }
        }
        return scanned;
    }

    void monitor_once() {
        const auto existing = locate_running_http_process();
        if (existing) {
            if (managed_pid_.has_value() && *managed_pid_ != existing->pid) {
                log_event(spdlog::level::warn,
                    {
                        {"msg", common::json_string("http_server_pid_changed")},
                        {"previousPid", common::json_value(*managed_pid_)},
                        {"newPid", common::json_value(existing->pid)}
                    });
            }
            managed_pid_ = existing->pid;
            return;
        }

        // Previous managed process is no longer running — log a crash event
        if (managed_pid_.has_value()) {
            log_event(spdlog::level::err,
                {
                    {"msg", common::json_string("http_server_process_lost")},
                    {"previousPid", common::json_value(*managed_pid_)},
                    {"event", common::json_string("process_crashed_or_exited_unexpectedly")}
                });
        }

        // Stop the previous output reader (its pipe has EOF'd because the
        // child is gone, so this should be a quick join). This releases the
        // pipe handle and frees the spdlog logger before we launch a new
        // child that takes over the same log file.
        if (output_reader_) {
            output_reader_->stop();
            output_reader_.reset();
        }

        // Set the log base path so that launch_process captures the child
        // process's stdout/stderr into a pipe, and HttpOutputReader forwards
        // each line into a spdlog rotating file sink (size-bounded).
        config_.http_server.log_output_path = config_.daemon_directory / "http_server_output.log";
        const auto launch = launch_process(config_.http_server);
        Json record = Json::object();
        record["timestamp"] = iso8601_now_local();
        record["reason"] = "process_not_found";
        record["executable"] = utf8_string_from_path(config_.http_server.executable);
        record["workingDirectory"] = utf8_string_from_path(config_.http_server.working_directory);
        record["arguments"] = config_.http_server.arguments;

        if (launch.pid == 0) {
            record["level"] = "error";
            record["event"] = "http_server_start_failed";
            record["error"] = launch.error;
            persist_restart_record(record);
            log_event(spdlog::level::err,
                {
                    {"msg", common::json_string("http_server_start_failed")},
                    {"reason", common::json_string(launch.error)},
                    {"path", common::json_string(utf8_string_from_path(config_.http_server.executable))}
                });
            return;
        }

        // Start the output reader thread, which will read from the pipe and
        // forward lines into the spdlog rotating file sink until the child
        // exits (EOF) or the daemon is shutting down.
        output_reader_ = std::make_unique<HttpOutputReader>();
        std::string reader_error;
        const bool reader_ok = output_reader_->start(
#if defined(_WIN32)
            launch.output_read_handle,
#else
            launch.output_read_fd,
#endif
            config_.http_server.log_output_path,
            config_.http_server.log_max_size_bytes,
            config_.http_server.log_max_files,
            &reader_error);
        if (!reader_ok) {
            log_event(spdlog::level::warn,
                {
                    {"msg", common::json_string("http_output_reader_start_failed")},
                    {"pid", common::json_value(launch.pid)},
                    {"reason", common::json_string(reader_error)}
                });
            output_reader_.reset();
        }

        managed_pid_ = launch.pid;
        std::string pid_error;
        if (!update_pid_file(config_, launch.pid, &pid_error)) {
            log_event(spdlog::level::warn,
                {
                    {"msg", common::json_string("pid_file_update_failed")},
                    {"pid", common::json_value(launch.pid)},
                    {"reason", common::json_string(pid_error)}
                });
        }

        record["level"] = "info";
        record["event"] = "http_server_started";
        record["pid"] = launch.pid;
        persist_restart_record(record);

        log_event(spdlog::level::info,
            {
                {"msg", common::json_string("http_server_started")},
                {"pid", common::json_value(launch.pid)},
                {"path", common::json_string(utf8_string_from_path(config_.http_server.executable))}
            });
    }

    void persist_restart_record(const Json &record) {
        std::string error;
        if (!append_restart_log_record(config_, record, &error)) {
            log_event(spdlog::level::err,
                {
                    {"msg", common::json_string("restart_log_trim_failed")},
                    {"reason", common::json_string(error)}
                });
        }
    }

    bool wait_for_stop(const std::function<bool()> &stop_requested) const {
        const auto deadline = std::chrono::steady_clock::now() + config_.check_interval;
        while (std::chrono::steady_clock::now() < deadline) {
            if (stop_requested()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return stop_requested();
    }

    void shutdown_managed_process() {
        // Stop the output reader first so the spdlog logger is flushed and
        // the pipe handle is closed before we terminate the child process.
        if (output_reader_) {
            output_reader_->stop();
            output_reader_.reset();
        }
        const auto process = locate_running_http_process();
        if (!process) {
            return;
        }
        std::string error;
        if (!stop_process(process->pid, std::chrono::seconds(30), &error)) {
            log_event(spdlog::level::warn,
                {
                    {"msg", common::json_string("http_server_stop_timeout")},
                    {"pid", common::json_value(process->pid)},
                    {"reason", common::json_string(error)}
                });
            return;
        }
        remove_pid_file(config_);
        log_event(spdlog::level::info,
            {
                {"msg", common::json_string("http_server_stopped")},
                {"pid", common::json_value(process->pid)}
            });
    }

    DaemonConfig config_;
    std::optional<std::uint64_t> managed_pid_;
    std::unique_ptr<HttpOutputReader> output_reader_;
};

#if defined(_WIN32)
struct WindowsServiceContext {
    explicit WindowsServiceContext(DaemonConfig config)
        : config(std::move(config)) {}

    DaemonConfig config;
    std::atomic_bool stop_requested{false};
    SERVICE_STATUS_HANDLE status_handle = nullptr;
    SERVICE_STATUS status{};
    std::wstring service_name_wide;
};

WindowsServiceContext *&windows_service_context() {
    static WindowsServiceContext *context = nullptr;
    return context;
}

void report_service_status(WindowsServiceContext &context, DWORD state, DWORD win32_exit_code, DWORD wait_hint) {
    context.status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    context.status.dwCurrentState = state;
    context.status.dwWin32ExitCode = win32_exit_code;
    context.status.dwWaitHint = wait_hint;
    context.status.dwControlsAccepted = state == SERVICE_RUNNING ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    context.status.dwCheckPoint = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : 1;
    if (context.status_handle != nullptr) {
        SetServiceStatus(context.status_handle, &context.status);
    }
}

DWORD WINAPI service_control_handler(DWORD control, DWORD, LPVOID, LPVOID) {
    auto *context = windows_service_context();
    if (context == nullptr) {
        return NO_ERROR;
    }
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        context->stop_requested.store(true);
        report_service_status(*context, SERVICE_STOP_PENDING, NO_ERROR, 30000);
        return NO_ERROR;
    default:
        return NO_ERROR;
    }
}

void WINAPI service_main(DWORD, LPWSTR *) {
    auto *context = windows_service_context();
    if (context == nullptr) {
        return;
    }
    context->status_handle = RegisterServiceCtrlHandlerExW(context->service_name_wide.c_str(), service_control_handler, nullptr);
    if (context->status_handle == nullptr) {
        return;
    }
    report_service_status(*context, SERVICE_START_PENDING, NO_ERROR, 3000);
    report_service_status(*context, SERVICE_RUNNING, NO_ERROR, 0);

    DaemonRuntime runtime(context->config);
    const int exit_code = runtime.run([&context]() {
        return context->stop_requested.load();
    });
    report_service_status(*context, SERVICE_STOPPED, exit_code == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR, 0);
}

int run_as_windows_service(DaemonConfig config) {
    WindowsServiceContext context(std::move(config));
    context.service_name_wide = wide_from_utf8(context.config.service_name);
    windows_service_context() = &context;
    SERVICE_TABLE_ENTRYW service_table[] = {
        {context.service_name_wide.data(), service_main},
        {nullptr, nullptr}
    };
    if (!StartServiceCtrlDispatcherW(service_table)) {
        std::cerr << "failed to start service dispatcher: " << last_os_error_string() << '\n';
        windows_service_context() = nullptr;
        return 1;
    }
    windows_service_context() = nullptr;
    return 0;
}
#endif

void print_usage() {
    std::cout << "usage: nesting_daemon [--config <path>]";
#if defined(_WIN32)
    std::cout << " [--service]";
#else
    std::cout << " [--daemonize]";
#endif
    std::cout << '\n';
}

}  // namespace

int main(int argc, char **argv) {
    ProgramOptions options;
    std::string option_error;

#if defined(_WIN32)
    const auto args = current_process_args_utf8();
#else
    const auto args = current_process_args_utf8(argc, argv);
    install_signal_handlers();
#endif

    if (!parse_program_options(args, &options, &option_error)) {
        if (option_error == "help") {
            print_usage();
            return 0;
        }
        std::cerr << option_error << '\n';
        print_usage();
        return 1;
    }

    DaemonConfig config;
    std::string config_error;
    if (!load_daemon_config(options.config_path, &config, &config_error)) {
        std::cerr << "failed to load daemon config: " << config_error << '\n';
        return 1;
    }

#if defined(_WIN32)
    if (options.service_mode) {
        return run_as_windows_service(std::move(config));
    }
#else
    if (options.daemonize) {
        std::string daemonize_error;
        if (!daemonize_current_process(&daemonize_error)) {
            std::cerr << "failed to daemonize process: " << daemonize_error << '\n';
            return 1;
        }
    }
#endif

    try {
        DaemonRuntime runtime(std::move(config));
        return runtime.run([]() {
            return global_stop_requested().load();
        });
    } catch (const std::exception &ex) {
        std::cerr << "daemon fatal exception: " << ex.what() << '\n';
        common::log_json(common::logger_or_default("daemon"), spdlog::level::critical,
            {"msg", common::json_string("daemon_fatal_exception")},
            {"reason", common::json_string(ex.what())});
        return 2;
    } catch (...) {
        std::cerr << "daemon fatal exception: non-std exception\n";
        common::log_json(common::logger_or_default("daemon"), spdlog::level::critical,
            {"msg", common::json_string("daemon_fatal_exception")},
            {"reason", common::json_string("non-std exception")});
        return 2;
    }
}