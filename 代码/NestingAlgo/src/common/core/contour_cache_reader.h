#pragma once

#include "semantic_contour_utils.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace common {
namespace contour_cache_reader_detail {

constexpr const char *kContourCacheFormatHeader = "CTR3";

inline std::uint32_t crc32(const std::string &text) {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (unsigned char ch : text) {
        crc ^= ch;
        for (int i = 0; i < 8; ++i) {
            const auto mask = static_cast<std::uint32_t>(-(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

inline std::string crc32_hex(const std::string &text) {
    std::ostringstream out;
    out << std::hex << std::setw(8) << std::setfill('0') << crc32(text);
    return out.str();
}

inline std::string read_text_file(const std::filesystem::path &path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

}  // namespace contour_cache_reader_detail

inline std::filesystem::path default_contour_cache_dir() {
    return std::filesystem::temp_directory_path() / "NestingAlgo" / "contour_cache";
}

inline std::optional<ContourDocument> deserialize_cached_contour_document(
    const std::string &payload,
    std::string *error = nullptr) {
    using namespace contour_cache_reader_detail;

    // Checked-in / Windows-copied fixtures may contain CRLF; CRC validation is LF-based.
    std::string normalized;
    normalized.reserve(payload.size());
    for (char ch : payload) {
        if (ch != '\r') {
            normalized.push_back(ch);
        }
    }

    const auto marker = normalized.rfind("\nCRC32 ");
    if (marker == std::string::npos) {
        if (error != nullptr) {
            *error = "missing crc";
        }
        return std::nullopt;
    }

    const auto body = normalized.substr(0, marker + 1);
    const auto crc = normalized.substr(marker + 7);
    if (crc32_hex(body) + "\n" != crc) {
        if (error != nullptr) {
            *error = "crc mismatch";
        }
        return std::nullopt;
    }

    std::istringstream input(body);
    std::string header;
    if (!std::getline(input, header) || header != kContourCacheFormatHeader) {
        if (error != nullptr) {
            *error = "unsupported contour cache version";
        }
        return std::nullopt;
    }

    ContourDocument document;
    std::string geometry_line;
    if (!std::getline(input, geometry_line) || geometry_line.empty()) {
        if (error != nullptr) {
            *error = "missing geometry";
        }
        return std::nullopt;
    }

    try {
        document.geometry = nlohmann::ordered_json::parse(geometry_line);
    } catch (...) {
        if (error != nullptr) {
            *error = "invalid geometry json";
        }
        return std::nullopt;
    }

    if (!semantic_contour::hydrate_document_loops_from_geometry(&document, error)) {
        return std::nullopt;
    }

    return document;
}

inline std::optional<ContourDocument> load_cached_contour_document_by_id(
    const std::string &contour_id,
    const std::filesystem::path &cache_dir = default_contour_cache_dir(),
    std::string *error = nullptr) {
    const auto path = cache_dir / (contour_id + ".ctr");
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        if (error != nullptr) {
            *error = "file not found: " + path.string();
        }
        return std::nullopt;
    }

    const auto payload = contour_cache_reader_detail::read_text_file(path);
    if (payload.empty()) {
        if (error != nullptr) {
            *error = "empty payload: " + path.string();
        }
        return std::nullopt;
    }

    return deserialize_cached_contour_document(payload, error);
}

}  // namespace common
