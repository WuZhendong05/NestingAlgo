#pragma once

#include "../../src/common/core/contour_cache_reader.h"
#include "../../src/common/core/semantic_contour_utils.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <system_error>

namespace test_common {
namespace detail {

inline std::string read_text_file(const std::filesystem::path &path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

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

inline std::string next_contour_id(const std::string &prefix) {
    static std::atomic<unsigned long long> counter{0};
    return prefix + "-" + std::to_string(++counter);
}

}  // namespace detail

inline std::filesystem::path contour_fixture_dir() {
    return std::filesystem::path(__FILE__).parent_path() / "fixtures";
}

inline std::string write_contour_cache_fixture(
    common::ContourDocument document,
    const std::string &contour_id_prefix,
    const std::filesystem::path &cache_dir = common::default_contour_cache_dir()) {
    if (!document.geometry.is_object()) {
        document.geometry = common::semantic_contour::build_fallback_geometry(document);
    }

    const auto contour_id = detail::next_contour_id(contour_id_prefix);
    const auto body = std::string{"CTR3\n"} + document.geometry.dump() + "\n";
    const auto payload = body + "CRC32 " + detail::crc32_hex(body) + "\n";

    std::error_code ec;
    std::filesystem::create_directories(cache_dir, ec);
    const auto path = cache_dir / (contour_id + ".ctr");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << payload;
    output.flush();

    return contour_id;
}

inline std::string write_contour_cache_fixture_from_payload(
    const std::string &payload,
    const std::string &contour_id_prefix,
    const std::filesystem::path &cache_dir = common::default_contour_cache_dir()) {
    const auto contour_id = detail::next_contour_id(contour_id_prefix);

    std::error_code ec;
    std::filesystem::create_directories(cache_dir, ec);
    const auto path = cache_dir / (contour_id + ".ctr");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << payload;
    output.flush();

    return contour_id;
}

inline std::string write_contour_cache_fixture_from_file(
    const std::filesystem::path &payload_file,
    const std::string &contour_id_prefix,
    const std::filesystem::path &cache_dir = common::default_contour_cache_dir()) {
    return write_contour_cache_fixture_from_payload(
        detail::read_text_file(payload_file),
        contour_id_prefix,
        cache_dir);
}

}  // namespace test_common
