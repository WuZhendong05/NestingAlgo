#include "contour_cache_store.h"

#include "../common/core/contour_cache_reader.h"
#include "../common/core/server_config.hpp"
#include "../common/logging.h"
#include "semantic_contour_utils.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <sstream>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace contour {

namespace {

constexpr int kPersistMaxAttempts = 3;
constexpr int kPersistBackoffMs[kPersistMaxAttempts] = {30, 80, 150};

std::filesystem::path default_cache_dir() {
    return common::server_config_detail::current_executable_directory() / "cache" / "contour";
}

bool is_empty_document(const ContourDocument &document) {
    return document.outer_contours.empty() && document.holes.empty();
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

bool existing_entry_payload_valid(const std::filesystem::path &path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return false;
    }
    const auto payload = read_text_file(path);
    if (payload.empty()) {
        return false;
    }
    const auto document = common::deserialize_cached_contour_document(payload);
    return document.has_value() && !is_empty_document(*document);
}

void log_persist_failure(const std::string &key,
                         int attempt,
                         const char *stage,
                         const std::string &reason,
                         const std::error_code &ec = {}) {
    if (ec) {
        common::log_json(common::logger_or_default("contour"), spdlog::level::err,
            {"msg", common::json_string("contour_cache_write_failed")},
            {"contour_id", common::json_string(key)},
            {"attempt", common::json_value(attempt)},
            {"stage", common::json_string(stage)},
            {"reason", common::json_string(reason)},
            {"os_error", common::json_string(ec.message())},
            {"os_error_code", common::json_value(ec.value())});
        return;
    }
    common::log_json(common::logger_or_default("contour"), spdlog::level::err,
        {"msg", common::json_string("contour_cache_write_failed")},
        {"contour_id", common::json_string(key)},
        {"attempt", common::json_value(attempt)},
        {"stage", common::json_string(stage)},
        {"reason", common::json_string(reason)});
}

bool is_orphan_temp_path(const std::filesystem::path &path) {
    // Classic fixed temps: *.tmp
    // Unique temps: <target>.tmp.<pid>.<token>
    // e.g. key.ctr.tmp.1234.5678, key.svg.tmp.1234.5678, key.sem.json.tmp.1234.5678
    if (path.extension() == ".tmp") {
        return true;
    }
    const auto name = path.filename().string();
    return name.find(".ctr.tmp.") != std::string::npos ||
           name.find(".svg.tmp.") != std::string::npos ||
           name.find(".json.tmp.") != std::string::npos;
}

void sleep_persist_backoff(int attempt) {
    if (attempt < 1 || attempt > kPersistMaxAttempts) {
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(kPersistBackoffMs[attempt - 1]));
}

std::string svg_escape(std::string_view text) {
    std::string escaped;
    escaped.reserve(text.size());
    for (const char ch : text) {
        switch (ch) {
            case '&': escaped += "&amp;"; break;
            case '<': escaped += "&lt;"; break;
            case '>': escaped += "&gt;"; break;
            case '"': escaped += "&quot;"; break;
            case '\'': escaped += "&apos;"; break;
            default: escaped.push_back(ch); break;
        }
    }
    return escaped;
}

struct Bounds {
    double min_x = std::numeric_limits<double>::infinity();
    double min_y = std::numeric_limits<double>::infinity();
    double max_x = -std::numeric_limits<double>::infinity();
    double max_y = -std::numeric_limits<double>::infinity();

    bool valid() const {
        return min_x <= max_x && min_y <= max_y;
    }
};

void extend_bounds(Bounds *bounds, const Polyline &polyline) {
    for (const auto &point : polyline.vertices) {
        bounds->min_x = std::min(bounds->min_x, point.x);
        bounds->min_y = std::min(bounds->min_y, point.y);
        bounds->max_x = std::max(bounds->max_x, point.x);
        bounds->max_y = std::max(bounds->max_y, point.y);
    }
}

void extend_bounds(Bounds *bounds, const std::vector<ParsedContourPath> &paths) {
    for (const auto &path : paths) {
        extend_bounds(bounds, path.polyline);
    }
}

std::string polyline_to_svg_path(const Polyline &polyline, const Bounds &bounds, double padding) {
    if (polyline.vertices.empty()) {
        return {};
    }
    std::ostringstream out;
    for (std::size_t index = 0; index < polyline.vertices.size(); ++index) {
        const auto &point = polyline.vertices[index];
        const double x = point.x - bounds.min_x + padding;
        const double y = bounds.max_y - point.y + padding;
        out << (index == 0 ? 'M' : 'L') << x << ' ' << y << ' ';
    }
    if (polyline.vertices.size() > 2 &&
        semantic_contour::same_point(polyline.vertices.front(), polyline.vertices.back())) {
        out << 'Z';
    }
    return out.str();
}

std::string build_debug_svg(const std::string &contour_id, const ContourDocument &document) {
    Bounds bounds;
    for (const auto &outer : document.outer_contours) {
        extend_bounds(&bounds, outer);
    }
    for (const auto &hole : document.holes) {
        extend_bounds(&bounds, hole);
    }
    if (!bounds.valid()) {
        return {};
    }

    constexpr double kPadding = 10.0;
    const double width = std::max(20.0, bounds.max_x - bounds.min_x + kPadding * 2.0);
    const double height = std::max(20.0, bounds.max_y - bounds.min_y + kPadding * 2.0);

    std::ostringstream combined_path;
    for (const auto &outer : document.outer_contours) {
        combined_path << polyline_to_svg_path(outer, bounds, kPadding) << ' ';
    }
    for (const auto &hole : document.holes) {
        combined_path << polyline_to_svg_path(hole, bounds, kPadding) << ' ';
    }

    std::ostringstream out;
    out << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << width
        << "\" height=\"" << height << "\" viewBox=\"0 0 " << width << ' ' << height << "\">\n";
    out << "  <title>" << svg_escape(contour_id) << "</title>\n";
    out << "  <rect x=\"0\" y=\"0\" width=\"100%\" height=\"100%\" fill=\"#ffffff\"/>\n";
    out << "  <path d=\"" << combined_path.str() << "\" fill=\"#dbeafe\" stroke=\"#1d4ed8\" stroke-width=\"1.25\" fill-rule=\"evenodd\"/>\n";
    for (const auto &hole : document.holes) {
        const auto hole_path = polyline_to_svg_path(hole, bounds, kPadding);
        if (!hole_path.empty()) {
            out << "  <path d=\"" << hole_path << "\" fill=\"none\" stroke=\"#dc2626\" stroke-width=\"1\"/>\n";
        }
    }
    out << "  <text x=\"10\" y=\"18\" font-size=\"12\" fill=\"#111827\">contour="
        << svg_escape(contour_id) << " outer=" << document.outer_contours.size() << " holes=" << document.holes.size() << "</text>\n";
    out << "</svg>\n";
    return out.str();
}

std::string build_raw_debug_svg(const std::string &contour_id, const std::vector<ParsedContourPath> &paths) {
    Bounds bounds;
    extend_bounds(&bounds, paths);
    if (!bounds.valid()) {
        return {};
    }

    constexpr double kPadding = 10.0;
    const double width = std::max(20.0, bounds.max_x - bounds.min_x + kPadding * 2.0);
    const double height = std::max(20.0, bounds.max_y - bounds.min_y + kPadding * 2.0);

    std::ostringstream out;
    out << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << width
        << "\" height=\"" << height << "\" viewBox=\"0 0 " << width << ' ' << height << "\">\n";
    out << "  <title>" << svg_escape(contour_id) << "</title>\n";
    out << "  <rect x=\"0\" y=\"0\" width=\"100%\" height=\"100%\" fill=\"#ffffff\"/>\n";
    for (const auto &path : paths) {
        const auto svg_path = polyline_to_svg_path(path.polyline, bounds, kPadding);
        if (svg_path.empty()) {
            continue;
        }
        out << "  <path d=\"" << svg_path << "\" fill=\"none\" stroke=\"#1d4ed8\" stroke-width=\"1\"/>\n";
    }
    out << "  <text x=\"10\" y=\"18\" font-size=\"12\" fill=\"#111827\">contour="
        << svg_escape(contour_id) << " paths=" << paths.size() << "</text>\n";
    out << "</svg>\n";
    return out.str();
}

}  // namespace

ContourCacheStore::ContourCacheStore() : ContourCacheStore(default_cache_dir(), false) {}

ContourCacheStore::ContourCacheStore(std::filesystem::path cache_dir) : ContourCacheStore(std::move(cache_dir), false) {}

ContourCacheStore::ContourCacheStore(std::filesystem::path cache_dir, bool debug_mode)
    : cache_dir_(std::move(cache_dir)), debug_mode_(debug_mode), index_(cache_dir_) {
    std::error_code ec;
    std::filesystem::create_directories(cache_dir_, ec);

    // Load the cache index from index.json
    if (!index_.load()) {
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("contour_cache_index_load_failed")},
            {"path", common::json_string(index_.index_path().string())});
    }

    // Purge orphan temp files left by processes that crashed mid-write.
    // Matches classic *.tmp and unique *.tmp.<pid>.<token> names.
    if (std::filesystem::is_directory(cache_dir_, ec) && !ec) {
        for (const auto &entry : std::filesystem::directory_iterator(cache_dir_, ec)) {
            if (ec) break;
            const auto &p = entry.path();
            std::error_code type_ec;
            if (!entry.is_regular_file(type_ec) || type_ec) {
                continue;
            }
            if (is_orphan_temp_path(p)) {
                std::error_code remove_ec;
                std::filesystem::remove(p, remove_ec);
                if (!remove_ec) {
                    common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
                        {"msg", common::json_string("contour_cache_orphan_tmp_removed")},
                        {"path", common::json_string(p.string())});
                }
            }
        }
    }
}

std::string ContourCacheStore::put(const std::string &source_text, const ContourDocument &document) {
    return put(source_text, document, nullptr);
}

std::string ContourCacheStore::put(const std::string &source_text, const ContourDocument &document, const std::vector<ParsedContourPath> *raw_paths) {
    const auto key = sha256_hex(source_text);
    const auto payload = serialize_compact_contour(document);
    if (!persist_entry(key, payload)) {
        return {};
    }

    cache_[key] = payload;
    // Update index: both updatedAt and lastAccessedAt set to now
    index_.upsert_entry(key);

    if (debug_mode_ && !persist_debug_svg(key, document, raw_paths)) {
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("contour_debug_svg_write_failed")},
            {"contour_id", common::json_string(key)});
    }
    common::log_json(common::logger_or_default("contour"), spdlog::level::info,
        {"msg", common::json_string("contour_cache_written")},
        {"contour_id", common::json_string(key)},
        {"bytes", common::json_value(payload.size())});
    return key;
}

std::optional<ContourDocument> ContourCacheStore::load(const std::string &source_text) const {
    return load_by_id(sha256_hex(source_text));
}

std::optional<ContourDocument> ContourCacheStore::load_by_id(const std::string &contour_id) const {
    const auto key = contour_id;
    const auto it = cache_.find(key);
    if (it == cache_.end()) {
        const auto path = entry_path(key);
        std::error_code ec;
        if (!std::filesystem::exists(path, ec) || ec) {
            common::log_json(common::logger_or_default("contour"), spdlog::level::debug,
                {"msg", common::json_string("contour_cache_miss")},
                {"contour_id", common::json_string(key)});
            return std::nullopt;
        }
        const auto payload = read_text_file(path);
        if (payload.empty()) {
            // Remove the invalid .ctr file and its index entry.
            std::filesystem::remove(path, ec);
            cache_.erase(key);
            index_.remove_entry(key);
            common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
                {"msg", common::json_string("contour_cache_missing")},
                {"contour_id", common::json_string(key)},
                {"ctr_path", common::json_string(path.string())});
            return std::nullopt;
        }
        cache_[key] = payload;
        const auto document = common::deserialize_cached_contour_document(payload);
        if (!document.has_value()) {
            common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
                {"msg", common::json_string("contour_cache_crc_error")},
                {"contour_id", common::json_string(key)},
                {"ctr_path", common::json_string(path.string())});
            return std::nullopt;
        }
        if (is_empty_document(*document)) {
            std::filesystem::remove(path, ec);
            cache_.erase(key);
            // Remove the index entry as well — the .ctr file is gone,
            // so a stale index reference would point to a nonexistent file.
            index_.remove_entry(key);
            common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
                {"msg", common::json_string("contour_cache_empty")},
                {"contour_id", common::json_string(key)},
                {"ctr_path", common::json_string(path.string())});
            return std::nullopt;
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::info,
            {"msg", common::json_string("contour_cache_hit")},
            {"contour_id", common::json_string(key)});
        // Update lastAccessedAt in the index (LRU reference time)
        if (!index_.touch_entry(key)) {
            // Entry not in index (e.g. index was empty or loaded from older format).
            // Add it so future expiration checks work correctly.
            index_.upsert_entry(key);
        }
        return document;
    }
    common::log_json(common::logger_or_default("contour"), spdlog::level::info,
        {"msg", common::json_string("contour_cache_hit")},
        {"contour_id", common::json_string(key)});
    const auto document = common::deserialize_cached_contour_document(it->second);
    if (!document.has_value() || is_empty_document(*document)) {
        cache_.erase(key);
        // Remove the index entry for empty/invalid documents from memory cache too.
        // The .ctr file on disk may also be corrupt, but we only have the in-memory
        // payload here; the disk cleanup will happen on the next load_by_id from disk.
        index_.remove_entry(key);
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string(document.has_value() ? "contour_cache_empty" : "contour_cache_crc_error")},
            {"contour_id", common::json_string(key)});
        return std::nullopt;
    }
    // Update lastAccessedAt in the index for in-memory cache hit
    if (!index_.touch_entry(key)) {
        index_.upsert_entry(key);
    }
    return document;
}

bool ContourCacheStore::contains(const std::string &source_text) const {
    return contains_by_id(sha256_hex(source_text));
}

bool ContourCacheStore::contains_by_id(const std::string &contour_id) const {
    const auto key = contour_id;
    if (cache_.find(key) != cache_.end()) {
        return true;
    }
    std::error_code ec;
    return std::filesystem::exists(entry_path(key), ec) && !ec;
}

std::filesystem::path ContourCacheStore::entry_path(const std::string &key) const {
    return cache_dir_ / (key + ".ctr");
}

std::filesystem::path ContourCacheStore::debug_svg_path(const std::string &key) const {
    return cache_dir_ / (key + ".svg");
}

bool ContourCacheStore::persist_entry(const std::string &key, const std::string &payload) const {
    std::error_code ec;
    std::filesystem::create_directories(cache_dir_, ec);
    const auto target = entry_path(key);

    for (int attempt = 1; attempt <= kPersistMaxAttempts; ++attempt) {
        const auto temp = make_unique_temp_path(target);
        {
            std::ofstream output(temp, std::ios::binary | std::ios::trunc);
            if (!output) {
                std::filesystem::remove(temp, ec);
                log_persist_failure(key, attempt, "write", "open failed");
                if (attempt < kPersistMaxAttempts) {
                    sleep_persist_backoff(attempt);
                }
                continue;
            }
            output << payload;
            output.flush();
            if (!output) {
                std::filesystem::remove(temp, ec);
                log_persist_failure(key, attempt, "write", "write/flush failed");
                if (attempt < kPersistMaxAttempts) {
                    sleep_persist_backoff(attempt);
                }
                continue;
            }
        }

        // Verify payload before committing
        const auto written = read_text_file(temp);
        if (written.empty() || written != payload) {
            std::filesystem::remove(temp, ec);
            log_persist_failure(key, attempt, "verify", "readback mismatch");
            if (attempt < kPersistMaxAttempts) {
                sleep_persist_backoff(attempt);
            }
            continue;
        }

        std::error_code rename_ec;
        std::filesystem::remove(target, ec);
        std::filesystem::rename(temp, target, rename_ec);
        if (!rename_ec) {
            return true;
        }

        std::filesystem::remove(temp, ec);
        // Concurrent same-key writer may have already committed a valid entry.
        if (existing_entry_payload_valid(target)) {
            return true;
        }

        log_persist_failure(key, attempt, "rename", "rename failed", rename_ec);
        if (attempt < kPersistMaxAttempts) {
            sleep_persist_backoff(attempt);
        }
    }
    return false;
}

bool ContourCacheStore::persist_debug_svg(const std::string &key, const ContourDocument &document, const std::vector<ParsedContourPath> *raw_paths) const {
    const auto svg = raw_paths != nullptr && !raw_paths->empty()
        ? build_raw_debug_svg(key, *raw_paths)
        : build_debug_svg(key, document);
    if (svg.empty()) {
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(cache_dir_, ec);
    const auto target = debug_svg_path(key);
    const auto temp = make_unique_temp_path(target);
    {
        std::ofstream output(temp, std::ios::binary | std::ios::trunc);
        if (!output) {
            std::filesystem::remove(temp, ec);
            return false;
        }
        output << svg;
        output.flush();
        if (!output) {
            std::filesystem::remove(temp, ec);
            return false;
        }
    }

    std::filesystem::remove(target, ec);
    std::filesystem::rename(temp, target, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        return false;
    }
    return true;
}

common::ContourCacheIndex &ContourCacheStore::index() {
    return index_;
}

const common::ContourCacheIndex &ContourCacheStore::index() const {
    return index_;
}

const std::filesystem::path &ContourCacheStore::cache_dir() const {
    return cache_dir_;
}

}  // namespace contour
