#include "contour_cache_cleaner.h"
#include "../../common/logging.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <system_error>

namespace http {

ContourCacheCleaner::ContourCacheCleaner(const common::ContourRuntimeConfig &contour_config)
    : contour_config_(contour_config),
      cleanup_interval_(contour_config.cleanup_interval_hours > 0
          ? std::chrono::duration<double, std::ratio<3600>>(contour_config.cleanup_interval_hours)
          : std::chrono::duration<double, std::ratio<3600>>(6)),
      expire_hours_(contour_config.cache_expire_hours > 0
          ? std::chrono::duration<double, std::ratio<3600>>(contour_config.cache_expire_hours)
          : std::chrono::duration<double, std::ratio<3600>>(72)) {
    // Resolve cache directory
    if (!contour_config.cache_dir.empty()) {
        cache_dir_ = std::filesystem::path(contour_config.cache_dir);
    } else {
        cache_dir_ = common::server_config_detail::current_executable_directory() / "cache" / "contour";
    }
}

ContourCacheCleaner::~ContourCacheCleaner() {
    stop();
}

void ContourCacheCleaner::start() {
    if (running_.exchange(true)) {
        return;  // Already running
    }
    cleanup_thread_ = std::thread(&ContourCacheCleaner::cleanup_loop, this);
    common::log_json(common::logger_or_default("http"), spdlog::level::info,
        {"msg", common::json_string("contour_cache_cleaner_started")},
        {"cacheDir", common::json_string(cache_dir_.string())},
        {"cleanupIntervalHours", common::json_value(cleanup_interval_.count())},
        {"cacheExpireHours", common::json_value(expire_hours_.count())});
}

void ContourCacheCleaner::stop() {
    if (!running_.exchange(false)) {
        return;  // Not running
    }
    stop_cv_.notify_all();
    if (cleanup_thread_.joinable()) {
        cleanup_thread_.join();
    }
    common::log_json(common::logger_or_default("http"), spdlog::level::info,
        {"msg", common::json_string("contour_cache_cleaner_stopped")});
}

void ContourCacheCleaner::pin_contour(const std::string &contour_id) {
    std::lock_guard<std::mutex> lock(pin_mutex_);
    pinned_ids_.insert(contour_id);
}

void ContourCacheCleaner::unpin_contour(const std::string &contour_id) {
    std::lock_guard<std::mutex> lock(pin_mutex_);
    pinned_ids_.erase(contour_id);
}

std::size_t ContourCacheCleaner::run_cleanup_cycle() {
    common::ContourCacheIndex index(cache_dir_);

    // Hold the cross-process index lock for the whole cycle so no worker can
    // write to index.json (upsert/touch/remove) while we are mid-cleanup; the
    // final save() below then reflects every removal we made plus nothing lost.
    common::ContourCacheIndex::LockGuard guard(index);
    if (!guard.locked()) {
        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
            {"msg", common::json_string("contour_cache_index_lock_failed")},
            {"path", common::json_string(index.index_path().string())});
        return 0;
    }

    if (!index.load()) {
        common::log_json(common::logger_or_default("http"), spdlog::level::warn,
            {"msg", common::json_string("contour_cache_index_missing")},
            {"path", common::json_string(index.index_path().string())});
        return 0;
    }

    // Snapshot the current pin set
    std::unordered_set<std::string> current_pins;
    {
        std::lock_guard<std::mutex> lock(pin_mutex_);
        current_pins = pinned_ids_;
    }

    const auto expired_ids = index.find_expired(expire_hours_, current_pins);
    std::size_t expired_count = 0;
    std::size_t pinned_count = 0;

    // Count pinned entries (for logging)
    for (const auto &[key, entry] : index.entries()) {
        if (current_pins.count(key) > 0) {
            ++pinned_count;
        }
    }

    for (const auto &contour_id : expired_ids) {
        // Save the original entry for potential rollback before removing
        const auto original_entry = index.find(contour_id);

        // Step 1: Remove from index first (per §7.2 rule 3)
        index.remove_entry(contour_id);

        // Step 2: Delete the .ctr file
        const auto ctr_path = cache_dir_ / (contour_id + ".ctr");
        std::error_code ec;
        if (!std::filesystem::remove(ctr_path, ec) && ec) {
            // File deletion failed — roll back the index entry with original timestamps
            common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                {"msg", common::json_string("contour_cache_cleanup_file_delete_failed")},
                {"contour_id", common::json_string(contour_id)},
                {"ctr_path", common::json_string(ctr_path.string())},
                {"reason", common::json_string(ec.message())});
            // Re-add the entry to the index with its original timestamps (rollback)
            if (original_entry.has_value()) {
                index.restore_entry(*original_entry);
            } else {
                // Fallback: if we couldn't find the original entry, use upsert_entry
                index.upsert_entry(contour_id);
            }
            continue;
        }

        // Also delete debug SVG sidecar if present
        const auto svg_path = cache_dir_ / (contour_id + ".svg");
        std::filesystem::remove(svg_path, ec);  // Ignore errors for sidecar

        ++expired_count;
    }

    // Persist the updated index
    if (expired_count > 0) {
        if (!index.save()) {
            common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                {"msg", common::json_string("contour_cache_index_update_failed")},
                {"path", common::json_string(index.index_path().string())});
        }
    }

    const auto remaining_count = index.entries().size();
    common::log_json(common::logger_or_default("http"), spdlog::level::info,
        {"msg", common::json_string("contour_cache_cleanup_completed")},
        {"expiredCount", common::json_value(expired_count)},
        {"pinnedCount", common::json_value(pinned_count)},
        {"remainingCount", common::json_value(remaining_count)});

    return expired_count;
}

void ContourCacheCleaner::cleanup_loop() {
    while (running_.load()) {
        // Wait for the cleanup interval, but wake up early if stop() is called
        {
            std::unique_lock<std::mutex> lock(pin_mutex_);
            if (stop_cv_.wait_for(lock, cleanup_interval_, [this] { return !running_.load(); })) {
                break;  // stop() was called
            }
        }

        if (!running_.load()) {
            break;
        }

        try {
            run_cleanup_cycle();
        } catch (const std::exception &ex) {
            common::log_json(common::logger_or_default("http"), spdlog::level::err,
                {"msg", common::json_string("contour_cache_cleanup_exception")},
                {"reason", common::json_string(ex.what())});
        } catch (...) {
            common::log_json(common::logger_or_default("http"), spdlog::level::err,
                {"msg", common::json_string("contour_cache_cleanup_exception")},
                {"reason", common::json_string("unknown exception")});
        }
    }
}

}  // namespace http
