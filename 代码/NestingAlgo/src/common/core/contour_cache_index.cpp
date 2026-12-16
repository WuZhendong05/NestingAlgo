#include "contour_cache_index.h"
#include "../logging.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <random>
#include <sstream>
#include <system_error>
#include <thread>

#include "../3rd/nlohmann/json.hpp"

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace common {

namespace {

using Json = nlohmann::json;

// Cross-process index lock retry policy. The lock file lives next to index.json
// (cache_dir/index.lock). Acquisition blocks with bounded retries so a worker
// never hangs forever, but the budget is generous enough to outlast a cleaner
// cycle that is holding the lock while deleting expired entries.
constexpr int kIndexLockMaxAttempts = 300;  // ~30 s at 100 ms
constexpr int kIndexLockBackoffMs = 100;

std::filesystem::path default_index_path(const std::filesystem::path &cache_dir) {
    return cache_dir / "index.json";
}

std::string read_text_file(const std::filesystem::path &path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

unsigned long current_process_id() {
#ifdef _WIN32
    return static_cast<unsigned long>(_getpid());
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

std::filesystem::path make_unique_temp_path(const std::filesystem::path &target) {
    thread_local std::mt19937 rng{std::random_device{}()};
    const auto token = rng();
    return std::filesystem::path(
        target.string() + ".tmp." + std::to_string(current_process_id()) + "." + std::to_string(token));
}

bool write_text_file_atomic(const std::filesystem::path &target, const std::string &content) {
    // Unique temp name (pid + random token) so two concurrent index writers can
    // never collide on the same .tmp file, even before the cross-process lock
    // is in effect. Leftovers are cleaned by the store's orphan-temp purger
    // (pattern matches "*.tmp.<pid>.<token>").
    const auto temp = make_unique_temp_path(target);
    {
        std::ofstream output(temp, std::ios::binary | std::ios::trunc);
        if (!output) {
            return false;
        }
        output << content;
        output.flush();
        if (!output) {
            std::error_code ec;
            std::filesystem::remove(temp, ec);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::remove(target, ec);  // Remove old file if exists
    std::filesystem::rename(temp, target, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        return false;
    }
    return true;
}

}  // namespace

ContourCacheIndex::ContourCacheIndex(std::filesystem::path cache_dir)
    : cache_dir_(std::move(cache_dir)) {}

bool ContourCacheIndex::load() {
    const auto path = index_path();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        entries_.clear();
        return true;
    }

    const auto text = read_text_file(path);
    if (text.empty()) {
        entries_.clear();
        log_json(logger_or_default("contour"), spdlog::level::warn,
            {"msg", json_string("contour_cache_index_missing")},
            {"path", json_string(path.string())});
        return true;
    }

    try {
        const auto root = Json::parse(text);
        if (!root.is_object()) {
            log_json(logger_or_default("contour"), spdlog::level::warn,
                {"msg", json_string("contour_cache_index_parse_failed")},
                {"path", json_string(path.string())});
            entries_.clear();
            return false;
        }

        const auto items = root.find("entries");
        if (items == root.end() || !items->is_array()) {
            entries_.clear();
            return true;
        }

        entries_.clear();
        for (const auto &item : *items) {
            if (!item.is_object()) continue;
            ContourCacheIndexEntry entry;
            entry.dxf_hash = item.value("dxfHash", "");
            entry.file = item.value("file", entry.dxf_hash + ".ctr");
            const auto updated_at_str = item.value("updatedAt", "");
            const auto last_accessed_at_str = item.value("lastAccessedAt", "");
            entry.updated_at = parse_iso8601(updated_at_str);
            entry.last_accessed_at = parse_iso8601(last_accessed_at_str);
            if (last_accessed_at_str.empty() || entry.last_accessed_at == std::chrono::system_clock::time_point{}) {
                entry.last_accessed_at = entry.updated_at;
            }
            if (!entry.dxf_hash.empty()) {
                entries_[entry.dxf_hash] = std::move(entry);
            }
        }
        return true;
    } catch (const std::exception &ex) {
        log_json(logger_or_default("contour"), spdlog::level::warn,
            {"msg", json_string("contour_cache_index_parse_failed")},
            {"path", json_string(path.string())},
            {"reason", json_string(ex.what())});
        entries_.clear();
        return false;
    }
}

bool ContourCacheIndex::save() {
    Json root;
    root["schemaVersion"] = 1;
    root["generatedAt"] = format_iso8601(std::chrono::system_clock::now());

    Json entries_arr = Json::array();
    for (const auto &[key, entry] : entries_) {
        Json item;
        item["dxfHash"] = entry.dxf_hash;
        item["file"] = entry.file;
        item["updatedAt"] = format_iso8601(entry.updated_at);
        item["lastAccessedAt"] = format_iso8601(entry.last_accessed_at);
        entries_arr.push_back(std::move(item));
    }
    root["entries"] = std::move(entries_arr);

    const auto path = index_path();
    std::error_code ec;
    std::filesystem::create_directories(cache_dir_, ec);

    const auto content = root.dump(2);
    if (!write_text_file_atomic(path, content)) {
        log_json(logger_or_default("contour"), spdlog::level::warn,
            {"msg", json_string("contour_cache_index_update_failed")},
            {"path", json_string(path.string())},
            {"reason", json_string("atomic write failed")});
        return false;
    }
    return true;
}

bool ContourCacheIndex::run_locked(
    bool persist_after,
    const std::function<bool(const std::unordered_map<std::string, ContourCacheIndexEntry> &previous)> &fn) {
    if (lock_held_) {
        // This instance already holds the lock (cleaner cycle). Apply the
        // mutation in memory only; the caller owns persistence (final save()).
        return fn(entries_);
    }
    if (!acquire_lock()) {
        return false;
    }
    // RAII release so the lock is never leaked if fn()/save() throws.
    struct LockRelease {
        ContourCacheIndex *self;
        ~LockRelease() { self->release_lock(); }
    } release{this};
    // Snapshot the current in-memory state. load() below refreshes entries_
    // from disk, whose ISO-8601 timestamps are second-precision and would
    // otherwise truncate the full-precision in-memory values. The snapshot is
    // handed to fn so partial mutations (touch_entry) can preserve the values
    // they do not modify; and if fn turns out to be a no-op (returns false,
    // e.g. restore_entry hitting an existing entry), the reload is rolled back.
    auto previous = entries_;
    load();
    const bool fn_ok = fn(previous);
    if (persist_after && fn_ok) {
        save();
    } else if (!fn_ok) {
        entries_ = std::move(previous);
    }
    return fn_ok;
}

bool ContourCacheIndex::lock() {
    if (lock_held_) {
        return true;
    }
    if (!acquire_lock()) {
        return false;
    }
    lock_held_ = true;
    return true;
}

void ContourCacheIndex::unlock() {
    if (!lock_held_) {
        return;
    }
    release_lock();
    lock_held_ = false;
}

std::filesystem::path ContourCacheIndex::lock_path() const {
    return cache_dir_ / "index.lock";
}

bool ContourCacheIndex::acquire_lock() {
#ifdef _WIN32
    // Open (create if needed) with share read/write so every process can open
    // the same lock file; byte-range LockFileEx does the mutual exclusion.
    const HANDLE handle = CreateFileW(
        lock_path().c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        log_json(logger_or_default("contour"), spdlog::level::warn,
            {"msg", json_string("contour_cache_index_lock_open_failed")},
            {"path", json_string(lock_path().string())},
            {"reason", json_string("CreateFileW failed")});
        return false;
    }

    OVERLAPPED overlapped{};
    for (int attempt = 0; attempt < kIndexLockMaxAttempts; ++attempt) {
        if (LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                       0, 1, 0, &overlapped)) {
            lock_handle_ = handle;
            return true;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_LOCK_VIOLATION) {
            CloseHandle(handle);
            log_json(logger_or_default("contour"), spdlog::level::warn,
                {"msg", json_string("contour_cache_index_lock_failed")},
                {"path", json_string(lock_path().string())},
                {"reason", json_string("LockFileEx failed")},
                {"os_error_code", json_value(static_cast<unsigned long>(error))});
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kIndexLockBackoffMs));
    }
    CloseHandle(handle);
    log_json(logger_or_default("contour"), spdlog::level::warn,
        {"msg", json_string("contour_cache_index_lock_timeout")},
        {"path", json_string(lock_path().string())},
        {"reason", json_string("timed out waiting for cross-process lock")});
    return false;
#else
    const int fd = ::open(lock_path().c_str(), O_CREAT | O_RDWR, 0644);
    if (fd < 0) {
        log_json(logger_or_default("contour"), spdlog::level::warn,
            {"msg", json_string("contour_cache_index_lock_open_failed")},
            {"path", json_string(lock_path().string())},
            {"reason", json_string("open failed")});
        return false;
    }

    for (int attempt = 0; attempt < kIndexLockMaxAttempts; ++attempt) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            lock_fd_ = fd;
            return true;
        }
        if (errno != EWOULDBLOCK && errno != EINTR) {
            ::close(fd);
            log_json(logger_or_default("contour"), spdlog::level::warn,
                {"msg", json_string("contour_cache_index_lock_failed")},
                {"path", json_string(lock_path().string())},
                {"reason", json_string("flock failed")},
                {"os_error_code", json_value(errno)});
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kIndexLockBackoffMs));
    }
    ::close(fd);
    log_json(logger_or_default("contour"), spdlog::level::warn,
        {"msg", json_string("contour_cache_index_lock_timeout")},
        {"path", json_string(lock_path().string())},
        {"reason", json_string("timed out waiting for cross-process lock")});
    return false;
#endif
}

void ContourCacheIndex::release_lock() {
#ifdef _WIN32
    if (lock_handle_ != nullptr) {
        OVERLAPPED overlapped{};
        UnlockFileEx(lock_handle_, 0, 1, 0, &overlapped);
        CloseHandle(lock_handle_);
        lock_handle_ = nullptr;
    }
#else
    if (lock_fd_ >= 0) {
        ::flock(lock_fd_, LOCK_UN);
        ::close(lock_fd_);
        lock_fd_ = -1;
    }
#endif
}

void ContourCacheIndex::upsert_entry(const std::string &dxf_hash) {
    run_locked(true, [this, &dxf_hash](const auto &) -> bool {
        const auto now = std::chrono::system_clock::now();
        auto it = entries_.find(dxf_hash);
        if (it != entries_.end()) {
            it->second.updated_at = now;
            it->second.last_accessed_at = now;
        } else {
            ContourCacheIndexEntry entry;
            entry.dxf_hash = dxf_hash;
            entry.file = dxf_hash + ".ctr";
            entry.updated_at = now;
            entry.last_accessed_at = now;
            entries_[dxf_hash] = std::move(entry);
        }
        return true;
    });
}

bool ContourCacheIndex::restore_entry(const ContourCacheIndexEntry &original_entry) {
    return run_locked(true, [this, &original_entry](const auto &) -> bool {
        auto it = entries_.find(original_entry.dxf_hash);
        if (it != entries_.end()) {
            // An entry already exists — do not overwrite (the entry may have been
            // re-created by a concurrent put or touch). Log and skip.
            log_json(logger_or_default("contour"), spdlog::level::warn,
                {"msg", json_string("contour_cache_index_restore_skipped")},
                {"dxfHash", json_string(original_entry.dxf_hash)});
            return false;
        }
        entries_[original_entry.dxf_hash] = original_entry;
        return true;
    });
}

bool ContourCacheIndex::touch_entry(const std::string &dxf_hash, bool save_on_update) {
    return run_locked(save_on_update, [this, &dxf_hash](const auto &previous) -> bool {
        auto it = entries_.find(dxf_hash);
        if (it == entries_.end()) {
            return false;
        }
        // A cache hit must not change updatedAt. load() inside run_locked
        // refreshed updated_at from disk at second precision; restore the
        // full-precision value we had in memory before the reload.
        const auto prev_it = previous.find(dxf_hash);
        if (prev_it != previous.end()) {
            it->second.updated_at = prev_it->second.updated_at;
        }
        it->second.last_accessed_at = std::chrono::system_clock::now();
        return true;
    });
}

bool ContourCacheIndex::remove_entry(const std::string &dxf_hash) {
    return run_locked(true, [this, &dxf_hash](const auto &) -> bool {
        auto it = entries_.find(dxf_hash);
        if (it == entries_.end()) {
            return false;
        }
        entries_.erase(it);
        return true;
    });
}

std::optional<ContourCacheIndexEntry> ContourCacheIndex::find(const std::string &dxf_hash) const {
    auto it = entries_.find(dxf_hash);
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return it->second;
}

const std::unordered_map<std::string, ContourCacheIndexEntry> &ContourCacheIndex::entries() const {
    return entries_;
}

std::vector<std::string> ContourCacheIndex::find_expired(
    std::chrono::duration<double, std::ratio<3600>> expire_hours,
    const std::unordered_set<std::string> &pinned_ids) const {
    const auto now = std::chrono::system_clock::now();
    // Convert fractional hours to an integral-representation duration so the
    // time_point subtraction below compiles and keeps minute-level precision.
    const auto expire_threshold = now - std::chrono::duration_cast<std::chrono::milliseconds>(expire_hours);

    std::vector<std::string> expired;
    for (const auto &[key, entry] : entries_) {
        if (pinned_ids.count(key) > 0) {
            continue;
        }
        if (entry.last_accessed_at < expire_threshold) {
            expired.push_back(key);
        }
    }
    return expired;
}

std::filesystem::path ContourCacheIndex::index_path() const {
    return default_index_path(cache_dir_);
}

std::chrono::system_clock::time_point ContourCacheIndex::parse_iso8601(const std::string &text) {
    if (text.empty()) {
        return {};
    }
    try {
        std::istringstream ss(text);
        int year, month, day, hour, min, sec;
        char sep1, sep2, sep3;
        ss >> year >> sep1 >> month >> sep2 >> day >> sep3 >> hour;
        char colon;
        ss >> colon >> min >> colon >> sec;

        if (ss.fail() || sep1 != '-' || sep2 != '-' || sep3 != 'T' || colon != ':') {
            return {};
        }

        if (ss.peek() == '.') {
            char dot;
            ss >> dot;
            int frac;
            ss >> frac;
        }

        int tz_hour = 0, tz_min = 0;
        char tz_sign = '+';
        if (ss.peek() == 'Z') {
            ss.get();
        } else if (ss.peek() == '+' || ss.peek() == '-') {
            tz_sign = static_cast<char>(ss.get());
            ss >> tz_hour;
            if (ss.peek() == ':') {
                char tz_colon;
                ss >> tz_colon >> tz_min;
            }
            if (tz_sign == '-') {
                tz_hour = -tz_hour;
                tz_min = -tz_min;
            }
        }

        const auto offset_seconds = tz_hour * 3600 + tz_min * 60;

        // Convert calendar date to epoch seconds using cumulative day counts
        // instead of approximate month lengths (old: month * 2678400 assumed 31-day months).
        static const int days_before_month[] = {
            0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334
        };
        const bool is_leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
        const int leap_day = (month > 2 && is_leap) ? 1 : 0;
        const auto day_of_year = days_before_month[month - 1] + (day - 1) + leap_day;

        // Compute days since 1970-01-01
        const auto years_from_epoch = year - 1970;
        const auto leap_years_before = (years_from_epoch > 0)
            ? (years_from_epoch - 1) / 4 - (years_from_epoch - 1) / 100 + (years_from_epoch - 1) / 400 + 1
            : 0;
        // Note: leap_years_before counts leap years in [1970, year-1]
        // For negative years_from_epoch, leap years in [year, 1969]
        long long days_since_epoch;
        if (years_from_epoch >= 0) {
            days_since_epoch = years_from_epoch * 365LL + leap_years_before + day_of_year;
        } else {
            // For dates before 1970, compute backwards
            const auto neg_years = -years_from_epoch;
            const auto leap_years_in_range = neg_years / 4 - neg_years / 100 + neg_years / 400;
            days_since_epoch = -(neg_years * 365LL + leap_years_in_range) + day_of_year;
        }

        const auto utc_sec = static_cast<long long>(
            days_since_epoch * 86400LL +
            hour * 3600LL + min * 60LL + sec - offset_seconds);

        return std::chrono::system_clock::from_time_t(static_cast<time_t>(utc_sec));
    } catch (...) {
        return {};
    }
}

std::string ContourCacheIndex::format_iso8601(std::chrono::system_clock::time_point tp) {
    const auto time_t_val = std::chrono::system_clock::to_time_t(tp);
    struct tm tm_buf {};
#ifdef _WIN32
    gmtime_s(&tm_buf, &time_t_val);
#else
    gmtime_r(&time_t_val, &tm_buf);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
        tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
        tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return std::string(buf);
}

}  // namespace common
