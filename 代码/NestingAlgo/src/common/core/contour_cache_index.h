#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace common {

/// A single entry in the contour cache index (index.json).
struct ContourCacheIndexEntry {
    std::string dxf_hash;          // SHA-256 of the DXF source text (also the contour_id)
    std::string file;              // Relative filename, e.g. "<hash>.ctr"
    std::chrono::system_clock::time_point updated_at;
    std::chrono::system_clock::time_point last_accessed_at;
};

/// Manages the contour/index.json file for LRU-based cache expiration.
///
/// The index maps dxfHash -> metadata including updatedAt and lastAccessedAt.
/// lastAccessedAt is the sole reference time for LRU expiration; file system
/// mtime/ctime/birthtime must NOT be used as substitutes (see contour_design.md §7.2.1).
///
/// All writes to index.json follow the atomic write pattern (tmp + rename)
/// consistent with contour_design.md §7.3.
class ContourCacheIndex {
public:
    explicit ContourCacheIndex(std::filesystem::path cache_dir);

    /// Load index.json from disk. Returns true if the file was successfully
    /// loaded (or if the file did not exist, which is treated as an empty index).
    /// Returns false if the file exists but could not be parsed.
    bool load();

    /// Persist the current index state to index.json using atomic write.
    /// Returns true on success, false on write failure.
    /// On failure, logs contour_cache_index_update_failed.
    bool save();

    /// Add or update an entry. updatedAt and lastAccessedAt are both set to now.
    /// Call this after a successful put().
    /// For existing entries, both updatedAt and lastAccessedAt are refreshed.
    void upsert_entry(const std::string &dxf_hash);

    /// Restore a previously removed entry with its original timestamps.
    /// Used for rollback when .ctr file deletion fails during cleanup.
    /// Returns true if the entry was restored, false if an entry with the
    /// same dxf_hash already exists (no overwrite).
    bool restore_entry(const ContourCacheIndexEntry &original_entry);

    /// Update lastAccessedAt for an existing entry to now.
    /// Returns true if the entry was found and updated, false if not found.
    /// If save_on_update is true, automatically persists the index after the update.
    bool touch_entry(const std::string &dxf_hash, bool save_on_update = true);

    /// Remove an entry from the index. Does NOT delete the .ctr file.
    /// Call this before deleting the .ctr file (per §7.2 rule 3).
    /// Returns true if the entry existed and was removed.
    bool remove_entry(const std::string &dxf_hash);

    /// Look up an entry by dxf_hash. Returns nullopt if not found.
    std::optional<ContourCacheIndexEntry> find(const std::string &dxf_hash) const;

    /// Return all entries in the index.
    const std::unordered_map<std::string, ContourCacheIndexEntry> &entries() const;

    /// Find entries that have expired (lastAccessedAt + expire_hours < now)
    /// and are NOT in the pinned set.
    /// pinned_ids is a set of contour_ids that are currently pinned by active tasks.
    std::vector<std::string> find_expired(
        std::chrono::duration<double, std::ratio<3600>> expire_hours,
        const std::unordered_set<std::string> &pinned_ids) const;

    /// Get the index.json file path.
    std::filesystem::path index_path() const;

    /// Acquire the cross-process lock that serializes index.json read-modify-write.
    /// Blocks with bounded retries (approximately 30 s) until the lock is
    /// available. Nested calls on the same instance are no-ops.
    /// Returns true when the lock is held by this instance.
    bool lock();

    /// Release the lock acquired by lock(). Safe to call when not held.
    void unlock();

    /// RAII guard that acquires the lock on construction and releases it on
    /// destruction. Used by the cleaner to hold the lock across a whole cleanup
    /// cycle so that every read-modify-write on index.json is serialized.
    class LockGuard {
    public:
        explicit LockGuard(ContourCacheIndex &index) : index_(index), locked_(index_.lock()) {}
        ~LockGuard() { index_.unlock(); }
        LockGuard(const LockGuard &) = delete;
        LockGuard &operator=(const LockGuard &) = delete;
        bool locked() const { return locked_; }

    private:
        ContourCacheIndex &index_;
        bool locked_;
    };

private:
    std::filesystem::path cache_dir_;
    std::unordered_map<std::string, ContourCacheIndexEntry> entries_;
    bool lock_held_ = false;
#ifdef _WIN32
    void *lock_handle_ = nullptr;  // HANDLE returned by CreateFileW
#else
    int lock_fd_ = -1;             // fd returned by ::open
#endif

    std::filesystem::path lock_path() const;
    bool acquire_lock();
    void release_lock();

    /// Run an in-memory mutation under the cross-process lock.
    /// If this instance already holds the lock (cleaner path), fn runs directly
    /// (with the current entries_ passed as the "previous" snapshot) and the
    /// caller owns persistence. Otherwise the lock is acquired, entries_ is
    /// refreshed from disk first (so the mutation is applied on top of the
    /// latest persisted state rather than a stale snapshot), and — when
    /// persist_after is true and fn returns true — the result is saved before
    /// releasing the lock. `previous` is the entries_ snapshot captured before
    /// the reload; mutations that only partially refresh timestamps (e.g.
    /// touch_entry) use it to avoid disturbing full-precision values. If fn
    /// returns false (no-op mutation), the reloaded state is rolled back to
    /// `previous`. Returns the value returned by fn (false on lock failure).
    bool run_locked(
        bool persist_after,
        const std::function<bool(const std::unordered_map<std::string, ContourCacheIndexEntry> &previous)> &fn);

    /// Parse an ISO 8601 timestamp string into system_clock::time_point.
    static std::chrono::system_clock::time_point parse_iso8601(const std::string &text);

    /// Format a system_clock::time_point into ISO 8601 string.
    static std::string format_iso8601(std::chrono::system_clock::time_point tp);
};

}  // namespace common
