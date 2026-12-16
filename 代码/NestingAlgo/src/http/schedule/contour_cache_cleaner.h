#pragma once

#include "../../common/core/contour_cache_index.h"
#include "../../common/core/server_config.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace http {

/// Periodic contour cache cleaner that runs in the HTTP main process.
///
/// Per contour_design.md §7.2.2, the cleaner:
/// 1. Runs on a timer interval configured by contour.cleanupIntervalHours.
/// 2. Scans contour/index.json for entries where now - lastAccessedAt > cacheExpireHours.
/// 3. Skips entries that are in the activeContourRefs pin set.
/// 4. Deletes expired entries: first removes from index, then deletes .ctr file.
/// 5. On .ctr file deletion failure, rolls back the index entry and logs a warning.
/// 6. Persists the updated index.json using atomic write (tmp + rename).
/// 7. Logs contour_cache_cleanup_completed with expiredCount, pinnedCount, remainingCount.
class ContourCacheCleaner {
public:
    /// Construct the cleaner with the given config.
    /// The cache_dir is resolved from config.contour.cache_dir (or the default).
    explicit ContourCacheCleaner(const common::ContourRuntimeConfig &contour_config);

    ~ContourCacheCleaner();

    /// Start the periodic cleanup thread.
    void start();

    /// Stop the cleanup thread and wait for it to finish.
    void stop();

    /// Add a contour_id to the pin set (called when a task starts using a contour).
    void pin_contour(const std::string &contour_id);

    /// Remove a contour_id from the pin set (called when a task finishes using a contour).
    void unpin_contour(const std::string &contour_id);

    /// Run a single cleanup cycle immediately (for testing or manual trigger).
    /// Returns the number of expired entries that were successfully deleted.
    std::size_t run_cleanup_cycle();

private:
    common::ContourRuntimeConfig contour_config_;
    std::filesystem::path cache_dir_;
    std::chrono::duration<double, std::ratio<3600>> cleanup_interval_;
    std::chrono::duration<double, std::ratio<3600>> expire_hours_;

    std::atomic<bool> running_{false};
    std::thread cleanup_thread_;
    std::mutex pin_mutex_;
    std::unordered_set<std::string> pinned_ids_;
    std::condition_variable stop_cv_;

    void cleanup_loop();
};

}  // namespace http
