#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <future>
#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../../3rd/SVGNest/svgnest_geometry.h"

namespace nesting {

struct TaskContext;
struct SheetSpec;
struct PartInstance;
struct PlacementRuntime;

struct PreprocessedContourCacheEntry {
    std::string contourId;
    int rotMilliDeg = 0;
    double rotatedWidth = 0.0;
    double rotatedHeight = 0.0;
    svgnest::Shape rotatedShape;
};

struct NfpCacheStats {
    std::size_t contourHits = 0;
    std::size_t contourMisses = 0;
    std::size_t nfpHits = 0;
    std::size_t nfpMisses = 0;
    std::size_t ifpHits = 0;
    std::size_t ifpMisses = 0;
    std::size_t solveHits = 0;
    std::size_t solveMisses = 0;
    std::size_t inflightDimensionHits = 0;
    std::size_t inflightDimensionWaits = 0;
    std::uint64_t inflightDimensionWaitNs = 0;
    std::size_t inflightContourHits = 0;
    std::size_t inflightContourWaits = 0;
    std::uint64_t inflightContourWaitNs = 0;
    std::size_t inflightPolygonHits = 0;
    std::size_t inflightPolygonWaits = 0;
    std::uint64_t inflightPolygonWaitNs = 0;
};

struct InflightHotKeyStat {
    std::string category;
    std::string cacheKey;
    std::size_t hits = 0;
    std::size_t waits = 0;
    std::uint64_t waitNs = 0;
};

class NfpCacheManager {
public:
    explicit NfpCacheManager(std::size_t maxEntries = 8192);

    std::pair<double, double> get_or_create_preprocessed(
        const std::string &contourId,
        double width,
        double height,
        double rotationDeg,
        const std::string &sizeType);

    std::optional<PreprocessedContourCacheEntry> get_or_create_preprocessed_contour(
        const TaskContext &context,
        const std::string &contourId,
        double rotationDeg);

    svgnest::Nfp get_or_create_nfp(
        const TaskContext &context,
        const PlacementRuntime &placed,
        const PartInstance &candidate,
        double candidateRotationDeg);

    svgnest::Nfp get_or_create_clearance_nfp(
        const TaskContext &context,
        const PlacementRuntime &placed,
        const PartInstance &candidate,
        double candidateRotationDeg,
        double safeGap);

    svgnest::Nfp get_or_create_sheet_ifp(
        const TaskContext &context,
        const SheetSpec &sheet,
        const PartInstance &candidate,
        double candidateRotationDeg);

    svgnest::Nfp get_or_create_hole_ifp(
        const TaskContext &context,
        const PlacementRuntime &hostPlacement,
        std::size_t holeIndex,
        const PartInstance &candidate,
        double candidateRotationDeg,
        double partGap = 0.0);

    bool touch_solve_context(
        const std::string &taskId,
        const std::string &requestHash,
        const std::string &sheetSizeType);

    bool has_preprocessed(
        const std::string &contourId,
        double rotationDeg,
        const std::string &sizeType) const;

    bool has_solve_context(
        const std::string &taskId,
        const std::string &requestHash,
        const std::string &sheetSizeType) const;

    bool has_nfp(
        const std::string &placedContourId,
        double placedRotationDeg,
        const std::string &candidateContourId,
        double candidateRotationDeg) const;

    bool has_clearance_nfp(
        const std::string &placedContourId,
        double placedRotationDeg,
        const std::string &candidateContourId,
        double candidateRotationDeg,
        double safeGap) const;

    bool has_sheet_ifp(
        const SheetSpec &sheet,
        const std::string &candidateContourId,
        double candidateRotationDeg) const;

    std::size_t entry_count() const;
    NfpCacheStats stats() const;
    std::vector<InflightHotKeyStat> top_inflight_wait_keys(std::size_t limit, std::string_view category = {}) const;

private:
    static constexpr std::size_t kShardCount = 16;

    struct Entry {
        double rotatedWidth = 0.0;
        double rotatedHeight = 0.0;
        bool hasPreprocessedContour = false;
        PreprocessedContourCacheEntry preprocessedContour;
        svgnest::Nfp nfp;
    };

    struct EvictionRecord {
        std::string key;
        std::size_t shardIndex = 0;
    };

    struct InflightHotKeyAggregate {
        std::string category;
        std::string cacheKey;
        std::size_t hits = 0;
        std::size_t waits = 0;
        std::uint64_t waitNs = 0;
    };

    std::size_t maxEntries_;
    mutable std::mutex statsMutex_;
    NfpCacheStats stats_;
    std::unordered_map<std::string, InflightHotKeyAggregate> inflightHotKeys_;
    std::list<EvictionRecord> evictionOrder_;
    mutable std::mutex evictionMutex_;
    std::atomic<std::size_t> entryCount_{0};
    std::array<std::unordered_map<std::string, Entry>, kShardCount> shards_;
    mutable std::array<std::mutex, kShardCount> shardMutexes_;
    std::unordered_map<std::string, std::shared_future<std::pair<double, double>>> inflightDimensions_;
    std::unordered_map<std::string, std::shared_future<std::optional<PreprocessedContourCacheEntry>>> inflightContours_;
    std::unordered_map<std::string, std::shared_future<svgnest::Nfp>> inflightPolygons_;
    mutable std::mutex inflightDimensionsMutex_;
    mutable std::mutex inflightContoursMutex_;
    mutable std::mutex inflightPolygonsMutex_;

    std::string contour_key(const std::string &contourId, double rotationDeg, const std::string &sizeType) const;
    std::string nfp_key(
        const std::string &placedContourId,
        double placedRotationDeg,
        const std::string &candidateContourId,
        double candidateRotationDeg) const;
    std::string clearance_nfp_key(
        const std::string &placedContourId,
        double placedRotationDeg,
        const std::string &candidateContourId,
        double candidateRotationDeg,
        double safeGap) const;
    std::string sheet_ifp_key(
        const SheetSpec &sheet,
        const std::string &candidateContourId,
        double candidateRotationDeg) const;
    std::string hole_ifp_key(
        const std::string &hostContourId,
        double hostRotationDeg,
        std::size_t holeIndex,
        const std::string &candidateContourId,
        double candidateRotationDeg,
        double partGap) const;
    std::string solve_key(const std::string &taskId, const std::string &requestHash, const std::string &sheetSizeType) const;
    std::size_t shard_index(const std::string &key) const;
    void record_hit(std::size_t NfpCacheStats::*member);
    void record_miss(std::size_t NfpCacheStats::*member);
    void touch_entry(const std::string &key, std::size_t shardIndex);
    void record_inflight_wait(
        const char *category,
        const std::string &key,
        std::size_t NfpCacheStats::*hitMember,
        std::size_t NfpCacheStats::*waitMember,
        std::uint64_t NfpCacheStats::*waitNsMember,
        std::uint64_t waitedNs);
    void record_insert(const std::string &key, std::size_t shardIndex);
    void evict_if_needed();
};

}  // namespace nesting
