#include "contour_worker_main.h"
#include "../common/core/server_config.hpp"
#include "../common/logging.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

std::filesystem::path path_from_utf8(const std::string &text) {
#ifdef _WIN32
#if defined(__cpp_lib_char8_t)
    return std::filesystem::path(reinterpret_cast<const char8_t*>(text.c_str()));
#else
    return std::filesystem::u8path(text);
#endif
#else
    return std::filesystem::path(text);
#endif
}

#ifdef _WIN32
std::string utf8_from_wide(const std::wstring &text) {
    if (text.empty()) {
        return {};
    }

    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }

    std::string converted(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), converted.data(), size, nullptr, nullptr);
    return converted;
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
#endif

bool write_optional_output(const std::filesystem::path &path, const std::string &text, std::string *error) {
    if (path.empty()) {
        return true;
    }
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        if (error != nullptr) {
            *error = "failed to open output file: " + path.string();
        }
        return false;
    }
    output << text;
    return true;
}

struct WorkerOptions {
    contour::SourceKind kind = contour::SourceKind::LocalPath;
    std::string location;
    std::string authorized_url;
    std::string canonical_path;
    std::vector<std::string> allowed_dxf_domains;
    std::string task_id;
    std::string request_hash;
    std::string morder_no;
    std::size_t max_bytes = 1024 * 1024;
    std::size_t download_timeout_seconds = 0;
    std::filesystem::path output_path;
    std::filesystem::path error_output_path;
};

std::string trim(const std::string &text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

bool parse_size_t(const std::string &text, std::size_t *value) {
    if (text.empty()) {
        return false;
    }
    char *end = nullptr;
    const auto parsed = std::strtoull(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0') {
        return false;
    }
    *value = static_cast<std::size_t>(parsed);
    return true;
}

std::vector<std::string> parse_csv_domains(const std::string &text) {
    std::vector<std::string> domains;
    std::string token;
    std::istringstream input(text);
    while (std::getline(input, token, ',')) {
        const auto trimmed = trim(token);
        if (!trimmed.empty()) {
            domains.push_back(trimmed);
        }
    }
    return domains;
}

std::string read_all(std::istream &input) {
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

WorkerOptions parse_options(int argc, char **argv) {
    WorkerOptions options;
    std::vector<std::string> lines;

    if (argc > 1) {
        for (int index = 1; index < argc; ++index) {
            const std::string argument = argv[index];
            if (argument == "--output") {
                if (index + 1 < argc) {
                    options.output_path = path_from_utf8(argv[++index]);
                }
                continue;
            }
            if (argument == "--error-output") {
                if (index + 1 < argc) {
                    options.error_output_path = path_from_utf8(argv[++index]);
                }
                continue;
            }
            lines.push_back(argument);
        }
    } else {
        const auto stdin_text = read_all(std::cin);
        std::string line;
        for (char ch : stdin_text) {
            if (ch == '\n') {
                lines.push_back(line);
                line.clear();
            } else if (ch != '\r') {
                line.push_back(ch);
            }
        }
        if (!line.empty()) {
            lines.push_back(line);
        }
    }

    for (const auto &raw_line : lines) {
        const auto line = trim(raw_line);
        if (line.empty()) {
            continue;
        }

        if (line == "url") {
            options.kind = contour::SourceKind::Url;
            continue;
        }
        if (line == "local") {
            options.kind = contour::SourceKind::LocalPath;
            continue;
        }

        const auto separator = line.find('=');
        if (separator == std::string::npos) {
            if (options.location.empty()) {
                options.location = line;
            }
            continue;
        }

        const auto key = trim(line.substr(0, separator));
        const auto value = trim(line.substr(separator + 1));
        if (key == "kind") {
            options.kind = value == "url" ? contour::SourceKind::Url : contour::SourceKind::LocalPath;
        } else if (key == "output_path") {
            options.output_path = path_from_utf8(value);
        } else if (key == "error_output_path") {
            options.error_output_path = path_from_utf8(value);
        } else if (key == "location") {
            options.location = value;
        } else if (key == "authorized_url") {
            options.authorized_url = value;
        } else if (key == "canonical_path") {
            options.canonical_path = value;
        } else if (key == "allowed_dxf_domains") {
            options.allowed_dxf_domains = parse_csv_domains(value);
        } else if (key == "task_id") {
            options.task_id = value;
        } else if (key == "request_hash") {
            options.request_hash = value;
        } else if (key == "morder_no") {
            options.morder_no = value;
        } else if (key == "max_bytes") {
            std::size_t parsed = 0;
            if (parse_size_t(value, &parsed)) {
                options.max_bytes = parsed;
            }
        } else if (key == "download_timeout_seconds") {
            std::size_t parsed = 0;
            if (parse_size_t(value, &parsed)) {
                options.download_timeout_seconds = parsed;
            }
        }
    }

    return options;
}

bool parse_persistent_block(const std::vector<std::string> &lines, WorkerOptions *options, bool *shutdown_requested) {
    *shutdown_requested = false;
    *options = WorkerOptions{};

    for (const auto &raw_line : lines) {
        const auto line = trim(raw_line);
        if (line.empty()) {
            continue;
        }

        const auto separator = line.find('=');
        if (separator == std::string::npos) {
            continue;
        }

        const auto key = trim(line.substr(0, separator));
        const auto value = trim(line.substr(separator + 1));
        if (key == "command") {
            if (value == "shutdown") {
                *shutdown_requested = true;
                return true;
            }
            continue;
        }
    }

    for (const auto &line : lines) {
        const auto separator = line.find('=');
        if (separator == std::string::npos) {
            continue;
        }
        const auto key = trim(line.substr(0, separator));
        const auto value = trim(line.substr(separator + 1));
        if (key == "kind") {
            options->kind = value == "url" ? contour::SourceKind::Url : contour::SourceKind::LocalPath;
        } else if (key == "output_path") {
            options->output_path = path_from_utf8(value);
        } else if (key == "error_output_path") {
            options->error_output_path = path_from_utf8(value);
        } else if (key == "location") {
            options->location = value;
        } else if (key == "authorized_url") {
            options->authorized_url = value;
        } else if (key == "canonical_path") {
            options->canonical_path = value;
        } else if (key == "allowed_dxf_domains") {
            options->allowed_dxf_domains = parse_csv_domains(value);
        } else if (key == "task_id") {
            options->task_id = value;
        } else if (key == "request_hash") {
            options->request_hash = value;
        } else if (key == "morder_no") {
            options->morder_no = value;
        } else if (key == "max_bytes") {
            std::size_t parsed = 0;
            if (parse_size_t(value, &parsed)) {
                options->max_bytes = parsed;
            }
        } else if (key == "download_timeout_seconds") {
            std::size_t parsed = 0;
            if (parse_size_t(value, &parsed)) {
                options->download_timeout_seconds = parsed;
            }
        }
    }

    return true;
}

int run_single_task(WorkerOptions options, const std::filesystem::path &program_path) {
    if (options.location.empty()) {
        const std::string message = "usage: contour_worker [location|kind=local|url] [location] [max_bytes=...] [download_timeout_seconds=...]\n";
        std::cerr << message;
        common::log_json(common::logger_or_default("contour"), spdlog::level::err,
            {"msg", common::json_string("contour_worker_usage_error")});
        std::string output_error;
        write_optional_output(options.error_output_path, message, &output_error);
        return 1;
    }

    const auto config_path = common::resolve_server_config_path(program_path);
    const auto config_load = common::load_server_config(config_path);
    if (!config_load.error.empty()) {
        const std::string message = "failed to load contour config: " + config_load.error + '\n';
        std::cerr << message;
        common::log_json(common::logger_or_default("contour"), spdlog::level::err,
            {"msg", common::json_string("contour_config_load_failed")},
            {"path", common::json_string(config_path.string())},
            {"reason", common::json_string(config_load.error)});
        std::string output_error;
        write_optional_output(options.error_output_path, message, &output_error);
        return 1;
    }
    if (options.download_timeout_seconds == 0) {
        options.download_timeout_seconds = config_load.config.contour.download_timeout_seconds;
    }

    contour::DxfAccessDescriptor descriptor;
    descriptor.kind = options.kind;
    descriptor.location = options.location;
    descriptor.authorized_url = options.authorized_url;
    descriptor.canonical_path = options.canonical_path;
    descriptor.allowed_dxf_domains = options.allowed_dxf_domains.empty()
        ? config_load.config.contour.allowed_dxf_domains
        : options.allowed_dxf_domains;
    descriptor.https_download_enabled = config_load.config.contour.https_download_enabled;
    descriptor.https_ca_cert_path = config_load.config.contour.https_ca_cert_path;
    descriptor.task_id = options.task_id;
    descriptor.request_hash = options.request_hash;
    descriptor.morder_no = options.morder_no;
    descriptor.max_bytes = options.max_bytes;
    descriptor.download_timeout_seconds = options.download_timeout_seconds;
    if (descriptor.kind == contour::SourceKind::Url && descriptor.authorized_url.empty()) {
        descriptor.authorized_url = options.location;
    }
    if (descriptor.kind == contour::SourceKind::LocalPath && descriptor.canonical_path.empty()) {
        descriptor.canonical_path = options.location;
    }

    common::log_json(common::logger_or_default("contour"), spdlog::level::info,
        {"msg", common::json_string("contour_worker_starting")},
        {"taskId", common::json_string(descriptor.task_id)},
        {"morder_no", common::json_string(descriptor.morder_no)},
        {"sourceKind", common::json_string(descriptor.kind == contour::SourceKind::Url ? "url" : "local")});

    std::string contour_id;
    std::string error;
    const int exit_code = contour::run_contour_worker(descriptor, config_load.config.debug_mode, config_load.config.contour.cache_dir, &contour_id, &error);
    if (exit_code == 0) {
        if (!options.output_path.empty()) {
            std::string output_error;
            if (!write_optional_output(options.output_path, contour_id + '\n', &output_error)) {
                std::cerr << output_error << '\n';
                return 1;
            }
        } else {
            std::cout << contour_id << '\n';
        }
    } else {
        const std::string message = error.empty() ? "contour worker failed\n" : error + '\n';
        if (!options.error_output_path.empty()) {
            std::string output_error;
            if (!write_optional_output(options.error_output_path, message, &output_error)) {
                std::cerr << output_error << '\n';
                return 1;
            }
        } else {
            std::cerr << message;
        }
    }

    return exit_code;
}

int run_persistent_loop(const std::filesystem::path &program_path) {
    std::vector<std::string> block_lines;
    std::string raw_line;
    while (std::getline(std::cin, raw_line)) {
        const auto line = trim(raw_line);
        if (line.empty()) {
            if (block_lines.empty()) {
                continue;
            }

            WorkerOptions options;
            bool shutdown_requested = false;
            parse_persistent_block(block_lines, &options, &shutdown_requested);
            block_lines.clear();
            if (shutdown_requested) {
                return 0;
            }

            const int exit_code = run_single_task(std::move(options), program_path);
            std::cout << "done=" << exit_code << '\n' << std::flush;
            continue;
        }
        block_lines.push_back(raw_line);
    }

    if (!block_lines.empty()) {
        WorkerOptions options;
        bool shutdown_requested = false;
        parse_persistent_block(block_lines, &options, &shutdown_requested);
        if (!shutdown_requested) {
            const int exit_code = run_single_task(std::move(options), program_path);
            std::cout << "done=" << exit_code << '\n' << std::flush;
        }
    }
    return 0;
}

int run_worker_entry(std::vector<std::string> args) {
    common::init_process_logger("contour", "logs/contour.log");
    const auto program_path = args.empty() ? std::filesystem::path{} : path_from_utf8(args.front());
    for (std::size_t index = 1; index < args.size(); ++index) {
        if (args[index] == "--persistent") {
            return run_persistent_loop(program_path);
        }
    }

    std::vector<char *> argv;
    argv.reserve(args.size());
    for (auto &argument : args) {
        argv.push_back(argument.data());
    }
    return run_single_task(parse_options(static_cast<int>(argv.size()), argv.data()), program_path);
}

}  // namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    (void)argc;
    (void)argv;
    return run_worker_entry(current_process_args_utf8());
#else
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int index = 0; index < argc; ++index) {
        args.emplace_back(argv[index]);
    }
    return run_worker_entry(std::move(args));
#endif
}
