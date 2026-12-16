#include "nfp_cache_manager.h"

#include "domain/nesting_model.h"
#include "../../common/logging.h"
#include "svgnest_preprocessor.h"

#include <chrono>
#include <cmath>
#include <future>
#include <algorithm>
#include <sstream>
#include <unordered_map>

namespace nesting {

namespace {

double avg_wait_ns(const InflightHotKeyStat &stat) {
    if (stat.waits == 0) {
        return 0.0;
    }
    return static_cast<double>(stat.waitNs) / static_cast<double>(stat.waits);
}

int to_milli_degrees(double rotationDeg) {
    return static_cast<int>(std::llround(normalize_rotation(rotationDeg) * 1000.0));
}

double quantize_q3(double value) {
    return static_cast<double>(std::llround(value * 1000.0)) / 1000.0;
}

svgnest::Point quantize_q3(const svgnest::Point &point) {
    return {quantize_q3(point.x), quantize_q3(point.y)};
}

svgnest::Loop quantize_q3(const svgnest::Loop &loop) {
    svgnest::Loop quantized;
    quantized.reserve(loop.size());
    for (const auto &point : loop) {
        quantized.push_back(quantize_q3(point));
    }
    return quantized;
}

svgnest::Loop to_svgnest_loop(const std::vector<contour::Point> &loop) {
    svgnest::Loop converted;
    converted.reserve(loop.size());
    for (const auto &point : loop) {
        converted.push_back({point.x, point.y});
    }
    return converted;
}

std::vector<svgnest::Loop> to_svgnest_loops(const std::vector<std::vector<contour::Point>> &loops) {
    std::vector<svgnest::Loop> converted;
    converted.reserve(loops.size());
    for (const auto &loop : loops) {
        if (loop.size() >= 3) {
            converted.push_back(to_svgnest_loop(loop));
        }
    }
    return converted;
}

svgnest::Shape shape_from_geometry(const ContourGeometry &geometry) {
    svgnest::Shape shape;
    shape.id = geometry.contour_id;
    shape.outerContours = to_svgnest_loops(geometry.outerContours);
    shape.holes = to_svgnest_loops(geometry.holes);
    shape.bounds = {0.0, 0.0, geometry.boundingBox.width, geometry.boundingBox.height};
    shape.outerArea = geometry.outerArea;
    shape.netArea = geometry.netArea;
    return shape;
}

svgnest::Bounds outer_bounds_of_shape(const svgnest::Shape &shape) {
    svgnest::Shape outerOnly;
    outerOnly.outerContours = shape.outerContours;
    return svgnest::bounds_of_shape(outerOnly);
}

svgnest::Shape normalize_rotated_shape(svgnest::Shape shape) {
    const auto outerBounds = outer_bounds_of_shape(shape);
    const auto minX = outerBounds.minX;
    const auto minY = outerBounds.minY;
    shape = svgnest::translate_shape(shape, -minX, -minY);
    for (auto &loop : shape.outerContours) {
        loop = quantize_q3(loop);
    }
    for (auto &hole : shape.holes) {
        hole = quantize_q3(hole);
    }
    shape.bounds = outer_bounds_of_shape(shape);
    shape.bounds.minX = quantize_q3(shape.bounds.minX);
    shape.bounds.minY = quantize_q3(shape.bounds.minY);
    shape.bounds.maxX = quantize_q3(shape.bounds.maxX);
    shape.bounds.maxY = quantize_q3(shape.bounds.maxY);
    return shape;
}

svgnest::Loop sheet_usable_loop(const SheetSpec &sheet) {
    const double minX = sheet.marginLeft;
    const double minY = sheet.marginBottom;
    const double maxX = sheet.width - sheet.marginRight;
    const double maxY = sheet.height - sheet.marginTop;
    if (maxX <= minX || maxY <= minY) {
        return {};
    }
    return {{minX, minY}, {maxX, minY}, {maxX, maxY}, {minX, maxY}};
}

void log_cache_access(const char *eventName, const std::string &key) {
    common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
        {"msg", common::json_string(eventName)},
        {"cacheKey", common::json_string(key)});
}

void log_inflight_wait(const char *eventName, const std::string &key, std::uint64_t waitedNs) {
    common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
        {"msg", common::json_string(eventName)},
        {"cacheKey", common::json_string(key)},
        {"waitNs", common::json_value(waitedNs)});
}

template <typename T>
std::pair<bool, std::shared_future<T>> begin_inflight(
    std::unordered_map<std::string, std::shared_future<T>> &inflight,
    std::mutex &mutex,
    const std::string &key,
    std::shared_ptr<std::promise<T>> &leaderPromise) {
    std::lock_guard<std::mutex> lock(mutex);
    const auto existing = inflight.find(key);
    if (existing != inflight.end()) {
        return {false, existing->second};
    }

    leaderPromise = std::make_shared<std::promise<T>>();
    auto future = leaderPromise->get_future().share();
    inflight.emplace(key, future);
    return {true, future};
}

template <typename T>
void complete_inflight(
    std::unordered_map<std::string, std::shared_future<T>> &inflight,
    std::mutex &mutex,
    const std::string &key,
    const std::shared_ptr<std::promise<T>> &leaderPromise,
    T value) {
    leaderPromise->set_value(std::move(value));
    std::lock_guard<std::mutex> lock(mutex);
    inflight.erase(key);
}

template <typename T>
void fail_inflight(
    std::unordered_map<std::string, std::shared_future<T>> &inflight,
    std::mutex &mutex,
    const std::string &key,
    const std::shared_ptr<std::promise<T>> &leaderPromise,
    std::exception_ptr error) {
    leaderPromise->set_exception(error);
    std::lock_guard<std::mutex> lock(mutex);
    inflight.erase(key);
}

template <typename T, typename Recorder>
T await_inflight(
    const std::shared_future<T> &future,
    const char *eventName,
    const std::string &key,
    Recorder &&recordWait) {
    const auto startedAt = std::chrono::steady_clock::now();
    auto result = future.get();
    const auto waitedNs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - startedAt).count());
    recordWait(waitedNs);
    log_inflight_wait(eventName, key, waitedNs);
    return result;
}

}  // namespace

NfpCacheManager::NfpCacheManager(std::size_t maxEntries) : maxEntries_(maxEntries == 0 ? 1 : maxEntries) {}

std::string NfpCacheManager::contour_key(const std::string &contourId, double rotationDeg, const std::string &sizeType) const {
    (void)sizeType;
    return "P|" + contourId + "|" + std::to_string(to_milli_degrees(rotationDeg));
}

std::string NfpCacheManager::nfp_key(
    const std::string &placedContourId,
    double placedRotationDeg,
    const std::string &candidateContourId,
    double candidateRotationDeg) const {
    return "N|" + placedContourId + "|" + std::to_string(to_milli_degrees(placedRotationDeg)) + "|" +
           candidateContourId + "|" + std::to_string(to_milli_degrees(candidateRotationDeg));
}

std::string NfpCacheManager::clearance_nfp_key(
    const std::string &placedContourId,
    double placedRotationDeg,
    const std::string &candidateContourId,
    double candidateRotationDeg,
    double safeGap) const {
    return "C|" + placedContourId + "|" + std::to_string(to_milli_degrees(placedRotationDeg)) + "|" +
           candidateContourId + "|" + std::to_string(to_milli_degrees(candidateRotationDeg)) + "|" +
           std::to_string(static_cast<long long>(std::llround(quantize_q3(safeGap) * 1000.0)));
}

std::string NfpCacheManager::sheet_ifp_key(
    const SheetSpec &sheet,
    const std::string &candidateContourId,
    double candidateRotationDeg) const {
    std::ostringstream key;
    key << "I|S|" << sheet.sizeType << '|'
        << quantize_q3(sheet.width) << 'x' << quantize_q3(sheet.height) << '|'
        << quantize_q3(sheet.marginLeft) << ',' << quantize_q3(sheet.marginBottom) << ','
        << quantize_q3(sheet.marginRight) << ',' << quantize_q3(sheet.marginTop) << '|'
        << candidateContourId << '|' << to_milli_degrees(candidateRotationDeg);
    return key.str();
}

std::string NfpCacheManager::hole_ifp_key(
    const std::string &hostContourId,
    double hostRotationDeg,
    std::size_t holeIndex,
    const std::string &candidateContourId,
    double candidateRotationDeg,
    double partGap) const {
    return "I|H|" + hostContourId + "|" + std::to_string(to_milli_degrees(hostRotationDeg)) + "|" +
           std::to_string(holeIndex) + "|" + candidateContourId + "|" + std::to_string(to_milli_degrees(candidateRotationDeg)) + "|" +
           std::to_string(static_cast<long long>(std::llround(quantize_q3(partGap) * 1000.0)));
}

std::string NfpCacheManager::solve_key(const std::string &taskId, const std::string &requestHash, const std::string &sheetSizeType) const {
    return "S|" + taskId + "|" + requestHash + "|" + sheetSizeType;
}

std::size_t NfpCacheManager::shard_index(const std::string &key) const {
    return std::hash<std::string>{}(key) % kShardCount;
}

void NfpCacheManager::record_hit(std::size_t NfpCacheStats::*member) {
    std::lock_guard<std::mutex> lock(statsMutex_);
    ++(stats_.*member);
}

void NfpCacheManager::record_miss(std::size_t NfpCacheStats::*member) {
    std::lock_guard<std::mutex> lock(statsMutex_);
    ++(stats_.*member);
}

void NfpCacheManager::touch_entry(const std::string &key, std::size_t shardIndex) {
    std::lock_guard<std::mutex> lock(evictionMutex_);
    const auto existing = std::find_if(
        evictionOrder_.begin(),
        evictionOrder_.end(),
        [&](const EvictionRecord &record) {
            return record.shardIndex == shardIndex && record.key == key;
        });
    if (existing != evictionOrder_.end()) {
        evictionOrder_.splice(evictionOrder_.end(), evictionOrder_, existing);
    }
}

void NfpCacheManager::record_inflight_wait(
    const char *category,
    const std::string &key,
    std::size_t NfpCacheStats::*hitMember,
    std::size_t NfpCacheStats::*waitMember,
    std::uint64_t NfpCacheStats::*waitNsMember,
    std::uint64_t waitedNs) {
    std::lock_guard<std::mutex> lock(statsMutex_);
    ++(stats_.*hitMember);
    ++(stats_.*waitMember);
    (stats_.*waitNsMember) += waitedNs;

    const auto aggregateKey = std::string(category) + '|' + key;
    auto &aggregate = inflightHotKeys_[aggregateKey];
    aggregate.category = category;
    aggregate.cacheKey = key;
    ++aggregate.hits;
    ++aggregate.waits;
    aggregate.waitNs += waitedNs;
}

void NfpCacheManager::record_insert(const std::string &key, std::size_t shardIndex) {
    {
        std::lock_guard<std::mutex> lock(evictionMutex_);
        evictionOrder_.push_back(EvictionRecord{key, shardIndex});
    }
    entryCount_.fetch_add(1, std::memory_order_relaxed);
    evict_if_needed();
}

void NfpCacheManager::evict_if_needed() {
    while (entryCount_.load(std::memory_order_relaxed) > maxEntries_) {
        EvictionRecord victim;
        {
            std::lock_guard<std::mutex> lock(evictionMutex_);
            if (entryCount_.load(std::memory_order_relaxed) <= maxEntries_ || evictionOrder_.empty()) {
                return;
            }
            victim = evictionOrder_.front();
            evictionOrder_.pop_front();
        }

        std::lock_guard<std::mutex> shardLock(shardMutexes_[victim.shardIndex]);
        auto &shard = shards_[victim.shardIndex];
        const auto erased = shard.erase(victim.key);
        if (erased > 0) {
            entryCount_.fetch_sub(erased, std::memory_order_relaxed);
        }
    }
}

std::pair<double, double> NfpCacheManager::get_or_create_preprocessed(
    const std::string &contourId,
    double width,
    double height,
    double rotationDeg,
    const std::string &sizeType) {
    const auto key = contour_key(contourId, rotationDeg, sizeType);
    const auto shardIndex = shard_index(key);
    bool hit = false;
    std::pair<double, double> result{};
    {
        std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
        const auto existing = shards_[shardIndex].find(key);
        if (existing != shards_[shardIndex].end()) {
            record_hit(&NfpCacheStats::contourHits);
            result = {existing->second.rotatedWidth, existing->second.rotatedHeight};
            hit = true;
        }
    }

    if (hit) {
        touch_entry(key, shardIndex);
        log_cache_access("nfp_cache_hit", key);
        return result;
    }

    std::shared_ptr<std::promise<std::pair<double, double>>> leaderPromise;
    const auto [isLeader, inflightFuture] = begin_inflight(inflightDimensions_, inflightDimensionsMutex_, key, leaderPromise);
    if (!isLeader) {
        return await_inflight(inflightFuture, "nfp_inflight_dimension_wait", key, [&](std::uint64_t waitedNs) {
            record_inflight_wait(
                "dimension",
                key,
                &NfpCacheStats::inflightDimensionHits,
                &NfpCacheStats::inflightDimensionWaits,
                &NfpCacheStats::inflightDimensionWaitNs,
                waitedNs);
        });
    }

    try {
        Entry entry;
        const auto rotated = svgnest_rotated_dimensions(BoundingBox{width, height}, rotationDeg);
        entry.rotatedWidth = rotated.first;
        entry.rotatedHeight = rotated.second;

        bool inserted = false;
        std::pair<double, double> result{entry.rotatedWidth, entry.rotatedHeight};
        {
            std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
            auto &shard = shards_[shardIndex];
            const auto existing = shard.find(key);
            if (existing != shard.end()) {
                result = {existing->second.rotatedWidth, existing->second.rotatedHeight};
            } else {
                shard.emplace(key, entry);
                inserted = true;
            }
        }

        if (inserted) {
            record_miss(&NfpCacheStats::contourMisses);
            record_insert(key, shardIndex);
            log_cache_access("nfp_cache_miss", key);
        } else {
            record_hit(&NfpCacheStats::contourHits);
            touch_entry(key, shardIndex);
            log_cache_access("nfp_cache_hit", key);
        }
        complete_inflight(inflightDimensions_, inflightDimensionsMutex_, key, leaderPromise, result);
        return result;
    } catch (...) {
        fail_inflight(inflightDimensions_, inflightDimensionsMutex_, key, leaderPromise, std::current_exception());
        throw;
    }
}

std::optional<PreprocessedContourCacheEntry> NfpCacheManager::get_or_create_preprocessed_contour(
    const TaskContext &context,
    const std::string &contourId,
    double rotationDeg) {
    const auto key = contour_key(contourId, rotationDeg, {});
    const auto shardIndex = shard_index(key);
    bool hit = false;
    std::optional<PreprocessedContourCacheEntry> hitResult;
    {
        std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
        const auto existing = shards_[shardIndex].find(key);
        if (existing != shards_[shardIndex].end() && existing->second.hasPreprocessedContour) {
            record_hit(&NfpCacheStats::contourHits);
            hitResult = existing->second.preprocessedContour;
            hit = true;
        }
    }

    if (hit) {
        touch_entry(key, shardIndex);
        log_cache_access("nfp_contour_geometry_hit", key);
        return hitResult;
    }

    std::shared_ptr<std::promise<std::optional<PreprocessedContourCacheEntry>>> leaderPromise;
    const auto [isLeader, inflightFuture] = begin_inflight(inflightContours_, inflightContoursMutex_, key, leaderPromise);
    if (!isLeader) {
        return await_inflight(inflightFuture, "nfp_inflight_contour_wait", key, [&](std::uint64_t waitedNs) {
            record_inflight_wait(
                "contour",
                key,
                &NfpCacheStats::inflightContourHits,
                &NfpCacheStats::inflightContourWaits,
                &NfpCacheStats::inflightContourWaitNs,
                waitedNs);
        });
    }

    try {
        const auto contourIt = context.contourRecords.find(contourId);
        if (contourIt == context.contourRecords.end() || contourIt->second.outerContours.empty()) {
            complete_inflight(
                inflightContours_,
                inflightContoursMutex_,
                key,
                leaderPromise,
                std::optional<PreprocessedContourCacheEntry>{});
            return std::nullopt;
        }

        Entry computedEntry;
        auto rotatedShape = normalize_rotated_shape(svgnest::rotate_shape(shape_from_geometry(contourIt->second), rotationDeg));
        computedEntry.rotatedWidth = rotatedShape.bounds.width();
        computedEntry.rotatedHeight = rotatedShape.bounds.height();
        computedEntry.hasPreprocessedContour = true;
        computedEntry.preprocessedContour.contourId = contourId;
        computedEntry.preprocessedContour.rotMilliDeg = to_milli_degrees(rotationDeg);
        computedEntry.preprocessedContour.rotatedWidth = computedEntry.rotatedWidth;
        computedEntry.preprocessedContour.rotatedHeight = computedEntry.rotatedHeight;
        computedEntry.preprocessedContour.rotatedShape = std::move(rotatedShape);

        bool inserted = false;
        std::optional<PreprocessedContourCacheEntry> result;
        {
            std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
            auto &shard = shards_[shardIndex];
            auto existing = shard.find(key);
            if (existing != shard.end() && existing->second.hasPreprocessedContour) {
                result = existing->second.preprocessedContour;
            } else if (existing != shard.end()) {
                existing->second.rotatedWidth = computedEntry.rotatedWidth;
                existing->second.rotatedHeight = computedEntry.rotatedHeight;
                existing->second.hasPreprocessedContour = true;
                existing->second.preprocessedContour = computedEntry.preprocessedContour;
                result = existing->second.preprocessedContour;
            } else {
                shard.emplace(key, computedEntry);
                result = computedEntry.preprocessedContour;
                inserted = true;
            }
        }

        if (inserted) {
            record_miss(&NfpCacheStats::contourMisses);
            record_insert(key, shardIndex);
            log_cache_access("nfp_contour_geometry_miss", key);
        } else {
            record_hit(&NfpCacheStats::contourHits);
            touch_entry(key, shardIndex);
            log_cache_access("nfp_contour_geometry_hit", key);
        }
        complete_inflight(inflightContours_, inflightContoursMutex_, key, leaderPromise, result);
        return result;
    } catch (...) {
        fail_inflight(inflightContours_, inflightContoursMutex_, key, leaderPromise, std::current_exception());
        throw;
    }
}

svgnest::Nfp NfpCacheManager::get_or_create_nfp(
    const TaskContext &context,
    const PlacementRuntime &placed,
    const PartInstance &candidate,
    double candidateRotationDeg) {
    const auto key = nfp_key(placed.contour_id, placed.rotationDeg, candidate.contour_id, candidateRotationDeg);
    const auto shardIndex = shard_index(key);
    bool hit = false;
    svgnest::Nfp hitResult;
    {
        std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
        const auto existing = shards_[shardIndex].find(key);
        if (existing != shards_[shardIndex].end()) {
            record_hit(&NfpCacheStats::nfpHits);
            hitResult = existing->second.nfp;
            hit = true;
        }
    }

    if (hit) {
        touch_entry(key, shardIndex);
        log_cache_access("nfp_polygon_hit", key);
        return hitResult;
    }

    std::shared_ptr<std::promise<svgnest::Nfp>> leaderPromise;
    const auto [isLeader, inflightFuture] = begin_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise);
    if (!isLeader) {
        return await_inflight(inflightFuture, "nfp_inflight_polygon_wait", key, [&](std::uint64_t waitedNs) {
            record_inflight_wait(
                "polygon",
                key,
                &NfpCacheStats::inflightPolygonHits,
                &NfpCacheStats::inflightPolygonWaits,
                &NfpCacheStats::inflightPolygonWaitNs,
                waitedNs);
        });
    }

    try {
        Entry entry;
        const auto placedContour = get_or_create_preprocessed_contour(context, placed.contour_id, placed.rotationDeg);
        const auto candidateContour = get_or_create_preprocessed_contour(context, candidate.contour_id, candidateRotationDeg);
        if (placedContour.has_value() && candidateContour.has_value() &&
            !placedContour->rotatedShape.outerContours.empty() && !candidateContour->rotatedShape.outerContours.empty()) {
            entry.nfp = svgnest::no_fit_polygon(
                placedContour->rotatedShape.outerContours.front(),
                candidateContour->rotatedShape.outerContours.front(),
                false,
                true);
        }

        bool inserted = false;
        svgnest::Nfp result = entry.nfp;
        {
            std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
            auto &shard = shards_[shardIndex];
            const auto existing = shard.find(key);
            if (existing != shard.end()) {
                result = existing->second.nfp;
            } else {
                shard.emplace(key, entry);
                inserted = true;
            }
        }

        if (inserted) {
            record_miss(&NfpCacheStats::nfpMisses);
            record_insert(key, shardIndex);
            log_cache_access("nfp_polygon_miss", key);
        } else {
            record_hit(&NfpCacheStats::nfpHits);
            touch_entry(key, shardIndex);
            log_cache_access("nfp_polygon_hit", key);
        }
        complete_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise, result);
        return result;
    } catch (...) {
        fail_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise, std::current_exception());
        throw;
    }
}

svgnest::Nfp NfpCacheManager::get_or_create_clearance_nfp(
    const TaskContext &context,
    const PlacementRuntime &placed,
    const PartInstance &candidate,
    double candidateRotationDeg,
    double safeGap) {
    if (safeGap <= 1e-6) {
        return get_or_create_nfp(context, placed, candidate, candidateRotationDeg);
    }

    const auto key = clearance_nfp_key(placed.contour_id, placed.rotationDeg, candidate.contour_id, candidateRotationDeg, safeGap);
    const auto shardIndex = shard_index(key);
    bool hit = false;
    svgnest::Nfp hitResult;
    {
        std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
        const auto existing = shards_[shardIndex].find(key);
        if (existing != shards_[shardIndex].end()) {
            record_hit(&NfpCacheStats::nfpHits);
            hitResult = existing->second.nfp;
            hit = true;
        }
    }

    if (hit) {
        touch_entry(key, shardIndex);
        log_cache_access("nfp_clearance_polygon_hit", key);
        return hitResult;
    }

    std::shared_ptr<std::promise<svgnest::Nfp>> leaderPromise;
    const auto [isLeader, inflightFuture] = begin_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise);
    if (!isLeader) {
        return await_inflight(inflightFuture, "nfp_inflight_polygon_wait", key, [&](std::uint64_t waitedNs) {
            record_inflight_wait(
                "polygon",
                key,
                &NfpCacheStats::inflightPolygonHits,
                &NfpCacheStats::inflightPolygonWaits,
                &NfpCacheStats::inflightPolygonWaitNs,
                waitedNs);
        });
    }

    try {
        Entry entry;
        const auto placedContour = get_or_create_preprocessed_contour(context, placed.contour_id, placed.rotationDeg);
        const auto candidateContour = get_or_create_preprocessed_contour(context, candidate.contour_id, candidateRotationDeg);
        if (placedContour.has_value() && candidateContour.has_value() &&
            !placedContour->rotatedShape.outerContours.empty() && !candidateContour->rotatedShape.outerContours.empty()) {
            const auto halfGap = safeGap / 2.0;
            const auto inflatedPlaced = svgnest::offset_shape(placedContour->rotatedShape, halfGap);
            const auto inflatedCandidate = svgnest::offset_shape(candidateContour->rotatedShape, halfGap);
            if (!inflatedPlaced.outerContours.empty() && !inflatedCandidate.outerContours.empty()) {
                const auto clearanceNfp = svgnest::no_fit_polygon(
                    inflatedPlaced.outerContours.front(),
                    inflatedCandidate.outerContours.front(),
                    false,
                    true);
                if (!clearanceNfp.empty()) {
                    const auto &originalReference = candidateContour->rotatedShape.outerContours.front().front();
                    const auto &inflatedReference = inflatedCandidate.outerContours.front().front();
                    entry.nfp.reserve(clearanceNfp.size());
                    for (const auto &loop : clearanceNfp) {
                        entry.nfp.push_back(svgnest::translate_loop(
                            loop,
                            originalReference.x - inflatedReference.x,
                            originalReference.y - inflatedReference.y));
                    }
                }
            }
        }
        if (entry.nfp.empty()) {
            entry.nfp = get_or_create_nfp(context, placed, candidate, candidateRotationDeg);
        }

        bool inserted = false;
        svgnest::Nfp result = entry.nfp;
        {
            std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
            auto &shard = shards_[shardIndex];
            const auto existing = shard.find(key);
            if (existing != shard.end()) {
                result = existing->second.nfp;
            } else {
                shard.emplace(key, entry);
                inserted = true;
            }
        }

        if (inserted) {
            record_miss(&NfpCacheStats::nfpMisses);
            record_insert(key, shardIndex);
            log_cache_access("nfp_clearance_polygon_miss", key);
        } else {
            record_hit(&NfpCacheStats::nfpHits);
            touch_entry(key, shardIndex);
            log_cache_access("nfp_clearance_polygon_hit", key);
        }
        complete_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise, result);
        return result;
    } catch (...) {
        fail_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise, std::current_exception());
        throw;
    }
}

svgnest::Nfp NfpCacheManager::get_or_create_sheet_ifp(
    const TaskContext &context,
    const SheetSpec &sheet,
    const PartInstance &candidate,
    double candidateRotationDeg) {
    const auto key = sheet_ifp_key(sheet, candidate.contour_id, candidateRotationDeg);
    const auto shardIndex = shard_index(key);
    bool hit = false;
    svgnest::Nfp hitResult;
    {
        std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
        const auto existing = shards_[shardIndex].find(key);
        if (existing != shards_[shardIndex].end()) {
            record_hit(&NfpCacheStats::ifpHits);
            hitResult = existing->second.nfp;
            hit = true;
        }
    }

    if (hit) {
        touch_entry(key, shardIndex);
        log_cache_access("ifp_sheet_hit", key);
        return hitResult;
    }

    std::shared_ptr<std::promise<svgnest::Nfp>> leaderPromise;
    const auto [isLeader, inflightFuture] = begin_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise);
    if (!isLeader) {
        return await_inflight(inflightFuture, "nfp_inflight_polygon_wait", key, [&](std::uint64_t waitedNs) {
            record_inflight_wait(
                "polygon",
                key,
                &NfpCacheStats::inflightPolygonHits,
                &NfpCacheStats::inflightPolygonWaits,
                &NfpCacheStats::inflightPolygonWaitNs,
                waitedNs);
        });
    }

    try {
        Entry entry;
        const auto candidateContour = get_or_create_preprocessed_contour(context, candidate.contour_id, candidateRotationDeg);
        const auto sheetLoop = sheet_usable_loop(sheet);
        if (candidateContour.has_value() && !sheetLoop.empty() && !candidateContour->rotatedShape.outerContours.empty()) {
            entry.nfp = svgnest::no_fit_polygon_rectangle(sheetLoop, candidateContour->rotatedShape.outerContours.front());
        }

        bool inserted = false;
        svgnest::Nfp result = entry.nfp;
        {
            std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
            auto &shard = shards_[shardIndex];
            const auto existing = shard.find(key);
            if (existing != shard.end()) {
                result = existing->second.nfp;
            } else {
                shard.emplace(key, entry);
                inserted = true;
            }
        }

        if (inserted) {
            record_miss(&NfpCacheStats::ifpMisses);
            record_insert(key, shardIndex);
            log_cache_access("ifp_sheet_miss", key);
        } else {
            record_hit(&NfpCacheStats::ifpHits);
            touch_entry(key, shardIndex);
            log_cache_access("ifp_sheet_hit", key);
        }
        complete_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise, result);
        return result;
    } catch (...) {
        fail_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise, std::current_exception());
        throw;
    }
}

svgnest::Nfp NfpCacheManager::get_or_create_hole_ifp(
    const TaskContext &context,
    const PlacementRuntime &hostPlacement,
    std::size_t holeIndex,
    const PartInstance &candidate,
    double candidateRotationDeg,
    double partGap) {
    const auto key = hole_ifp_key(hostPlacement.contour_id, hostPlacement.rotationDeg, holeIndex, candidate.contour_id, candidateRotationDeg, partGap);
    const auto shardIndex = shard_index(key);
    bool hit = false;
    svgnest::Nfp hitResult;
    {
        std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
        const auto existing = shards_[shardIndex].find(key);
        if (existing != shards_[shardIndex].end()) {
            record_hit(&NfpCacheStats::ifpHits);
            hitResult = existing->second.nfp;
            hit = true;
        }
    }

    if (hit) {
        touch_entry(key, shardIndex);
        log_cache_access("ifp_hole_hit", key);
        return hitResult;
    }

    std::shared_ptr<std::promise<svgnest::Nfp>> leaderPromise;
    const auto [isLeader, inflightFuture] = begin_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise);
    if (!isLeader) {
        return await_inflight(inflightFuture, "nfp_inflight_polygon_wait", key, [&](std::uint64_t waitedNs) {
            record_inflight_wait(
                "polygon",
                key,
                &NfpCacheStats::inflightPolygonHits,
                &NfpCacheStats::inflightPolygonWaits,
                &NfpCacheStats::inflightPolygonWaitNs,
                waitedNs);
        });
    }

    try {
        Entry entry;
        const auto hostContour = get_or_create_preprocessed_contour(context, hostPlacement.contour_id, hostPlacement.rotationDeg);
        const auto candidateContour = get_or_create_preprocessed_contour(context, candidate.contour_id, candidateRotationDeg);
        if (hostContour.has_value() && candidateContour.has_value() && holeIndex < hostContour->rotatedShape.holes.size() &&
            !candidateContour->rotatedShape.outerContours.empty()) {
            // Shrink the hole wall inward by partGap so IFP candidate points keep
            // the required clearance from the host's solid material.
            const auto holeBoundary = partGap > 1e-6
                ? svgnest::loop_offset(hostContour->rotatedShape.holes[holeIndex], -partGap)
                : hostContour->rotatedShape.holes[holeIndex];
            if (holeBoundary.size() >= 3) {
                entry.nfp = svgnest::no_fit_polygon(
                    holeBoundary,
                    candidateContour->rotatedShape.outerContours.front(),
                    true,
                    false);
            }
        }

        bool inserted = false;
        svgnest::Nfp result = entry.nfp;
        {
            std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
            auto &shard = shards_[shardIndex];
            const auto existing = shard.find(key);
            if (existing != shard.end()) {
                result = existing->second.nfp;
            } else {
                shard.emplace(key, entry);
                inserted = true;
            }
        }

        if (inserted) {
            record_miss(&NfpCacheStats::ifpMisses);
            record_insert(key, shardIndex);
            log_cache_access("ifp_hole_miss", key);
        } else {
            record_hit(&NfpCacheStats::ifpHits);
            touch_entry(key, shardIndex);
            log_cache_access("ifp_hole_hit", key);
        }
        complete_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise, result);
        return result;
    } catch (...) {
        fail_inflight(inflightPolygons_, inflightPolygonsMutex_, key, leaderPromise, std::current_exception());
        throw;
    }
}

bool NfpCacheManager::touch_solve_context(
    const std::string &taskId,
    const std::string &requestHash,
    const std::string &sheetSizeType) {
    const auto key = solve_key(taskId, requestHash, sheetSizeType);
    const auto shardIndex = shard_index(key);
    bool hit = false;
    bool inserted = false;
    {
        std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
        const auto existing = shards_[shardIndex].find(key);
        if (existing != shards_[shardIndex].end()) {
            hit = true;
        } else {
            shards_[shardIndex].emplace(key, Entry{});
            inserted = true;
        }
    }

    if (hit) {
        record_hit(&NfpCacheStats::solveHits);
        touch_entry(key, shardIndex);
        common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
            {"msg", common::json_string("nfp_solve_context_hit")},
            {"cacheKey", common::json_string(key)});
        return true;
    }

    if (inserted) {
        record_miss(&NfpCacheStats::solveMisses);
        record_insert(key, shardIndex);
    }
    common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
        {"msg", common::json_string("nfp_solve_context_miss")},
        {"cacheKey", common::json_string(key)});
    return false;
}

bool NfpCacheManager::has_preprocessed(const std::string &contourId, double rotationDeg, const std::string &sizeType) const {
    const auto key = contour_key(contourId, rotationDeg, sizeType);
    const auto shardIndex = shard_index(key);
    std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
    return shards_[shardIndex].find(key) != shards_[shardIndex].end();
}

bool NfpCacheManager::has_solve_context(
    const std::string &taskId,
    const std::string &requestHash,
    const std::string &sheetSizeType) const {
    const auto key = solve_key(taskId, requestHash, sheetSizeType);
    const auto shardIndex = shard_index(key);
    std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
    return shards_[shardIndex].find(key) != shards_[shardIndex].end();
}

bool NfpCacheManager::has_nfp(
    const std::string &placedContourId,
    double placedRotationDeg,
    const std::string &candidateContourId,
    double candidateRotationDeg) const {
    const auto key = nfp_key(placedContourId, placedRotationDeg, candidateContourId, candidateRotationDeg);
    const auto shardIndex = shard_index(key);
    std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
    return shards_[shardIndex].find(key) != shards_[shardIndex].end();
}

bool NfpCacheManager::has_clearance_nfp(
    const std::string &placedContourId,
    double placedRotationDeg,
    const std::string &candidateContourId,
    double candidateRotationDeg,
    double safeGap) const {
    if (safeGap <= 1e-6) {
        return has_nfp(placedContourId, placedRotationDeg, candidateContourId, candidateRotationDeg);
    }

    const auto key = clearance_nfp_key(placedContourId, placedRotationDeg, candidateContourId, candidateRotationDeg, safeGap);
    const auto shardIndex = shard_index(key);
    std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
    return shards_[shardIndex].find(key) != shards_[shardIndex].end();
}

bool NfpCacheManager::has_sheet_ifp(
    const SheetSpec &sheet,
    const std::string &candidateContourId,
    double candidateRotationDeg) const {
    const auto key = sheet_ifp_key(sheet, candidateContourId, candidateRotationDeg);
    const auto shardIndex = shard_index(key);
    std::lock_guard<std::mutex> lock(shardMutexes_[shardIndex]);
    return shards_[shardIndex].find(key) != shards_[shardIndex].end();
}

std::size_t NfpCacheManager::entry_count() const {
    return entryCount_.load(std::memory_order_relaxed);
}

NfpCacheStats NfpCacheManager::stats() const {
    std::lock_guard<std::mutex> lock(statsMutex_);
    return stats_;
}

std::vector<InflightHotKeyStat> NfpCacheManager::top_inflight_wait_keys(std::size_t limit, std::string_view category) const {
    std::lock_guard<std::mutex> lock(statsMutex_);

    std::vector<InflightHotKeyStat> hotKeys;
    hotKeys.reserve(inflightHotKeys_.size());
    for (const auto &entry : inflightHotKeys_) {
        if (!category.empty() && entry.second.category != category) {
            continue;
        }
        hotKeys.push_back(InflightHotKeyStat{
            entry.second.category,
            entry.second.cacheKey,
            entry.second.hits,
            entry.second.waits,
            entry.second.waitNs,
        });
    }

    std::sort(hotKeys.begin(), hotKeys.end(), [](const InflightHotKeyStat &lhs, const InflightHotKeyStat &rhs) {
        if (lhs.waitNs != rhs.waitNs) {
            return lhs.waitNs > rhs.waitNs;
        }
        const auto lhsAvgWaitNs = avg_wait_ns(lhs);
        const auto rhsAvgWaitNs = avg_wait_ns(rhs);
        if (lhsAvgWaitNs != rhsAvgWaitNs) {
            return lhsAvgWaitNs > rhsAvgWaitNs;
        }
        if (lhs.waits != rhs.waits) {
            return lhs.waits > rhs.waits;
        }
        if (lhs.hits != rhs.hits) {
            return lhs.hits > rhs.hits;
        }
        if (lhs.category != rhs.category) {
            return lhs.category < rhs.category;
        }
        return lhs.cacheKey < rhs.cacheKey;
    });

    if (hotKeys.size() > limit) {
        hotKeys.resize(limit);
    }
    return hotKeys;
}

}  // namespace nesting
