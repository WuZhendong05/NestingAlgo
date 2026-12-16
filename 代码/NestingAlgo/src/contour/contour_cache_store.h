#pragma once

#include "compact_contour_serializer.h"
#include "../common/core/contour_cache_index.h"
#include "crypto_hash.h"
#include "dxf_parser_adapter.h"

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>

namespace contour {

class ContourCacheStore {
public:
    ContourCacheStore();
    explicit ContourCacheStore(std::filesystem::path cache_dir);
    ContourCacheStore(std::filesystem::path cache_dir, bool debug_mode);

    std::string put(const std::string &source_text, const ContourDocument &document);
    std::string put(const std::string &source_text, const ContourDocument &document, const std::vector<ParsedContourPath> *raw_paths);
    std::optional<ContourDocument> load(const std::string &source_text) const;
    bool contains(const std::string &source_text) const;
    std::optional<ContourDocument> load_by_id(const std::string &contour_id) const;
    bool contains_by_id(const std::string &contour_id) const;

    /// Access the underlying cache index for external operations (e.g. cleaner).
    common::ContourCacheIndex &index();
    const common::ContourCacheIndex &index() const;

    /// Get the cache directory path.
    const std::filesystem::path &cache_dir() const;

private:
    std::filesystem::path cache_dir_;
    bool debug_mode_ = false;
    mutable std::unordered_map<std::string, std::string> cache_;
    mutable common::ContourCacheIndex index_;

    std::filesystem::path entry_path(const std::string &key) const;
    std::filesystem::path debug_svg_path(const std::string &key) const;
    bool persist_entry(const std::string &key, const std::string &payload) const;
    bool persist_debug_svg(const std::string &key, const ContourDocument &document, const std::vector<ParsedContourPath> *raw_paths) const;
};

}  // namespace contour
