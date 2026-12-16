#pragma once

#include <spdlog/logger.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/spdlog.h>

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <system_error>
#include <utility>
#include <vector>

namespace common {

inline constexpr std::size_t kLogRotationMaxFileSizeBytes = 30UL * 1024 * 1024;
inline constexpr std::size_t kLogRotationMaxFiles = 6;

inline std::mutex &logger_registry_mutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::map<std::string, std::shared_ptr<spdlog::logger>> &logger_registry() {
    static std::map<std::string, std::shared_ptr<spdlog::logger>> registry;
    return registry;
}

using LogMirrorCallback = std::function<void(spdlog::level::level_enum, std::string_view)>;

inline std::map<std::string, LogMirrorCallback> &log_mirror_registry() {
    static std::map<std::string, LogMirrorCallback> registry;
    return registry;
}

inline std::string json_string(std::string_view text) {
    return nlohmann::json(std::string(text)).dump();
}

template <typename T>
inline std::string json_value(T value) {
    if constexpr (std::is_same_v<T, bool>) {
        return nlohmann::json(value).dump();
    } else if constexpr (std::is_integral_v<T> || std::is_floating_point_v<T>) {
        return nlohmann::json(value).dump();
    } else {
        return nlohmann::json(value).dump();
    }
}

inline std::string json_object(std::initializer_list<std::pair<std::string, std::string>> fields) {
    nlohmann::ordered_json object = nlohmann::ordered_json::object();
    for (const auto &field : fields) {
        object[field.first] = nlohmann::ordered_json::parse(field.second, nullptr, false);
    }
    return object.dump();
}

inline void init_logger(
    const std::string &name,
    const std::string &log_path,
    spdlog::level::level_enum level = spdlog::level::info,
    bool enable_console = true,
    spdlog::level::level_enum flush_level = spdlog::level::warn,
    bool enable_rotation = true) {
    const auto log_dir = std::filesystem::path(log_path).parent_path();
    if (!log_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(log_dir, ec);
    }

    std::vector<spdlog::sink_ptr> sinks;
    if (enable_console) {
        auto console = std::make_shared<spdlog::sinks::stdout_sink_mt>();
        sinks.push_back(std::move(console));
    }
    if (!log_path.empty()) {
        if (enable_rotation) {
            sinks.push_back(std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                log_path, kLogRotationMaxFileSizeBytes, kLogRotationMaxFiles));
        } else {
            sinks.push_back(std::make_shared<spdlog::sinks::basic_file_sink_mt>(log_path));
        }
    }
    auto logger = std::make_shared<spdlog::logger>(name, sinks.begin(), sinks.end());
    logger->set_level(level);
    logger->flush_on(flush_level);
    logger->set_pattern(R"({"%Y-%m-%dT%H:%M:%S.%f%z","level":"%l","logger":"%n","msg":%v})");

    std::lock_guard<std::mutex> lock(logger_registry_mutex());
    auto &registry = logger_registry();
    const auto existing = registry.find(name);
    if (existing != registry.end()) {
        existing->second->flush();
        if (spdlog::default_logger() == existing->second) {
            spdlog::set_default_logger(logger);
        }
        registry.erase(existing);
    } else if (spdlog::default_logger() == nullptr) {
        spdlog::set_default_logger(logger);
    }
    registry[name] = logger;
}

inline void init_process_logger(
    const std::string &name,
    const std::string &log_path,
    spdlog::level::level_enum level = spdlog::level::info,
    bool enable_console = false,
    spdlog::level::level_enum flush_level = spdlog::level::warn,
    bool enable_rotation = true) {
    init_logger(name, log_path, level, enable_console, flush_level, enable_rotation);
    std::lock_guard<std::mutex> lock(logger_registry_mutex());
    const auto found = logger_registry().find(name);
    if (found != logger_registry().end()) {
        spdlog::set_default_logger(found->second);
    }
}

inline void set_log_mirror(const std::string &name, LogMirrorCallback callback) {
    std::lock_guard<std::mutex> lock(logger_registry_mutex());
    auto &registry = log_mirror_registry();
    if (callback) {
        registry[name] = std::move(callback);
    } else {
        registry.erase(name);
    }
}

inline spdlog::logger *logger_or_default(const char *name = nullptr) {
    std::lock_guard<std::mutex> lock(logger_registry_mutex());
    if (name != nullptr) {
        const auto found = logger_registry().find(name);
        if (found != logger_registry().end()) {
            return found->second.get();
        }
    }
    return spdlog::default_logger_raw();
}

inline void log_json_impl(spdlog::logger *logger, spdlog::level::level_enum level, std::initializer_list<std::pair<std::string, std::string>> fields) {
    if (logger == nullptr) {
        return;
    }
    try {
        const auto payload = json_object(fields);
        LogMirrorCallback mirror;
        {
            std::lock_guard<std::mutex> lock(logger_registry_mutex());
            const auto found = log_mirror_registry().find(std::string(logger->name()));
            if (found != log_mirror_registry().end()) {
                mirror = found->second;
            }
        }
        logger->log(level, "{}", payload);
        if (mirror) {
            mirror(level, payload);
        }
    } catch (const std::exception &) {
        return;
    } catch (...) {
        return;
    }
}

}  // namespace common

#define log_json(logger, level, ...) log_json_impl(logger, level, {__VA_ARGS__})
