#include "compact_contour_serializer.h"

#include "crypto_hash.h"
#include "contour_normalizer.h"
#include "semantic_contour_utils.h"
#include "../common/logging.h"

#include "../3rd/nlohmann/json.hpp"

#include <sstream>

namespace contour {

namespace {

constexpr const char *kContourCacheFormatHeader = "CTR3";

}  // namespace

std::string serialize_compact_contour(const ContourDocument &document) {
    const auto normalized = normalize_document(document);
    const auto geometry = normalized.geometry.is_object() ? normalized.geometry : semantic_contour::build_fallback_geometry(normalized);
    std::ostringstream body;
    body << kContourCacheFormatHeader << '\n';
    body << geometry.dump() << '\n';
    const auto body_text = body.str();
    std::ostringstream out;
    out << body_text;
    out << "CRC32 " << crc32_hex(body_text) << '\n';
    common::log_json(common::logger_or_default("contour"), spdlog::level::debug,
        {"msg", common::json_string("compact_contour_serialized")},
        {"outerCount", common::json_value(normalized.outer_contours.size())},
        {"holeCount", common::json_value(normalized.holes.size())});
    return out.str();
}

std::optional<ContourDocument> deserialize_compact_contour(const std::string &payload, std::string *error) {
    const auto marker = payload.rfind("\nCRC32 ");
    if (marker == std::string::npos) {
        if (error != nullptr) {
            *error = "missing crc";
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("compact_contour_deserialize_failed")},
            {"reason", common::json_string("missing crc")});
        return std::nullopt;
    }

    const auto body = payload.substr(0, marker + 1);
    const auto crc = payload.substr(marker + 7);
    if (crc32_hex(body) + "\n" != crc) {
        if (error != nullptr) {
            *error = "crc mismatch";
        }
        common::log_json(common::logger_or_default("contour"), spdlog::level::warn,
            {"msg", common::json_string("compact_contour_crc_mismatch")});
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

}  // namespace contour
