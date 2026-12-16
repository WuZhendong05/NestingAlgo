#include "placement_engine.h"

#include "constraint/hole_nesting_engine.h"
#include "constraint/placement_geometry.h"
#include "libnest2d_engine.h"
#include "strategy_timing.h"
#include "thread_pool.h"
#include "pixel_rasterizer.h"
#include "../../3rd/SVGNest/svgnest_engine.h"
#include "../../common/logging.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <ctime>
#include <cstdint>
#include <chrono>
#include <cmath>
#include <deque>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <tuple>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

namespace nesting {

namespace {

// Active timing sink for the current top-level place_parts. Nested Screen/replan
// passes see the same pointer but skip fine-grained buckets (lightPass / depth).
thread_local StrategyTimingStats *g_active_strategy_timing = nullptr;

// Forward decls: free-AABB helpers used by dense free-space retry (skinny spoil guard).
struct FreePocketRect {
    double minX = 0.0;
    double minY = 0.0;
    double width = 0.0;
    double height = 0.0;
    double min_dim() const { return std::min(width, height); }
};
std::vector<contour::Point> free_rectangle_anchors(
    const OccupancyGrid &grid, double width, double height, std::size_t maxPoints);
FreePocketRect containing_free_pocket(
    const OccupancyGrid &grid, double x, double y, double width, double height);
double pocket_residual_min_dim(
    const FreePocketRect &pocket, double x, double y, double width, double height, double sheetGap);
double gap_safe_tighten_sheet(const TaskContext &context, SheetRuntime &sheet);
std::size_t reseat_sheet_parts_denser(
    TaskContext &context,
    SheetRuntime &sheet,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine);
bool sheet_is_underfilled(const TaskContext &context, const SheetRuntime &sheet);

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
        converted.push_back(to_svgnest_loop(loop));
    }
    return converted;
}

svgnest::Bounds outer_bounds_of_shape(const svgnest::Shape &shape) {
    svgnest::Shape outerOnly;
    outerOnly.outerContours = shape.outerContours;
    return svgnest::bounds_of_shape(outerOnly);
}

std::string make_sheet_id() {
    const auto now = std::chrono::system_clock::now();
    const auto nowTime = std::chrono::system_clock::to_time_t(now);
    std::tm localTime{};
#ifdef _WIN32
    localtime_s(&localTime, &nowTime);
#else
    localtime_r(&nowTime, &localTime);
#endif

    auto timestamp = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    static std::atomic<std::int64_t> lastTimestamp{0};
    std::int64_t previous = lastTimestamp.load(std::memory_order_relaxed);
    while (true) {
        if (timestamp <= previous) {
            timestamp = previous + 1;
        }
        if (lastTimestamp.compare_exchange_weak(previous, timestamp, std::memory_order_relaxed, std::memory_order_relaxed)) {
            break;
        }
    }

    std::ostringstream sheetId;
    sheetId << "PB" << std::put_time(&localTime, "%y%m%d") << timestamp;
    return sheetId.str();
}

struct Rect {
    double minX = 0.0;
    double minY = 0.0;
    double maxX = 0.0;
    double maxY = 0.0;
};

struct PlacementCandidate {
    bool createNewSheet = false;
    std::size_t sheetIndex = 0;
    SheetSpec spec;
    std::size_t successfulMordersAfter = 0;
    std::size_t placedPartCountAfter = 0;
    std::size_t estimatedBatchSheetCount = 0;
    std::size_t compatibleUnplacedCount = 0;
    bool completesRemainingOnOneSheet = false;
    double x = 0.0;
    double y = 0.0;
    double rotationDeg = 0.0;
    double rotatedWidth = 0.0;
    double rotatedHeight = 0.0;
    double grossRate = 0.0;
    double remainingArea = 0.0;
    double occupiedEnvelopeArea = 0.0;
    double occupiedEnvelopeWidth = 0.0;
    double occupiedEnvelopeHeight = 0.0;
    // Min center-to-center distance to already-placed (non-hole) parts on the sheet.
    // Used as a near-tie break so envelope-similar candidates prefer adjacency over sparse gaps.
    double nearestPlacedDistance = 0.0;
    // How many already-placed surface parts on this sheet share the candidate's morder.
    // Prefer co-locating the same order when multiple sheets are open.
    std::size_t sameMorderCountOnSheet = 0;
    // Min dimension of the free AABB pocket containing this pose (dense search).
    double freePocketMinDim = 0.0;
    // Largest leftover square-side in that pocket after this pose (skinny dense).
    double freePocketResidual = 0.0;
    double estimatedBatchFillRate = 0.0;
    double tailSheetUtilizationRate = 0.0;
    double remainingUnplacedAreaAfter = 0.0;
    std::size_t sheetCountAfter = 0;
    // Area-weighted centroid of the candidate contour in sheet coordinates.
    // Empty-sheet seeds prefer mass toward the origin (bottom-left) so the
    // wide side sits in the corner and the interlocking pocket faces remaining space.
    // Also the final tie-break for same-anchor mirrored poses (0/180, 90/270)
    // on existing sheets so every part lands wide side down.
    double contourCentroidX = 0.0;
    double contourCentroidY = 0.0;
};

struct CandidateSearchDiagnostics {
    std::size_t rotationsTried = 0;
    std::size_t anchorSetsEmpty = 0;
    std::size_t candidatesChecked = 0;
    std::size_t outOfBoundsRejected = 0;
    std::size_t overlapRejected = 0;
    std::size_t gapRejected = 0;
    std::size_t toolLimitRejected = 0;
    std::size_t minSheetCountRejected = 0;
    std::size_t tailSheetBudgetRejected = 0;
    std::size_t occupancyRejected = 0;
    std::size_t parallelDispatchBatches = 0;
    std::size_t parallelTasksSubmitted = 0;
    std::size_t searchDurationMs = 0;
    std::size_t enumerateSheetCandidatesDurationMs = 0;
    std::size_t cachedGeometryBuildDurationMs = 0;
    std::size_t legalLoopDurationMs = 0;
    CandidateEnumerationDiagnostics enumeration;
};

struct CandidateSearchResult {
    std::optional<PlacementCandidate> candidate;
    CandidateSearchDiagnostics diagnostics;
};

struct SheetCombinationBudget {
    std::vector<SheetSpec> specs;
    double totalArea = 0.0;
    // Count quota by physical catalog row (sheetId + sizeType + WxH), NOT sizeType alone.
    // MES often reuses the same sizeType string for different W脳H; sizeType-only budgets
    // let the greedy opener consume a "1脳 large" slot with a small sheet and then fail.
    std::unordered_map<std::string, std::size_t> maxCountBySpecKey;
};

std::string sheet_spec_key(const SheetSpec &spec) {
    std::ostringstream stream;
    stream << spec.sheetId << '@' << spec.sizeType << '@' << spec.width << 'x' << spec.height;
    return stream.str();
}

bool budget_allows_new_sheet(
    const SheetCombinationBudget &budget,
    const std::vector<SheetRuntime> &sheets,
    const SheetSpec &spec);

constexpr double kEpsilon = 1e-9;

struct FollowUpNudgeMemo {
    bool shifted = false;
    double x = 0.0;
    double centroidX = 0.0;
};

std::mutex g_follow_up_nudge_mu;
std::unordered_map<std::string, FollowUpNudgeMemo> g_follow_up_nudge_memo;

std::string make_follow_up_nudge_key(
    const TaskContext &context,
    const SheetSpec &spec,
    const PartInstance &instance,
    const PlacementCandidate &seed) {
    auto q = [](double v) { return std::llround(v * 100.0); };
    std::ostringstream key;
    key << instance.contour_id << '|'
        << q(spec.width) << 'x' << q(spec.height) << '|'
        << q(spec.marginLeft) << ',' << q(spec.marginRight) << ','
        << q(spec.marginBottom) << ',' << q(spec.marginTop) << '|'
        << q(effective_part_gap(spec, context.partGap)) << '|'
        << q(seed.rotationDeg) << '|'
        << q(seed.x) << ',' << q(seed.y) << '|'
        << q(seed.rotatedWidth) << 'x' << q(seed.rotatedHeight) << '|'
        << q(seed.contourCentroidX);
    return key.str();
}

constexpr double kGeometryTolerance = 1e-3;
// When occupied-envelope areas differ by at most this relative fraction of the
// larger envelope, treat them as near-equal and break ties with adjacency
// (nearestPlacedDistance) so sparse far placements do not beat nearby ones.
constexpr double kEnvelopeNearEqualRatio = 0.05;
// SVGNest fast path is only invoked for single-order repeated identical complex contours; in that
// regime per-rotation NFPs are cached once and reused for every instance, so the per-instance cost
// stays roughly constant. The earlier 64-instance / 4096 vertex*instance caps were tuned for
// arbitrary mixed inputs and unnecessarily blocked common real-world batches (e.g. 100 identical
// L-shaped parts whose concave region naturally accepts a 180-rotated mate). Raise the caps so
// the NFP-driven placement can actually find interlocking arrangements for these batches.
constexpr std::size_t kMaxSvgNestInstanceCount = 256;
constexpr std::size_t kMinCachedGeometryPlacements = 64;

// Wall-clock budget for the tail-sheet spec optimization replan, shared by the
// heuristic post-pass and the pair-tile / SVGNest early-return paths so every
// exit path of place_parts_heuristic gets the same trim-aware tail treatment.
constexpr std::uint64_t kTailReplanBudgetMs = 8000;

constexpr std::size_t kMaxSvgNestVertexBudget = 65536;
constexpr std::size_t kMinParallelRotationWorkItems = 4;
constexpr std::size_t kMaxPairTileContourVertices = 8192;

std::size_t resolve_parallel_worker_limit(const TaskContext &context) {
    const auto hardware = std::max<std::size_t>(1, static_cast<std::size_t>(std::thread::hardware_concurrency()));
    if (context.maxParallelWorkers == 0) {
        return hardware;
    }
    return std::max<std::size_t>(1, context.maxParallelWorkers);
}

bool should_parallelize(std::size_t workerCount, std::size_t workItems) {
    return workerCount > 1 && workItems > 1;
}

bool should_parallelize_rotations(ThreadPool *threadPool, std::size_t rotationCount) {
    return threadPool != nullptr && rotationCount >= kMinParallelRotationWorkItems && should_parallelize(threadPool->worker_count(), rotationCount);
}

void merge_enumeration_diagnostics(CandidateEnumerationDiagnostics &target, const CandidateEnumerationDiagnostics &source) {
    target.calls += source.calls;
    target.sheetIfpDurationMs += source.sheetIfpDurationMs;
    target.forbiddenRegionDurationMs += source.forbiddenRegionDurationMs;
    target.allowedRegionDurationMs += source.allowedRegionDurationMs;
    target.allowedIfpVertexDurationMs += source.allowedIfpVertexDurationMs;
    target.allowedForbiddenVertexDurationMs += source.allowedForbiddenVertexDurationMs;
    target.allowedForbiddenVertexIfpDurationMs += source.allowedForbiddenVertexIfpDurationMs;
    target.allowedForbiddenVertexForbiddenStateDurationMs += source.allowedForbiddenVertexForbiddenStateDurationMs;
    target.allowedEdgeIntersectionDurationMs += source.allowedEdgeIntersectionDurationMs;
    target.fallbackDurationMs += source.fallbackDurationMs;
    target.fallbackAnchorSortDurationMs += source.fallbackAnchorSortDurationMs;
    target.fallbackCartesianDurationMs += source.fallbackCartesianDurationMs;
    target.finalizeDurationMs += source.finalizeDurationMs;
    target.placementsScanned += source.placementsScanned;
    target.forbiddenRegions += source.forbiddenRegions;
    target.allowedRegionCandidates += source.allowedRegionCandidates;
    target.allowedIfpVertexPoints += source.allowedIfpVertexPoints;
    target.allowedForbiddenVertexPoints += source.allowedForbiddenVertexPoints;
    target.allowedEdgeIntersectionPairs += source.allowedEdgeIntersectionPairs;
    target.allowedEdgeIntersectionBoundsSkipped += source.allowedEdgeIntersectionBoundsSkipped;
    target.allowedEdgeIntersections += source.allowedEdgeIntersections;
    target.fallbackXAnchors += source.fallbackXAnchors;
    target.fallbackYAnchors += source.fallbackYAnchors;
    target.fallbackCartesianCandidates += source.fallbackCartesianCandidates;
    target.rawCandidates += source.rawCandidates;
    target.finalCandidates += source.finalCandidates;
    target.dedupedCandidates += source.dedupedCandidates;
    target.maxFallbackCartesianCandidates = std::max(target.maxFallbackCartesianCandidates, source.maxFallbackCartesianCandidates);
    target.maxFinalCandidates = std::max(target.maxFinalCandidates, source.maxFinalCandidates);
    target.skipExactCalls += source.skipExactCalls;
    target.exactNfpCalls += source.exactNfpCalls;
    target.maxContourVertices = std::max(target.maxContourVertices, source.maxContourVertices);
    target.reservedCartesianPoints += source.reservedCartesianPoints;
    target.truncatedDropped += source.truncatedDropped;
}

void merge_diagnostics(CandidateSearchDiagnostics &target, const CandidateSearchDiagnostics &source) {
    target.rotationsTried += source.rotationsTried;
    target.anchorSetsEmpty += source.anchorSetsEmpty;
    target.candidatesChecked += source.candidatesChecked;
    target.outOfBoundsRejected += source.outOfBoundsRejected;
    target.overlapRejected += source.overlapRejected;
    target.gapRejected += source.gapRejected;
    target.toolLimitRejected += source.toolLimitRejected;
    target.minSheetCountRejected += source.minSheetCountRejected;
    target.tailSheetBudgetRejected += source.tailSheetBudgetRejected;
    target.occupancyRejected += source.occupancyRejected;
    target.parallelDispatchBatches += source.parallelDispatchBatches;
    target.parallelTasksSubmitted += source.parallelTasksSubmitted;
    target.searchDurationMs += source.searchDurationMs;
    target.enumerateSheetCandidatesDurationMs += source.enumerateSheetCandidatesDurationMs;
    target.cachedGeometryBuildDurationMs += source.cachedGeometryBuildDurationMs;
    target.legalLoopDurationMs += source.legalLoopDurationMs;
    merge_enumeration_diagnostics(target.enumeration, source.enumeration);
}

struct ScopedSearchTimer {
    explicit ScopedSearchTimer(CandidateSearchDiagnostics *target)
        : target_(target), startedAt_(std::chrono::steady_clock::now()) {}

    ~ScopedSearchTimer() {
        if (target_ == nullptr) {
            return;
        }
        target_->searchDurationMs += static_cast<std::size_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - startedAt_).count());
    }

    ScopedSearchTimer(const ScopedSearchTimer &) = delete;
    ScopedSearchTimer &operator=(const ScopedSearchTimer &) = delete;

private:
    CandidateSearchDiagnostics *target_;
    std::chrono::steady_clock::time_point startedAt_;
};

struct ScopedDurationTimer {
    explicit ScopedDurationTimer(std::size_t *target)
        : target_(target), startedAt_(std::chrono::steady_clock::now()) {}

    ~ScopedDurationTimer() {
        if (target_ == nullptr) {
            return;
        }
        *target_ += static_cast<std::size_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - startedAt_).count());
    }

    ScopedDurationTimer(const ScopedDurationTimer &) = delete;
    ScopedDurationTimer &operator=(const ScopedDurationTimer &) = delete;

private:
    std::size_t *target_;
    std::chrono::steady_clock::time_point startedAt_;
};

std::uint64_t elapsed_ms_since(const std::chrono::steady_clock::time_point &startedAt) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startedAt).count());
}

// Shared by try_replan_tail_on_spec / replan_parts_onto_spec / absorb / merge.
// Also read by place_parts_heuristic to skip dense+post-pass work when nested.
thread_local int g_sheet_replan_depth = 0;

StrategyTimingStats *strategy_timing_detail_sink(bool lightPass) {
    if (g_active_strategy_timing == nullptr || lightPass || g_sheet_replan_depth > 0) {
        return nullptr;
    }
    return g_active_strategy_timing;
}

StrategyTimingStats *strategy_timing_any_sink() {
    return g_active_strategy_timing;
}

// Full: dense + post-pass (incumbent / final polish).
// Screen: NFP main loop only — used for nested replan and sheet-combo probing.
enum class PlacementPassMode {
    Full,
    Screen
};

std::size_t estimate_rotation_work_items(const TaskContext &context, int symmetryFold) {
    const int fold = std::max(1, symmetryFold);
    const int angleLimit = std::max(1, 360 / fold);
    const int step = context.adaptiveSparseRotation && context.rotationAngleStep == 1
        ? 10
        : (context.rotationAngleStep <= 0 ? 360 : context.rotationAngleStep);
    return static_cast<std::size_t>((angleLimit + std::max(1, step) - 1) / std::max(1, step));
}

bool should_enable_parallel_pool(
    const TaskContext &context,
    std::size_t currentSheetCount,
    std::size_t workerCount,
    std::size_t rotationWorkItems = 0) {
    if (workerCount <= 1) {
        return false;
    }
    return currentSheetCount > 1 || context.sheetSpecs.size() > 1 || rotationWorkItems >= kMinParallelRotationWorkItems;
}

std::size_t contour_vertex_count(const ContourGeometry &geometry) {
    std::size_t count = 0;
    for (const auto &loop : geometry.outerContours) {
        count += loop.size();
    }
    for (const auto &hole : geometry.holes) {
        count += hole.size();
    }
    return count;
}

Rect usable_region(const SheetSpec &spec) {
    return {
        spec.marginLeft,
        spec.marginBottom,
        spec.width - spec.marginRight,
        spec.height - spec.marginTop,
    };
}

double sheet_area(const SheetSpec &spec) {
    return std::max(0.0, spec.width * spec.height);
}

double usable_area(const SheetSpec &spec) {
    const auto region = usable_region(spec);
    return std::max(0.0, region.maxX - region.minX) * std::max(0.0, region.maxY - region.minY);
}

std::pair<double, double> rotated_bbox_dimensions(const PartInstance &instance, double rotationDeg) {
    const auto radians = normalize_rotation(rotationDeg) * 3.14159265358979323846 / 180.0;
    const auto cosine = std::abs(std::cos(radians));
    const auto sine = std::abs(std::sin(radians));
    return {
        instance.bboxWidth * cosine + instance.bboxHeight * sine,
        instance.bboxWidth * sine + instance.bboxHeight * cosine,
    };
}

bool can_fit_on_empty_sheet(const TaskContext &context, const SheetSpec &spec, const PartInstance &instance) {
    const auto region = usable_region(spec);
    const auto availableWidth = std::max(0.0, region.maxX - region.minX);
    const auto availableHeight = std::max(0.0, region.maxY - region.minY);
    if (availableWidth <= 0.0 || availableHeight <= 0.0) {
        return false;
    }
    for (const auto rotation : enumerate_rotations(context, instance.symmetryFold)) {
        const auto [rotatedWidth, rotatedHeight] = rotated_bbox_dimensions(instance, rotation);
        if (rotatedWidth <= availableWidth + kEpsilon && rotatedHeight <= availableHeight + kEpsilon) {
            return true;
        }
    }
    return false;
}

double footprint_area(const PartInstance &instance) {
    if (instance.outerArea > 0.0) {
        return instance.outerArea;
    }
    return std::max(0.0, instance.bboxWidth * instance.bboxHeight);
}

// Conservative bbox-based capacity for placing copies of `instance` on a single empty `spec`.
// Uses axis-aligned grid packing of the rotated bbox plus the same-order safe gap. Returns 0 when
// the part cannot fit in any rotation. This is intentionally simple (orientations 0/90 only) so
// it stays cheap to evaluate while still catching the cases the area-only estimate misses.
std::size_t bbox_grid_capacity_on_empty_sheet(
    const TaskContext &context,
    const SheetSpec &spec,
    const PartInstance &instance) {
    const auto region = usable_region(spec);
    const auto availableWidth = std::max(0.0, region.maxX - region.minX);
    const auto availableHeight = std::max(0.0, region.maxY - region.minY);
    if (availableWidth <= 0.0 || availableHeight <= 0.0) {
        return 0;
    }
    if (instance.bboxWidth <= 0.0 || instance.bboxHeight <= 0.0) {
        return 0;
    }
    const auto gap = effective_part_gap(spec, context.partGap);
    auto capacity_for_orientation = [&](double partWidth, double partHeight) -> std::size_t {
        if (partWidth <= 0.0 || partHeight <= 0.0) {
            return 0;
        }
        if (partWidth > availableWidth + kEpsilon || partHeight > availableHeight + kEpsilon) {
            return 0;
        }
        const auto pitchX = partWidth + gap;
        const auto pitchY = partHeight + gap;
        if (pitchX <= 0.0 || pitchY <= 0.0) {
            return 0;
        }
        const auto cols = static_cast<std::size_t>(std::floor((availableWidth + gap) / pitchX));
        const auto rows = static_cast<std::size_t>(std::floor((availableHeight + gap) / pitchY));
        return cols * rows;
    };
    const auto rotated = capacity_for_orientation(instance.bboxWidth, instance.bboxHeight);
    const auto swapped = capacity_for_orientation(instance.bboxHeight, instance.bboxWidth);
    return std::max(rotated, swapped);
}

struct NewSheetSpecProfile {
    std::size_t estimatedBatchSheetCount = 1;
    std::size_t compatibleUnplacedCount = 1;
    bool completesRemainingOnOneSheet = false;
    double estimatedBatchFillRate = 0.0;
    double tailSheetUtilizationRate = 0.0;
};

NewSheetSpecProfile estimate_new_sheet_spec_profile(
    const TaskContext &context,
    const SheetSpec &spec,
    const PartInstance &instance,
    const std::deque<PartInstance> &remaining) {
    NewSheetSpecProfile profile;
    double compatibleArea = footprint_area(instance);
    profile.compatibleUnplacedCount = 1;
    std::size_t incompatibleCount = 0;

    for (const auto &candidate : remaining) {
        if (!can_fit_on_empty_sheet(context, spec, candidate)) {
            ++incompatibleCount;
            continue;
        }
        ++profile.compatibleUnplacedCount;
        compatibleArea += footprint_area(candidate);
    }

    const auto area = usable_area(spec);
    if (area <= 0.0) {
        profile.estimatedBatchSheetCount = std::numeric_limits<std::size_t>::max();
        profile.estimatedBatchFillRate = 0.0;
        return profile;
    }

    const auto areaBasedSheetCount = std::max<std::size_t>(
        1,
        static_cast<std::size_t>(std::ceil(compatibleArea / area)));

    // Cross-check the area-based estimate against a simple bbox-grid capacity. When the per-sheet
    // bbox grid cannot hold all compatible parts, raising the sheet count prevents specs with
    // higher area-density but lower geometric throughput (e.g. a small sheet that cannot fit the
    // whole batch in one go) from beating roomier specs that can finish the batch in a single
    // sheet at acceptable utilization.
    const auto gridCapacity = bbox_grid_capacity_on_empty_sheet(context, spec, instance);
    std::size_t gridBasedSheetCount = areaBasedSheetCount;
    // 0/90 AABB grid of the *current* part is only a hint. It must not explode the
    // sheet count to SIZE_MAX when every remaining part already passed
    // can_fit_on_empty_sheet (often at a non-0/90 rotation). ZX-DG-002 tail: 38
    // leftovers, 125k area, all fit 500×450, but the current part's AABB grid said
    // 4×500 (900k) vs 2×700 (630k) and opened 700; 13 parts then sat at 19% util.
    if (gridCapacity > 0 && profile.compatibleUnplacedCount > 0) {
        gridBasedSheetCount = std::max<std::size_t>(
            1,
            (profile.compatibleUnplacedCount + gridCapacity - 1) / gridCapacity);
    }

    const auto compatibleSheetCount = std::max(areaBasedSheetCount, gridBasedSheetCount);
    // "Fits on one sheet" follows area + per-part fit, not the current part's AABB
    // grid. When both specs complete on one sheet, better_new_sheet_candidate already
    // prefers the smaller blank.
    profile.completesRemainingOnOneSheet = incompatibleCount == 0 && areaBasedSheetCount == 1;
    profile.estimatedBatchSheetCount = compatibleSheetCount + incompatibleCount;
    profile.estimatedBatchFillRate = compatibleArea / (static_cast<double>(profile.estimatedBatchSheetCount) * area);
    const auto fullSheetArea = sheet_area(spec);
    profile.tailSheetUtilizationRate = fullSheetArea > 0.0 ? compatibleArea / fullSheetArea : 0.0;
    return profile;
}

std::vector<std::string> merged_board_tools(const SheetRuntime &sheet, const PartInstance &instance) {
    auto merged = merge_unique_tools(sheet.totalFrontToolList, sheet.totalBackToolList);
    merged.insert(merged.end(), instance.frontToolList.begin(), instance.frontToolList.end());
    merged.insert(merged.end(), instance.backToolList.begin(), instance.backToolList.end());
    std::sort(merged.begin(), merged.end());
    merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
    return merged;
}

Rect occupied_envelope_after(const SheetRuntime &sheet, const PlacementCandidate &candidate) {
    Rect envelope{
        candidate.x,
        candidate.y,
        candidate.x + candidate.rotatedWidth,
        candidate.y + candidate.rotatedHeight,
    };
    for (const auto &placement : sheet.placements) {
        if (placement.placedInsideHole) {
            continue;
        }
        envelope.minX = std::min(envelope.minX, placement.x);
        envelope.minY = std::min(envelope.minY, placement.y);
        envelope.maxX = std::max(envelope.maxX, placement.x + placement.rotatedWidth);
        envelope.maxY = std::max(envelope.maxY, placement.y + placement.rotatedHeight);
    }
    return envelope;
}

struct ContourCentroidXY {
    double x = 0.0;
    double y = 0.0;
};

ContourCentroidXY local_contour_centroid(const svgnest::Shape &shape) {
    double areaAcc = 0.0;
    double cxAcc = 0.0;
    double cyAcc = 0.0;
    for (const auto &loop : shape.outerContours) {
        if (loop.size() < 3) {
            continue;
        }
        double area = 0.0;
        double cx = 0.0;
        double cy = 0.0;
        for (std::size_t i = 0, n = loop.size(); i < n; ++i) {
            const auto &a = loop[i];
            const auto &b = loop[(i + 1) % n];
            const double cross = a.x * b.y - b.x * a.y;
            area += cross;
            cx += (a.x + b.x) * cross;
            cy += (a.y + b.y) * cross;
        }
        area *= 0.5;
        if (std::abs(area) <= kEpsilon) {
            continue;
        }
        cx /= (6.0 * area);
        cy /= (6.0 * area);
        const double absArea = std::abs(area);
        areaAcc += absArea;
        cxAcc += cx * absArea;
        cyAcc += cy * absArea;
    }
    if (areaAcc <= kEpsilon) {
        return {};
    }
    return {cxAcc / areaAcc, cyAcc / areaAcc};
}

void fill_candidate_envelope_metrics(const TaskContext &context, const SheetRuntime &sheet, PlacementCandidate &candidate) {
    const auto envelope = occupied_envelope_after(sheet, candidate);
    candidate.occupiedEnvelopeWidth = std::max(0.0, envelope.maxX - envelope.minX);
    candidate.occupiedEnvelopeHeight = std::max(0.0, envelope.maxY - envelope.minY);
    candidate.occupiedEnvelopeArea = candidate.occupiedEnvelopeWidth * candidate.occupiedEnvelopeHeight;

    // Trim-aware scoring (doc/input/拼板尾料切料规则.md §5): with trimming enabled,
    // a margin-tight cut below the machine minimum is EXPANDED to
    // (trimmingMinLength x trimmingMinWidth), so envelope growth inside that free
    // window is FREE — the trimmed board size does not change. Floor the scored
    // spans at the free-window size so pose selection stops flattening layouts
    // into thin bottom strips (small height, huge width) that trimming later pads
    // with pure waste; stacking into the free window now ties with stretching
    // sideways and BL/adjacency tie-breaks keep the cluster compact. Per-axis the
    // floor is the trim minimum minus that axis's margins (the trimmer measures
    // the cut from the sheet origin, so the margin band is never free).
    // trimming != 1 keeps the raw spans: behavior unchanged.
    if (context.trimming == 1) {
        const auto freeWidth = std::max(0.0,
            context.trimmingMinLength - sheet.spec.marginLeft - sheet.spec.marginRight);
        const auto freeHeight = std::max(0.0,
            context.trimmingMinWidth - sheet.spec.marginBottom - sheet.spec.marginTop);
        candidate.occupiedEnvelopeWidth = std::max(candidate.occupiedEnvelopeWidth, freeWidth);
        candidate.occupiedEnvelopeHeight = std::max(candidate.occupiedEnvelopeHeight, freeHeight);
        candidate.occupiedEnvelopeArea = candidate.occupiedEnvelopeWidth * candidate.occupiedEnvelopeHeight;
    }

    if (sheet.placements.empty()) {
        candidate.nearestPlacedDistance = 0.0;
        return;
    }
    const auto candidateCx = candidate.x + candidate.rotatedWidth * 0.5;
    const auto candidateCy = candidate.y + candidate.rotatedHeight * 0.5;
    double nearest = std::numeric_limits<double>::max();
    for (const auto &placement : sheet.placements) {
        if (placement.placedInsideHole) {
            continue;
        }
        const auto placedCx = placement.x + placement.rotatedWidth * 0.5;
        const auto placedCy = placement.y + placement.rotatedHeight * 0.5;
        nearest = std::min(nearest, std::hypot(candidateCx - placedCx, candidateCy - placedCy));
    }
    candidate.nearestPlacedDistance =
        nearest == std::numeric_limits<double>::max() ? 0.0 : nearest;
}

std::size_t count_same_morder_on_sheet(const SheetRuntime &sheet, const std::string &morderNo) {
    std::size_t count = 0;
    for (const auto &placement : sheet.placements) {
        if (!placement.placedInsideHole && placement.morder_no == morderNo) {
            ++count;
        }
    }
    return count;
}

bool can_still_reach_min_sheet_count(
    const TaskContext &context,
    const std::vector<SheetRuntime> & /*sheets*/,
    const PartInstance &instance,
    std::size_t /*candidateSheetSeq*/) {
    // Precheck stores AABB/area-based minSheetCount as an estimate of sheets needed.
    // Enforcing it as a hard "must spread across >= N sheets" floor rejects denser
    // concave interlocking that finishes on fewer boards and forces extra sheets.
    // Placement only requires the order to exist; geometry/gap checks remain elsewhere.
    return find_order(context, instance.morder_no) != nullptr;
}

std::size_t count_placed_parts(const std::vector<SheetRuntime> &sheets) {
    std::size_t placed = 0;
    for (const auto &sheet : sheets) {
        placed += sheet.placements.size();
    }
    return placed;
}

std::size_t count_successful_orders_after(const TaskContext &context, const std::vector<SheetRuntime> &sheets, const PartInstance &instance) {
    std::unordered_map<std::string, std::size_t> placedByOrder;
    for (const auto &sheet : sheets) {
        for (const auto &placement : sheet.placements) {
            ++placedByOrder[placement.morder_no];
        }
    }
    ++placedByOrder[instance.morder_no];

    std::size_t successfulOrders = 0;
    for (const auto &order : context.orderContexts) {
        if (order.status != OrderStatus::Pending) {
            continue;
        }
        if (placedByOrder[order.morder_no] == static_cast<std::size_t>(std::max(order.quantity, 0))) {
            ++successfulOrders;
        }
    }
    return successfulOrders;
}

bool inevitably_under_threshold(const TaskContext &context, const SheetRuntime &sheet, double extraGrossArea, double remainingUnplacedAreaAfter) {
    if (context.triggerType != "1" || context.minUtilizationRate <= 0.0) {
        return false;
    }
    const double sheetArea = sheet.spec.width * sheet.spec.height;
    if (sheetArea <= 0.0) {
        return false;
    }
    const double bestPossibleGrossArea = sheet.grossAreaUsed + extraGrossArea + remainingUnplacedAreaAfter;
    return bestPossibleGrossArea + kEpsilon < context.minUtilizationRate * sheetArea;
}

bool violates_tail_sheet_budget(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const SheetRuntime &candidateSheet,
    const PartInstance &instance,
    const PlacementCandidate &candidate) {
    if (context.triggerType != "1" || context.minUtilizationRate <= 0.0) {
        return false;
    }

    const std::size_t projectedSheetCount = sheets.size() + (candidate.createNewSheet ? 1 : 0);
    if (projectedSheetCount == 0) {
        return false;
    }
    const std::size_t tailSheetIndex = projectedSheetCount - 1;

    common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
        {"msg", common::json_string("DEBUG_BUDGET_START")},
        {"sheetsSize", common::json_value(sheets.size())},
        {"createNewSheet", common::json_value(candidate.createNewSheet)},
        {"projectedSheetCount", common::json_value(projectedSheetCount)},
        {"tailSheetIndex", common::json_value(tailSheetIndex)},
        {"instId", common::json_string(instance.instanceId)},
        {"remainingUnplacedAreaAfter", common::json_value(candidate.remainingUnplacedAreaAfter)});

    for (std::size_t index = 0; index < sheets.size(); ++index) {
        const bool targetExistingSheet = !candidate.createNewSheet && index == candidate.sheetIndex;
        const bool isUnder = inevitably_under_threshold(context, sheets[index], targetExistingSheet ? instance.outerArea : 0.0, candidate.remainingUnplacedAreaAfter);
        common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
            {"msg", common::json_string("DEBUG_BUDGET_LOOP")},
            {"index", common::json_value(index)},
            {"grossAreaUsed", common::json_value(sheets[index].grossAreaUsed)},
            {"extra", common::json_value(targetExistingSheet ? instance.outerArea : 0.0)},
            {"isUnder", common::json_value(isUnder)},
            {"isNotTail", common::json_value(index != tailSheetIndex)});
        if (isUnder) {
            if (index != tailSheetIndex) {
                common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
                    {"msg", common::json_string("DEBUG_BUDGET_VIOLATED_EXISTING")},
                    {"index", common::json_value(index)});
                return true;
            }
        }
    }

    if (candidate.createNewSheet) {
        const bool isUnder = inevitably_under_threshold(context, candidateSheet, instance.outerArea, candidate.remainingUnplacedAreaAfter);
        common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
            {"msg", common::json_string("DEBUG_BUDGET_NEW")},
            {"isUnder", common::json_value(isUnder)});
        if (isUnder) {
            common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
                {"msg", common::json_string("DEBUG_BUDGET_NEW_UNDER")},
                {"sheetsSize", common::json_value(sheets.size())},
                {"tailSheetIndex", common::json_value(tailSheetIndex)});
            return sheets.size() != tailSheetIndex;
        }
    }

    return false;
}

struct CachedPlacementGeometry {
    const PlacementRuntime *placement = nullptr;
    std::vector<svgnest::Loop> outerContours;
};

std::vector<svgnest::Loop> translate_outer_contours(const svgnest::Shape &shape, double x, double y) {
    std::vector<svgnest::Loop> translated;
    translated.reserve(shape.outerContours.size());
    for (const auto &loop : shape.outerContours) {
        translated.push_back(svgnest::translate_loop(loop, x, y));
    }
    return translated;
}

std::vector<CachedPlacementGeometry> build_cached_placement_geometry(
    const TaskContext &context,
    const SheetRuntime &sheet,
    NfpCacheManager &cache) {
    std::vector<CachedPlacementGeometry> geometries;
    geometries.reserve(sheet.placements.size());
    for (const auto &placement : sheet.placements) {
        CachedPlacementGeometry geometry;
        geometry.placement = &placement;
        const auto preprocessed = cache.get_or_create_preprocessed_contour(context, placement.contour_id, placement.rotationDeg);
        if (preprocessed.has_value()) {
            geometry.outerContours = translate_outer_contours(preprocessed->rotatedShape, placement.x, placement.y);
        }
        geometries.push_back(std::move(geometry));
    }
    return geometries;
}

double cached_local_squared_distance(const svgnest::Point &lhs, const svgnest::Point &rhs) {
    const auto dx = lhs.x - rhs.x;
    const auto dy = lhs.y - rhs.y;
    return dx * dx + dy * dy;
}

double cached_cross(const svgnest::Point &a, const svgnest::Point &b, const svgnest::Point &c) {
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

bool cached_bounds_overlap(const svgnest::Bounds &lhs, const svgnest::Bounds &rhs) {
    return !(lhs.maxX < rhs.minX - kGeometryTolerance ||
             rhs.maxX < lhs.minX - kGeometryTolerance ||
             lhs.maxY < rhs.minY - kGeometryTolerance ||
             rhs.maxY < lhs.minY - kGeometryTolerance);
}

bool cached_point_on_segment_tolerant(const svgnest::Point &point, const svgnest::Point &start, const svgnest::Point &end) {
    const auto dx = end.x - start.x;
    const auto dy = end.y - start.y;
    const auto lengthSquared = dx * dx + dy * dy;
    if (lengthSquared <= kGeometryTolerance * kGeometryTolerance) {
        return cached_local_squared_distance(point, start) <= kGeometryTolerance * kGeometryTolerance;
    }

    const auto projected = ((point.x - start.x) * dx + (point.y - start.y) * dy) / lengthSquared;
    if (projected < -kGeometryTolerance || projected > 1.0 + kGeometryTolerance) {
        return false;
    }

    const auto nearest = svgnest::Point{start.x + projected * dx, start.y + projected * dy};
    return cached_local_squared_distance(point, nearest) <= kGeometryTolerance * kGeometryTolerance;
}

int cached_orientation_sign(const svgnest::Point &a, const svgnest::Point &b, const svgnest::Point &c) {
    const auto abLength = std::hypot(b.x - a.x, b.y - a.y);
    const auto tolerance = kGeometryTolerance * std::max(1.0, abLength);
    const auto value = cached_cross(a, b, c);
    if (value > tolerance) {
        return 1;
    }
    if (value < -tolerance) {
        return -1;
    }
    return 0;
}

bool cached_segments_intersect_tolerant(
    const svgnest::Point &a1,
    const svgnest::Point &a2,
    const svgnest::Point &b1,
    const svgnest::Point &b2) {
    const auto o1 = cached_orientation_sign(a1, a2, b1);
    const auto o2 = cached_orientation_sign(a1, a2, b2);
    const auto o3 = cached_orientation_sign(b1, b2, a1);
    const auto o4 = cached_orientation_sign(b1, b2, a2);

    if (o1 == 0 && cached_point_on_segment_tolerant(b1, a1, a2)) {
        return true;
    }
    if (o2 == 0 && cached_point_on_segment_tolerant(b2, a1, a2)) {
        return true;
    }
    if (o3 == 0 && cached_point_on_segment_tolerant(a1, b1, b2)) {
        return true;
    }
    if (o4 == 0 && cached_point_on_segment_tolerant(a2, b1, b2)) {
        return true;
    }
    return o1 != o2 && o3 != o4;
}

bool cached_loop_edges_intersect_tolerant(const svgnest::Loop &lhsLoop, const svgnest::Loop &rhsLoop) {
    for (std::size_t lhsIndex = 0; lhsIndex < lhsLoop.size(); ++lhsIndex) {
        const auto &a1 = lhsLoop[lhsIndex];
        const auto &a2 = lhsLoop[(lhsIndex + 1) % lhsLoop.size()];
        for (std::size_t rhsIndex = 0; rhsIndex < rhsLoop.size(); ++rhsIndex) {
            const auto &b1 = rhsLoop[rhsIndex];
            const auto &b2 = rhsLoop[(rhsIndex + 1) % rhsLoop.size()];
            if (cached_segments_intersect_tolerant(a1, a2, b1, b2)) {
                return true;
            }
        }
    }
    return false;
}

bool cached_loop_contains_vertex(const svgnest::Loop &outer, const svgnest::Loop &inner) {
    for (const auto &point : inner) {
        if (svgnest::point_in_polygon(point, outer)) {
            return true;
        }
    }
    return false;
}

bool cached_loop_intersects_tolerant(const svgnest::Loop &lhsLoop, const svgnest::Loop &rhsLoop) {
    if (lhsLoop.size() < 3 || rhsLoop.size() < 3) {
        return false;
    }
    if (!cached_bounds_overlap(svgnest::bounds_of_loop(lhsLoop), svgnest::bounds_of_loop(rhsLoop))) {
        return false;
    }
    if (cached_loop_edges_intersect_tolerant(lhsLoop, rhsLoop)) {
        return true;
    }
    return cached_loop_contains_vertex(lhsLoop, rhsLoop) || cached_loop_contains_vertex(rhsLoop, lhsLoop);
}
bool cached_loops_intersect(const std::vector<svgnest::Loop> &lhsLoops, const std::vector<svgnest::Loop> &rhsLoops) {
    for (const auto &lhsLoop : lhsLoops) {
        for (const auto &rhsLoop : rhsLoops) {
            // cached_loop_intersects_tolerant already performs bounds pruning,
            // edge-intersection and bidirectional vertex containment — a complete
            // polygon-intersection test. The former svgnest::polygon_intersects /
            // polygon_contains_polygon calls were redundant duplicates on this
            // hot path (invoked per placement in legal_on_sheet).
            if (cached_loop_intersects_tolerant(lhsLoop, rhsLoop)) {
                return true;
            }
        }
    }
    return false;
}

double cached_squared_distance(const svgnest::Point &lhs, const svgnest::Point &rhs) {
    const auto dx = lhs.x - rhs.x;
    const auto dy = lhs.y - rhs.y;
    return dx * dx + dy * dy;
}

double cached_point_segment_distance_squared(const svgnest::Point &point, const svgnest::Point &start, const svgnest::Point &end) {
    const auto dx = end.x - start.x;
    const auto dy = end.y - start.y;
    const auto lengthSquared = dx * dx + dy * dy;
    if (lengthSquared <= 1e-18) {
        return cached_squared_distance(point, start);
    }

    const auto t = std::clamp(((point.x - start.x) * dx + (point.y - start.y) * dy) / lengthSquared, 0.0, 1.0);
    return cached_squared_distance(point, {start.x + t * dx, start.y + t * dy});
}

double cached_segment_distance_squared(
    const svgnest::Point &a1,
    const svgnest::Point &a2,
    const svgnest::Point &b1,
    const svgnest::Point &b2) {
    // The tolerant intersection test already covers crossing, touching and
    // endpoint-on-segment cases within kGeometryTolerance. The follow-up
    // svgnest::segments_intersect + 4x point_on_segment calls were redundant
    // (the tolerant version returning false implies they are too) and dominated
    // the inner loop of cached_loops_distance's O(V1*V2) scan.
    if (cached_segments_intersect_tolerant(a1, a2, b1, b2)) {
        return 0.0;
    }

    return std::min({
        cached_point_segment_distance_squared(a1, b1, b2),
        cached_point_segment_distance_squared(a2, b1, b2),
        cached_point_segment_distance_squared(b1, a1, a2),
        cached_point_segment_distance_squared(b2, a1, a2),
    });
}

std::optional<double> cached_loops_distance(const std::vector<svgnest::Loop> &lhsLoops, const std::vector<svgnest::Loop> &rhsLoops) {
    double bestSquared = std::numeric_limits<double>::max();
    // Pre-compute per-loop bounds so far-apart loop pairs are skipped without an
    // O(V1*V2) edge scan. This is the single biggest win for large contours.
    for (const auto &lhsLoop : lhsLoops) {
        if (lhsLoop.size() < 2) {
            continue;
        }
        const auto lhsBounds = svgnest::bounds_of_loop(lhsLoop);
        for (const auto &rhsLoop : rhsLoops) {
            if (rhsLoop.size() < 2) {
                continue;
            }
            const auto rhsBounds = svgnest::bounds_of_loop(rhsLoop);
            // AABB distance lower bound: if the two bounding boxes are already
            // farther apart than the current best, no edge pair can improve it.
            const double dxBox = (lhsBounds.minX > rhsBounds.maxX)
                ? (lhsBounds.minX - rhsBounds.maxX)
                : (rhsBounds.minX > lhsBounds.maxX ? (rhsBounds.minX - lhsBounds.maxX) : 0.0);
            const double dyBox = (lhsBounds.minY > rhsBounds.maxY)
                ? (lhsBounds.minY - rhsBounds.maxY)
                : (rhsBounds.minY > lhsBounds.maxY ? (rhsBounds.minY - lhsBounds.maxY) : 0.0);
            const double boxDistSquared = dxBox * dxBox + dyBox * dyBox;
            if (boxDistSquared >= bestSquared) {
                continue;
            }
            for (std::size_t lhsIndex = 0; lhsIndex < lhsLoop.size(); ++lhsIndex) {
                const auto &a1 = lhsLoop[lhsIndex];
                const auto &a2 = lhsLoop[(lhsIndex + 1) % lhsLoop.size()];
                for (std::size_t rhsIndex = 0; rhsIndex < rhsLoop.size(); ++rhsIndex) {
                    const auto &b1 = rhsLoop[rhsIndex];
                    const auto &b2 = rhsLoop[(rhsIndex + 1) % rhsLoop.size()];
                    bestSquared = std::min(bestSquared, cached_segment_distance_squared(a1, a2, b1, b2));
                    if (bestSquared <= 1e-6) {
                        return 0.0;
                    }
                }
            }
        }
    }

    if (bestSquared == std::numeric_limits<double>::max()) {
        return std::nullopt;
    }
    return std::sqrt(bestSquared);
}

bool legal_on_sheet(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const SheetRuntime &sheet,
    const PartInstance &instance,
    const PlacementCandidate &candidate,
    CandidateSearchDiagnostics *diagnostics = nullptr,
    const std::vector<CachedPlacementGeometry> *cachedPlacementGeometry = nullptr,
    const svgnest::Shape *candidateRotatedShape = nullptr) {
    const auto region = usable_region(sheet.spec);
    // Contour-in-sheet, not AABB-in-sheet: an L/U interlocking pose often has empty
    // AABB corners hanging past the usable edge while the solid contour still fits.
    // Rejecting those forces an unnecessary new_sheet even when geometry is legal.
    bool outOfBounds = false;
    if (candidateRotatedShape != nullptr && !candidateRotatedShape->outerContours.empty()) {
        const auto loops = translate_outer_contours(*candidateRotatedShape, candidate.x, candidate.y);
        for (const auto &loop : loops) {
            for (const auto &point : loop) {
                if (point.x + kEpsilon < region.minX || point.y + kEpsilon < region.minY ||
                    point.x > region.maxX + kEpsilon || point.y > region.maxY + kEpsilon) {
                    outOfBounds = true;
                    break;
                }
            }
            if (outOfBounds) {
                break;
            }
        }
    } else if (candidate.x < region.minX || candidate.y < region.minY ||
               candidate.x + candidate.rotatedWidth > region.maxX ||
               candidate.y + candidate.rotatedHeight > region.maxY) {
        outOfBounds = true;
    }
    if (outOfBounds) {
        if (diagnostics != nullptr) {
            ++diagnostics->outOfBoundsRejected;
        }
        return false;
    }

    PlacementRuntime runtimeCandidate;
    runtimeCandidate.instanceId = instance.instanceId;
    runtimeCandidate.morder_no = instance.morder_no;
    runtimeCandidate.model = instance.model;
    runtimeCandidate.contour_id = instance.contour_id;
    runtimeCandidate.x = candidate.x;
    runtimeCandidate.y = candidate.y;
    runtimeCandidate.rotationDeg = candidate.rotationDeg;
    runtimeCandidate.rotatedWidth = candidate.rotatedWidth;
    runtimeCandidate.rotatedHeight = candidate.rotatedHeight;
    runtimeCandidate.blankAllowance = instance.blankAllowance;

    std::vector<svgnest::Loop> cachedCandidateOuterContours;
    bool candidateOuterContoursBuilt = false;
    auto candidateOuterContours = [&]() -> const std::vector<svgnest::Loop> * {
        if (candidateRotatedShape == nullptr || candidateRotatedShape->outerContours.empty()) {
            return nullptr;
        }
        if (!candidateOuterContoursBuilt) {
            cachedCandidateOuterContours = translate_outer_contours(*candidateRotatedShape, candidate.x, candidate.y);
            candidateOuterContoursBuilt = true;
        }
        return &cachedCandidateOuterContours;
    };

    auto rejectOverlap = [&]() {
        if (diagnostics != nullptr) {
            ++diagnostics->overlapRejected;
        }
        return false;
    };
    auto rejectGap = [&]() {
        if (diagnostics != nullptr) {
            ++diagnostics->gapRejected;
        }
        return false;
    };

    auto checkPlacement = [&](const PlacementRuntime &placement, const CachedPlacementGeometry *cachedGeometry) {
        // Hole-nested parts are constrained by their parent (same as tighten/trial).
        if (placement.placedInsideHole) {
            return true;
        }
        const auto minGap = effective_part_gap(sheet.spec, context.partGap);
        const bool boxesOverlap = placement_boxes_overlap(runtimeCandidate, placement);
        if (!boxesOverlap && placement_box_distance(runtimeCandidate, placement) + kGeometryTolerance >= minGap) {
            return true;
        }

        if (cachedGeometry != nullptr) {
            const auto *candidateContours = candidateOuterContours();
            if (candidateContours != nullptr && !cachedGeometry->outerContours.empty() && !candidateContours->empty()) {
                if (boxesOverlap && cached_loops_intersect(*candidateContours, cachedGeometry->outerContours)) {
                    return rejectOverlap();
                }
                const auto distance = cached_loops_distance(*candidateContours, cachedGeometry->outerContours);
                if (distance.has_value() && *distance + kGeometryTolerance >= minGap) {
                    return true;
                }
                return rejectGap();
            }
        }
        if (boxesOverlap && placements_overlap_geometry(context, runtimeCandidate, placement)) {
            return rejectOverlap();
        }
        if (!placements_satisfy_min_gap(context, runtimeCandidate, placement, minGap)) {
            return rejectGap();
        }
        return true;
    };

    if (cachedPlacementGeometry != nullptr) {
        for (const auto &geometry : *cachedPlacementGeometry) {
            if (geometry.placement == nullptr) {
                continue;
            }
            if (!checkPlacement(*geometry.placement, &geometry)) {
                return false;
            }
        }
    } else {
        for (const auto &placement : sheet.placements) {
            if (!checkPlacement(placement, nullptr)) {
                return false;
            }
        }
    }

    if (merged_board_tools(sheet, instance).size() > context.maxToolMerge) {
        if (diagnostics != nullptr) {
            ++diagnostics->toolLimitRejected;
        }
        return false;
    }

    if (!can_still_reach_min_sheet_count(context, sheets, instance, candidate.createNewSheet ? sheets.size() + 1 : sheet.seqNo)) {
        if (diagnostics != nullptr) {
            ++diagnostics->minSheetCountRejected;
        }
        return false;
    }

    // Auto-trigger utilization pruning has been relaxed: parts are allowed to
    // open new sheets even when the resulting non-tail sheet would fall below
    // the minimum utilization threshold.  The task still ends up FAILED because
    // plan_satisfies_tail_sheet_utilization (the final post-placement check)
    // catches the under-threshold non-tail sheet.  Removing this pre-prune lets
    // downstream data consumers see the actually-placed parts instead of having
    // them silently dropped into unplacedInstances.
    if (violates_tail_sheet_budget(context, sheets, sheet, instance, candidate)) {
        if (diagnostics != nullptr) {
            ++diagnostics->tailSheetBudgetRejected;
        }
        common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
            {"msg", common::json_string("placement_opened_under_threshold_sheet")},
            {"taskId", common::json_string(context.taskId)},
            {"sheetId", common::json_string(sheet.sheetId)},
            {"instanceId", common::json_string(instance.instanceId)},
            {"createNewSheet", common::json_value(candidate.createNewSheet)},
            {"note", common::json_string("sheet will fail final utilization validation")});
    }

    return true;
}

bool better_existing_candidate(const PlacementCandidate &lhs, const PlacementCandidate &rhs) {
    // Fill earlier sheets first. Same-morder clustering must NOT pull parts onto a
    // later sheet when an earlier sheet still has a legal pose (logs: 0020-I7 was
    // legal at sheet0 (652,8) but preferred sheet1 for sameMorderCount).
    if (lhs.sheetIndex != rhs.sheetIndex) {
        return lhs.sheetIndex < rhs.sheetIndex;
    }
    if (lhs.sameMorderCountOnSheet != rhs.sameMorderCountOnSheet) {
        return lhs.sameMorderCountOnSheet > rhs.sameMorderCountOnSheet;
    }
    if (std::abs(lhs.grossRate - rhs.grossRate) > kEpsilon) {
        return lhs.grossRate > rhs.grossRate;
    }
    if (std::abs(lhs.remainingArea - rhs.remainingArea) > kEpsilon) {
        return lhs.remainingArea < rhs.remainingArea;
    }
    // Clearly denser envelope still wins (keeps L/U pocket nesting). Near-equal
    // envelopes break ties with adjacency so the last part does not drift far away.
    const auto largerEnvelope = std::max(lhs.occupiedEnvelopeArea, rhs.occupiedEnvelopeArea);
    if (largerEnvelope > kEpsilon &&
        std::abs(lhs.occupiedEnvelopeArea - rhs.occupiedEnvelopeArea) >
            kEnvelopeNearEqualRatio * largerEnvelope) {
        return lhs.occupiedEnvelopeArea < rhs.occupiedEnvelopeArea;
    }
    if (std::abs(lhs.nearestPlacedDistance - rhs.nearestPlacedDistance) > kEpsilon) {
        return lhs.nearestPlacedDistance < rhs.nearestPlacedDistance;
    }
    if (std::abs(lhs.occupiedEnvelopeHeight - rhs.occupiedEnvelopeHeight) > kEpsilon) {
        return lhs.occupiedEnvelopeHeight < rhs.occupiedEnvelopeHeight;
    }
    if (std::abs(lhs.occupiedEnvelopeWidth - rhs.occupiedEnvelopeWidth) > kEpsilon) {
        return lhs.occupiedEnvelopeWidth < rhs.occupiedEnvelopeWidth;
    }
    if (lhs.y != rhs.y) {
        return lhs.y < rhs.y;
    }
    if (lhs.x != rhs.x) {
        return lhs.x < rhs.x;
    }
    if (lhs.sheetIndex != rhs.sheetIndex) {
        return lhs.sheetIndex < rhs.sheetIndex;
    }
    // Same-anchor mirrored poses (0/180, 90/270) share AABB, y and x, so the
    // rotationDeg tie-break below would always keep the smaller angle and pin
    // asymmetric parts narrow side down. Prefer mass toward the bottom (wide
    // side down) then the left, mirroring the empty-sheet seed rule above.
    // Symmetric contours have coincident centroids and fall through untouched.
    if (std::abs(lhs.contourCentroidY - rhs.contourCentroidY) > kEpsilon) {
        return lhs.contourCentroidY < rhs.contourCentroidY;
    }
    if (std::abs(lhs.contourCentroidX - rhs.contourCentroidX) > kEpsilon) {
        return lhs.contourCentroidX < rhs.contourCentroidX;
    }
    return lhs.rotationDeg < rhs.rotationDeg;
}

bool same_existing_score(const PlacementCandidate &lhs, const PlacementCandidate &rhs) {
    return std::abs(lhs.y - rhs.y) <= kEpsilon && std::abs(lhs.x - rhs.x) <= kEpsilon;
}

bool better_new_sheet_candidate(const PlacementCandidate &lhs, const PlacementCandidate &rhs) {
    if (lhs.successfulMordersAfter != rhs.successfulMordersAfter) {
        return lhs.successfulMordersAfter > rhs.successfulMordersAfter;
    }
    if (lhs.placedPartCountAfter != rhs.placedPartCountAfter) {
        return lhs.placedPartCountAfter > rhs.placedPartCountAfter;
    }
    if (lhs.compatibleUnplacedCount != rhs.compatibleUnplacedCount) {
        return lhs.compatibleUnplacedCount > rhs.compatibleUnplacedCount;
    }
    // Tail / sparse batch: when both specs can finish remaining parts on one
    // sheet, prefer the smaller board (higher utilization) before batch heuristics
    // that might still favor a roomier sheet.
    if (lhs.completesRemainingOnOneSheet && rhs.completesRemainingOnOneSheet) {
        if (std::abs(lhs.tailSheetUtilizationRate - rhs.tailSheetUtilizationRate) > kEpsilon) {
            return lhs.tailSheetUtilizationRate > rhs.tailSheetUtilizationRate;
        }
        const auto lhsSheetArea = sheet_area(lhs.spec);
        const auto rhsSheetArea = sheet_area(rhs.spec);
        if (std::abs(lhsSheetArea - rhsSheetArea) > kEpsilon) {
            return lhsSheetArea < rhsSheetArea;
        }
    }
    // Prefer lower estimated total blank area before fill-rate. Fill-rate alone can
    // favor many small boards even when their estimated total area is worse
    // (ZX-DG-002: 4 remainders → 4×300×200 @240k beat 1×500×450 @225k on fill-rate).
    const auto lhsEstimatedArea = static_cast<double>(lhs.estimatedBatchSheetCount) * sheet_area(lhs.spec);
    const auto rhsEstimatedArea = static_cast<double>(rhs.estimatedBatchSheetCount) * sheet_area(rhs.spec);
    if (std::abs(lhsEstimatedArea - rhsEstimatedArea) > kEpsilon) {
        return lhsEstimatedArea < rhsEstimatedArea;
    }
    if (lhs.estimatedBatchSheetCount != rhs.estimatedBatchSheetCount) {
        return lhs.estimatedBatchSheetCount < rhs.estimatedBatchSheetCount;
    }
    if (lhs.completesRemainingOnOneSheet != rhs.completesRemainingOnOneSheet) {
        return lhs.completesRemainingOnOneSheet;
    }
    if (std::abs(lhs.estimatedBatchFillRate - rhs.estimatedBatchFillRate) > kEpsilon) {
        return lhs.estimatedBatchFillRate > rhs.estimatedBatchFillRate;
    }
    if (std::abs(lhs.tailSheetUtilizationRate - rhs.tailSheetUtilizationRate) > kEpsilon) {
        return lhs.tailSheetUtilizationRate > rhs.tailSheetUtilizationRate;
    }
    if (lhs.sheetCountAfter != rhs.sheetCountAfter) {
        return lhs.sheetCountAfter < rhs.sheetCountAfter;
    }
    if (lhs.grossRate != rhs.grossRate) {
        return lhs.grossRate > rhs.grossRate;
    }
    if (lhs.remainingArea != rhs.remainingArea) {
        return lhs.remainingArea < rhs.remainingArea;
    }
    if (lhs.spec.sizeType != rhs.spec.sizeType) {
        return lhs.spec.sizeType < rhs.spec.sizeType;
    }
    // Empty-sheet 0°/180° poses share the same AABB. Prefer mass toward the
    // bottom (wide side down) then the left — before the BLF x/y tie-break,
    // which would otherwise keep a mass-right 180° seed pinned at the left
    // margin and block the interlocking partner.
    if (std::abs(lhs.contourCentroidY - rhs.contourCentroidY) > kEpsilon) {
        return lhs.contourCentroidY < rhs.contourCentroidY;
    }
    if (std::abs(lhs.contourCentroidX - rhs.contourCentroidX) > kEpsilon) {
        return lhs.contourCentroidX < rhs.contourCentroidX;
    }
    if (lhs.y != rhs.y) {
        return lhs.y < rhs.y;
    }
    if (lhs.x != rhs.x) {
        return lhs.x < rhs.x;
    }
    return lhs.rotationDeg < rhs.rotationDeg;
}

std::vector<double> coarse_rotations(const TaskContext &context, int symmetryFold) {
    if (!context.adaptiveSparseRotation || context.rotationAngleStep != 1) {
        return enumerate_rotations(context, symmetryFold);
    }

    std::vector<double> rotations;
    const int fold = std::max(1, symmetryFold);
    const int angleLimit = std::max(1, 360 / fold);
    for (int degree = 0; degree < angleLimit; degree += 10) {
        rotations.push_back(normalize_rotation(static_cast<double>(degree)));
    }
    if (rotations.empty()) {
        rotations.push_back(0.0);
    }
    return rotations;
}

std::vector<double> refined_rotations(const TaskContext &context, int symmetryFold, const std::vector<double> &coarseBestRotations) {
    if (!context.adaptiveSparseRotation || context.rotationAngleStep != 1 || coarseBestRotations.empty()) {
        return enumerate_rotations(context, symmetryFold);
    }

    const int fold = std::max(1, symmetryFold);
    const int angleLimit = std::max(1, 360 / fold);
    std::vector<double> rotations;
    for (const auto coarseRotation : coarseBestRotations) {
        const int coarseDegree = static_cast<int>(std::llround(normalize_rotation(coarseRotation)));
        const int from = std::max(0, coarseDegree - 10);
        const int to = std::min(angleLimit - 1, coarseDegree + 10);
        for (int degree = from; degree <= to; ++degree) {
            rotations.push_back(normalize_rotation(static_cast<double>(degree)));
        }
    }
    std::sort(rotations.begin(), rotations.end());
    rotations.erase(std::unique(rotations.begin(), rotations.end()), rotations.end());
    if (rotations.empty()) {
        rotations.push_back(0.0);
    }
    return rotations;
}

std::vector<double> full_rotations(const TaskContext &context, int symmetryFold) {
    return enumerate_rotations(context, symmetryFold);
}

double sum_outer_area(const std::deque<PartInstance> &instances) {
    double total = 0.0;
    for (const auto &instance : instances) {
        total += instance.outerArea;
    }
    return total;
}

void update_sheet_totals(SheetRuntime &sheet, const PartInstance &instance) {
    sheet.grossAreaUsed += instance.outerArea;
    sheet.netAreaUsed += instance.netArea;
    sheet.totalFrontToolList.insert(sheet.totalFrontToolList.end(), instance.frontToolList.begin(), instance.frontToolList.end());
    sheet.totalBackToolList.insert(sheet.totalBackToolList.end(), instance.backToolList.begin(), instance.backToolList.end());
    std::sort(sheet.totalFrontToolList.begin(), sheet.totalFrontToolList.end());
    sheet.totalFrontToolList.erase(std::unique(sheet.totalFrontToolList.begin(), sheet.totalFrontToolList.end()), sheet.totalFrontToolList.end());
    std::sort(sheet.totalBackToolList.begin(), sheet.totalBackToolList.end());
    sheet.totalBackToolList.erase(std::unique(sheet.totalBackToolList.begin(), sheet.totalBackToolList.end()), sheet.totalBackToolList.end());
}

bool occupancy_rejects_pose(
    const OccupancyGrid &grid,
    const svgnest::Shape *candidateRotatedShape,
    double x,
    double y,
    double rotatedWidth,
    double rotatedHeight) {
    if (!grid.collides_aabb(x, y, rotatedWidth, rotatedHeight, /*margin=*/0.0)) {
        return false;
    }
    if (candidateRotatedShape != nullptr && !candidateRotatedShape->outerContours.empty()) {
        return grid.collides_loops(candidateRotatedShape->outerContours, x, y);
    }
    return true;
}

OccupancyGrid make_sheet_occupancy_grid(const SheetRuntime &sheet, const TaskContext &context) {
    // Dilate by part gap so occupancy rejects gap-illegal poses before legal_on_sheet.
    return build_occupancy_grid(
        sheet, context, /*cellSize=*/2.0, effective_part_gap(sheet.spec, context.partGap));
}

std::optional<PlacementCandidate> best_existing_candidate_for_rotation(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const SheetRuntime &sheet,
    std::size_t sheetIndex,
    const PartInstance &instance,
    double rotation,
    double remainingUnplacedAreaAfter,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    CandidateSearchDiagnostics *diagnostics = nullptr,
    const OccupancyGrid *occupancyGrid = nullptr) {
    if (diagnostics != nullptr) {
        ++diagnostics->rotationsTried;
    }
    const auto preprocessed = cache.get_or_create_preprocessed_contour(context, instance.contour_id, rotation);
    const auto fallbackDimensions = cache.get_or_create_preprocessed(
        instance.contour_id,
        instance.bboxWidth,
        instance.bboxHeight,
        rotation,
        sheet.spec.sizeType);
    const auto rotatedWidth = preprocessed.has_value() ? preprocessed->rotatedWidth : fallbackDimensions.first;
    const auto rotatedHeight = preprocessed.has_value() ? preprocessed->rotatedHeight : fallbackDimensions.second;
    const auto enumerateStartedAt = std::chrono::steady_clock::now();
    const auto points = libnestEngine.enumerate_sheet_candidates(
        context,
        sheet,
        instance,
        rotation,
        cache,
        diagnostics == nullptr ? nullptr : &diagnostics->enumeration);
    if (diagnostics != nullptr) {
        diagnostics->enumerateSheetCandidatesDurationMs += elapsed_ms_since(enumerateStartedAt);
    }
    if (diagnostics != nullptr && points.empty()) {
        ++diagnostics->anchorSetsEmpty;
    }
    const auto *candidateRotatedShape = preprocessed.has_value() && !preprocessed->rotatedShape.outerContours.empty()
        ? &preprocessed->rotatedShape
        : nullptr;
    // Rotated-contour centroid in local origin-pinned coordinates. Depends only
    // on the rotation, so compute once here and translate per candidate point.
    // Feeds the mirror-pose tie-break in better_existing_candidate (wide side down).
    ContourCentroidXY localCentroid{rotatedWidth * 0.5, rotatedHeight * 0.5};
    if (candidateRotatedShape != nullptr) {
        const auto computedCentroid = local_contour_centroid(*candidateRotatedShape);
        if (std::abs(computedCentroid.x) > kEpsilon || std::abs(computedCentroid.y) > kEpsilon) {
            localCentroid = computedCentroid;
        }
    }
    std::vector<CachedPlacementGeometry> cachedPlacementGeometry;
    const std::vector<CachedPlacementGeometry> *cachedPlacementGeometryPtr = nullptr;
    if (candidateRotatedShape != nullptr && sheet.placements.size() >= kMinCachedGeometryPlacements) {
        const auto cachedGeometryStartedAt = std::chrono::steady_clock::now();
        cachedPlacementGeometry = build_cached_placement_geometry(context, sheet, cache);
        if (diagnostics != nullptr) {
            diagnostics->cachedGeometryBuildDurationMs += elapsed_ms_since(cachedGeometryStartedAt);
        }
        cachedPlacementGeometryPtr = &cachedPlacementGeometry;
    }

    // Gap-dilated contour occupancy: skip legal_on_sheet for poses that already
    // collide solids or sit inside the part-gap halo. AABB-clear is a cheap out.
    OccupancyGrid localOccGrid;
    const OccupancyGrid *occGrid = occupancyGrid;
    if (occGrid == nullptr) {
        localOccGrid = make_sheet_occupancy_grid(sheet, context);
        occGrid = &localOccGrid;
    }

    const auto pointLimit = std::min(points.size(), context.maxCandidatesPerSheet == 0 ? points.size() : context.maxCandidatesPerSheet);

    std::optional<PlacementCandidate> best;
    {
        ScopedDurationTimer legalLoopTimer(diagnostics == nullptr ? nullptr : &diagnostics->legalLoopDurationMs);
        for (std::size_t pointIndex = 0; pointIndex < pointLimit; ++pointIndex) {
            const auto &point = points[pointIndex];
            if (diagnostics != nullptr) {
                ++diagnostics->candidatesChecked;
            }

            // Coarse solid+gap reject. Exact gap / contour-in-sheet stay in legal_on_sheet.
            if (occupancy_rejects_pose(
                    *occGrid, candidateRotatedShape, point.x, point.y, rotatedWidth, rotatedHeight)) {
                if (diagnostics != nullptr) {
                    ++diagnostics->occupancyRejected;
                }
                continue;
            }

            PlacementCandidate candidate;
            candidate.sheetIndex = sheetIndex;
            candidate.spec = sheet.spec;
            candidate.x = point.x;
            candidate.y = point.y;
            candidate.rotationDeg = rotation;
            candidate.rotatedWidth = rotatedWidth;
            candidate.rotatedHeight = rotatedHeight;
            candidate.sheetCountAfter = sheets.size();
            const auto area = sheet_area(sheet.spec);
            candidate.grossRate = area > 0.0 ? (sheet.grossAreaUsed + instance.outerArea) / area : 0.0;
            candidate.remainingArea = area - (sheet.grossAreaUsed + instance.outerArea);
            candidate.remainingUnplacedAreaAfter = remainingUnplacedAreaAfter;
            candidate.sameMorderCountOnSheet = count_same_morder_on_sheet(sheet, instance.morder_no);
            fill_candidate_envelope_metrics(context, sheet, candidate);
            candidate.contourCentroidX = point.x + localCentroid.x;
            candidate.contourCentroidY = point.y + localCentroid.y;

            if (!legal_on_sheet(
                    context,
                    sheets,
                    sheet,
                    instance,
                    candidate,
                    diagnostics,
                    cachedPlacementGeometryPtr,
                    candidateRotatedShape)) {
                continue;
            }
            // Prefer denser placements (smaller occupied envelope) over first Bottom-Left hit
            // so L/U pocket nesting and interlocking are not discarded for side-by-side packing.
            // Near-equal envelopes break ties with adjacency (see better_existing_candidate).
            // Final tie-break is classic BL (lower y, then lower x).
            if (!best.has_value() || better_existing_candidate(candidate, *best)) {
                best = candidate;
            }
        }
    }
    return best;
}

std::optional<PlacementCandidate> best_existing_candidate_for_rotations(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const SheetRuntime &sheet,
    std::size_t sheetIndex,
    const PartInstance &instance,
    const std::vector<double> &rotations,
    double remainingUnplacedAreaAfter,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool,
    std::vector<double> *bestRotations,
    CandidateSearchDiagnostics *diagnostics = nullptr) {
    std::optional<PlacementCandidate> best;
    if (bestRotations != nullptr) {
        bestRotations->clear();
    }

    const auto occGrid = make_sheet_occupancy_grid(sheet, context);

    auto acceptCandidate = [&](double rotation, const std::optional<PlacementCandidate> &candidate) {
        if (!candidate.has_value()) {
            return;
        }
        if (!best.has_value() || better_existing_candidate(*candidate, *best)) {
            best = candidate;
            if (bestRotations != nullptr) {
                *bestRotations = {rotation};
            }
        } else if (bestRotations != nullptr && same_existing_score(*candidate, *best)) {
            bestRotations->push_back(rotation);
        }
    };

    if (should_parallelize_rotations(threadPool, rotations.size())) {
        if (diagnostics != nullptr) {
            ++diagnostics->parallelDispatchBatches;
            diagnostics->parallelTasksSubmitted += rotations.size();
        }
        std::vector<std::future<CandidateSearchResult>> futures;
        futures.reserve(rotations.size());
        for (const auto rotation : rotations) {
            futures.push_back(threadPool->submit([&, rotation]() -> CandidateSearchResult {
                CandidateSearchResult result;
                result.candidate = best_existing_candidate_for_rotation(
                    context,
                    sheets,
                    sheet,
                    sheetIndex,
                    instance,
                    rotation,
                    remainingUnplacedAreaAfter,
                    cache,
                    libnestEngine,
                    &result.diagnostics,
                    &occGrid);
                return result;
            }));
        }

        for (std::size_t index = 0; index < futures.size(); ++index) {
            const auto result = futures[index].get();
            if (diagnostics != nullptr) {
                merge_diagnostics(*diagnostics, result.diagnostics);
            }
            acceptCandidate(rotations[index], result.candidate);
        }
        return best;
    }

    for (const auto rotation : rotations) {
        acceptCandidate(rotation, best_existing_candidate_for_rotation(
            context,
            sheets,
            sheet,
            sheetIndex,
            instance,
            rotation,
            remainingUnplacedAreaAfter,
            cache,
            libnestEngine,
            diagnostics,
            &occGrid));
    }
    return best;
}

std::optional<PlacementCandidate> best_existing_candidate_on_sheet(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const SheetRuntime &sheet,
    std::size_t sheetIndex,
    const PartInstance &instance,
    double remainingUnplacedAreaAfter,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool = nullptr,
    CandidateSearchDiagnostics *diagnostics = nullptr) {
    if (context.adaptiveSparseRotation && context.rotationAngleStep == 1) {
        std::vector<double> coarseBestRotations;
        const auto coarseBest = best_existing_candidate_for_rotations(
            context, sheets, sheet, sheetIndex, instance, coarse_rotations(context, instance.symmetryFold), remainingUnplacedAreaAfter, cache, libnestEngine, threadPool, &coarseBestRotations, diagnostics);
        if (coarseBest.has_value()) {
            return best_existing_candidate_for_rotations(
                context, sheets, sheet, sheetIndex, instance, refined_rotations(context, instance.symmetryFold, coarseBestRotations), remainingUnplacedAreaAfter, cache, libnestEngine, threadPool, nullptr, diagnostics);
        }
    }

    return best_existing_candidate_for_rotations(
        context, sheets, sheet, sheetIndex, instance, full_rotations(context, instance.symmetryFold), remainingUnplacedAreaAfter, cache, libnestEngine, threadPool, nullptr, diagnostics);
}

bool follow_up_fits_on_seeded_sheet(
    const TaskContext &context,
    const SheetSpec &spec,
    const PartInstance &seedInstance,
    const PlacementCandidate &seed,
    const PartInstance &followUp,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine) {
    SheetRuntime trial;
    trial.spec = spec;
    trial.seqNo = 1;
    trial.sheetId = "look-ahead-seed";
    PlacementRuntime seedPlacement;
    seedPlacement.placementId = seedInstance.instanceId;
    seedPlacement.instanceId = seedInstance.instanceId;
    seedPlacement.morder_no = seedInstance.morder_no;
    seedPlacement.model = seedInstance.model;
    seedPlacement.contour_id = seedInstance.contour_id;
    seedPlacement.sheetId = trial.sheetId;
    seedPlacement.sheetSeqNo = trial.seqNo;
    seedPlacement.x = seed.x;
    seedPlacement.y = seed.y;
    seedPlacement.rotationDeg = seed.rotationDeg;
    seedPlacement.rotatedWidth = seed.rotatedWidth;
    seedPlacement.rotatedHeight = seed.rotatedHeight;
    seedPlacement.area = seedInstance.outerArea;
    seedPlacement.netArea = seedInstance.netArea;
    seedPlacement.blankAllowance = seedInstance.blankAllowance;
    trial.placements.push_back(std::move(seedPlacement));
    update_sheet_totals(trial, seedInstance);
    std::vector<SheetRuntime> trialSheets;
    trialSheets.push_back(std::move(trial));
    std::vector<double> lookAheadRotations;
    const int fold = std::max(1, followUp.symmetryFold);
    const int angleLimit = std::max(1, 360 / fold);
    for (int degree = 0; degree < angleLimit; degree += 90) {
        lookAheadRotations.push_back(normalize_rotation(static_cast<double>(degree)));
    }
    if (lookAheadRotations.empty()) {
        lookAheadRotations.push_back(0.0);
    }
    return best_existing_candidate_for_rotations(
        context,
        trialSheets,
        trialSheets.front(),
        0,
        followUp,
        lookAheadRotations,
        0.0,
        cache,
        libnestEngine,
        nullptr,
        nullptr,
        nullptr).has_value();
}

void nudge_empty_sheet_seed_for_follow_up(
    const TaskContext &context,
    const SheetSpec &spec,
    const PartInstance &instance,
    const std::deque<PartInstance> &remaining,
    PlacementCandidate &seed,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine) {
    const PartInstance *followUp = nullptr;
    for (const auto &part : remaining) {
        if (part.contour_id == instance.contour_id) {
            followUp = &part;
            break;
        }
    }
    if (followUp == nullptr) {
        return;
    }
    const double localCx = seed.contourCentroidX - seed.x;
    if (localCx <= seed.rotatedWidth * 0.5 + 1.0) {
        return;
    }

    const auto region = usable_region(spec);
    const double originX = seed.x;
    const double maxX = region.maxX - seed.rotatedWidth;
    if (maxX <= originX + kEpsilon) {
        return;
    }

    const auto memoKey = make_follow_up_nudge_key(context, spec, instance, seed);
    {
        std::lock_guard<std::mutex> lock(g_follow_up_nudge_mu);
        const auto it = g_follow_up_nudge_memo.find(memoKey);
        if (it != g_follow_up_nudge_memo.end()) {
            if (it->second.shifted) {
                seed.x = it->second.x;
                seed.contourCentroidX = it->second.centroidX;
            }
            return;
        }
    }
    auto store_memo = [&](bool shifted) {
        FollowUpNudgeMemo memo;
        memo.shifted = shifted;
        memo.x = seed.x;
        memo.centroidX = seed.contourCentroidX;
        std::lock_guard<std::mutex> lock(g_follow_up_nudge_mu);
        g_follow_up_nudge_memo[memoKey] = memo;
    };

    if (follow_up_fits_on_seeded_sheet(
            context, spec, instance, seed, *followUp, cache, libnestEngine)) {
        store_memo(false);
        return;
    }

    PlacementCandidate probed = seed;
    probed.x = maxX;
    probed.contourCentroidX += (maxX - originX);
    if (!follow_up_fits_on_seeded_sheet(
            context, spec, instance, probed, *followUp, cache, libnestEngine)) {
        store_memo(false);
        return;
    }

    double lo = originX;
    double hi = maxX;
    constexpr double kShiftTol = 1.0;
    while (hi - lo > kShiftTol) {
        const double mid = 0.5 * (lo + hi);
        probed = seed;
        probed.x = mid;
        probed.contourCentroidX = seed.contourCentroidX + (mid - originX);
        if (follow_up_fits_on_seeded_sheet(
                context, spec, instance, probed, *followUp, cache, libnestEngine)) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    seed.x = hi;
    seed.contourCentroidX += (hi - originX);
    store_memo(true);
}

std::optional<PlacementCandidate> best_new_sheet_candidate_for_rotation(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const SheetSpec &spec,
    const SheetRuntime &virtualSheet,
    const PartInstance &instance,
    double rotation,
    double remainingUnplacedAreaAfter,
    std::size_t successfulMordersAfter,
    std::size_t placedPartCountAfter,
    const NewSheetSpecProfile &specProfile,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    CandidateSearchDiagnostics *diagnostics = nullptr) {
    if (diagnostics != nullptr) {
        ++diagnostics->rotationsTried;
    }
    const auto preprocessed = cache.get_or_create_preprocessed_contour(context, instance.contour_id, rotation);
    const auto fallbackDimensions = cache.get_or_create_preprocessed(
        instance.contour_id,
        instance.bboxWidth,
        instance.bboxHeight,
        rotation,
        spec.sizeType);
    const auto rotatedWidth = preprocessed.has_value() ? preprocessed->rotatedWidth : fallbackDimensions.first;
    const auto rotatedHeight = preprocessed.has_value() ? preprocessed->rotatedHeight : fallbackDimensions.second;
    // Hoisted per-rotation centroid (see best_existing_candidate_for_rotation):
    // previously recomputed per candidate point inside the loop below.
    ContourCentroidXY localCentroid{rotatedWidth * 0.5, rotatedHeight * 0.5};
    if (preprocessed.has_value() && !preprocessed->rotatedShape.outerContours.empty()) {
        const auto computedCentroid = local_contour_centroid(preprocessed->rotatedShape);
        if (std::abs(computedCentroid.x) > kEpsilon || std::abs(computedCentroid.y) > kEpsilon) {
            localCentroid = computedCentroid;
        }
    }
    const auto points = libnestEngine.enumerate_sheet_candidates(
        context,
        virtualSheet,
        instance,
        rotation,
        cache,
        diagnostics == nullptr ? nullptr : &diagnostics->enumeration);
    if (diagnostics != nullptr && points.empty()) {
        ++diagnostics->anchorSetsEmpty;
    }
    const auto pointLimit = std::min(points.size(), context.maxCandidatesPerSheet == 0 ? points.size() : context.maxCandidatesPerSheet);
    std::optional<PlacementCandidate> best;
    for (std::size_t pointIndex = 0; pointIndex < pointLimit; ++pointIndex) {
        const auto &point = points[pointIndex];
        if (diagnostics != nullptr) {
            ++diagnostics->candidatesChecked;
        }
        PlacementCandidate candidate;
        candidate.createNewSheet = true;
        candidate.sheetIndex = sheets.size();
        candidate.spec = spec;
        candidate.successfulMordersAfter = successfulMordersAfter;
        candidate.placedPartCountAfter = placedPartCountAfter;
        candidate.estimatedBatchSheetCount = specProfile.estimatedBatchSheetCount;
        candidate.compatibleUnplacedCount = specProfile.compatibleUnplacedCount;
        candidate.completesRemainingOnOneSheet = specProfile.completesRemainingOnOneSheet;
        candidate.x = point.x;
        candidate.y = point.y;
        candidate.rotationDeg = rotation;
        candidate.rotatedWidth = rotatedWidth;
        candidate.rotatedHeight = rotatedHeight;
        candidate.sheetCountAfter = sheets.size() + 1;
        const auto area = sheet_area(spec);
        candidate.grossRate = area > 0.0 ? instance.outerArea / area : 0.0;
        candidate.remainingArea = area - instance.outerArea;
        fill_candidate_envelope_metrics(context, virtualSheet, candidate);
        candidate.estimatedBatchFillRate = specProfile.estimatedBatchFillRate;
        candidate.tailSheetUtilizationRate = specProfile.tailSheetUtilizationRate;
        candidate.remainingUnplacedAreaAfter = remainingUnplacedAreaAfter;
        const auto *candidateRotatedShape = preprocessed.has_value() && !preprocessed->rotatedShape.outerContours.empty()
            ? &preprocessed->rotatedShape
            : nullptr;
        candidate.contourCentroidX = candidate.x + localCentroid.x;
        candidate.contourCentroidY = candidate.y + localCentroid.y;
        if (!legal_on_sheet(context, sheets, virtualSheet, instance, candidate, diagnostics, nullptr, candidateRotatedShape)) {
            continue;
        }
        if (!best.has_value() || better_new_sheet_candidate(candidate, *best)) {
            best = candidate;
        }
    }
    return best;
}

std::optional<PlacementCandidate> best_new_sheet_candidate_for_rotations(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const SheetSpec &spec,
    std::size_t nextSheetSeq,
    const PartInstance &instance,
    const std::vector<double> &rotations,
    double remainingUnplacedAreaAfter,
    const std::deque<PartInstance> &remaining,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool,
    std::vector<double> *bestRotations,
    CandidateSearchDiagnostics *diagnostics = nullptr) {
    std::optional<PlacementCandidate> best;
    if (bestRotations != nullptr) {
        bestRotations->clear();
    }

    const auto successfulMordersAfter = count_successful_orders_after(context, sheets, instance);
    const auto placedPartCountAfter = count_placed_parts(sheets) + 1;
    const auto specProfile = estimate_new_sheet_spec_profile(context, spec, instance, remaining);

    SheetRuntime virtualSheet;
    virtualSheet.spec = spec;
    virtualSheet.seqNo = nextSheetSeq;
    virtualSheet.sheetId = make_sheet_id();

    auto acceptCandidate = [&](double rotation, const std::optional<PlacementCandidate> &candidate) {
        if (!candidate.has_value()) {
            return;
        }
        if (!best.has_value() || better_new_sheet_candidate(*candidate, *best)) {
            best = candidate;
            if (bestRotations != nullptr) {
                *bestRotations = {rotation};
            }
        } else if (bestRotations != nullptr && candidate->grossRate == best->grossRate && candidate->remainingArea == best->remainingArea) {
            bestRotations->push_back(rotation);
        }
    };

    if (should_parallelize_rotations(threadPool, rotations.size())) {
        if (diagnostics != nullptr) {
            ++diagnostics->parallelDispatchBatches;
            diagnostics->parallelTasksSubmitted += rotations.size();
        }
        std::vector<std::future<CandidateSearchResult>> futures;
        futures.reserve(rotations.size());
        for (const auto rotation : rotations) {
            futures.push_back(threadPool->submit([&, rotation]() -> CandidateSearchResult {
                CandidateSearchResult result;
                result.candidate = best_new_sheet_candidate_for_rotation(
                    context,
                    sheets,
                    spec,
                    virtualSheet,
                    instance,
                    rotation,
                    remainingUnplacedAreaAfter,
                    successfulMordersAfter,
                    placedPartCountAfter,
                    specProfile,
                    cache,
                    libnestEngine,
                    &result.diagnostics);
                return result;
            }));
        }

        for (std::size_t index = 0; index < futures.size(); ++index) {
            const auto result = futures[index].get();
            if (diagnostics != nullptr) {
                merge_diagnostics(*diagnostics, result.diagnostics);
            }
            acceptCandidate(rotations[index], result.candidate);
        }
        return best;
    }

    for (const auto rotation : rotations) {
        acceptCandidate(rotation, best_new_sheet_candidate_for_rotation(
            context,
            sheets,
            spec,
            virtualSheet,
            instance,
            rotation,
            remainingUnplacedAreaAfter,
            successfulMordersAfter,
            placedPartCountAfter,
            specProfile,
            cache,
            libnestEngine,
            diagnostics));
    }
    return best;
}

std::optional<PlacementCandidate> best_new_sheet_candidate_on_spec(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const SheetSpec &spec,
    std::size_t nextSheetSeq,
    const PartInstance &instance,
    double remainingUnplacedAreaAfter,
    const std::deque<PartInstance> &remaining,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool = nullptr,
    CandidateSearchDiagnostics *diagnostics = nullptr) {
    if (context.adaptiveSparseRotation && context.rotationAngleStep == 1) {
        std::vector<double> coarseBestRotations;
        const auto coarseBest = best_new_sheet_candidate_for_rotations(
            context, sheets, spec, nextSheetSeq, instance, coarse_rotations(context, instance.symmetryFold), remainingUnplacedAreaAfter, remaining, cache, libnestEngine, threadPool, &coarseBestRotations, diagnostics);
        if (coarseBest.has_value()) {
            return best_new_sheet_candidate_for_rotations(
                context, sheets, spec, nextSheetSeq, instance, refined_rotations(context, instance.symmetryFold, coarseBestRotations), remainingUnplacedAreaAfter, remaining, cache, libnestEngine, threadPool, nullptr, diagnostics);
        }
    }

    return best_new_sheet_candidate_for_rotations(
        context, sheets, spec, nextSheetSeq, instance, full_rotations(context, instance.symmetryFold), remainingUnplacedAreaAfter, remaining, cache, libnestEngine, threadPool, nullptr, diagnostics);
}

std::optional<PlacementCandidate> best_existing_candidate_parallel(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const PartInstance &instance,
    double remainingUnplacedAreaAfter,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool,
    CandidateSearchDiagnostics *diagnostics = nullptr) {
    ScopedSearchTimer timer(diagnostics);
    std::optional<PlacementCandidate> bestCandidate;
    const auto rotationWorkItems = estimate_rotation_work_items(context, instance.symmetryFold);
    const bool canFlattenSheetRotation = threadPool != nullptr &&
        sheets.size() > 1 &&
        !(context.adaptiveSparseRotation && context.rotationAngleStep == 1);
    if (canFlattenSheetRotation) {
        struct SheetRotationWorkItem {
            std::size_t sheetIndex = 0;
            double rotation = 0.0;
        };
        const auto rotations = full_rotations(context, instance.symmetryFold);
        std::vector<SheetRotationWorkItem> workItems;
        workItems.reserve(sheets.size() * rotations.size());
        for (std::size_t sheetIndex = 0; sheetIndex < sheets.size(); ++sheetIndex) {
            for (const auto rotation : rotations) {
                workItems.push_back({sheetIndex, rotation});
            }
        }
        if (should_parallelize(threadPool->worker_count(), workItems.size()) && workItems.size() > rotations.size()) {
            if (diagnostics != nullptr) {
                ++diagnostics->parallelDispatchBatches;
                diagnostics->parallelTasksSubmitted += workItems.size();
            }
            std::vector<std::future<CandidateSearchResult>> futures;
            futures.reserve(workItems.size());
            std::vector<OccupancyGrid> sheetOccGrids;
            sheetOccGrids.reserve(sheets.size());
            for (const auto &sheet : sheets) {
                sheetOccGrids.push_back(make_sheet_occupancy_grid(sheet, context));
            }
            for (const auto workItem : workItems) {
                futures.push_back(threadPool->submit([&, workItem]() -> CandidateSearchResult {
                    const auto &sheet = sheets[workItem.sheetIndex];
                    cache.touch_solve_context(context.taskId, context.requestHash, sheet.spec.sizeType);
                    CandidateSearchResult result;
                    result.candidate = best_existing_candidate_for_rotation(
                        context,
                        sheets,
                        sheet,
                        workItem.sheetIndex,
                        instance,
                        workItem.rotation,
                        remainingUnplacedAreaAfter,
                        cache,
                        libnestEngine,
                        &result.diagnostics,
                        &sheetOccGrids[workItem.sheetIndex]);
                    return result;
                }));
            }

            for (auto &future : futures) {
                const auto result = future.get();
                if (diagnostics != nullptr) {
                    merge_diagnostics(*diagnostics, result.diagnostics);
                }
                if (result.candidate.has_value() && (!bestCandidate.has_value() || better_existing_candidate(*result.candidate, *bestCandidate))) {
                    bestCandidate = result.candidate;
                }
            }
            return bestCandidate;
        }
    }

    const bool useSheetParallel = threadPool != nullptr &&
        should_parallelize(threadPool->worker_count(), sheets.size()) &&
        sheets.size() >= std::min(threadPool->worker_count(), std::max<std::size_t>(1, rotationWorkItems));

    if (!useSheetParallel) {
        for (std::size_t sheetIndex = 0; sheetIndex < sheets.size(); ++sheetIndex) {
            const auto &sheet = sheets[sheetIndex];
            cache.touch_solve_context(context.taskId, context.requestHash, sheet.spec.sizeType);
            const auto candidate = best_existing_candidate_on_sheet(
                context,
                sheets,
                sheet,
                sheetIndex,
                instance,
                remainingUnplacedAreaAfter,
                cache,
                libnestEngine,
                threadPool,
                diagnostics);
            if (candidate.has_value() && (!bestCandidate.has_value() || better_existing_candidate(*candidate, *bestCandidate))) {
                bestCandidate = candidate;
            }
        }
        return bestCandidate;
    }

    if (diagnostics != nullptr) {
        ++diagnostics->parallelDispatchBatches;
        diagnostics->parallelTasksSubmitted += sheets.size();
    }
    std::vector<std::future<CandidateSearchResult>> futures;
    futures.reserve(sheets.size());
    for (std::size_t sheetIndex = 0; sheetIndex < sheets.size(); ++sheetIndex) {
        futures.push_back(threadPool->submit([&, sheetIndex]() -> CandidateSearchResult {
            const auto &sheet = sheets[sheetIndex];
            cache.touch_solve_context(context.taskId, context.requestHash, sheet.spec.sizeType);
            CandidateSearchResult result;
            result.candidate = best_existing_candidate_on_sheet(
                context,
                sheets,
                sheet,
                sheetIndex,
                instance,
                remainingUnplacedAreaAfter,
                cache,
                libnestEngine,
                nullptr,
                &result.diagnostics);
            return result;
        }));
    }

    for (auto &future : futures) {
        const auto result = future.get();
        if (diagnostics != nullptr) {
            merge_diagnostics(*diagnostics, result.diagnostics);
        }
        if (result.candidate.has_value() && (!bestCandidate.has_value() || better_existing_candidate(*result.candidate, *bestCandidate))) {
            bestCandidate = result.candidate;
        }
    }
    return bestCandidate;
}

// When NFP/fallback contact candidates miss open free regions, sample free
// AABB windows on the occupancy grid (plus a fine BL grid) before opening a new sheet.
std::vector<contour::Point> free_rectangle_anchors(
    const OccupancyGrid &grid,
    double width,
    double height,
    std::size_t maxPoints) {
    std::vector<contour::Point> points;
    if (grid.cols == 0 || grid.rows == 0 || width <= kEpsilon || height <= kEpsilon) {
        return points;
    }
    const int needCols = std::max(1, static_cast<int>(std::ceil(width / grid.cellSize)));
    const int needRows = std::max(1, static_cast<int>(std::ceil(height / grid.cellSize)));
    if (needCols > static_cast<int>(grid.cols) || needRows > static_cast<int>(grid.rows)) {
        return points;
    }
    int stride = 1;
    const auto approxWindows = static_cast<std::size_t>(
        std::max(1, static_cast<int>(grid.cols) - needCols + 1)) *
        static_cast<std::size_t>(std::max(1, static_cast<int>(grid.rows) - needRows + 1));
    while (stride < 16 && approxWindows / static_cast<std::size_t>(stride * stride) > maxPoints) {
        ++stride;
    }
    points.reserve(std::min(maxPoints, approxWindows / static_cast<std::size_t>(stride * stride) + 1));
    for (int row = 0; row + needRows <= static_cast<int>(grid.rows); row += stride) {
        for (int col = 0; col + needCols <= static_cast<int>(grid.cols); col += stride) {
            bool freeWindow = true;
            for (int rr = row; freeWindow && rr < row + needRows; ++rr) {
                for (int cc = col; cc < col + needCols; ++cc) {
                    if (grid.cells[static_cast<std::size_t>(rr) * grid.cols + static_cast<std::size_t>(cc)] != 0) {
                        freeWindow = false;
                        break;
                    }
                }
            }
            if (!freeWindow) {
                continue;
            }
            points.push_back({
                grid.originX + static_cast<double>(col) * grid.cellSize,
                grid.originY + static_cast<double>(row) * grid.cellSize,
            });
            if (points.size() >= maxPoints) {
                return points;
            }
        }
    }
    return points;
}

std::vector<contour::Point> dense_free_space_candidates(const SheetRuntime &sheet, const PartInstance &instance) {
    const auto region = usable_region(sheet.spec);
    const double usableW = std::max(0.0, region.maxX - region.minX);
    const double usableH = std::max(0.0, region.maxY - region.minY);
    if (usableW <= kEpsilon || usableH <= kEpsilon) {
        return {};
    }
    // Coarse FULL-sheet coverage (never truncate top/right). Fine local search is
    // handled by free-rect anchors + explicit corners in the dense retry path.
    // Previous fine grid (step=4, ~20k pts 脳 rotations 脳 legal checks) made nesting
    // dramatically slower.
    const double partMin = std::min(instance.bboxWidth, instance.bboxHeight);
    double step = partMin <= 50.0 + kEpsilon
        ? std::max(6.0, std::min({12.0, partMin * 0.5}))
        : std::max(8.0, std::min({16.0, instance.bboxWidth * 0.35, instance.bboxHeight * 0.35}));
    constexpr std::size_t kMaxDensePoints = 4096;
    auto approxCount = [&](double s) {
        const auto nx = static_cast<std::size_t>(usableW / s) + 1;
        const auto ny = static_cast<std::size_t>(usableH / s) + 1;
        return nx * ny;
    };
    while (approxCount(step) > kMaxDensePoints && step < 32.0) {
        step += 2.0;
    }
    std::vector<contour::Point> points;
    points.reserve(std::min(kMaxDensePoints, approxCount(step) + 4));
    for (double y = region.minY; y <= region.maxY + kEpsilon; y += step) {
        for (double x = region.minX; x <= region.maxX + kEpsilon; x += step) {
            points.push_back({x, y});
        }
    }
    return points;
}

// How large is the free AABB pocket containing [x,x+w]×[y,y+h].
// Used so skinny dense fills can best-fit corridors and preserve square leftovers.
FreePocketRect containing_free_pocket(
    const OccupancyGrid &grid,
    double x,
    double y,
    double width,
    double height) {
    FreePocketRect pocket;
    if (grid.cols == 0 || grid.rows == 0 || grid.cellSize <= kEpsilon) {
        return pocket;
    }
    auto col_of = [&](double px) {
        return static_cast<int>(std::floor((px - grid.originX) / grid.cellSize));
    };
    auto row_of = [&](double py) {
        return static_cast<int>(std::floor((py - grid.originY) / grid.cellSize));
    };
    int c0 = std::clamp(col_of(x), 0, static_cast<int>(grid.cols) - 1);
    int c1 = std::clamp(col_of(x + width - kEpsilon), 0, static_cast<int>(grid.cols) - 1);
    int r0 = std::clamp(row_of(y), 0, static_cast<int>(grid.rows) - 1);
    int r1 = std::clamp(row_of(y + height - kEpsilon), 0, static_cast<int>(grid.rows) - 1);
    if (c1 < c0 || r1 < r0) {
        return pocket;
    }

    auto stripFree = [&](int col, int rowStart, int rowEnd) {
        for (int row = rowStart; row <= rowEnd; ++row) {
            if (grid.cells[static_cast<std::size_t>(row) * grid.cols + static_cast<std::size_t>(col)] != 0) {
                return false;
            }
        }
        return true;
    };
    auto rowFree = [&](int row, int colStart, int colEnd) {
        for (int col = colStart; col <= colEnd; ++col) {
            if (grid.cells[static_cast<std::size_t>(row) * grid.cols + static_cast<std::size_t>(col)] != 0) {
                return false;
            }
        }
        return true;
    };

    while (c0 > 0 && stripFree(c0 - 1, r0, r1)) {
        --c0;
    }
    while (c1 + 1 < static_cast<int>(grid.cols) && stripFree(c1 + 1, r0, r1)) {
        ++c1;
    }
    while (r0 > 0 && rowFree(r0 - 1, c0, c1)) {
        --r0;
    }
    while (r1 + 1 < static_cast<int>(grid.rows) && rowFree(r1 + 1, c0, c1)) {
        ++r1;
    }

    pocket.minX = grid.originX + static_cast<double>(c0) * grid.cellSize;
    pocket.minY = grid.originY + static_cast<double>(r0) * grid.cellSize;
    pocket.width = static_cast<double>(c1 - c0 + 1) * grid.cellSize;
    pocket.height = static_cast<double>(r1 - r0 + 1) * grid.cellSize;
    return pocket;
}

// Largest leftover square-side after placing part at (x,y) inside pocket (gap applied).
double pocket_residual_min_dim(
    const FreePocketRect &pocket,
    double x,
    double y,
    double partW,
    double partH,
    double gap) {
    if (pocket.width <= kEpsilon || pocket.height <= kEpsilon) {
        return 0.0;
    }
    const double left = std::max(0.0, x - pocket.minX - gap);
    const double right = std::max(0.0, pocket.minX + pocket.width - (x + partW) - gap);
    const double below = std::max(0.0, y - pocket.minY - gap);
    const double above = std::max(0.0, pocket.minY + pocket.height - (y + partH) - gap);
    const double leftMin = left > kEpsilon ? std::min(left, pocket.height) : 0.0;
    const double rightMin = right > kEpsilon ? std::min(right, pocket.height) : 0.0;
    const double belowMin = below > kEpsilon ? std::min(pocket.width, below) : 0.0;
    const double aboveMin = above > kEpsilon ? std::min(pocket.width, above) : 0.0;
    return std::max({leftMin, rightMin, belowMin, aboveMin});
}

std::optional<PlacementCandidate> best_existing_dense_free_space_retry(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const PartInstance &instance,
    double remainingUnplacedAreaAfter,
    double remnantPreserveExtent,
    NfpCacheManager &cache,
    CandidateSearchDiagnostics *diagnostics = nullptr,
    bool sparseBoardsOnly = false) {
    std::optional<PlacementCandidate> best;
    const auto rotations = full_rotations(context, instance.symmetryFold);
    const double preserveExtent = std::max(40.0, remnantPreserveExtent);

    bool anyUnderfilledRoom = false;
    std::size_t firstRoomIndex = sheets.size();
    if (sparseBoardsOnly) {
        for (std::size_t i = 0; i < sheets.size(); ++i) {
            const double freeArea = std::max(0.0, sheet_area(sheets[i].spec) - sheets[i].grossAreaUsed);
            if (freeArea + kEpsilon < instance.outerArea) {
                continue;
            }
            if (firstRoomIndex == sheets.size()) {
                firstRoomIndex = i;
            }
            if (sheet_is_underfilled(context, sheets[i])) {
                anyUnderfilledRoom = true;
                break;
            }
        }
    }

    for (std::size_t sheetIndex = 0; sheetIndex < sheets.size(); ++sheetIndex) {
        // Already have a legal pose on an earlier sheet — do not search later sheets
        // (same-morder on a later sheet must not override).
        if (best.has_value() && best->sheetIndex < sheetIndex) {
            break;
        }
        const auto &sheet = sheets[sheetIndex];
        const auto freeArea = std::max(0.0, sheet_area(sheet.spec) - sheet.grossAreaUsed);
        if (freeArea + kEpsilon < instance.outerArea) {
            continue;
        }
        if (sparseBoardsOnly) {
            if (anyUnderfilledRoom) {
                if (!sheet_is_underfilled(context, sheet)) {
                    continue;
                }
            } else if (sheetIndex != firstRoomIndex) {
                continue;
            }
        }
        auto occGrid = make_sheet_occupancy_grid(sheet, context);
        const double sheetGap = effective_part_gap(sheet.spec, context.partGap);
        const auto region = usable_region(sheet.spec);
        for (const auto rotation : rotations) {
            if (diagnostics != nullptr) {
                ++diagnostics->rotationsTried;
            }
            const auto preprocessed = cache.get_or_create_preprocessed_contour(context, instance.contour_id, rotation);
            const auto fallbackDimensions = cache.get_or_create_preprocessed(
                instance.contour_id,
                instance.bboxWidth,
                instance.bboxHeight,
                rotation,
                sheet.spec.sizeType);
            const auto rotatedWidth = preprocessed.has_value() ? preprocessed->rotatedWidth : fallbackDimensions.first;
            const auto rotatedHeight = preprocessed.has_value() ? preprocessed->rotatedHeight : fallbackDimensions.second;
            const auto *candidateRotatedShape = preprocessed.has_value() && !preprocessed->rotatedShape.outerContours.empty()
                ? &preprocessed->rotatedShape
                : nullptr;
            std::vector<CachedPlacementGeometry> cachedPlacementGeometry;
            const std::vector<CachedPlacementGeometry> *cachedPlacementGeometryPtr = nullptr;
            if (candidateRotatedShape != nullptr && sheet.placements.size() >= kMinCachedGeometryPlacements) {
                cachedPlacementGeometry = build_cached_placement_geometry(context, sheet, cache);
                cachedPlacementGeometryPtr = &cachedPlacementGeometry;
            }

            const double partMinSide = std::min(rotatedWidth, rotatedHeight);
            const double partMaxSide = std::max(rotatedWidth, rotatedHeight);
            const bool isSkinny = partMaxSide > 2.5 * partMinSide + kEpsilon;
            const double squareReserveThreshold = partMinSide * 2.0 + sheetGap;
            const double smallPartNeed = preserveExtent + 2.0 * sheetGap;

            double nextRowY = region.minY;
            for (const auto &placed : sheet.placements) {
                if (!placed.placedInsideHole) {
                    nextRowY = std::max(nextRowY, placed.y + placed.rotatedHeight + sheetGap);
                }
            }
            if (nextRowY + rotatedHeight > region.maxY + kEpsilon) {
                nextRowY = std::max(region.minY, region.maxY - rotatedHeight);
            }

            auto sortBl = [&](std::vector<contour::Point> &pts) {
                std::sort(pts.begin(), pts.end(), [&](const contour::Point &a, const contour::Point &b) {
                    return a.y < b.y - kEpsilon || (std::abs(a.y - b.y) <= kEpsilon && a.x < b.x - kEpsilon);
                });
            };

            constexpr std::size_t kMaxLegalChecks = 2500;
            auto scanPoints = [&](const std::vector<contour::Point> &scan, bool skipOccupancy = false) -> bool {
                std::size_t legalChecks = 0;
                for (const auto &point : scan) {
                    if (diagnostics != nullptr) {
                        ++diagnostics->candidatesChecked;
                    }
                    if (!skipOccupancy) {
                        if (occupancy_rejects_pose(
                                occGrid, candidateRotatedShape, point.x, point.y, rotatedWidth, rotatedHeight)) {
                            if (diagnostics != nullptr) {
                                ++diagnostics->occupancyRejected;
                            }
                            continue;
                        }
                    }
                    if (legalChecks >= kMaxLegalChecks) {
                        break;
                    }
                    ++legalChecks;
                    PlacementCandidate candidate;
                    candidate.sheetIndex = sheetIndex;
                    candidate.spec = sheet.spec;
                    candidate.x = point.x;
                    candidate.y = point.y;
                    candidate.rotationDeg = rotation;
                    candidate.rotatedWidth = rotatedWidth;
                    candidate.rotatedHeight = rotatedHeight;
                    candidate.sheetCountAfter = sheets.size();
                    const auto area = sheet_area(sheet.spec);
                    candidate.grossRate = area > 0.0 ? (sheet.grossAreaUsed + instance.outerArea) / area : 0.0;
                    candidate.remainingArea = area - (sheet.grossAreaUsed + instance.outerArea);
                    candidate.remainingUnplacedAreaAfter = remainingUnplacedAreaAfter;
                    candidate.sameMorderCountOnSheet = count_same_morder_on_sheet(sheet, instance.morder_no);
                    if (!legal_on_sheet(
                            context,
                            sheets,
                            sheet,
                            instance,
                            candidate,
                            diagnostics,
                            cachedPlacementGeometryPtr,
                            candidateRotatedShape)) {
                        continue;
                    }
                    fill_candidate_envelope_metrics(context, sheet, candidate);

                    bool isReserve = false;
                    if (isSkinny) {
                        const auto pocket = containing_free_pocket(
                            occGrid, point.x, point.y, rotatedWidth, rotatedHeight);
                        candidate.freePocketMinDim = pocket.min_dim();
                        candidate.freePocketResidual = pocket_residual_min_dim(
                            pocket, point.x, point.y, rotatedWidth, rotatedHeight, sheetGap);
                        // Reject poses that carve square-capable pockets below what
                        // remaining remnant-scale parts still need (extent from queue).
                        if (candidate.freePocketMinDim + kEpsilon >= squareReserveThreshold &&
                            candidate.freePocketResidual + kEpsilon < smallPartNeed) {
                            continue;
                        }
                        isReserve = candidate.freePocketMinDim + kEpsilon >= squareReserveThreshold;
                    }

                    auto betterPose = [&](const PlacementCandidate &lhs, const PlacementCandidate &rhs) {
                        if (isSkinny) {
                            const bool lhsReserve = lhs.freePocketMinDim + kEpsilon >= squareReserveThreshold;
                            const bool rhsReserve = rhs.freePocketMinDim + kEpsilon >= squareReserveThreshold;
                            if (lhsReserve != rhsReserve) {
                                return !lhsReserve;
                            }
                        }
                        return lhs.y < rhs.y - kEpsilon ||
                            (std::abs(lhs.y - rhs.y) <= kEpsilon && lhs.x < rhs.x - kEpsilon) ||
                            (std::abs(lhs.y - rhs.y) <= kEpsilon &&
                                std::abs(lhs.x - rhs.x) <= kEpsilon &&
                                lhs.rotationDeg < rhs.rotationDeg);
                    };

                    bool takeCandidate = false;
                    if (!best.has_value()) {
                        takeCandidate = true;
                    } else if (candidate.sheetIndex != best->sheetIndex) {
                        takeCandidate = candidate.sheetIndex < best->sheetIndex;
                    } else if (candidate.sameMorderCountOnSheet != best->sameMorderCountOnSheet) {
                        takeCandidate = candidate.sameMorderCountOnSheet > best->sameMorderCountOnSheet;
                    } else {
                        takeCandidate = betterPose(candidate, *best);
                    }
                    if (takeCandidate) {
                        best = candidate;
                        // Non-skinny: first BL-legal pose wins.
                        // Skinny: first corridor (!reserve) in BL order is best — stop.
                        // Keep scanning only while best is still inside a reserved pocket.
                        if (best->sheetIndex == sheetIndex && (!isSkinny || !isReserve)) {
                            return true;
                        }
                    }
                }
                return false;
            };

            std::vector<contour::Point> priorityPoints = {
                {region.minX, nextRowY},
                {region.minX, std::max(region.minY, region.maxY - rotatedHeight)},
                {std::max(region.minX, region.maxX - rotatedWidth),
                 std::max(region.minY, region.maxY - rotatedHeight)},
                {std::max(region.minX, region.maxX - rotatedWidth), region.minY},
                {region.minX, region.minY},
            };
            // Occupancy raster can false-positive on concave hosts and skip a
            // gap-legal next-row pose; try these few points through legal_on_sheet.
            if (scanPoints(priorityPoints, /*skipOccupancy=*/true)) {
                continue;
            }

            // Phase A: free-rect + corners + small TR patch. Phase B only if A misses.
            auto points = free_rectangle_anchors(occGrid, rotatedWidth, rotatedHeight, /*maxPoints=*/384);
            // Gapped windows matter most for skinny corridor fits; skip second full
            // grid scan for chunky parts to cut dense cost roughly in half.
            if (isSkinny && sheetGap > kEpsilon) {
                auto gapped = free_rectangle_anchors(
                    occGrid,
                    rotatedWidth + 2.0 * sheetGap,
                    rotatedHeight + 2.0 * sheetGap,
                    /*maxPoints=*/256);
                for (const auto &anchor : gapped) {
                    double px = anchor.x + sheetGap;
                    double py = anchor.y + sheetGap;
                    if (anchor.x <= region.minX + kEpsilon) {
                        px = region.minX;
                    }
                    if (anchor.y <= region.minY + kEpsilon) {
                        py = region.minY;
                    }
                    points.push_back({px, py});
                }
            }
            points.push_back({std::max(region.minX, region.maxX - rotatedWidth),
                              std::max(region.minY, region.maxY - rotatedHeight)});
            points.push_back({region.minX, std::max(region.minY, region.maxY - rotatedHeight)});
            points.push_back({std::max(region.minX, region.maxX - rotatedWidth), region.minY});
            points.push_back({region.minX, region.minY});
            {
                const double x0 = std::max(region.minX, region.maxX - rotatedWidth - 40.0);
                const double y0 = std::max(region.minY, region.maxY - rotatedHeight - 40.0);
                for (double y = y0; y <= region.maxY - rotatedHeight + kEpsilon; y += 5.0) {
                    for (double x = x0; x <= region.maxX - rotatedWidth + kEpsilon; x += 5.0) {
                        points.push_back({x, y});
                    }
                }
            }
            sortBl(points);

            if (!scanPoints(points)) {
                // P1.4: Cap PhaseB generation. The two grid/dock loops below can
                // otherwise emit ~20k points for wide parts or many similar
                // neighbours, all of which were then sorted and resize()'d to
                // 2048 — pure waste on both generation and the full sort.
                constexpr std::size_t kMaxPhaseBPoints = 2048;
                auto phaseB = dense_free_space_candidates(sheet, instance);
                phaseB.reserve(kMaxPhaseBPoints);
                const auto phaseBFull = [&]() { return phaseB.size() >= kMaxPhaseBPoints; };

                if (!phaseBFull() && std::min(rotatedWidth, rotatedHeight) >= 80.0 - kEpsilon) {
                    const double yLo = std::max(region.minY, region.maxY - rotatedHeight - 160.0);
                    const double yHi = std::max(region.minY, region.maxY - rotatedHeight);
                    for (double y = yLo; y <= yHi + kEpsilon && !phaseBFull(); y += 4.0) {
                        for (double x = region.minX; x <= region.maxX - rotatedWidth + kEpsilon; x += 4.0) {
                            phaseB.push_back({x, y});
                            if (phaseBFull()) break;
                        }
                    }
                }
                for (const auto &placed : sheet.placements) {
                    if (phaseBFull()) break;
                    if (placed.placedInsideHole) {
                        continue;
                    }
                    const bool similar =
                        (std::abs(placed.rotatedWidth - rotatedWidth) <= 25.0 &&
                            std::abs(placed.rotatedHeight - rotatedHeight) <= 25.0) ||
                        (std::abs(placed.rotatedWidth - rotatedHeight) <= 25.0 &&
                            std::abs(placed.rotatedHeight - rotatedWidth) <= 25.0);
                    if (!similar) {
                        continue;
                    }
                    const double gap = sheetGap;
                    const double xR = placed.x + placed.rotatedWidth + gap;
                    const double xL = placed.x - rotatedWidth - gap;
                    const double yT = placed.y + placed.rotatedHeight + gap;
                    const double yB = placed.y - rotatedHeight - gap;
                    // Step 4 (was 2) — enough for contact docks, far fewer samples.
                    for (double y = placed.y - rotatedHeight; y <= placed.y + placed.rotatedHeight + kEpsilon; y += 4.0) {
                        phaseB.push_back({xR, y});
                        phaseB.push_back({xL, y});
                        if (phaseBFull()) break;
                    }
                    for (double x = placed.x - rotatedWidth; x <= placed.x + placed.rotatedWidth + kEpsilon; x += 4.0) {
                        phaseB.push_back({x, yT});
                        phaseB.push_back({x, yB});
                        if (phaseBFull()) break;
                    }
                    for (double o = 0.0; o <= std::min(rotatedWidth, rotatedHeight) + kEpsilon; o += 4.0) {
                        phaseB.push_back({placed.x + o, placed.y});
                        phaseB.push_back({placed.x, placed.y + o});
                        phaseB.push_back({placed.x + o, yB});
                        phaseB.push_back({xR, placed.y + o});
                        if (phaseBFull()) break;
                    }
                }
                sortBl(phaseB);
                if (phaseB.size() > kMaxPhaseBPoints) {
                    phaseB.resize(kMaxPhaseBPoints);
                }
                scanPoints(phaseB);
            }
        }
    }
    return best;
}

double remnant_preserve_extent_mm(const std::deque<PartInstance> &remaining) {
    // Baseline covers common 40x40 remnants; raise to the longest side of any
    // still-queued non-skinny remnant-scale part (e.g. 54x34 -> 54).
    double extent = 40.0;
    for (const auto &part : remaining) {
        const double mn = std::min(part.bboxWidth, part.bboxHeight);
        const double mx = std::max(part.bboxWidth, part.bboxHeight);
        if (mn <= kEpsilon || mn > 100.0 + kEpsilon) {
            continue;
        }
        if (mx > 2.5 * mn + kEpsilon) {
            continue;
        }
        extent = std::max(extent, mx);
    }
    return extent;
}

double max_free_area_on_sheets(const std::vector<SheetRuntime> &sheets) {
    double maxFree = 0.0;
    for (const auto &sheet : sheets) {
        maxFree = std::max(maxFree, std::max(0.0, sheet_area(sheet.spec) - sheet.grossAreaUsed));
    }
    return maxFree;
}

void rebuild_sheet_totals_from_placements(SheetRuntime &sheet) {
    sheet.grossAreaUsed = 0.0;
    sheet.netAreaUsed = 0.0;
    sheet.totalFrontToolList.clear();
    sheet.totalBackToolList.clear();
    for (const auto &placement : sheet.placements) {
        sheet.grossAreaUsed += placement.area;
        sheet.netAreaUsed += placement.netArea;
        sheet.totalFrontToolList.insert(sheet.totalFrontToolList.end(), placement.frontToolList.begin(), placement.frontToolList.end());
        sheet.totalBackToolList.insert(sheet.totalBackToolList.end(), placement.backToolList.begin(), placement.backToolList.end());
    }
    std::sort(sheet.totalFrontToolList.begin(), sheet.totalFrontToolList.end());
    sheet.totalFrontToolList.erase(std::unique(sheet.totalFrontToolList.begin(), sheet.totalFrontToolList.end()), sheet.totalFrontToolList.end());
    std::sort(sheet.totalBackToolList.begin(), sheet.totalBackToolList.end());
    sheet.totalBackToolList.erase(std::unique(sheet.totalBackToolList.begin(), sheet.totalBackToolList.end()), sheet.totalBackToolList.end());
}

PartInstance part_instance_from_placement(
    const TaskContext &context,
    const PlacementRuntime &saved) {
    PartInstance instance;
    instance.instanceId = saved.instanceId;
    instance.morder_no = saved.morder_no;
    instance.model = saved.model;
    instance.contour_id = saved.contour_id;
    instance.blankAllowance = saved.blankAllowance;
    instance.frontToolList = saved.frontToolList;
    instance.backToolList = saved.backToolList;
    instance.outerArea = saved.area;
    instance.netArea = saved.netArea;
    instance.symmetryFold = 1;
    const auto contourIt = context.contourRecords.find(saved.contour_id);
    if (contourIt != context.contourRecords.end()) {
        instance.bboxWidth = contourIt->second.boundingBox.width;
        instance.bboxHeight = contourIt->second.boundingBox.height;
    } else {
        instance.bboxWidth = saved.rotatedWidth;
        instance.bboxHeight = saved.rotatedHeight;
    }
    for (const auto &orderCtx : context.orderContexts) {
        if (orderCtx.morder_no == saved.morder_no) {
            instance.symmetryFold = std::max(1, orderCtx.symmetryFold);
            break;
        }
    }
    return instance;
}

PlacementRuntime make_placement_runtime(
    const PartInstance &instance,
    const SheetRuntime &sheet,
    const PlacementCandidate &candidate) {
    PlacementRuntime placement;
    placement.placementId = instance.instanceId;
    placement.instanceId = instance.instanceId;
    placement.morder_no = instance.morder_no;
    placement.model = instance.model;
    placement.contour_id = instance.contour_id;
    placement.sheetId = sheet.sheetId;
    placement.sheetSeqNo = sheet.seqNo;
    placement.x = candidate.x;
    placement.y = candidate.y;
    placement.rotationDeg = candidate.rotationDeg;
    placement.rotatedWidth = candidate.rotatedWidth;
    placement.rotatedHeight = candidate.rotatedHeight;
    placement.area = instance.outerArea;
    placement.netArea = instance.netArea;
    placement.blankAllowance = instance.blankAllowance;
    placement.frontToolList = instance.frontToolList;
    placement.backToolList = instance.backToolList;
    return placement;
}

// Compact earlier sheets, then search ONLY those sheets (dense + NFP). Used when
// a part would otherwise open a later/new sheet while earlier free area remains.
std::optional<PlacementCandidate> find_earlier_sheet_pose_after_compact(
    TaskContext &context,
    std::vector<SheetRuntime> &sheets,
    const PartInstance &instance,
    double remainingUnplacedAreaAfter,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool,
    std::size_t beforeSheetIndex) {
    if (beforeSheetIndex == 0 || sheets.empty()) {
        return std::nullopt;
    }
    bool compacted = false;
    for (std::size_t sheetIndex = 0; sheetIndex < sheets.size() && sheetIndex < beforeSheetIndex; ++sheetIndex) {
        auto &sheet = sheets[sheetIndex];
        const double freeArea = std::max(0.0, sheet_area(sheet.spec) - sheet.grossAreaUsed);
        if (freeArea + kEpsilon < instance.outerArea) {
            continue;
        }
        if (sheet.placements.size() >= 2) {
            reseat_sheet_parts_denser(context, sheet, cache, libnestEngine);
        }
        gap_safe_tighten_sheet(context, sheet);
        compacted = true;
    }
    if (!compacted) {
        return std::nullopt;
    }

    std::vector<SheetRuntime> earlierSheets(
        sheets.begin(), sheets.begin() + static_cast<std::ptrdiff_t>(std::min(beforeSheetIndex, sheets.size())));
    // Do not reserve remnant squares on recover — goal is fill TR with this part.
    auto candidate = best_existing_dense_free_space_retry(
        context,
        earlierSheets,
        instance,
        remainingUnplacedAreaAfter,
        /*remnantPreserveExtent=*/0.0,
        cache,
        nullptr,
        /*sparseBoardsOnly=*/true);
    if (!candidate.has_value()) {
        candidate = best_existing_candidate_parallel(
            context,
            earlierSheets,
            instance,
            remainingUnplacedAreaAfter,
            cache,
            libnestEngine,
            threadPool,
            nullptr);
    }
    if (candidate.has_value() && !candidate->createNewSheet && candidate->sheetIndex < beforeSheetIndex) {
        return candidate;
    }
    return std::nullopt;
}

// Back-compat wrapper name used by mid-loop recover call site.
std::optional<PlacementCandidate> retry_dense_after_tighten_earlier(
    TaskContext &context,
    std::vector<SheetRuntime> &sheets,
    const PartInstance &instance,
    double remainingUnplacedAreaAfter,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool,
    std::size_t beforeSheetIndex) {
    return find_earlier_sheet_pose_after_compact(
        context,
        sheets,
        instance,
        remainingUnplacedAreaAfter,
        cache,
        libnestEngine,
        threadPool,
        beforeSheetIndex);
}

// After BL tighten frees TR space: place leftover unplaced parts into existing sheets.
std::size_t continue_fill_unplaced_after_tighten(
    TaskContext &context,
    PlacementPlan &plan,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool) {
    if (plan.unplacedInstances.empty() || plan.sheets.empty()) {
        return 0;
    }
    std::vector<PartInstance> pending = std::move(plan.unplacedInstances);
    plan.unplacedInstances.clear();
    // Small-first fills fragmented TR pockets created by tighten.
    std::stable_sort(pending.begin(), pending.end(), [](const PartInstance &lhs, const PartInstance &rhs) {
        if (lhs.outerArea != rhs.outerArea) {
            return lhs.outerArea < rhs.outerArea;
        }
        if (lhs.morder_no != rhs.morder_no) {
            return lhs.morder_no < rhs.morder_no;
        }
        return lhs.instanceSeq < rhs.instanceSeq;
    });

    std::size_t filled = 0;
    for (auto &instance : pending) {
        const double maxFree = max_free_area_on_sheets(plan.sheets);
        if (maxFree + kEpsilon < instance.outerArea) {
            plan.unplacedInstances.push_back(std::move(instance));
            continue;
        }
        // NFP first — dense-first here previously mirrored consolidate's cost profile.
        auto candidate = best_existing_candidate_parallel(
            context,
            plan.sheets,
            instance,
            /*remainingUnplacedAreaAfter=*/0.0,
            cache,
            libnestEngine,
            threadPool,
            nullptr);
        if (!candidate.has_value() || candidate->createNewSheet) {
            plan.unplacedInstances.push_back(std::move(instance));
            continue;
        }
        auto &sheet = plan.sheets[candidate->sheetIndex];
        sheet.placements.push_back(make_placement_runtime(instance, sheet, *candidate));
        update_sheet_totals(sheet, instance);
        ++filled;
    }
    return filled;
}

double sparse_util_threshold(const TaskContext &context) {
    return context.minUtilizationRate > 0.0 ? context.minUtilizationRate : 0.55;
}

bool sheet_is_underfilled(const TaskContext &context, const SheetRuntime &sheet) {
    const double area = sheet_area(sheet.spec);
    if (area <= kEpsilon) {
        return false;
    }
    return sheet.grossAreaUsed / area + kEpsilon < sparse_util_threshold(context);
}

// Move later-sheet surface parts onto earlier sheets when compact opened room.
// Same-morder parts preferred so co-location improves without reshuffling a sheet.
std::size_t consolidate_later_parts_to_earlier_sheets(
    TaskContext &context,
    PlacementPlan &plan,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool,
    bool skipReseat = false,
    bool lastSheetOnly = false) {
    if (plan.sheets.size() < 2) {
        return 0;
    }
    // Profiles (NEST-0720-05): even NFP-only consolidate still burned ~58s on 22 sheets
    // after every part was already placed. Cap wall time; keep best-effort early moves.
    constexpr std::uint64_t kConsolidateBudgetMs = 15000;
    constexpr std::uint64_t kSparseDenseBudgetMs = 8000;
    constexpr std::size_t kMaxSparseDenseAttempts = 6;
    const auto consolidateStartedAt = std::chrono::steady_clock::now();
    std::size_t sparseDenseAttempts = 0;

    // Compact every earlier sheet once so TR pockets are contiguous before moves.
    // Caller may skip reseat when the global post-pass just reseated every sheet.
    for (std::size_t si = 0; si + 1 < plan.sheets.size(); ++si) {
        auto &sheet = plan.sheets[si];
        if (!skipReseat && sheet.placements.size() >= 2) {
            reseat_sheet_parts_denser(context, sheet, cache, libnestEngine);
        }
        gap_safe_tighten_sheet(context, sheet);
    }

    std::size_t moved = 0;
    for (std::size_t src = plan.sheets.size(); src-- > 1;) {
        if (elapsed_ms_since(consolidateStartedAt) >= kConsolidateBudgetMs) {
            break;
        }
        if (lastSheetOnly && src + 1 != plan.sheets.size()) {
            break;
        }
        auto &srcSheet = plan.sheets[src];
        std::vector<std::string> candidateIds;
        for (const auto &p : srcSheet.placements) {
            if (!p.placedInsideHole) {
                candidateIds.push_back(p.placementId);
            }
        }
        // Precompute each candidate's same-morder count across earlier sheets and
        // its area ONCE. The sort comparator used to repeat std::find_if (O(K))
        // plus a per-comparison dst-loop with count_same_morder_on_sheet (O(src*M))
        // inside O(K log K) comparisons, blowing up to O(K²·log K·src·M). Now the
        // comparator is O(1). Output (sort order) is byte-for-byte identical.
        struct CandidateRank {
            int sameMorderTotal = 0;
            double area = 0.0;
        };
        std::unordered_map<std::string, CandidateRank> rank;
        rank.reserve(candidateIds.size() * 2);
        for (const auto &p : srcSheet.placements) {
            if (p.placedInsideHole) {
                continue;
            }
            if (rank.find(p.placementId) != rank.end()) {
                continue;
            }
            CandidateRank r;
            r.area = p.area;
            for (std::size_t dst = 0; dst < src; ++dst) {
                r.sameMorderTotal += static_cast<int>(count_same_morder_on_sheet(plan.sheets[dst], p.morder_no));
            }
            rank.emplace(p.placementId, r);
        }
        // Prefer: same-morder already on earlier sheet, then smaller area.
        std::sort(candidateIds.begin(), candidateIds.end(), [&](const std::string &a, const std::string &b) {
            const auto &ra = rank.at(a);
            const auto &rb = rank.at(b);
            if (ra.sameMorderTotal != rb.sameMorderTotal) {
                return ra.sameMorderTotal > rb.sameMorderTotal;
            }
            if (ra.area != rb.area) {
                return ra.area < rb.area;
            }
            return a < b;
        });

        for (const auto &placementId : candidateIds) {
            if (elapsed_ms_since(consolidateStartedAt) >= kConsolidateBudgetMs) {
                break;
            }
            const auto it = std::find_if(srcSheet.placements.begin(), srcSheet.placements.end(),
                [&](const PlacementRuntime &p) { return p.placementId == placementId; });
            if (it == srcSheet.placements.end() || it->placedInsideHole) {
                continue;
            }
            const bool hasHoleChild = std::any_of(
                srcSheet.placements.begin(),
                srcSheet.placements.end(),
                [&](const PlacementRuntime &other) {
                    return other.parentPlacementId == it->placementId;
                });
            if (hasHoleChild) {
                continue;
            }

            PlacementRuntime saved = *it;
            const auto instance = part_instance_from_placement(context, saved);
            bool earlierHasRoom = false;
            for (std::size_t dst = 0; dst < src; ++dst) {
                const double freeArea =
                    std::max(0.0, sheet_area(plan.sheets[dst].spec) - plan.sheets[dst].grossAreaUsed);
                if (freeArea + kEpsilon >= instance.outerArea) {
                    earlierHasRoom = true;
                    break;
                }
            }
            if (!earlierHasRoom) {
                continue;
            }

            srcSheet.placements.erase(it);
            rebuild_sheet_totals_from_placements(srcSheet);

            std::vector<SheetRuntime> earlierSheets(
                plan.sheets.begin(), plan.sheets.begin() + static_cast<std::ptrdiff_t>(src));
            // Profiles (NEST-0720-04): dense-first consolidate burned ~429s with 22 sheets
            // while all parts were already placed. Use NFP only — same policy as reseat
            // ("no dense — too slow") in the surrounding post-pass.
            auto candidate = best_existing_candidate_parallel(
                context,
                earlierSheets,
                instance,
                /*remainingUnplacedAreaAfter=*/0.0,
                cache,
                libnestEngine,
                threadPool,
                nullptr);
            // NFP often misses leftover space on underfilled boards. Dense is capped:
            // only under-min-util destinations, only parts that are small vs free area
            // (or a 1-part source sheet), max 6 attempts / 8s — not all-parts dense.
            const bool nfpMissed =
                !candidate.has_value() || candidate->createNewSheet || candidate->sheetIndex >= src;
            if (nfpMissed &&
                sparseDenseAttempts < kMaxSparseDenseAttempts &&
                elapsed_ms_since(consolidateStartedAt) < kSparseDenseBudgetMs) {
                std::vector<SheetRuntime> sparseDests;
                std::vector<std::size_t> sparseIndexMap;
                const bool singletonSource = lastSheetOnly || candidateIds.size() == 1;
                for (std::size_t dst = 0; dst < earlierSheets.size(); ++dst) {
                    const auto &destSheet = earlierSheets[dst];
                    if (!sheet_is_underfilled(context, destSheet)) {
                        continue;
                    }
                    const double freeArea =
                        std::max(0.0, sheet_area(destSheet.spec) - destSheet.grossAreaUsed);
                    if (freeArea + kEpsilon < instance.outerArea) {
                        continue;
                    }
                    if (!singletonSource && instance.outerArea > 0.35 * freeArea + kEpsilon) {
                        continue;
                    }
                    sparseDests.push_back(destSheet);
                    sparseIndexMap.push_back(dst);
                }
                if (!sparseDests.empty()) {
                    ++sparseDenseAttempts;
                    auto denseCandidate = best_existing_dense_free_space_retry(
                        context,
                        sparseDests,
                        instance,
                        /*remainingUnplacedAreaAfter=*/0.0,
                        /*remnantPreserveExtent=*/0.0,
                        cache,
                        nullptr);
                    if (denseCandidate.has_value() &&
                        !denseCandidate->createNewSheet &&
                        denseCandidate->sheetIndex < sparseIndexMap.size()) {
                        denseCandidate->sheetIndex = sparseIndexMap[denseCandidate->sheetIndex];
                        candidate = std::move(denseCandidate);
                    }
                }
            }
            if (candidate.has_value() && !candidate->createNewSheet && candidate->sheetIndex < src) {
                auto &dstSheet = plan.sheets[candidate->sheetIndex];
                dstSheet.placements.push_back(make_placement_runtime(instance, dstSheet, *candidate));
                update_sheet_totals(dstSheet, instance);
                ++moved;
            } else {
                srcSheet.placements.push_back(std::move(saved));
                rebuild_sheet_totals_from_placements(srcSheet);
            }
        }
    }

    plan.sheets.erase(
        std::remove_if(
            plan.sheets.begin(),
            plan.sheets.end(),
            [](const SheetRuntime &sheet) { return sheet.placements.empty(); }),
        plan.sheets.end());
    return moved;
}

// Pre-tighten path kept as a no-op call site; real consolidation runs after BL tighten.
std::size_t backfill_to_earlier_sheets(
    TaskContext &context,
    PlacementPlan &plan,
    const std::unordered_map<std::string, PartInstance> &instancesById,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool) {
    (void)context;
    (void)plan;
    (void)instancesById;
    (void)cache;
    (void)libnestEngine;
    (void)threadPool;
    return 0;
}

// Disabled: bumping removes settled placements and requeues them, which breaks
// area-order stability and same-morder co-location on a sheet.
std::optional<PlacementCandidate> try_bump_larger_to_fit_small(
    TaskContext & /*context*/,
    PlacementPlan & /*plan*/,
    const PartInstance & /*instance*/,
    double /*remainingUnplacedAreaAfter*/,
    std::deque<PartInstance> & /*remaining*/,
    double & /*remainingOuterArea*/,
    const std::unordered_map<std::string, PartInstance> & /*instancesById*/,
    NfpCacheManager & /*cache*/,
    CandidateSearchDiagnostics * /*diagnostics*/) {
    return std::nullopt;
}

void log_new_sheet_spec_selection(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    const PartInstance &instance,
    const std::deque<PartInstance> &remaining,
    const std::optional<PlacementCandidate> &selected) {
    if (context.sheetSpecs.size() <= 1) {
        return;
    }

    nlohmann::ordered_json specsJson = nlohmann::ordered_json::array();
    for (const auto &spec : context.sheetSpecs) {
        const auto profile = estimate_new_sheet_spec_profile(context, spec, instance, remaining);
        const auto area = sheet_area(spec);
        const auto estimatedTotalArea = static_cast<double>(profile.estimatedBatchSheetCount) * area;
        const auto gridCapacity = bbox_grid_capacity_on_empty_sheet(context, spec, instance);
        specsJson.push_back({
            {"sizeType", spec.sizeType},
            {"width", spec.width},
            {"height", spec.height},
            {"area", area},
            {"gridCapacityCurrentPart", gridCapacity},
            {"estimatedBatchSheetCount", profile.estimatedBatchSheetCount},
            {"estimatedTotalSheetArea", estimatedTotalArea},
            {"estimatedBatchFillRate", profile.estimatedBatchFillRate},
            {"compatibleUnplacedCount", profile.compatibleUnplacedCount},
            {"completesRemainingOnOneSheet", profile.completesRemainingOnOneSheet},
            {"tailSheetUtilizationRate", profile.tailSheetUtilizationRate},
        });
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("new_sheet_spec_selection_evaluated")},
        {"taskId", common::json_string(context.taskId)},
        {"morder_no", common::json_string(instance.morder_no)},
        {"instanceId", common::json_string(instance.instanceId)},
        {"currentSheetCount", common::json_value(sheets.size())},
        {"remainingIncludingCurrent", common::json_value(remaining.size() + 1)},
        {"specsConsidered", specsJson.dump()},
        {"selectedSizeType", common::json_string(selected.has_value() ? selected->spec.sizeType : "")},
        {"selectedEstimatedBatchFillRate", common::json_value(selected.has_value() ? selected->estimatedBatchFillRate : 0.0)},
        {"selectedEstimatedBatchSheetCount", common::json_value(selected.has_value() ? selected->estimatedBatchSheetCount : 0U)},
        {"selectedCompletesRemainingOnOneSheet", common::json_value(selected.has_value() && selected->completesRemainingOnOneSheet)});
}

std::optional<PlacementCandidate> best_new_sheet_candidate_parallel(
    const TaskContext &context,
    const std::vector<SheetRuntime> &sheets,
    std::size_t nextSheetSeq,
    const PartInstance &instance,
    double remainingUnplacedAreaAfter,
    const std::deque<PartInstance> &remaining,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine,
    ThreadPool *threadPool,
    const SheetCombinationBudget *sheetBudget = nullptr,
    CandidateSearchDiagnostics *diagnostics = nullptr) {
    ScopedSearchTimer timer(diagnostics);
    std::optional<PlacementCandidate> bestCandidate;
    const auto rotationWorkItems = estimate_rotation_work_items(context, instance.symmetryFold);
    std::vector<SheetSpec> candidateSpecs;
    candidateSpecs.reserve(context.sheetSpecs.size());
    for (const auto &spec : context.sheetSpecs) {
        if (sheetBudget == nullptr || budget_allows_new_sheet(*sheetBudget, sheets, spec)) {
            candidateSpecs.push_back(spec);
        }
    }
    if (candidateSpecs.empty()) {
        log_new_sheet_spec_selection(context, sheets, instance, remaining, std::nullopt);
        return std::nullopt;
    }

    const bool useSpecParallel = threadPool != nullptr &&
        should_parallelize(threadPool->worker_count(), candidateSpecs.size()) &&
        candidateSpecs.size() >= std::min(threadPool->worker_count(), std::max<std::size_t>(1, rotationWorkItems));

    if (!useSpecParallel) {
        for (const auto &spec : candidateSpecs) {
            cache.touch_solve_context(context.taskId, context.requestHash, spec.sizeType);
            const auto candidate = best_new_sheet_candidate_on_spec(
                context,
                sheets,
                spec,
                nextSheetSeq,
                instance,
                remainingUnplacedAreaAfter,
                remaining,
                cache,
                libnestEngine,
                threadPool,
                diagnostics);
            if (candidate.has_value() && (!bestCandidate.has_value() || better_new_sheet_candidate(*candidate, *bestCandidate))) {
                bestCandidate = candidate;
            }
        }
        log_new_sheet_spec_selection(context, sheets, instance, remaining, bestCandidate);
        if (bestCandidate.has_value() && !remaining.empty()) {
            nudge_empty_sheet_seed_for_follow_up(
                context, bestCandidate->spec, instance, remaining, *bestCandidate, cache, libnestEngine);
        }
        return bestCandidate;
    }

    if (diagnostics != nullptr) {
        ++diagnostics->parallelDispatchBatches;
        diagnostics->parallelTasksSubmitted += candidateSpecs.size();
    }
    std::vector<std::future<CandidateSearchResult>> futures;
    futures.reserve(candidateSpecs.size());
    for (const auto &spec : candidateSpecs) {
        futures.push_back(threadPool->submit([&, spec]() -> CandidateSearchResult {
            cache.touch_solve_context(context.taskId, context.requestHash, spec.sizeType);
            CandidateSearchResult result;
            result.candidate = best_new_sheet_candidate_on_spec(
                context,
                sheets,
                spec,
                nextSheetSeq,
                instance,
                remainingUnplacedAreaAfter,
                remaining,
                cache,
                libnestEngine,
                nullptr,
                &result.diagnostics);
            return result;
        }));
    }

    for (auto &future : futures) {
        const auto result = future.get();
        if (diagnostics != nullptr) {
            merge_diagnostics(*diagnostics, result.diagnostics);
        }
        if (result.candidate.has_value() && (!bestCandidate.has_value() || better_new_sheet_candidate(*result.candidate, *bestCandidate))) {
            bestCandidate = result.candidate;
        }
    }
    log_new_sheet_spec_selection(context, sheets, instance, remaining, bestCandidate);
    if (bestCandidate.has_value() && !remaining.empty()) {
        nudge_empty_sheet_seed_for_follow_up(
            context, bestCandidate->spec, instance, remaining, *bestCandidate, cache, libnestEngine);
    }
    return bestCandidate;
}

bool can_try_svgnest_core(const TaskContext &context, const std::vector<PartInstance> &parts, const std::vector<SheetRuntime> &initialSheets) {
    if (!initialSheets.empty() || parts.empty()) {
        return false;
    }

    if (context.orderContexts.size() != 1) {
        return false;
    }

    const auto &first = parts.front();
    for (const auto &part : parts) {
        if (part.contour_id != first.contour_id || part.morder_no != first.morder_no) {
            return false;
        }
    }

    const auto contourIt = context.contourRecords.find(first.contour_id);
    if (contourIt == context.contourRecords.end() || contourIt->second.outerContours.empty()) {
        return false;
    }
    if (contourIt->second.holes.empty() && contourIt->second.outerContours.front().size() <= 5) {
        return false;
    }

    const auto vertexCount = contour_vertex_count(contourIt->second);
    if (vertexCount == 0) {
        return false;
    }

    if (parts.size() > kMaxSvgNestInstanceCount) {
        return false;
    }

    if (parts.size() * vertexCount > kMaxSvgNestVertexBudget) {
        return false;
    }

    return true;
}

}  // namespace

bool can_try_svgnest_fast_path(
    const TaskContext &context,
    const std::vector<PartInstance> &parts,
    const std::vector<SheetRuntime> &initialSheets) {
    return can_try_svgnest_core(context, parts, initialSheets);
}

namespace {

svgnest::Shape make_svgnest_part_shape(const ContourGeometry &geometry, const std::string &instanceId) {
    svgnest::Shape shape;
    shape.id = instanceId;
    shape.outerContours = to_svgnest_loops(geometry.outerContours);
    shape.holes = to_svgnest_loops(geometry.holes);
    shape.bounds = {0.0, 0.0, geometry.boundingBox.width, geometry.boundingBox.height};
    shape.outerArea = geometry.outerArea;
    shape.netArea = geometry.netArea;
    return shape;
}

svgnest::Shape make_svgnest_bin_shape(const SheetSpec &spec) {
    const double usableWidth = spec.width - spec.marginLeft - spec.marginRight;
    const double usableHeight = spec.height - spec.marginTop - spec.marginBottom;

    svgnest::Shape bin;
    if (usableWidth <= 0.0 || usableHeight <= 0.0) {
        return bin;
    }

    bin.id = spec.sizeType;
    bin.outerContours = {{{0.0, 0.0}, {usableWidth, 0.0}, {usableWidth, usableHeight}, {0.0, usableHeight}}};
    bin.bounds = {0.0, 0.0, usableWidth, usableHeight};
    bin.outerArea = usableWidth * usableHeight;
    bin.netArea = bin.outerArea;
    return bin;
}

// SVGNest may still inset the layout by ~half spacing because parts are expanded
// for inter-part clearance. Snap the whole sheet layout to the margin corner so
// the first part sits on the sheet edge while relative gaps are preserved.
void snap_sheet_placements_to_margins(SheetRuntime &sheet) {
    if (sheet.placements.empty()) {
        return;
    }

    double minX = sheet.placements.front().x;
    double minY = sheet.placements.front().y;
    for (const auto &placement : sheet.placements) {
        minX = std::min(minX, placement.x);
        minY = std::min(minY, placement.y);
    }

    const double dx = minX - sheet.spec.marginLeft;
    const double dy = minY - sheet.spec.marginBottom;
    if (std::abs(dx) <= kEpsilon && std::abs(dy) <= kEpsilon) {
        return;
    }

    for (auto &placement : sheet.placements) {
        placement.x -= dx;
        placement.y -= dy;
    }
}

bool trial_tail_placement_clear(
    const TaskContext &context,
    const SheetRuntime &sheet,
    const PlacementRuntime &trial,
    std::size_t selfIndex) {
    const auto region = usable_region(sheet.spec);
    if (trial.x + kEpsilon < region.minX || trial.y + kEpsilon < region.minY ||
        trial.x + trial.rotatedWidth > region.maxX + kEpsilon ||
        trial.y + trial.rotatedHeight > region.maxY + kEpsilon) {
        return false;
    }
    const auto minGap = effective_part_gap(sheet.spec, context.partGap);
    for (std::size_t index = 0; index < sheet.placements.size(); ++index) {
        if (index == selfIndex) {
            continue;
        }
        const auto &other = sheet.placements[index];
        if (other.placedInsideHole) {
            continue;
        }
        if (placement_boxes_overlap(trial, other) &&
            placements_overlap_geometry(context, trial, other)) {
            return false;
        }
        if (!placements_satisfy_min_gap(context, trial, other, minGap)) {
            return false;
        }
    }
    return true;
}

bool trial_group_placement_clear(
    const TaskContext &context,
    const SheetRuntime &sheet,
    const std::vector<std::size_t> &groupIndices,
    double dx,
    double dy) {
    const auto region = usable_region(sheet.spec);
    const auto minGap = effective_part_gap(sheet.spec, context.partGap);
    std::unordered_set<std::size_t> inGroup(groupIndices.begin(), groupIndices.end());

    for (const auto index : groupIndices) {
        const auto &source = sheet.placements[index];
        PlacementRuntime trial = source;
        trial.x += dx;
        trial.y += dy;
        if (trial.x + kEpsilon < region.minX || trial.y + kEpsilon < region.minY ||
            trial.x + trial.rotatedWidth > region.maxX + kEpsilon ||
            trial.y + trial.rotatedHeight > region.maxY + kEpsilon) {
            return false;
        }
        for (std::size_t otherIndex = 0; otherIndex < sheet.placements.size(); ++otherIndex) {
            if (inGroup.count(otherIndex) != 0) {
                continue;
            }
            const auto &other = sheet.placements[otherIndex];
            // Hole children of other parents are constrained by their parent only.
            if (other.placedInsideHole) {
                continue;
            }
            const bool boxesOverlap = placement_boxes_overlap(trial, other);
            const double boxDist = placement_box_distance(trial, other);
            // Cheap accept: AABBs already clear partSpacing 鈥?skip contour distance.
            if (!boxesOverlap && boxDist + kGeometryTolerance >= minGap) {
                continue;
            }
            if (boxesOverlap &&
                placements_overlap_geometry(context, trial, other)) {
                return false;
            }
            if (!placements_satisfy_min_gap(context, trial, other, minGap)) {
                return false;
            }
        }
    }
    return true;
}

std::vector<std::size_t> placement_group_indices(const SheetRuntime &sheet, std::size_t rootIndex) {
    std::vector<std::size_t> group{rootIndex};
    std::unordered_set<std::string> groupIds{sheet.placements[rootIndex].placementId};
    bool grew = true;
    while (grew) {
        grew = false;
        for (std::size_t index = 0; index < sheet.placements.size(); ++index) {
            if (groupIds.count(sheet.placements[index].placementId) != 0) {
                continue;
            }
            const auto &parentId = sheet.placements[index].parentPlacementId;
            if (!parentId.empty() && groupIds.count(parentId) != 0) {
                group.push_back(index);
                groupIds.insert(sheet.placements[index].placementId);
                grew = true;
            }
        }
    }
    return group;
}

// Common post-pass for every sheet: pack toward bottom-left while keeping
// partSpacing. Parent + hole-nested children move as one rigid group.
double gap_safe_tighten_sheet(const TaskContext &context, SheetRuntime &sheet) {
    if (sheet.placements.size() < 2) {
        snap_sheet_placements_to_margins(sheet);
        return 0.0;
    }

    constexpr double kStep = 0.5;
    constexpr int kMaxPasses = 10;
    double movedTotal = 0.0;
    for (int pass = 0; pass < kMaxPasses; ++pass) {
        std::vector<std::size_t> order;
        order.reserve(sheet.placements.size());
        for (std::size_t index = 0; index < sheet.placements.size(); ++index) {
            if (sheet.placements[index].placedInsideHole) {
                continue;
            }
            order.push_back(index);
        }
        std::sort(order.begin(), order.end(), [&](std::size_t lhs, std::size_t rhs) {
            const auto &a = sheet.placements[lhs];
            const auto &b = sheet.placements[rhs];
            return (a.x + a.y) > (b.x + b.y);
        });

        double passMoved = 0.0;
        for (const auto rootIndex : order) {
            if (rootIndex >= sheet.placements.size() || sheet.placements[rootIndex].placedInsideHole) {
                continue;
            }
            const auto group = placement_group_indices(sheet, rootIndex);
            auto slideGroup = [&](double dirX, double dirY) {
                while (true) {
                    const double dx = dirX * kStep;
                    const double dy = dirY * kStep;
                    if (!trial_group_placement_clear(context, sheet, group, dx, dy)) {
                        break;
                    }
                    for (const auto index : group) {
                        sheet.placements[index].x += dx;
                        sheet.placements[index].y += dy;
                    }
                    passMoved += kStep;
                }
            };
            // Bottom-left only: down then left.
            slideGroup(0.0, -1.0);
            slideGroup(-1.0, 0.0);
            slideGroup(0.0, -1.0);
            slideGroup(-1.0, 0.0);
        }
        movedTotal += passMoved;
        if (passMoved < 0.5) {
            break;
        }
    }
    snap_sheet_placements_to_margins(sheet);
    return movedTotal;
}

// Re-search a denser legal pose for each surface part (closes excess gaps between
// clusters, e.g. L-shapes floating away from neighbors). Callers may pass any sheet.
std::size_t reseat_sheet_parts_denser(
    TaskContext &context,
    SheetRuntime &sheet,
    NfpCacheManager &cache,
    const LibNest2dEngine &libnestEngine) {
    if (sheet.placements.size() < 2) {
        return 0;
    }

    std::vector<std::string> orderIds;
    orderIds.reserve(sheet.placements.size());
    {
        std::vector<std::size_t> order(sheet.placements.size());
        std::iota(order.begin(), order.end(), 0);
        // Farthest from origin first 鈥?right/top clusters tend to leave large gaps.
        std::sort(order.begin(), order.end(), [&](std::size_t lhs, std::size_t rhs) {
            const auto &a = sheet.placements[lhs];
            const auto &b = sheet.placements[rhs];
            return (a.x + a.y) > (b.x + b.y);
        });
        for (const auto index : order) {
            orderIds.push_back(sheet.placements[index].placementId);
        }
    }

    std::size_t reseated = 0;
    // sheet.spec is invariant across the loop body, so hoist the gap lookup
    // out of the per-placement iteration.
    const double sheetPartGap = effective_part_gap(sheet.spec, context.partGap);
    for (const auto &placementId : orderIds) {
        const auto indexIt = std::find_if(
            sheet.placements.begin(),
            sheet.placements.end(),
            [&](const PlacementRuntime &p) { return p.placementId == placementId; });
        if (indexIt == sheet.placements.end()) {
            continue;
        }
        const auto index = static_cast<std::size_t>(std::distance(sheet.placements.begin(), indexIt));
        const auto saved = sheet.placements[index];
        if (saved.placedInsideHole) {
            continue;
        }
        const bool hasHoleChild = std::any_of(
            sheet.placements.begin(),
            sheet.placements.end(),
            [&](const PlacementRuntime &other) {
                return other.parentPlacementId == saved.placementId;
            });
        if (hasHoleChild) {
            // Group BL slide is handled by gap_safe_tighten_sheet; avoid dense rescans here.
            continue;
        }

        // Skip already-tight parts (AABB nearest within ~partSpacing) 鈥?reseat NFP is expensive.
        {
            const double need = sheetPartGap;
            const double tightThreshold = need + 2.0;
            double nearest = std::numeric_limits<double>::max();
            // Early exit: once any neighbour is within tightThreshold the skip
            // decision is settled, so no need to scan the remaining M parts.
            for (std::size_t j = 0; j < sheet.placements.size(); ++j) {
                if (j == index || sheet.placements[j].placedInsideHole) {
                    continue;
                }
                nearest = std::min(nearest, placement_box_distance(saved, sheet.placements[j]));
                if (nearest <= tightThreshold) {
                    break;
                }
            }
            if (nearest <= tightThreshold) {
                continue;
            }
        }

        PartInstance instance;
        instance.instanceId = saved.instanceId;
        instance.morder_no = saved.morder_no;
        instance.model = saved.model;
        instance.contour_id = saved.contour_id;
        instance.blankAllowance = saved.blankAllowance;
        instance.frontToolList = saved.frontToolList;
        instance.backToolList = saved.backToolList;
        instance.outerArea = saved.area;
        instance.netArea = saved.netArea;
        instance.symmetryFold = 1;
        const auto contourIt = context.contourRecords.find(saved.contour_id);
        if (contourIt != context.contourRecords.end()) {
            instance.bboxWidth = contourIt->second.boundingBox.width;
            instance.bboxHeight = contourIt->second.boundingBox.height;
        } else {
            instance.bboxWidth = saved.rotatedWidth;
            instance.bboxHeight = saved.rotatedHeight;
        }
        for (const auto &orderCtx : context.orderContexts) {
            if (orderCtx.morder_no == saved.morder_no) {
                instance.symmetryFold = std::max(1, orderCtx.symmetryFold);
                break;
            }
        }

        sheet.placements.erase(sheet.placements.begin() + static_cast<std::ptrdiff_t>(index));
        rebuild_sheet_totals_from_placements(sheet);

        PlacementCandidate savedPose;
        savedPose.sheetIndex = 0;
        savedPose.spec = sheet.spec;
        savedPose.x = saved.x;
        savedPose.y = saved.y;
        savedPose.rotationDeg = saved.rotationDeg;
        savedPose.rotatedWidth = saved.rotatedWidth;
        savedPose.rotatedHeight = saved.rotatedHeight;
        fill_candidate_envelope_metrics(context, sheet, savedPose);

        std::vector<SheetRuntime> sheets{sheet};
        auto candidate = best_existing_candidate_on_sheet(
            context, sheets, sheet, 0, instance, 0.0, cache, libnestEngine, nullptr, nullptr);
        // Skip dense retry during reseat 鈥?it dominated runtime (~26s) while tighten
        // already slides toward BL. Dense remains for placement-time free-space fills.

        const bool improved = candidate.has_value() &&
            (candidate->y + 1.0 < saved.y ||
                (std::abs(candidate->y - saved.y) <= kEpsilon && candidate->x + 1.0 < saved.x) ||
                candidate->occupiedEnvelopeArea + 1.0 < savedPose.occupiedEnvelopeArea ||
                (candidate->nearestPlacedDistance + 1.0 < savedPose.nearestPlacedDistance &&
                    candidate->occupiedEnvelopeArea <= savedPose.occupiedEnvelopeArea + kEpsilon));

        PlacementRuntime placed = saved;
        if (improved) {
            placed.x = candidate->x;
            placed.y = candidate->y;
            placed.rotationDeg = candidate->rotationDeg;
            placed.rotatedWidth = candidate->rotatedWidth;
            placed.rotatedHeight = candidate->rotatedHeight;
            ++reseated;
        }
        sheet.placements.push_back(placed);
        rebuild_sheet_totals_from_placements(sheet);
    }
    snap_sheet_placements_to_margins(sheet);
    return reseated;
}

void sheet_layout_aabb(
    const SheetRuntime &sheet,
    double &minX,
    double &minY,
    double &maxX,
    double &maxY) {
    minX = sheet.placements.front().x;
    minY = sheet.placements.front().y;
    maxX = minX + sheet.placements.front().rotatedWidth;
    maxY = minY + sheet.placements.front().rotatedHeight;
    for (const auto &placement : sheet.placements) {
        minX = std::min(minX, placement.x);
        minY = std::min(minY, placement.y);
        maxX = std::max(maxX, placement.x + placement.rotatedWidth);
        maxY = std::max(maxY, placement.y + placement.rotatedHeight);
    }
}

bool better_svgnest_result(const PlacementPlan &lhs, const PlacementPlan &rhs) {
    if (lhs.unplacedInstances.size() != rhs.unplacedInstances.size()) {
        return lhs.unplacedInstances.size() < rhs.unplacedInstances.size();
    }
    if (lhs.sheets.size() != rhs.sheets.size()) {
        return lhs.sheets.size() < rhs.sheets.size();
    }

    const auto lhsLastSheetArea = lhs.sheets.empty() ? 0.0 : sheet_area(lhs.sheets.back().spec);
    const auto rhsLastSheetArea = rhs.sheets.empty() ? 0.0 : sheet_area(rhs.sheets.back().spec);
    const auto lhsLastSheetUtilization = lhsLastSheetArea > 0.0 ? lhs.sheets.back().grossAreaUsed / lhsLastSheetArea : 0.0;
    const auto rhsLastSheetUtilization = rhsLastSheetArea > 0.0 ? rhs.sheets.back().grossAreaUsed / rhsLastSheetArea : 0.0;
    if (std::abs(lhsLastSheetUtilization - rhsLastSheetUtilization) > kEpsilon) {
        return lhsLastSheetUtilization > rhsLastSheetUtilization;
    }

    double lhsSheetArea = 0.0;
    for (const auto &sheet : lhs.sheets) {
        lhsSheetArea += sheet_area(sheet.spec);
    }
    double rhsSheetArea = 0.0;
    for (const auto &sheet : rhs.sheets) {
        rhsSheetArea += sheet_area(sheet.spec);
    }
    if (std::abs(lhsSheetArea - rhsSheetArea) > kEpsilon) {
        return lhsSheetArea < rhsSheetArea;
    }

    double lhsGross = 0.0;
    for (const auto &sheet : lhs.sheets) {
        lhsGross += sheet.grossAreaUsed;
    }
    double rhsGross = 0.0;
    for (const auto &sheet : rhs.sheets) {
        rhsGross += sheet.grossAreaUsed;
    }
    if (std::abs(lhsGross - rhsGross) > kEpsilon) {
        return lhsGross > rhsGross;
    }

    const auto lhsUtilization = lhsSheetArea > 0.0 ? lhsGross / lhsSheetArea : 0.0;
    const auto rhsUtilization = rhsSheetArea > 0.0 ? rhsGross / rhsSheetArea : 0.0;
    return lhsUtilization > rhsUtilization;
}

bool better_tail_sheet_spec(const SheetSpec &lhs, const SheetSpec &rhs, double grossAreaUsed) {
    const auto lhsArea = sheet_area(lhs);
    const auto rhsArea = sheet_area(rhs);
    const auto lhsUtilization = lhsArea > 0.0 ? grossAreaUsed / lhsArea : 0.0;
    const auto rhsUtilization = rhsArea > 0.0 ? grossAreaUsed / rhsArea : 0.0;
    if (std::abs(lhsUtilization - rhsUtilization) > kEpsilon) {
        return lhsUtilization > rhsUtilization;
    }
    if (std::abs(lhsArea - rhsArea) > kEpsilon) {
        return lhsArea < rhsArea;
    }
    return lhs.sizeType < rhs.sizeType;
}

std::unordered_map<std::string, double> non_tail_size_type_utilization(const PlacementPlan &plan) {
    std::unordered_map<std::string, std::pair<double, double>> areaBySizeType;
    if (plan.sheets.size() <= 1) {
        return {};
    }
    for (std::size_t index = 0; index + 1 < plan.sheets.size(); ++index) {
        const auto &sheet = plan.sheets[index];
        auto &entry = areaBySizeType[sheet.spec.sizeType];
        entry.first += sheet.grossAreaUsed;
        entry.second += sheet_area(sheet.spec);
    }

    std::unordered_map<std::string, double> utilizationBySizeType;
    for (const auto &entry : areaBySizeType) {
        utilizationBySizeType[entry.first] = entry.second.second > 0.0 ? entry.second.first / entry.second.second : 0.0;
    }
    return utilizationBySizeType;
}

bool sheet_spec_can_fit_layout(const SheetSpec &spec, double layoutWidth, double layoutHeight) {
    const auto region = usable_region(spec);
    const auto availableWidth = std::max(0.0, region.maxX - region.minX);
    const auto availableHeight = std::max(0.0, region.maxY - region.minY);
    return layoutWidth <= availableWidth + kEpsilon && layoutHeight <= availableHeight + kEpsilon;
}

bool sheet_spec_matches_tail_requirements(const SheetSpec &spec, const SheetSpec &tailSpec, double layoutWidth, double layoutHeight) {
    const bool materialCompatible = spec.material == tailSpec.material &&
        std::abs(spec.thickness - tailSpec.thickness) < kEpsilon;
    return materialCompatible && sheet_spec_can_fit_layout(spec, layoutWidth, layoutHeight);
}

std::vector<std::string> highest_tail_layout_utilization_size_types(
    const std::vector<SheetSpec> &sheetSpecs,
    const SheetSpec &tailSpec,
    double layoutWidth,
    double layoutHeight,
    double grossAreaUsed) {
    double bestUtilization = -1.0;
    std::vector<std::string> bestSizeTypes;
    for (const auto &spec : sheetSpecs) {
        if (!sheet_spec_matches_tail_requirements(spec, tailSpec, layoutWidth, layoutHeight)) {
            continue;
        }
        const auto area = sheet_area(spec);
        const auto utilization = area > 0.0 ? grossAreaUsed / area : 0.0;
        if (utilization > bestUtilization + kEpsilon) {
            bestUtilization = utilization;
            bestSizeTypes.clear();
            bestSizeTypes.push_back(spec.sizeType);
        } else if (std::abs(utilization - bestUtilization) <= kEpsilon) {
            bestSizeTypes.push_back(spec.sizeType);
        }
    }
    std::sort(bestSizeTypes.begin(), bestSizeTypes.end());
    bestSizeTypes.erase(std::unique(bestSizeTypes.begin(), bestSizeTypes.end()), bestSizeTypes.end());
    return bestSizeTypes;
}

bool better_tail_sheet_spec_for_plan(
    const SheetSpec &lhs,
    const SheetSpec &rhs,
    double grossAreaUsed,
    const std::unordered_map<std::string, double> &nonTailUtilizationBySizeType) {
    const auto lhsTypeIt = nonTailUtilizationBySizeType.find(lhs.sizeType);
    const auto rhsTypeIt = nonTailUtilizationBySizeType.find(rhs.sizeType);
    const bool lhsHasNonTailType = lhsTypeIt != nonTailUtilizationBySizeType.end();
    const bool rhsHasNonTailType = rhsTypeIt != nonTailUtilizationBySizeType.end();
    if (lhsHasNonTailType != rhsHasNonTailType) {
        return lhsHasNonTailType;
    }
    if (lhsHasNonTailType && std::abs(lhsTypeIt->second - rhsTypeIt->second) > kEpsilon) {
        return lhsTypeIt->second > rhsTypeIt->second;
    }
    return better_tail_sheet_spec(lhs, rhs, grossAreaUsed);
}

// True when every non-hole placement pair on the sheet already clears `requiredGap`.
// Used before rematerializing a finished layout onto another catalog blank that may
// declare a stricter partSpacing (same sizeType, different W脳H is common in MES).
bool sheet_layout_satisfies_part_gap(
    const TaskContext &context,
    const SheetRuntime &sheet,
    double requiredGap) {
    if (requiredGap <= kEpsilon || sheet.placements.size() < 2) {
        return true;
    }
    for (std::size_t i = 0; i < sheet.placements.size(); ++i) {
        const auto &lhs = sheet.placements[i];
        if (lhs.placedInsideHole) {
            continue;
        }
        for (std::size_t j = i + 1; j < sheet.placements.size(); ++j) {
            const auto &rhs = sheet.placements[j];
            if (rhs.placedInsideHole) {
                continue;
            }
            if (!placements_satisfy_min_gap(context, lhs, rhs, requiredGap)) {
                return false;
            }
        }
    }
    return true;
}

// Defined after place_parts_heuristic so a failed rematerialize can re-nest the
// tail parts onto a smaller blank using that blank's partSpacing.
void optimize_tail_sheet_spec_for_utilization(
    TaskContext &context,
    PlacementPlan &plan,
    NfpCacheManager *cache,
    std::uint64_t replanBudgetMs = 0);

std::optional<SheetRuntime> try_replan_tail_on_spec(
    TaskContext &context,
    NfpCacheManager &cache,
    const SheetRuntime &tailSheet,
    const SheetSpec &spec);

// Mid-loop / post-pass: replan underfilled sheets so we do not open another board
// while sparse earlier boards still have area (and geometry packs after a fresh layout).
bool try_absorb_instance_into_underfilled_sheets(
    TaskContext &context,
    std::vector<SheetRuntime> &sheets,
    const PartInstance &instance,
    NfpCacheManager &cache,
    std::size_t *absorbedSheetIndex);

std::size_t merge_sparse_sheets_by_replan(
    TaskContext &context,
    PlacementPlan &plan,
    NfpCacheManager &cache);

bool plan_satisfies_tail_sheet_utilization(const TaskContext &context, const PlacementPlan &plan, std::string *reason) {
    if (context.triggerType != "1" || context.minUtilizationRate <= 0.0 || plan.sheets.empty()) {
        return true;
    }

    for (std::size_t index = 0; index < plan.sheets.size(); ++index) {
        const auto &sheet = plan.sheets[index];
        const bool isTailSheet = index + 1 == plan.sheets.size();
        const double sheetArea = sheet.spec.width * sheet.spec.height;
        const double grossRate = sheetArea > 0.0 ? sheet.grossAreaUsed / sheetArea : 0.0;
        if (!isTailSheet && grossRate + kEpsilon < context.minUtilizationRate) {
            if (reason != nullptr) {
                *reason = "non-tail sheet utilization below minimum";
            }
            return false;
        }
    }

    const auto &tailSheet = plan.sheets.back();
    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    double maxX = std::numeric_limits<double>::lowest();
    double maxY = std::numeric_limits<double>::lowest();
    for (const auto &placement : tailSheet.placements) {
        minX = std::min(minX, placement.x);
        minY = std::min(minY, placement.y);
        maxX = std::max(maxX, placement.x + placement.rotatedWidth);
        maxY = std::max(maxY, placement.y + placement.rotatedHeight);
    }
    const auto layoutWidth = minX == std::numeric_limits<double>::max() ? 0.0 : std::max(0.0, maxX - minX);
    const auto layoutHeight = minY == std::numeric_limits<double>::max() ? 0.0 : std::max(0.0, maxY - minY);
    const auto requiredTailSizeTypes = highest_tail_layout_utilization_size_types(
        context.sheetSpecs,
        tailSheet.spec,
        layoutWidth,
        layoutHeight,
        tailSheet.grossAreaUsed);
    if (!requiredTailSizeTypes.empty() &&
        std::find(requiredTailSizeTypes.begin(), requiredTailSizeTypes.end(), tailSheet.spec.sizeType) == requiredTailSizeTypes.end()) {
        if (reason != nullptr) {
            *reason = "tail sheet sizeType is not the highest-utilization sheet type";
        }
        return false;
    }

    return true;
}

const PlacementRuntime *find_sheet_placement_by_id(const SheetRuntime &sheet, const std::string &placementId) {
    if (placementId.empty()) {
        return nullptr;
    }
    for (const auto &placement : sheet.placements) {
        if (placement.placementId == placementId) {
            return &placement;
        }
    }
    return nullptr;
}

std::optional<std::size_t> parse_hole_path_index(const std::string &holePath) {
    const auto marker = holePath.rfind("#H");
    if (marker == std::string::npos || marker + 2 >= holePath.size()) {
        return std::nullopt;
    }
    const auto valueText = holePath.substr(marker + 2);
    std::size_t value = 0;
    for (const auto ch : valueText) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::size_t>(ch - '0');
    }
    if (value == 0) {
        return std::nullopt;
    }
    return value - 1;
}

bool placement_is_descendant_of(
    const SheetRuntime &sheet,
    const PlacementRuntime &child,
    const PlacementRuntime &ancestor) {
    std::string parentId = child.parentPlacementId;
    std::size_t guard = 0;
    while (!parentId.empty() && guard++ < sheet.placements.size()) {
        if (parentId == ancestor.placementId) {
            return true;
        }
        const auto *parent = find_sheet_placement_by_id(sheet, parentId);
        if (parent == nullptr) {
            return false;
        }
        parentId = parent->parentPlacementId;
    }
    return false;
}

bool placements_have_allowed_hole_containment(
    const SheetRuntime &sheet,
    const PlacementRuntime &lhs,
    const PlacementRuntime &rhs) {
    return placement_is_descendant_of(sheet, lhs, rhs) || placement_is_descendant_of(sheet, rhs, lhs);
}

bool plan_geometry_valid(const TaskContext &context, const PlacementPlan &plan, std::string *reason) {
    for (const auto &sheet : plan.sheets) {
        const auto region = usable_region(sheet.spec);
        const auto sheetGap = effective_part_gap(sheet.spec, context.partGap);
        for (std::size_t index = 0; index < sheet.placements.size(); ++index) {
            const auto &placement = sheet.placements[index];
            if (!placement_contour_inside_bounds(
                    context,
                    placement,
                    region.minX,
                    region.minY,
                    region.maxX,
                    region.maxY,
                    1e-3)) {  // same quantum as quantize_q3 / kGeometryTolerance
                if (reason != nullptr) {
                    *reason = "placement out of bounds";
                }
                return false;
            }

            if (placement.placedInsideHole) {
                const auto *parent = find_sheet_placement_by_id(sheet, placement.parentPlacementId);
                const auto holeIndex = parse_hole_path_index(placement.holePath);
                if (parent == nullptr || !holeIndex.has_value()) {
                    if (reason != nullptr) {
                        *reason = "hole placement missing valid parent or hole path";
                    }
                    return false;
                }
                if (!placement_fits_host_hole(context, *parent, *holeIndex, placement, sheetGap)) {
                    if (reason != nullptr) {
                        *reason = "hole placement does not fit parent hole";
                    }
                    return false;
                }
            }

            for (std::size_t otherIndex = 0; otherIndex < index; ++otherIndex) {
                const auto &other = sheet.placements[otherIndex];
                if (placements_have_allowed_hole_containment(sheet, placement, other)) {
                    continue;
                }
                if (placements_overlap_geometry(context, placement, other)) {
                    if (reason != nullptr) {
                        std::ostringstream oss;
                        oss << "placement overlap (i=" << index << " j=" << otherIndex
                            << " a=[" << placement.x << "," << placement.y << " w=" << placement.rotatedWidth
                            << " h=" << placement.rotatedHeight << " rot=" << placement.rotationDeg << "]"
                            << " b=[" << other.x << "," << other.y << " w=" << other.rotatedWidth
                            << " h=" << other.rotatedHeight << " rot=" << other.rotationDeg << "])";
                        *reason = oss.str();
                    }
                    return false;
                }

                if (!placements_satisfy_min_gap(context, placement, other, sheetGap)) {
                    if (reason != nullptr) {
                        *reason = "placement gap violation";
                    }
                    return false;
                }
            }
        }
    }

    if (!plan_satisfies_tail_sheet_utilization(context, plan, reason)) {
        return false;
    }
    return true;
}
bool svgnest_candidate_plan_valid(const TaskContext &context, const PlacementPlan &plan, std::string *reason) {
    return plan_geometry_valid(context, plan, reason);
}

}  // namespace

bool placement_plan_geometry_valid(
    const TaskContext &context,
    const PlacementPlan &plan,
    std::string *reason) {
    return plan_geometry_valid(context, plan, reason);
}

namespace {
std::optional<PlacementPlan> try_place_with_svgnest(
    TaskContext &context,
    const std::vector<PartInstance> &parts,
    const std::vector<SheetRuntime> &initialSheets,
    NfpCacheManager *cache) {
    if (!can_try_svgnest_core(context, parts, initialSheets)) {
        if (!initialSheets.empty() || parts.empty()) {
            return std::nullopt;
        }

        const auto contourIt = context.contourRecords.find(parts.front().contour_id);
        const auto vertexCount = contourIt == context.contourRecords.end() ? 0U : contour_vertex_count(contourIt->second);
        if (parts.size() > kMaxSvgNestInstanceCount || (vertexCount > 0 && parts.size() * vertexCount > kMaxSvgNestVertexBudget)) {
            common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                {"msg", common::json_string("placement_svgnest_skipped")},
                {"taskId", common::json_string(context.taskId)},
                {"reason", common::json_string(parts.size() > kMaxSvgNestInstanceCount ? "instance_count_budget_exceeded" : "vertex_budget_exceeded")},
                {"instanceCount", common::json_value(parts.size())},
                {"contourVertexCount", common::json_value(vertexCount)},
                {"vertexBudget", common::json_value(kMaxSvgNestVertexBudget)},
                {"instanceBudget", common::json_value(kMaxSvgNestInstanceCount)});
        }
        return std::nullopt;
    }

    const auto contourIt = context.contourRecords.find(parts.front().contour_id);

    std::vector<svgnest::Shape> shapes;
    shapes.reserve(parts.size());
    for (const auto &part : parts) {
        shapes.push_back(make_svgnest_part_shape(contourIt->second, part.instanceId));
    }

    PlacementPlan bestPlan;
    bool haveBest = false;
    for (const auto &spec : context.sheetSpecs) {
        const auto bin = make_svgnest_bin_shape(spec);
        if (bin.outerContours.empty()) {
            continue;
        }

        svgnest::Config config;
        config.spacing = effective_part_gap(spec, context.partGap);
        config.rotations = std::max(1, 360 / (context.rotationAngleStep <= 0 ? 360 : context.rotationAngleStep));
        config.populationSize = 1;
        config.useHoles = false;

        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_svgnest_path_started")},
            {"taskId", common::json_string(context.taskId)},
            {"sizeType", common::json_string(spec.sizeType)},
            {"instanceCount", common::json_value(parts.size())},
            {"contourVertexCount", common::json_value(contour_vertex_count(contourIt->second))},
            {"spacing", common::json_value(config.spacing)},
            {"rotations", common::json_value(config.rotations)},
            {"populationSize", common::json_value(config.populationSize)});

        svgnest::Engine engine(config);
        const auto result = engine.nest(bin, shapes);
        if (result.sheets.empty()) {
            continue;
        }

        PlacementPlan candidatePlan;
        std::unordered_map<std::string, const PartInstance *> partIndex;
        for (const auto &part : parts) {
            partIndex.emplace(part.instanceId, &part);
        }

        candidatePlan.sheets.reserve(result.sheets.size());
        for (std::size_t sheetIndex = 0; sheetIndex < result.sheets.size(); ++sheetIndex) {
            const auto &sourceSheet = result.sheets[sheetIndex];
            if (sourceSheet.placements.empty()) {
                continue;
            }

            SheetRuntime sheet;
            sheet.spec = spec;
            sheet.seqNo = candidatePlan.sheets.size() + 1;
            sheet.sheetId = make_sheet_id();

            for (const auto &sourcePlacement : sourceSheet.placements) {
                const auto instanceIt = partIndex.find(sourcePlacement.shapeId);
                if (instanceIt == partIndex.end()) {
                    continue;
                }
                const auto &instance = *instanceIt->second;

                PlacementRuntime placement;
                placement.placementId = instance.instanceId;
                placement.instanceId = instance.instanceId;
                placement.morder_no = instance.morder_no;
                placement.model = instance.model;
                placement.contour_id = instance.contour_id;
                placement.sheetId = sheet.sheetId;
                placement.sheetSeqNo = sheet.seqNo;
                placement.rotationDeg = sourcePlacement.rotationDeg;
                auto originalShape = make_svgnest_part_shape(contourIt->second, instance.instanceId);
                const auto rotatedShape = svgnest::rotate_shape(originalShape, sourcePlacement.rotationDeg);
                const auto outerBounds = outer_bounds_of_shape(rotatedShape);
                placement.x = spec.marginLeft + sourcePlacement.x + outerBounds.minX;
                placement.y = spec.marginBottom + sourcePlacement.y + outerBounds.minY;
                placement.rotatedWidth = outerBounds.width();
                placement.rotatedHeight = outerBounds.height();
                placement.area = instance.outerArea;
                placement.netArea = instance.netArea;
                placement.blankAllowance = instance.blankAllowance;
                placement.frontToolList = instance.frontToolList;
                placement.backToolList = instance.backToolList;
                sheet.placements.push_back(placement);
                update_sheet_totals(sheet, instance);
            }

            if (!sheet.placements.empty()) {
                snap_sheet_placements_to_margins(sheet);
                candidatePlan.sheets.push_back(std::move(sheet));
            }
        }

        std::unordered_set<std::string> placedIds;
        for (const auto &sheet : candidatePlan.sheets) {
            for (const auto &placement : sheet.placements) {
                placedIds.insert(placement.instanceId);
            }
        }
        for (const auto &part : parts) {
            if (placedIds.find(part.instanceId) == placedIds.end()) {
                candidatePlan.unplacedInstances.push_back(part);
            }
        }

        // Trim-aware tail optimization. With a cache the virtual minimum board
        // (trimming==1) becomes a replan candidate; with nullptr (budgeted combo
        // polish) this stays rematerialize-only so the spec mix is not altered.
        optimize_tail_sheet_spec_for_utilization(context, candidatePlan, cache, kTailReplanBudgetMs);

        std::string invalidReason;
        if (!svgnest_candidate_plan_valid(context, candidatePlan, &invalidReason)) {
            common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
                {"msg", common::json_string("placement_svgnest_plan_rejected")},
                {"taskId", common::json_string(context.taskId)},
                {"sizeType", common::json_string(spec.sizeType)},
                {"reason", common::json_string(invalidReason)});
            continue;
        }

        if (!haveBest || better_svgnest_result(candidatePlan, bestPlan)) {
            bestPlan = std::move(candidatePlan);
            haveBest = true;
        }
    }

    if (!haveBest || bestPlan.sheets.empty()) {
        return std::nullopt;
    }
    return bestPlan;
}

// Lower bound on the total sheet area the simple bbox-grid heuristic would consume for the given
// part set, evaluated over all available specs. We use the best (smallest) per-spec result as the
// baseline. SVGNest plans are accepted only when they do not increase this material usage.
double estimate_bbox_baseline_sheet_area(const TaskContext &context, const std::vector<PartInstance> &parts) {
    if (parts.empty() || context.sheetSpecs.empty()) {
        return std::numeric_limits<double>::infinity();
    }
    const auto &instance = parts.front();
    double best = std::numeric_limits<double>::infinity();
    for (const auto &spec : context.sheetSpecs) {
        const auto capacity = bbox_grid_capacity_on_empty_sheet(context, spec, instance);
        if (capacity == 0) {
            continue;
        }
        const auto sheetCount = (parts.size() + capacity - 1) / capacity;
        const auto totalArea = static_cast<double>(sheetCount) * sheet_area(spec);
        if (totalArea < best) {
            best = totalArea;
        }
    }
    return best;
}

double plan_total_sheet_area(const PlacementPlan &plan) {
    double total = 0.0;
    for (const auto &sheet : plan.sheets) {
        total += sheet_area(sheet.spec);
    }
    return total;
}

double parts_total_footprint_area(const std::vector<PartInstance> &parts) {
    double total = 0.0;
    for (const auto &part : parts) {
        total += footprint_area(part);
    }
    return total;
}

bool plan_places_all_parts(const PlacementPlan &plan, std::size_t expectedPartCount) {
    return plan.unplacedInstances.empty() && count_placed_parts(plan.sheets) == expectedPartCount;
}

std::unordered_map<std::string, std::size_t> sheet_counts_by_spec_key(const std::vector<SheetRuntime> &sheets) {
    std::unordered_map<std::string, std::size_t> counts;
    for (const auto &sheet : sheets) {
        ++counts[sheet_spec_key(sheet.spec)];
    }
    return counts;
}

bool budget_allows_new_sheet(
    const SheetCombinationBudget &budget,
    const std::vector<SheetRuntime> &sheets,
    const SheetSpec &spec) {
    const auto key = sheet_spec_key(spec);
    const auto maxIt = budget.maxCountBySpecKey.find(key);
    if (maxIt == budget.maxCountBySpecKey.end() || maxIt->second == 0) {
        return false;
    }
    const auto currentCounts = sheet_counts_by_spec_key(sheets);
    const auto currentIt = currentCounts.find(key);
    const auto current = currentIt == currentCounts.end() ? 0U : currentIt->second;
    return current < maxIt->second;
}

bool sheets_fit_budget(const std::vector<SheetRuntime> &sheets, const SheetCombinationBudget &budget) {
    const auto counts = sheet_counts_by_spec_key(sheets);
    for (const auto &entry : counts) {
        const auto maxIt = budget.maxCountBySpecKey.find(entry.first);
        if (maxIt == budget.maxCountBySpecKey.end() || entry.second > maxIt->second) {
            return false;
        }
    }
    double totalArea = 0.0;
    for (const auto &sheet : sheets) {
        totalArea += sheet_area(sheet.spec);
    }
    return totalArea <= budget.totalArea + kEpsilon;
}

bool plan_fits_budget(const PlacementPlan &plan, const SheetCombinationBudget &budget) {
    return sheets_fit_budget(plan.sheets, budget);
}

std::string sheet_combination_signature(const std::vector<SheetSpec> &specs) {
    std::vector<std::string> keys;
    keys.reserve(specs.size());
    for (const auto &spec : specs) {
        keys.push_back(sheet_spec_key(spec));
    }
    std::sort(keys.begin(), keys.end());
    std::ostringstream stream;
    for (std::size_t index = 0; index < keys.size(); ++index) {
        if (index != 0) {
            stream << '+';
        }
        stream << keys[index];
    }
    return stream.str();
}

bool combination_can_fit_every_part(
    const TaskContext &context,
    const std::vector<SheetSpec> &combination,
    const std::vector<PartInstance> &parts) {
    for (const auto &part : parts) {
        const bool anySpecFits = std::any_of(combination.begin(), combination.end(), [&](const SheetSpec &spec) {
            return can_fit_on_empty_sheet(context, spec, part);
        });
        if (!anySpecFits) {
            return false;
        }
    }
    return true;
}

std::vector<SheetCombinationBudget> enumerate_sheet_combination_budgets(
    const TaskContext &context,
    const std::vector<PartInstance> &parts,
    double upperExclusiveArea) {
    std::vector<SheetSpec> specs;
    for (const auto &spec : context.sheetSpecs) {
        if (sheet_area(spec) > kEpsilon) {
            specs.push_back(spec);
        }
    }
    std::sort(specs.begin(), specs.end(), [](const SheetSpec &lhs, const SheetSpec &rhs) {
        const auto lhsArea = sheet_area(lhs);
        const auto rhsArea = sheet_area(rhs);
        if (std::abs(lhsArea - rhsArea) > kEpsilon) {
            return lhsArea < rhsArea;
        }
        return lhs.sizeType < rhs.sizeType;
    });

    const double totalPartArea = parts_total_footprint_area(parts);
    std::vector<SheetCombinationBudget> budgets;
    std::vector<SheetSpec> current;
    std::unordered_set<std::string> seen;

    std::function<void(std::size_t, double)> search = [&](std::size_t startIndex, double currentArea) {
        for (std::size_t index = startIndex; index < specs.size(); ++index) {
            const auto specArea = sheet_area(specs[index]);
            const auto nextArea = currentArea + specArea;
            if (nextArea >= upperExclusiveArea - kEpsilon) {
                continue;
            }

            current.push_back(specs[index]);
            if (nextArea + kEpsilon >= totalPartArea &&
                combination_can_fit_every_part(context, current, parts)) {
                const auto signature = sheet_combination_signature(current);
                if (seen.insert(signature).second) {
                    SheetCombinationBudget budget;
                    budget.specs = current;
                    budget.totalArea = nextArea;
                    for (const auto &selectedSpec : current) {
                        ++budget.maxCountBySpecKey[sheet_spec_key(selectedSpec)];
                    }
                    budgets.push_back(std::move(budget));
                }
            }
            search(index, nextArea);
            current.pop_back();
        }
    };
    search(0, 0.0);

    std::sort(budgets.begin(), budgets.end(), [](const SheetCombinationBudget &lhs, const SheetCombinationBudget &rhs) {
        if (std::abs(lhs.totalArea - rhs.totalArea) > kEpsilon) {
            return lhs.totalArea < rhs.totalArea;
        }
        if (lhs.specs.size() != rhs.specs.size()) {
            return lhs.specs.size() < rhs.specs.size();
        }
        return sheet_combination_signature(lhs.specs) < sheet_combination_signature(rhs.specs);
    });
    return budgets;
}

// ============================================================================
// Pair-tile heuristic
// ----------------------------------------------------------------------------
// For batches of repeated identical complex parts (e.g. L-shaped contours),
// placing two parts as a rotation-pair "tile" can interlock and yield a
// combined bbox that is much smaller than two single bboxes side by side.
// We compute the best 2-part tile by sliding one rotated copy toward another
// along an axis using contour-level intersection tests, then bbox-grid the
// resulting tiles on the cheapest sheet spec. If the total sheet area beats
// the single-bbox baseline, we emit the plan directly; otherwise we fall back
// to the heuristic placer unchanged.
// ============================================================================

struct PairTile {
    double width = 0.0;
    double height = 0.0;
    double rotA = 0.0;
    double rotB = 0.0;
    double ax = 0.0;            // bbox lower-left of part A in tile-local frame
    double ay = 0.0;
    double bx = 0.0;            // bbox lower-left of part B in tile-local frame
    double by = 0.0;
    double rotatedWidthA = 0.0;
    double rotatedHeightA = 0.0;
    double rotatedWidthB = 0.0;
    double rotatedHeightB = 0.0;
};

ContourLoops rotate_and_normalize_loops(
    const ContourLoops &loops,
    double rotationDeg,
    double &outWidth,
    double &outHeight) {
    const double radians = rotationDeg * 3.14159265358979323846 / 180.0;
    const double cs = std::cos(radians);
    const double sn = std::sin(radians);
    ContourLoops rotated;
    rotated.reserve(loops.size());
    double minX = std::numeric_limits<double>::infinity();
    double minY = std::numeric_limits<double>::infinity();
    double maxX = -std::numeric_limits<double>::infinity();
    double maxY = -std::numeric_limits<double>::infinity();
    for (const auto &loop : loops) {
        std::vector<contour::Point> rotatedLoop;
        rotatedLoop.reserve(loop.size());
        for (const auto &p : loop) {
            const double rx = p.x * cs - p.y * sn;
            const double ry = p.x * sn + p.y * cs;
            rotatedLoop.push_back({rx, ry});
            minX = std::min(minX, rx);
            minY = std::min(minY, ry);
            maxX = std::max(maxX, rx);
            maxY = std::max(maxY, ry);
        }
        rotated.push_back(std::move(rotatedLoop));
    }
    if (!std::isfinite(minX)) {
        outWidth = 0.0;
        outHeight = 0.0;
        return rotated;
    }
    for (auto &loop : rotated) {
        for (auto &p : loop) {
            p.x -= minX;
            p.y -= minY;
        }
    }
    outWidth = maxX - minX;
    outHeight = maxY - minY;
    return rotated;
}

// Even-odd ray-casting point-in-loop test. Returns true if the point lies
// strictly inside the polygon (excluding boundary within tolerance).
bool point_strictly_inside_loop(
    double px,
    double py,
    const std::vector<contour::Point> &loop) {
    if (loop.size() < 3) {
        return false;
    }
    bool inside = false;
    const std::size_t n = loop.size();
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
        const double xi = loop[i].x;
        const double yi = loop[i].y;
        const double xj = loop[j].x;
        const double yj = loop[j].y;
        const bool crosses = ((yi > py) != (yj > py)) &&
            (px < (xj - xi) * (py - yi) / ((yj - yi) == 0.0 ? 1e-30 : (yj - yi)) + xi);
        if (crosses) {
            inside = !inside;
        }
    }
    return inside;
}

// True if any vertex of one transformed loop set lies strictly inside any
// loop of the other. This is the missing safety net for polygons whose
// boundaries don't cross (e.g. axis-aligned rectangles overlapping wholly).
bool loops_have_interior_vertex(
    const ContourLoops &loopsA,
    const ContourLoops &loopsB,
    double bX,
    double bY) {
    for (const auto &loopA : loopsA) {
        for (const auto &loopB : loopsB) {
            for (const auto &p : loopB) {
                if (point_strictly_inside_loop(p.x + bX, p.y + bY, loopA)) {
                    return true;
                }
            }
            for (const auto &p : loopA) {
                if (point_strictly_inside_loop(p.x - bX, p.y - bY, loopB)) {
                    return true;
                }
            }
        }
    }
    return false;
}

// Find the smallest positive offset along the slide axis at which two
// pre-rotated, bbox-normalized part copies stop intersecting AND satisfy the
// minimum safety gap. Returns +infinity if no valid offset is found within
// the conservative search bracket.
double find_min_pair_offset(
    const ContourLoops &loopsA,
    double widthA,
    double heightA,
    const ContourLoops &loopsB,
    double widthB,
    double heightB,
    double minSafeGap,
    bool slideX) {
    constexpr double kPairGeometryTolerance = 1e-3;
    auto ok = [&](double d) {
        const double bX = slideX ? d : 0.0;
        const double bY = slideX ? 0.0 : d;
        if (transformed_outer_contours_intersect(loopsA, 0.0, 0.0, 0.0, loopsB, bX, bY, 0.0)) {
            return false;
        }
        if (loops_have_interior_vertex(loopsA, loopsB, bX, bY)) {
            return false;
        }
        return true;
    };
    // Conservative bracket: use the sum of both rotated dims along the slide
    // axis plus an extra margin so that for any simple polygon the two copies
    // are guaranteed to be disjoint at d == hi0.
    const double hi0 = (slideX ? widthA + widthB : heightA + heightB) + 1.0;
    if (!ok(hi0)) {
        return std::numeric_limits<double>::infinity();
    }
    double lo = 0.0;
    double hi = hi0;
    for (int iter = 0; iter < 36; ++iter) {
        const double mid = 0.5 * (lo + hi);
        if (mid <= lo || mid >= hi) {
            break;
        }
        if (ok(mid)) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    // Add the minimum safety gap as a conservative buffer along the slide axis.
    // This avoids depending on the polygon-distance helper, which has been
    // observed to mis-report distance as 0 for complex L-shape contours.
    return hi + std::max(0.0, minSafeGap);
}

std::vector<PairTile> compute_pair_tile_candidates(
    const TaskContext &context,
    const PartInstance &instance) {
    const auto contourIt = context.contourRecords.find(instance.contour_id);
    if (contourIt == context.contourRecords.end()) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_compute_failed")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("contour_record_not_found")},
            {"contourId", common::json_string(instance.contour_id)});
        return {};
    }
    const auto &baseLoops = contourIt->second.outerContours;
    if (baseLoops.empty()) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_compute_failed")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("outer_contours_empty")},
            {"contourId", common::json_string(instance.contour_id)});
        return {};
    }
    const auto baseVertexCount = contour_vertex_count(contourIt->second);
    if (baseVertexCount > kMaxPairTileContourVertices) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_compute_failed")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("vertex_budget_exceeded")},
            {"contourId", common::json_string(instance.contour_id)},
            {"baseVertexCountTotal", common::json_value(baseVertexCount)},
            {"vertexBudget", common::json_value(kMaxPairTileContourVertices)});
        return {};
    }

    // Candidate rotation pairs. 180 flip is the classic "interlocking" case for L
    // shapes; 90/270 covers cases where the tile shrinks via cross-axis
    // interlock; same-orientation pairs are kept as a degenerate baseline so
    // the search never returns nullopt when sliding succeeds at all.
    const std::array<std::pair<double, double>, 6> rotationPairs = {{
        {0.0, 180.0},
        {0.0, 0.0},
        {0.0, 90.0},
        {0.0, 270.0},
        {90.0, 270.0},
        {90.0, 90.0},
    }};

    const double minSafeGap = context.partGap;

    std::unordered_map<int, std::tuple<ContourLoops, double, double>> rotationCache;
    auto loops_for = [&](double rot) -> const std::tuple<ContourLoops, double, double> & {
        const int key = static_cast<int>(std::round(rot * 1000.0));
        auto it = rotationCache.find(key);
        if (it == rotationCache.end()) {
            double w = 0.0;
            double h = 0.0;
            auto loops = rotate_and_normalize_loops(baseLoops, rot, w, h);
            it = rotationCache.emplace(key, std::make_tuple(std::move(loops), w, h)).first;
        }
        return it->second;
    };

    std::vector<PairTile> candidates;

    auto consider = [&](double rotA, double rotB, bool slideX) {
        const auto &a = loops_for(rotA);
        const auto &b = loops_for(rotB);
        const auto &loopsA = std::get<0>(a);
        const double widthA = std::get<1>(a);
        const double heightA = std::get<2>(a);
        const auto &loopsB = std::get<0>(b);
        const double widthB = std::get<1>(b);
        const double heightB = std::get<2>(b);
        if (widthA <= 0.0 || heightA <= 0.0 || widthB <= 0.0 || heightB <= 0.0) {
            return;
        }
        const double offset = find_min_pair_offset(loopsA, widthA, heightA, loopsB, widthB, heightB, minSafeGap, slideX);
        if (!std::isfinite(offset)) {
            return;
        }
        PairTile tile;
        tile.rotA = rotA;
        tile.rotB = rotB;
        tile.rotatedWidthA = widthA;
        tile.rotatedHeightA = heightA;
        tile.rotatedWidthB = widthB;
        tile.rotatedHeightB = heightB;
        tile.ax = 0.0;
        tile.ay = 0.0;
        if (slideX) {
            tile.bx = offset;
            tile.by = 0.0;
            tile.width = std::max(widthA, offset + widthB);
            tile.height = std::max(heightA, heightB);
        } else {
            tile.bx = 0.0;
            tile.by = offset;
            tile.width = std::max(widthA, widthB);
            tile.height = std::max(heightA, offset + heightB);
        }
        candidates.push_back(tile);
    };

    for (const auto &pair : rotationPairs) {
        consider(pair.first, pair.second, true);
        consider(pair.first, pair.second, false);
    }
    if (candidates.empty()) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_compute_failed")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("no_finite_offset_found")},
            {"contourId", common::json_string(instance.contour_id)},
            {"baseLoopCount", common::json_value(baseLoops.size())},
            {"baseVertexCountTotal", common::json_value(
                std::accumulate(baseLoops.begin(), baseLoops.end(), std::size_t{0},
                    [](std::size_t acc, const std::vector<contour::Point> &l) { return acc + l.size(); }))},
            {"minSafeGap", common::json_value(minSafeGap)});
    }
    return candidates;
}

std::size_t pair_tile_grid_capacity(
    const TaskContext &context,
    const SheetSpec &spec,
    const PairTile &tile,
    double interTileGap) {
    const auto region = usable_region(spec);
    const auto availableWidth = std::max(0.0, region.maxX - region.minX);
    const auto availableHeight = std::max(0.0, region.maxY - region.minY);
    if (tile.width <= 0.0 || tile.height <= 0.0) {
        return 0;
    }
    if (tile.width > availableWidth + kEpsilon || tile.height > availableHeight + kEpsilon) {
        return 0;
    }
    const double gap = std::max(effective_part_gap(spec, context.partGap), interTileGap);
    const double pitchX = tile.width + gap;
    const double pitchY = tile.height + gap;
    if (pitchX <= 0.0 || pitchY <= 0.0) {
        return 0;
    }
    const auto cols = static_cast<std::size_t>(std::floor((availableWidth + gap) / pitchX));
    const auto rows = static_cast<std::size_t>(std::floor((availableHeight + gap) / pitchY));
    return cols * rows;
}

std::size_t pair_tile_column_count(
    const TaskContext &context,
    const SheetSpec &spec,
    const PairTile &tile,
    double interTileGap) {
    const auto region = usable_region(spec);
    const auto availableWidth = std::max(0.0, region.maxX - region.minX);
    if (tile.width <= 0.0 || tile.width > availableWidth + kEpsilon) {
        return 0;
    }
    const double gap = std::max(effective_part_gap(spec, context.partGap), interTileGap);
    const double pitchX = tile.width + gap;
    if (pitchX <= 0.0) {
        return 0;
    }
    return static_cast<std::size_t>(std::floor((availableWidth + gap) / pitchX));
}

std::size_t pair_tile_rows_for_pairs(std::size_t pairCount, std::size_t columnCount) {
    if (pairCount == 0 || columnCount == 0) {
        return 0;
    }
    return (pairCount + columnCount - 1) / columnCount;
}

double pair_tile_layout_span(double tileSpan, double gap, std::size_t count) {
    if (count == 0) {
        return 0.0;
    }
    return static_cast<double>(count) * tileSpan + static_cast<double>(count - 1) * gap;
}

bool blank_allowance_matches(const BlankAllowance &lhs, const BlankAllowance &rhs) {
    return std::abs(lhs.x - rhs.x) <= kEpsilon && std::abs(lhs.y - rhs.y) <= kEpsilon;
}

PlacementRuntime make_pair_tile_placement(
    const PartInstance &instance,
    const SheetRuntime &sheet,
    double rotationDeg,
    double x,
    double y,
    double rotatedWidth,
    double rotatedHeight) {
    PlacementRuntime placement;
    placement.placementId = instance.instanceId;
    placement.instanceId = instance.instanceId;
    placement.morder_no = instance.morder_no;
    placement.model = instance.model;
    placement.contour_id = instance.contour_id;
    placement.sheetId = sheet.sheetId;
    placement.sheetSeqNo = sheet.seqNo;
    placement.rotationDeg = rotationDeg;
    placement.x = x;
    placement.y = y;
    placement.rotatedWidth = rotatedWidth;
    placement.rotatedHeight = rotatedHeight;
    placement.area = instance.outerArea;
    placement.netArea = instance.netArea;
    placement.blankAllowance = instance.blankAllowance;
    placement.frontToolList = instance.frontToolList;
    placement.backToolList = instance.backToolList;
    return placement;
}

void append_pair_tile_pair(
    SheetRuntime &sheet,
    const PairTile &tile,
    const PartInstance &instanceA,
    const PartInstance &instanceB,
    double tileOriginX,
    double tileOriginY) {
    sheet.placements.push_back(make_pair_tile_placement(
        instanceA,
        sheet,
        tile.rotA,
        tileOriginX + tile.ax,
        tileOriginY + tile.ay,
        tile.rotatedWidthA,
        tile.rotatedHeightA));
    update_sheet_totals(sheet, instanceA);

    sheet.placements.push_back(make_pair_tile_placement(
        instanceB,
        sheet,
        tile.rotB,
        tileOriginX + tile.bx,
        tileOriginY + tile.by,
        tile.rotatedWidthB,
        tile.rotatedHeightB));
    update_sheet_totals(sheet, instanceB);
}

bool all_parts_share_contour(const std::vector<PartInstance> &parts) {
    if (parts.empty()) {
        return false;
    }
    const auto &first = parts.front().contour_id;
    for (const auto &part : parts) {
        if (part.contour_id != first) {
            return false;
        }
    }
    return true;
}

std::optional<PlacementPlan> try_place_with_pair_tiles(
    TaskContext &context,
    const std::vector<PartInstance> &parts,
    const std::vector<SheetRuntime> &initialSheets) {
    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("placement_pair_tile_path_entered")},
        {"taskId", common::json_string(context.taskId)},
        {"instanceCount", common::json_value(parts.size())},
        {"initialSheetCount", common::json_value(initialSheets.size())});
    if (!initialSheets.empty() || parts.size() < 2 || (parts.size() % 2) != 0) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_path_skipped")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("guard_initial_or_parity")});
        return std::nullopt;
    }
    if (!all_parts_share_contour(parts)) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_path_skipped")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("guard_contour_mismatch")});
        return std::nullopt;
    }
    const auto pairTileCandidates = compute_pair_tile_candidates(context, parts.front());
    if (pairTileCandidates.empty()) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_path_skipped")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("compute_best_pair_tile_returned_none")},
            {"contourId", common::json_string(parts.front().contour_id)});
        return std::nullopt;
    }

    const std::size_t pairsNeeded = parts.size() / 2;

    struct SpecChoice {
        std::size_t tileIndex = 0;
        std::size_t specIndex = 0;
        std::size_t sheetCount = 0;
        std::size_t pairsPerSheet = 0;
        double totalArea = std::numeric_limits<double>::infinity();
        double interTileGap = 0.0;
    };
    std::optional<SpecChoice> best;
    for (std::size_t tileIdx = 0; tileIdx < pairTileCandidates.size(); ++tileIdx) {
        const auto &tile = pairTileCandidates[tileIdx];
        for (std::size_t specIndex = 0; specIndex < context.sheetSpecs.size(); ++specIndex) {
            const auto &spec = context.sheetSpecs[specIndex];
            const double interTileGap = effective_part_gap(spec, context.partGap);
            const auto pairsPerSheet = pair_tile_grid_capacity(context, spec, tile, interTileGap);
            if (pairsPerSheet == 0) {
                continue;
            }
            const auto sheetCount = (pairsNeeded + pairsPerSheet - 1) / pairsPerSheet;
            const double totalArea = static_cast<double>(sheetCount) * sheet_area(spec);
            if (!best.has_value() || totalArea < best->totalArea - kEpsilon ||
                (std::abs(totalArea - best->totalArea) <= kEpsilon && sheetCount < best->sheetCount)) {
                best = SpecChoice{tileIdx, specIndex, sheetCount, pairsPerSheet, totalArea, interTileGap};
            }
        }
    }
    if (!best.has_value()) {
        return std::nullopt;
    }
    const auto &pairTile = pairTileCandidates[best->tileIndex];

    const auto &instance = parts.front();
    const double singleBboxArea = std::max(0.0, instance.bboxWidth * instance.bboxHeight);
    const double pairBboxArea = pairTile.width * pairTile.height;
    // Require a meaningful per-part footprint shrink (>=5%) to justify the
    // dedicated tile path; otherwise the regular single-bbox grid is at least
    // as good and the heuristic placer may do even better.
    if (singleBboxArea > 0.0 && pairBboxArea > (2.0 * singleBboxArea) * 0.95) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_path_skipped")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("no_meaningful_interlock_shrink")},
            {"singleBboxArea", common::json_value(singleBboxArea)},
            {"pairBboxArea", common::json_value(pairBboxArea)},
            {"tileWidth", common::json_value(pairTile.width)},
            {"tileHeight", common::json_value(pairTile.height)},
            {"tileRotA", common::json_value(pairTile.rotA)},
            {"tileRotB", common::json_value(pairTile.rotB)});
        return std::nullopt;
    }

    const double baselineArea = estimate_bbox_baseline_sheet_area(context, parts);
    // Accept interlocking when it does not consume more sheet area than the
    // single-bbox baseline. Equal area still prefers Pair Tile because the
    // 0/180 structure packs denser on the same board stock.
    if (best->totalArea > baselineArea + kEpsilon) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_path_skipped")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("not_better_than_bbox_baseline")},
            {"pairTotalSheetArea", common::json_value(best->totalArea)},
            {"bboxBaselineSheetArea", common::json_value(baselineArea)},
            {"tileWidth", common::json_value(pairTile.width)},
            {"tileHeight", common::json_value(pairTile.height)});
        return std::nullopt;
    }

    const auto &spec = context.sheetSpecs[best->specIndex];
    const auto region = usable_region(spec);
    const auto availableWidth = std::max(0.0, region.maxX - region.minX);
    const double gridGap = std::max(effective_part_gap(spec, context.partGap), best->interTileGap);
    const double pitchX = pairTile.width + gridGap;
    const double pitchY = pairTile.height + gridGap;
    const auto cols = static_cast<std::size_t>(std::floor((availableWidth + gridGap) / pitchX));
    if (cols == 0) {
        return std::nullopt;
    }

    PlacementPlan plan;
    plan.sheets.reserve(best->sheetCount);

    std::size_t pairIndex = 0;
    std::size_t sheetSeq = 1;
    for (std::size_t sheetIdx = 0; sheetIdx < best->sheetCount && pairIndex < pairsNeeded; ++sheetIdx) {
        SheetRuntime sheet;
        sheet.spec = spec;
        sheet.seqNo = sheetSeq++;
        sheet.sheetId = make_sheet_id();
        for (std::size_t slot = 0; slot < best->pairsPerSheet && pairIndex < pairsNeeded; ++slot, ++pairIndex) {
            const std::size_t col = slot % cols;
            const std::size_t row = slot / cols;
            const double offsetX = static_cast<double>(col) * pitchX;
            const double offsetY = static_cast<double>(row) * pitchY;

            const auto &instanceA = parts[pairIndex * 2];
            const auto &instanceB = parts[pairIndex * 2 + 1];
            append_pair_tile_pair(sheet, pairTile, instanceA, instanceB, region.minX + offsetX, region.minY + offsetY);
        }
        plan.sheets.push_back(std::move(sheet));
    }

    std::string invalidReason;
    if (!plan_geometry_valid(context, plan, &invalidReason)) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
            {"msg", common::json_string("placement_pair_tile_path_rejected")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string(invalidReason)},
            {"sizeType", common::json_string(spec.sizeType)},
            {"tileWidth", common::json_value(pairTile.width)},
            {"tileHeight", common::json_value(pairTile.height)},
            {"tileRotA", common::json_value(pairTile.rotA)},
            {"tileRotB", common::json_value(pairTile.rotB)});
        return std::nullopt;
    }
    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("placement_pair_tile_path_used")},
        {"taskId", common::json_string(context.taskId)},
        {"sizeType", common::json_string(spec.sizeType)},
        {"instanceCount", common::json_value(parts.size())},
        {"pairsNeeded", common::json_value(pairsNeeded)},
        {"pairsPerSheet", common::json_value(best->pairsPerSheet)},
        {"sheetCount", common::json_value(best->sheetCount)},
        {"tileWidth", common::json_value(pairTile.width)},
        {"tileHeight", common::json_value(pairTile.height)},
        {"tileRotA", common::json_value(pairTile.rotA)},
        {"tileRotB", common::json_value(pairTile.rotB)},
        {"pairTotalSheetArea", common::json_value(best->totalArea)},
        {"bboxBaselineSheetArea", common::json_value(baselineArea)});

    return plan;
}

struct MixedPairTileSeedResult {
    std::vector<SheetRuntime> initialSheets;
    std::vector<PartInstance> remainingParts;
};

struct MixedPairTileSeedChoice {
    std::string contourId;
    std::vector<std::size_t> partIndexes;
    PairTile tile;
    SheetSpec spec;
    std::size_t columnCount = 0;
    std::size_t pairCount = 0;
    double interTileGap = 0.0;
    double layoutWidth = 0.0;
    double layoutHeight = 0.0;
    double grossArea = 0.0;
    double sheetArea = 0.0;
    double benefitArea = 0.0;
};

bool better_mixed_pair_tile_seed(const MixedPairTileSeedChoice &lhs, const MixedPairTileSeedChoice &rhs) {
    if (std::abs(lhs.benefitArea - rhs.benefitArea) > kEpsilon) {
        return lhs.benefitArea > rhs.benefitArea;
    }
    if (std::abs(lhs.sheetArea - rhs.sheetArea) > kEpsilon) {
        return lhs.sheetArea < rhs.sheetArea;
    }
    if (std::abs(lhs.layoutHeight - rhs.layoutHeight) > kEpsilon) {
        return lhs.layoutHeight < rhs.layoutHeight;
    }
    if (std::abs(lhs.layoutWidth - rhs.layoutWidth) > kEpsilon) {
        return lhs.layoutWidth < rhs.layoutWidth;
    }
    return lhs.contourId < rhs.contourId;
}

std::optional<MixedPairTileSeedResult> try_seed_mixed_pair_tiles(
    TaskContext &context,
    const std::vector<PartInstance> &parts,
    const std::vector<SheetRuntime> &initialSheets) {
    if (!initialSheets.empty() || parts.size() < 4 || all_parts_share_contour(parts)) {
        return std::nullopt;
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("placement_pair_tile_seed_path_entered")},
        {"taskId", common::json_string(context.taskId)},
        {"instanceCount", common::json_value(parts.size())});

    std::vector<std::string> contourOrder;
    std::unordered_map<std::string, std::vector<std::size_t>> indexesByContour;
    for (std::size_t index = 0; index < parts.size(); ++index) {
        auto &indexes = indexesByContour[parts[index].contour_id];
        if (indexes.empty()) {
            contourOrder.push_back(parts[index].contour_id);
        }
        indexes.push_back(index);
    }

    std::optional<MixedPairTileSeedChoice> best;
    for (const auto &contourId : contourOrder) {
        const auto groupIt = indexesByContour.find(contourId);
        if (groupIt == indexesByContour.end()) {
            continue;
        }
        const auto &indexes = groupIt->second;
        const std::size_t selectedCount = indexes.size() - (indexes.size() % 2);
        if (selectedCount < 4) {
            continue;
        }

        const auto &representative = parts[indexes.front()];
        bool compatibleAllowances = true;
        double grossArea = 0.0;
        for (std::size_t offset = 0; offset < selectedCount; ++offset) {
            const auto &part = parts[indexes[offset]];
            if (!blank_allowance_matches(part.blankAllowance, representative.blankAllowance)) {
                compatibleAllowances = false;
                break;
            }
            grossArea += part.outerArea;
        }
        if (!compatibleAllowances) {
            continue;
        }

        const auto pairTileCandidates = compute_pair_tile_candidates(context, representative);
        if (pairTileCandidates.empty()) {
            continue;
        }

        const double singleBboxArea = std::max(0.0, representative.bboxWidth * representative.bboxHeight);
        const std::size_t pairCount = selectedCount / 2;

        for (const auto &tile : pairTileCandidates) {
            const double pairBboxArea = tile.width * tile.height;
            if (singleBboxArea > 0.0 && pairBboxArea > (2.0 * singleBboxArea) * 0.95) {
                continue;
            }
            const double benefitArea = std::max(0.0, (2.0 * singleBboxArea - pairBboxArea) * static_cast<double>(pairCount));
            if (benefitArea <= kEpsilon) {
                continue;
            }

            for (const auto &spec : context.sheetSpecs) {
                const double interTileGap = effective_part_gap(spec, context.partGap);
                const auto pairsPerSheet = pair_tile_grid_capacity(context, spec, tile, interTileGap);
                if (pairsPerSheet < pairCount) {
                    continue;
                }
                const double area = sheet_area(spec);
                if (area <= 0.0 || grossArea > area + kEpsilon) {
                    continue;
                }
                const auto columns = pair_tile_column_count(context, spec, tile, interTileGap);
                if (columns == 0) {
                    continue;
                }
                const auto rows = pair_tile_rows_for_pairs(pairCount, columns);
                if (rows == 0) {
                    continue;
                }
                const double gap = std::max(effective_part_gap(spec, context.partGap), interTileGap);
                const auto usedColumns = std::min(columns, pairCount);
                const double layoutWidth = pair_tile_layout_span(tile.width, gap, usedColumns);
                const double layoutHeight = pair_tile_layout_span(tile.height, gap, rows);
                if (layoutWidth <= 0.0 || layoutHeight <= 0.0) {
                    continue;
                }

                MixedPairTileSeedChoice choice;
                choice.contourId = contourId;
                choice.partIndexes.assign(indexes.begin(), indexes.begin() + static_cast<std::ptrdiff_t>(selectedCount));
                choice.tile = tile;
                choice.spec = spec;
                choice.columnCount = columns;
                choice.pairCount = pairCount;
                choice.interTileGap = interTileGap;
                choice.layoutWidth = layoutWidth;
                choice.layoutHeight = layoutHeight;
                choice.grossArea = grossArea;
                choice.sheetArea = area;
                choice.benefitArea = benefitArea;
                if (!best.has_value() || better_mixed_pair_tile_seed(choice, *best)) {
                    best = std::move(choice);
                }
            }
        }
    }

    if (!best.has_value()) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_seed_path_skipped")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("no_eligible_mixed_contour_group")});
        return std::nullopt;
    }

    const auto region = usable_region(best->spec);
    const double gap = std::max(effective_part_gap(best->spec, context.partGap), best->interTileGap);
    const double pitchX = best->tile.width + gap;
    const double pitchY = best->tile.height + gap;
    const double startX = region.minX;
    const double startY = region.maxY - best->layoutHeight;
    if (startY < region.minY - kEpsilon || pitchX <= 0.0 || pitchY <= 0.0) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_pair_tile_seed_path_skipped")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("selected_layout_out_of_bounds")},
            {"contourId", common::json_string(best->contourId)},
            {"layoutWidth", common::json_value(best->layoutWidth)},
            {"layoutHeight", common::json_value(best->layoutHeight)},
            {"sizeType", common::json_string(best->spec.sizeType)});
        return std::nullopt;
    }

    SheetRuntime sheet;
    sheet.spec = best->spec;
    sheet.seqNo = 1;
    sheet.sheetId = make_sheet_id();

    std::vector<bool> seeded(parts.size(), false);
    for (std::size_t pairIndex = 0; pairIndex < best->pairCount; ++pairIndex) {
        const auto slot = pairIndex;
        const std::size_t col = slot % best->columnCount;
        const std::size_t row = slot / best->columnCount;
        const double tileOriginX = startX + static_cast<double>(col) * pitchX;
        const double tileOriginY = startY + static_cast<double>(row) * pitchY;
        const auto indexA = best->partIndexes[pairIndex * 2];
        const auto indexB = best->partIndexes[pairIndex * 2 + 1];
        append_pair_tile_pair(sheet, best->tile, parts[indexA], parts[indexB], tileOriginX, tileOriginY);
        seeded[indexA] = true;
        seeded[indexB] = true;
    }

    MixedPairTileSeedResult result;
    result.initialSheets.push_back(std::move(sheet));
    result.remainingParts.reserve(parts.size() - best->partIndexes.size());
    for (std::size_t index = 0; index < parts.size(); ++index) {
        if (!seeded[index]) {
            result.remainingParts.push_back(parts[index]);
        }
    }

    PlacementPlan seedPlan;
    seedPlan.sheets = result.initialSheets;
    std::string invalidReason;
    if (!plan_geometry_valid(context, seedPlan, &invalidReason)) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
            {"msg", common::json_string("placement_pair_tile_seed_path_rejected")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string(invalidReason)},
            {"contourId", common::json_string(best->contourId)},
            {"sizeType", common::json_string(best->spec.sizeType)},
            {"tileWidth", common::json_value(best->tile.width)},
            {"tileHeight", common::json_value(best->tile.height)},
            {"tileRotA", common::json_value(best->tile.rotA)},
            {"tileRotB", common::json_value(best->tile.rotB)});
        return std::nullopt;
    }
    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("placement_pair_tile_seed_path_used")},
        {"taskId", common::json_string(context.taskId)},
        {"contourId", common::json_string(best->contourId)},
        {"sizeType", common::json_string(best->spec.sizeType)},
        {"seededCount", common::json_value(best->partIndexes.size())},
        {"remainingCount", common::json_value(result.remainingParts.size())},
        {"pairsSeeded", common::json_value(best->pairCount)},
        {"tileWidth", common::json_value(best->tile.width)},
        {"tileHeight", common::json_value(best->tile.height)},
        {"tileRotA", common::json_value(best->tile.rotA)},
        {"tileRotB", common::json_value(best->tile.rotB)},
        {"layoutWidth", common::json_value(best->layoutWidth)},
        {"layoutHeight", common::json_value(best->layoutHeight)},
        {"grossArea", common::json_value(best->grossArea)},
        {"sheetArea", common::json_value(best->sheetArea)},
        {"benefitArea", common::json_value(best->benefitArea)});

    return result;
}

}  // namespace

PlacementPlan place_parts_heuristic(
    TaskContext &context,
    const std::vector<PartInstance> &parts,
    NfpCacheManager &cache,
    std::vector<SheetRuntime> initialSheets,
    const SheetCombinationBudget *sheetBudget = nullptr,
    PlacementPassMode mode = PlacementPassMode::Full) {
    const auto placementStartedAt = std::chrono::steady_clock::now();
    // Wall-clock accumulators used by dense/absorb budgets (not just diagnostics).
    std::uint64_t totalDenseRetryMs = 0;
    std::uint64_t totalAbsorbMs = 0;
    // Detail sink only for top-level Full passes; nested Screen/replan skip fine buckets.
    // Pair/SVGNest still record on any active sink so early exits are visible.
    StrategyTimingStats *const timingAny = strategy_timing_any_sink();

    // Prefer Pair Tile interlocking (0°/180°) when it beats the bbox-area baseline.
    // This runs before SVGNest so successful interlocking skips the more expensive path.
    {
        ScopedStrategyTimer pairTimer(timingAny == nullptr ? nullptr : &timingAny->pairTile);
        if (auto pairPlan = try_place_with_pair_tiles(context, parts, initialSheets); pairPlan.has_value()) {
            const bool fitsSheetBudget = sheetBudget == nullptr || plan_fits_budget(*pairPlan, *sheetBudget);
            const bool allPlaced = pairPlan->unplacedInstances.empty();
            if (fitsSheetBudget && allPlaced) {
                // Trim-aware tail optimization (same contract as the heuristic
                // post-pass): the pair-tile grid fills whole sheets, but the tail
                // cluster is exactly what trimming later pads to the machine
                // minimum — re-cluster it onto the virtual minimum board when
                // trimming is enabled. Top-level unbudgeted Full pass only:
                // budgeted combo polish must keep its exact spec mix, and nested
                // Screen replans already carry their own target spec.
                if (mode == PlacementPassMode::Full && sheetBudget == nullptr) {
                    optimize_tail_sheet_spec_for_utilization(context, *pairPlan, &cache, kTailReplanBudgetMs);
                }
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - placementStartedAt).count();
                const auto pairArea = plan_total_sheet_area(*pairPlan);
                const auto bboxBaselineArea = estimate_bbox_baseline_sheet_area(context, parts);
                common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                    {"msg", common::json_string("placement_pair_tile_preferred_over_svgnest")},
                    {"taskId", common::json_string(context.taskId)},
                    {"durationMs", common::json_value(elapsedMs)},
                    {"instanceCount", common::json_value(parts.size())},
                    {"sheetCount", common::json_value(pairPlan->sheets.size())},
                    {"pairTotalSheetArea", common::json_value(pairArea)},
                    {"bboxBaselineSheetArea", common::json_value(bboxBaselineArea)});
                if (timingAny != nullptr) {
                    timingAny->pairTileAccepted = true;
                }
                return *pairPlan;
            }
        }
    }

    {
        ScopedStrategyTimer svgnestTimer(timingAny == nullptr ? nullptr : &timingAny->svgnest);
        // Pass the cache only on the unbudgeted path: combo polish (budget !=
        // null) must keep the exact spec mix it screened, so its SVGNest plans
        // stay rematerialize-only.
        if (auto svgnestPlan = try_place_with_svgnest(
                context, parts, initialSheets,
                /*cache=*/sheetBudget == nullptr ? &cache : nullptr);
            svgnestPlan.has_value()) {
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - placementStartedAt).count();
            const auto svgnestArea = plan_total_sheet_area(*svgnestPlan);
            const auto bboxBaselineArea = estimate_bbox_baseline_sheet_area(context, parts);
            const bool allPlaced = svgnestPlan->unplacedInstances.empty();
            const bool fitsSheetBudget = sheetBudget == nullptr || plan_fits_budget(*svgnestPlan, *sheetBudget);
            // Only accept the SVGNest plan when it places all parts and does not use more sheet area
            // than the bbox-grid heuristic baseline. Otherwise fall through to the heuristic path so
            // we never regress material usage just because SVGNest found a geometrically-valid layout.
            const bool acceptSvgnest = allPlaced && fitsSheetBudget && svgnestArea <= bboxBaselineArea + kEpsilon;
            common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                {"msg", common::json_string("placement_svgnest_path_evaluated")},
                {"taskId", common::json_string(context.taskId)},
                {"durationMs", common::json_value(elapsedMs)},
                {"instanceCount", common::json_value(parts.size())},
                {"sheetCount", common::json_value(svgnestPlan->sheets.size())},
                {"unplacedCount", common::json_value(svgnestPlan->unplacedInstances.size())},
                {"svgnestTotalSheetArea", common::json_value(svgnestArea)},
                {"bboxBaselineSheetArea", common::json_value(bboxBaselineArea)},
                {"fitsSheetBudget", common::json_value(fitsSheetBudget)},
                {"accepted", common::json_value(acceptSvgnest)});
            if (acceptSvgnest) {
                common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                    {"msg", common::json_string("placement_svgnest_path_used")},
                    {"taskId", common::json_string(context.taskId)},
                    {"durationMs", common::json_value(elapsedMs)},
                    {"instanceCount", common::json_value(parts.size())},
                    {"sheetCount", common::json_value(svgnestPlan->sheets.size())},
                    {"unplacedCount", common::json_value(svgnestPlan->unplacedInstances.size())});
                if (timingAny != nullptr) {
                    timingAny->svgnestAccepted = true;
                }
                return *svgnestPlan;
            }
        }
    }

    std::vector<PartInstance> heuristicParts(parts.begin(), parts.end());
    {
        ScopedStrategyTimer mixedTimer(timingAny == nullptr ? nullptr : &timingAny->mixedPairSeed);
        if (auto mixedSeed = try_seed_mixed_pair_tiles(context, heuristicParts, initialSheets); mixedSeed.has_value()) {
            if (sheetBudget == nullptr || sheets_fit_budget(mixedSeed->initialSheets, *sheetBudget)) {
                initialSheets = std::move(mixedSeed->initialSheets);
                heuristicParts = std::move(mixedSeed->remainingParts);
            }
        }
    }

    PlacementPlan plan;
    LibNest2dEngine libnestEngine;
    const auto parallelWorkerLimit = resolve_parallel_worker_limit(context);
    std::unique_ptr<ThreadPool> parallelPool;
    plan.sheets = std::move(initialSheets);

    std::size_t nextSheetSeq = 1;
    for (std::size_t index = 0; index < plan.sheets.size(); ++index) {
        if (plan.sheets[index].seqNo == 0) {
            plan.sheets[index].seqNo = nextSheetSeq++;
        } else {
            nextSheetSeq = std::max(nextSheetSeq, plan.sheets[index].seqNo + 1);
        }
        if (plan.sheets[index].sheetId.empty()) {
            plan.sheets[index].sheetId = make_sheet_id();
        }
    }

    std::deque<PartInstance> remaining(heuristicParts.begin(), heuristicParts.end());
    double remainingOuterArea = sum_outer_area(remaining);
    std::unordered_map<std::string, PartInstance> instancesById;
    for (const auto &part : heuristicParts) {
        instancesById.emplace(part.instanceId, part);
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("placement_heuristic_path_started")},
        {"taskId", common::json_string(context.taskId)},
        {"instanceCount", common::json_value(heuristicParts.size())},
        {"initialSheetCount", common::json_value(plan.sheets.size())},
        {"sheetSpecCount", common::json_value(context.sheetSpecs.size())},
        {"parallelWorkersRequested", common::json_value(parallelWorkerLimit)},
        {"parallelEligibleInitial", common::json_value(should_enable_parallel_pool(context, plan.sheets.size(), parallelWorkerLimit))},
        {"rotationAngleStep", common::json_value(context.rotationAngleStep)},
        {"adaptiveSparseRotation", common::json_value(context.adaptiveSparseRotation)});

    // Screen / nested replan only need a legal pack. Dense/post-pass inside
    // merge/optimize/absorb/combo probing was the dominant cost.
    const bool nestedReplan = g_sheet_replan_depth > 0;
    const bool lightPass = mode == PlacementPassMode::Screen;
    StrategyTimingStats *const timingDetail = strategy_timing_detail_sink(lightPass || nestedReplan);

    // Profiles (NEST-0720-03): dense free-space retry alone burned ~474s (~28% of
    // the request) after sheet-combo was skipped. Cap total dense wall time so it
    // cannot dominate a full placement the way combo screens did.
    constexpr std::uint64_t kDefaultDenseBudgetMs = 90000;
    constexpr std::uint64_t kMinDenseBudgetMs = 30000;
    constexpr std::uint64_t kMaxDenseBudgetMs = 180000;
    constexpr double kDenseTimeoutShare = 0.05;
    std::uint64_t denseBudgetMs = 0;
    if (!lightPass) {
        denseBudgetMs = kDefaultDenseBudgetMs;
        if (context.timeoutSeconds > 0) {
            const auto scaled = static_cast<std::uint64_t>(std::llround(
                static_cast<double>(context.timeoutSeconds) * 1000.0 * kDenseTimeoutShare));
            denseBudgetMs = std::clamp(scaled, kMinDenseBudgetMs, kMaxDenseBudgetMs);
        }
    }
    // Absorb replan is useful but each attempt re-nests a whole sheet. Cap it so
    // it cannot quietly burn minutes after dense is already budgeted (NEST-0720-04: ~123s).
    constexpr std::uint64_t kDefaultAbsorbBudgetMs = 30000;
    constexpr std::uint64_t kMinAbsorbBudgetMs = 10000;
    constexpr std::uint64_t kMaxAbsorbBudgetMs = 60000;
    constexpr double kAbsorbTimeoutShare = 0.02;
    std::uint64_t absorbBudgetMs = 0;
    if (!lightPass && !nestedReplan) {
        absorbBudgetMs = kDefaultAbsorbBudgetMs;
        if (context.timeoutSeconds > 0) {
            const auto scaled = static_cast<std::uint64_t>(std::llround(
                static_cast<double>(context.timeoutSeconds) * 1000.0 * kAbsorbTimeoutShare));
            absorbBudgetMs = std::clamp(scaled, kMinAbsorbBudgetMs, kMaxAbsorbBudgetMs);
        }
    }

    {
    ScopedStrategyTimer mainLoopTimer(timingDetail == nullptr ? nullptr : &timingDetail->mainLoop);
    while (!remaining.empty()) {
        PartInstance instance = remaining.front();
        remaining.pop_front();
        remainingOuterArea = std::max(0.0, remainingOuterArea - instance.outerArea);
        const auto decisionStartedAt = std::chrono::steady_clock::now();
        const double remainingUnplacedAreaAfter = remainingOuterArea;
        const std::string morderNo = instance.morder_no;
        const std::string instanceId = instance.instanceId;
        const auto rotationWorkItems = estimate_rotation_work_items(context, instance.symmetryFold);
        if (!parallelPool && should_enable_parallel_pool(context, plan.sheets.size(), parallelWorkerLimit, rotationWorkItems)) {
            parallelPool = std::make_unique<ThreadPool>(parallelWorkerLimit);
            common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                {"msg", common::json_string("placement_parallel_pool_created")},
                {"taskId", common::json_string(context.taskId)},
                {"workerCount", common::json_value(parallelPool->worker_count())},
                {"currentSheetCount", common::json_value(plan.sheets.size())},
                {"sheetSpecCount", common::json_value(context.sheetSpecs.size())},
                {"rotationWorkItems", common::json_value(rotationWorkItems)},
                {"remainingInstances", common::json_value(remaining.size() + 1)});
        }
        CandidateSearchDiagnostics existingDiagnostics;
        CandidateSearchDiagnostics newSheetDiagnostics;
        std::uint64_t existingSearchDurationMs = 0;
        std::uint64_t newSheetSearchDurationMs = 0;
        const auto parallelWorkerCount = parallelPool == nullptr ? 0U : parallelPool->worker_count();
        const bool rotationParallelPotential = parallelPool != nullptr &&
            rotationWorkItems >= kMinParallelRotationWorkItems &&
            should_parallelize(parallelWorkerCount, rotationWorkItems);
        const bool sheetParallelPotential = parallelPool != nullptr &&
            should_parallelize(parallelWorkerCount, plan.sheets.size()) &&
            plan.sheets.size() >= std::min(parallelWorkerCount, std::max<std::size_t>(1, rotationWorkItems));
        const bool specParallelPotential = parallelPool != nullptr &&
            should_parallelize(parallelWorkerCount, context.sheetSpecs.size()) &&
            context.sheetSpecs.size() >= std::min(parallelWorkerCount, std::max<std::size_t>(1, rotationWorkItems));

        const auto existingSearchStartedAt = std::chrono::steady_clock::now();
        auto bestCandidate = best_existing_candidate_parallel(
            context,
            plan.sheets,
            instance,
            remainingUnplacedAreaAfter,
            cache,
            libnestEngine,
            parallelPool.get(),
            &existingDiagnostics);
        const auto existingMs = elapsed_ms_since(existingSearchStartedAt);
        existingSearchDurationMs += existingMs;
        if (timingDetail != nullptr) {
            strategy_timing_add(timingDetail->existingNfp, existingMs);
        }

        const double maxFreeArea = max_free_area_on_sheets(plan.sheets);
        const bool primaryOnLaterSheet = bestCandidate.has_value() &&
            !bestCandidate->createNewSheet &&
            bestCandidate->sheetIndex > 0;
        const bool denseForEmpty = !bestCandidate.has_value() && !plan.sheets.empty() &&
            maxFreeArea + kEpsilon >= instance.outerArea;
        // Primary NFP often lands on a newly opened later sheet while earlier sheets
        // still have gap-feasible pockets that only the dense free-space pass finds.
        // Only then may dense replace the candidate — never after a same-sheet
        // primary pose is already chosen.
        const bool denseForEarlierSheet = primaryOnLaterSheet &&
            maxFreeArea + kEpsilon >= instance.outerArea;

        if (!lightPass && (denseForEmpty || denseForEarlierSheet)) {
            if (totalDenseRetryMs < denseBudgetMs) {
                const auto denseStartedAt = std::chrono::steady_clock::now();
                const double remnantPreserveExtent = remnant_preserve_extent_mm(remaining);
                auto denseCandidate = best_existing_dense_free_space_retry(
                    context,
                    plan.sheets,
                    instance,
                    remainingUnplacedAreaAfter,
                    remnantPreserveExtent,
                    cache,
                    &existingDiagnostics,
                    /*sparseBoardsOnly=*/true);
                const auto denseMs = elapsed_ms_since(denseStartedAt);
                existingSearchDurationMs += denseMs;
                totalDenseRetryMs += denseMs;
                if (timingDetail != nullptr) {
                    strategy_timing_add(timingDetail->denseRetry, denseMs);
                }
                if (denseCandidate.has_value()) {
                    if (!bestCandidate.has_value() ||
                        denseCandidate->sheetIndex < bestCandidate->sheetIndex) {
                        bestCandidate = std::move(denseCandidate);
                    }
                }
            }
        }

        // Do not bump/remove already-placed parts. Area-descending order locks
        // each part once chosen; dense only runs when primary missed or landed
        // on a later sheet.

        if (!bestCandidate.has_value()) {
            const auto newSheetSearchStartedAt = std::chrono::steady_clock::now();
            bestCandidate = best_new_sheet_candidate_parallel(
                context,
                plan.sheets,
                nextSheetSeq,
                instance,
                remainingUnplacedAreaAfter,
                remaining,
                cache,
                libnestEngine,
                parallelPool.get(),
                sheetBudget,
                &newSheetDiagnostics);
            const auto newSheetMs = elapsed_ms_since(newSheetSearchStartedAt);
            newSheetSearchDurationMs += newSheetMs;
            if (timingDetail != nullptr) {
                strategy_timing_add(timingDetail->newSheet, newSheetMs);
            }
        }

        // About to open a new sheet or land on a later sheet while earlier sheets
        // still have free area: BL-tighten earlier sheets and retry dense so the
        // same morder stays together when geometry allows.
        if (!lightPass &&
            bestCandidate.has_value() &&
            (bestCandidate->createNewSheet || bestCandidate->sheetIndex > 0) &&
            !plan.sheets.empty()) {
            const std::size_t beforeIdx = bestCandidate->createNewSheet
                ? plan.sheets.size()
                : bestCandidate->sheetIndex;
            bool earlierRoom = false;
            for (std::size_t si = 0; si < beforeIdx && si < plan.sheets.size(); ++si) {
                const double freeArea =
                    std::max(0.0, sheet_area(plan.sheets[si].spec) - plan.sheets[si].grossAreaUsed);
                if (freeArea + kEpsilon >= instance.outerArea) {
                    earlierRoom = true;
                    break;
                }
            }
            if (earlierRoom) {
                if (totalDenseRetryMs < denseBudgetMs) {
                    const auto retryDenseStartedAt = std::chrono::steady_clock::now();
                    auto recovered = retry_dense_after_tighten_earlier(
                        context,
                        plan.sheets,
                        instance,
                        remainingUnplacedAreaAfter,
                        cache,
                        libnestEngine,
                        parallelPool.get(),
                        beforeIdx);
                    // Count tighten-retry toward the same dense wall budget.
                    const auto retryMs = elapsed_ms_since(retryDenseStartedAt);
                    totalDenseRetryMs += retryMs;
                    if (timingDetail != nullptr) {
                        strategy_timing_add(timingDetail->denseAfterTighten, retryMs);
                    }
                    if (recovered.has_value() && recovered->sheetIndex < beforeIdx) {
                        bestCandidate = std::move(recovered);
                    }
                }
            }
        }

        // Area remains on earlier boards but incremental NFP/dense missed — try a
        // fresh single-sheet replan of an underfilled board + this part (fixes
        // premature board-2 open leaving util ~20% while board-3 packs denser).
        if (bestCandidate.has_value() && bestCandidate->createNewSheet && !plan.sheets.empty() && !nestedReplan) {
            if (totalAbsorbMs < absorbBudgetMs) {
                std::size_t absorbedIdx = 0;
                const auto absorbStartedAt = std::chrono::steady_clock::now();
                const bool absorbed = try_absorb_instance_into_underfilled_sheets(
                    context, plan.sheets, instance, cache, &absorbedIdx);
                const auto absorbMs = elapsed_ms_since(absorbStartedAt);
                totalAbsorbMs += absorbMs;
                if (timingDetail != nullptr) {
                    strategy_timing_add(timingDetail->absorbReplan, absorbMs);
                }
                if (absorbed) {
                    const auto decisionDurationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - decisionStartedAt).count();
                    const auto placementElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - placementStartedAt).count();
                    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                        {"msg", common::json_string("part_placed")},
                        {"taskId", common::json_string(context.taskId)},
                        {"morder_no", common::json_string(instance.morder_no)},
                        {"instanceId", common::json_string(instance.instanceId)},
                        {"sheetId", common::json_string(plan.sheets[absorbedIdx].sheetId)},
                        {"sheetIndex", common::json_value(absorbedIdx)},
                        {"selectedPath", common::json_string("absorb_replan")},
                        {"decisionDurationMs", common::json_value(decisionDurationMs)},
                        {"placementElapsedMs", common::json_value(placementElapsedMs)});
                    continue;
                }
            }
        }


        const char *selectedPath = !bestCandidate.has_value()
            ? "none"
            : (bestCandidate->createNewSheet ? "new_sheet" : "existing_sheet");

        const auto placementElapsedMsForProfile = elapsed_ms_since(placementStartedAt);
        const auto decisionDurationMsForProfile = elapsed_ms_since(decisionStartedAt);

        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_candidate_search_profile")},
            {"taskId", common::json_string(context.taskId)},
            {"morder_no", common::json_string(morderNo)},
            {"instanceId", common::json_string(instanceId)},
            {"placementElapsedMs", common::json_value(placementElapsedMsForProfile)},
            {"decisionDurationMs", common::json_value(decisionDurationMsForProfile)},
            {"existingSearchDurationMs", common::json_value(existingSearchDurationMs)},
            {"existingEnumerateSheetCandidatesDurationMs", common::json_value(existingDiagnostics.enumerateSheetCandidatesDurationMs)},
            {"existingCachedGeometryBuildDurationMs", common::json_value(existingDiagnostics.cachedGeometryBuildDurationMs)},
            {"existingLegalLoopDurationMs", common::json_value(existingDiagnostics.legalLoopDurationMs)},
            {"existingEnumerateCalls", common::json_value(existingDiagnostics.enumeration.calls)},
            {"existingEnumerateIfpDurationMs", common::json_value(existingDiagnostics.enumeration.sheetIfpDurationMs)},
            {"existingEnumerateForbiddenRegionDurationMs", common::json_value(existingDiagnostics.enumeration.forbiddenRegionDurationMs)},
            {"existingEnumerateAllowedRegionDurationMs", common::json_value(existingDiagnostics.enumeration.allowedRegionDurationMs)},
            {"existingEnumerateAllowedIfpVertexDurationMs", common::json_value(existingDiagnostics.enumeration.allowedIfpVertexDurationMs)},
            {"existingEnumerateAllowedForbiddenVertexDurationMs", common::json_value(existingDiagnostics.enumeration.allowedForbiddenVertexDurationMs)},
            {"existingEnumerateAllowedForbiddenVertexIfpDurationMs", common::json_value(existingDiagnostics.enumeration.allowedForbiddenVertexIfpDurationMs)},
            {"existingEnumerateAllowedForbiddenVertexForbiddenStateDurationMs", common::json_value(existingDiagnostics.enumeration.allowedForbiddenVertexForbiddenStateDurationMs)},
            {"existingEnumerateAllowedEdgeIntersectionDurationMs", common::json_value(existingDiagnostics.enumeration.allowedEdgeIntersectionDurationMs)},
            {"existingEnumerateFallbackDurationMs", common::json_value(existingDiagnostics.enumeration.fallbackDurationMs)},
            {"existingEnumerateFallbackAnchorSortDurationMs", common::json_value(existingDiagnostics.enumeration.fallbackAnchorSortDurationMs)},
            {"existingEnumerateFallbackCartesianDurationMs", common::json_value(existingDiagnostics.enumeration.fallbackCartesianDurationMs)},
            {"existingEnumerateFinalizeDurationMs", common::json_value(existingDiagnostics.enumeration.finalizeDurationMs)},
            {"existingEnumeratePlacementsScanned", common::json_value(existingDiagnostics.enumeration.placementsScanned)},
            {"existingEnumerateForbiddenRegions", common::json_value(existingDiagnostics.enumeration.forbiddenRegions)},
            {"existingEnumerateAllowedCandidates", common::json_value(existingDiagnostics.enumeration.allowedRegionCandidates)},
            {"existingEnumerateAllowedIfpVertexPoints", common::json_value(existingDiagnostics.enumeration.allowedIfpVertexPoints)},
            {"existingEnumerateAllowedForbiddenVertexPoints", common::json_value(existingDiagnostics.enumeration.allowedForbiddenVertexPoints)},
            {"existingEnumerateAllowedEdgeIntersectionPairs", common::json_value(existingDiagnostics.enumeration.allowedEdgeIntersectionPairs)},
            {"existingEnumerateAllowedEdgeIntersectionBoundsSkipped", common::json_value(existingDiagnostics.enumeration.allowedEdgeIntersectionBoundsSkipped)},
            {"existingEnumerateAllowedEdgeIntersections", common::json_value(existingDiagnostics.enumeration.allowedEdgeIntersections)},
            {"existingEnumerateFallbackXAnchors", common::json_value(existingDiagnostics.enumeration.fallbackXAnchors)},
            {"existingEnumerateFallbackYAnchors", common::json_value(existingDiagnostics.enumeration.fallbackYAnchors)},
            {"existingEnumerateFallbackCartesianCandidates", common::json_value(existingDiagnostics.enumeration.fallbackCartesianCandidates)},
            {"existingEnumerateRawCandidates", common::json_value(existingDiagnostics.enumeration.rawCandidates)},
            {"existingEnumerateFinalCandidates", common::json_value(existingDiagnostics.enumeration.finalCandidates)},
            {"existingEnumerateDedupedCandidates", common::json_value(existingDiagnostics.enumeration.dedupedCandidates)},
            {"existingEnumerateMaxFallbackCartesianCandidates", common::json_value(existingDiagnostics.enumeration.maxFallbackCartesianCandidates)},
            {"existingEnumerateMaxFinalCandidates", common::json_value(existingDiagnostics.enumeration.maxFinalCandidates)},
            {"newSheetSearchDurationMs", common::json_value(newSheetSearchDurationMs)},
            {"parallelPoolActive", common::json_value(parallelPool != nullptr)},
            {"parallelWorkerCount", common::json_value(parallelWorkerCount)},
            {"rotationWorkItems", common::json_value(rotationWorkItems)},
            {"rotationParallelPotential", common::json_value(rotationParallelPotential)},
            {"sheetParallelPotential", common::json_value(sheetParallelPotential)},
            {"specParallelPotential", common::json_value(specParallelPotential)},
            {"selectedPath", common::json_string(selectedPath)},
            {"existingRotationsTried", common::json_value(existingDiagnostics.rotationsTried)},
            {"existingCandidatesChecked", common::json_value(existingDiagnostics.candidatesChecked)},
            {"existingOccupancyRejected", common::json_value(existingDiagnostics.occupancyRejected)},
            {"existingTailSheetBudgetRejected", common::json_value(existingDiagnostics.tailSheetBudgetRejected)},
            {"existingParallelDispatchBatches", common::json_value(existingDiagnostics.parallelDispatchBatches)},
            {"existingParallelTasksSubmitted", common::json_value(existingDiagnostics.parallelTasksSubmitted)},
            {"newSheetRotationsTried", common::json_value(newSheetDiagnostics.rotationsTried)},
            {"newSheetCandidatesChecked", common::json_value(newSheetDiagnostics.candidatesChecked)},
            {"newSheetTailSheetBudgetRejected", common::json_value(newSheetDiagnostics.tailSheetBudgetRejected)},
            {"newSheetParallelDispatchBatches", common::json_value(newSheetDiagnostics.parallelDispatchBatches)},
            {"newSheetParallelTasksSubmitted", common::json_value(newSheetDiagnostics.parallelTasksSubmitted)});

        if (!bestCandidate.has_value()) {
            const auto decisionDurationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - decisionStartedAt).count();
            const auto placementElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - placementStartedAt).count();
            common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
                {"msg", common::json_string("placement_no_candidate")},
                {"taskId", common::json_string(context.taskId)},
                {"morder_no", common::json_string(morderNo)},
                {"instanceId", common::json_string(instanceId)},
                {"placementElapsedMs", common::json_value(placementElapsedMs)},
                {"decisionDurationMs", common::json_value(decisionDurationMs)},
                {"parallelPoolActive", common::json_value(parallelPool != nullptr)},
                {"existingRotationsTried", common::json_value(existingDiagnostics.rotationsTried)},
                {"existingAnchorSetsEmpty", common::json_value(existingDiagnostics.anchorSetsEmpty)},
                {"existingCandidatesChecked", common::json_value(existingDiagnostics.candidatesChecked)},
                {"existingOccupancyRejected", common::json_value(existingDiagnostics.occupancyRejected)},
                {"existingOutOfBoundsRejected", common::json_value(existingDiagnostics.outOfBoundsRejected)},
                {"existingOverlapRejected", common::json_value(existingDiagnostics.overlapRejected)},
                {"existingGapRejected", common::json_value(existingDiagnostics.gapRejected)},
                {"existingToolLimitRejected", common::json_value(existingDiagnostics.toolLimitRejected)},
                {"existingMinSheetCountRejected", common::json_value(existingDiagnostics.minSheetCountRejected)},
                {"existingTailSheetBudgetRejected", common::json_value(existingDiagnostics.tailSheetBudgetRejected)},
                {"existingParallelDispatchBatches", common::json_value(existingDiagnostics.parallelDispatchBatches)},
                {"existingParallelTasksSubmitted", common::json_value(existingDiagnostics.parallelTasksSubmitted)},
                {"existingSearchDurationMs", common::json_value(existingDiagnostics.searchDurationMs)},
                {"existingEnumerateSheetCandidatesDurationMs", common::json_value(existingDiagnostics.enumerateSheetCandidatesDurationMs)},
                {"existingCachedGeometryBuildDurationMs", common::json_value(existingDiagnostics.cachedGeometryBuildDurationMs)},
                {"existingLegalLoopDurationMs", common::json_value(existingDiagnostics.legalLoopDurationMs)},
                {"newSheetRotationsTried", common::json_value(newSheetDiagnostics.rotationsTried)},
                {"newSheetAnchorSetsEmpty", common::json_value(newSheetDiagnostics.anchorSetsEmpty)},
                {"newSheetCandidatesChecked", common::json_value(newSheetDiagnostics.candidatesChecked)},
                {"newSheetOutOfBoundsRejected", common::json_value(newSheetDiagnostics.outOfBoundsRejected)},
                {"newSheetOverlapRejected", common::json_value(newSheetDiagnostics.overlapRejected)},
                {"newSheetGapRejected", common::json_value(newSheetDiagnostics.gapRejected)},
                {"newSheetToolLimitRejected", common::json_value(newSheetDiagnostics.toolLimitRejected)},
                {"newSheetMinSheetCountRejected", common::json_value(newSheetDiagnostics.minSheetCountRejected)},
                {"newSheetTailSheetBudgetRejected", common::json_value(newSheetDiagnostics.tailSheetBudgetRejected)},
                {"newSheetParallelDispatchBatches", common::json_value(newSheetDiagnostics.parallelDispatchBatches)},
                {"newSheetParallelTasksSubmitted", common::json_value(newSheetDiagnostics.parallelTasksSubmitted)},
                {"newSheetSearchDurationMs", common::json_value(newSheetDiagnostics.searchDurationMs)});
            plan.unplacedInstances.push_back(std::move(instance));
            continue;
        }

        SheetRuntime *targetSheet = nullptr;
        if (bestCandidate->createNewSheet) {
            SheetRuntime sheet;
            sheet.spec = bestCandidate->spec;
            sheet.seqNo = nextSheetSeq++;
            sheet.sheetId = make_sheet_id();
            plan.sheets.push_back(std::move(sheet));
            targetSheet = &plan.sheets.back();
            common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                {"msg", common::json_string("sheet_created")},
                {"taskId", common::json_string(context.taskId)},
                {"sheetId", common::json_string(targetSheet->sheetId)},
                {"sizeType", common::json_string(targetSheet->spec.sizeType)},
                {"sheetWidth", common::json_value(targetSheet->spec.width)},
                {"sheetHeight", common::json_value(targetSheet->spec.height)},
                {"sheetArea", common::json_value(sheet_area(targetSheet->spec))},
                {"triggerInstanceId", common::json_string(instanceId)},
                {"completesRemainingOnOneSheet", common::json_value(bestCandidate->completesRemainingOnOneSheet)},
                {"tailSheetUtilizationRate", common::json_value(bestCandidate->tailSheetUtilizationRate)},
                {"grossRate", common::json_value(bestCandidate->grossRate)},
                {"estimatedBatchSheetCount", common::json_value(bestCandidate->estimatedBatchSheetCount)},
                {"estimatedBatchFillRate", common::json_value(bestCandidate->estimatedBatchFillRate)},
                {"availableSpecCount", common::json_value(context.sheetSpecs.size())});
        } else {
            targetSheet = &plan.sheets[bestCandidate->sheetIndex];
        }

        PlacementRuntime placement;
        placement.placementId = instance.instanceId;
        placement.instanceId = instance.instanceId;
        placement.morder_no = instance.morder_no;
        placement.model = instance.model;
        placement.contour_id = instance.contour_id;
        placement.sheetId = targetSheet->sheetId;
        placement.sheetSeqNo = targetSheet->seqNo;
        placement.x = bestCandidate->x;
        placement.y = bestCandidate->y;
        placement.rotationDeg = bestCandidate->rotationDeg;
        placement.rotatedWidth = bestCandidate->rotatedWidth;
        placement.rotatedHeight = bestCandidate->rotatedHeight;
        placement.area = instance.outerArea;
        placement.netArea = instance.netArea;
        placement.blankAllowance = instance.blankAllowance;
        placement.frontToolList = instance.frontToolList;
        placement.backToolList = instance.backToolList;
        targetSheet->placements.push_back(placement);
        update_sheet_totals(*targetSheet, instance);
        if (targetSheet->placements.size() == 2) {
            gap_safe_tighten_sheet(context, *targetSheet);
        }
        const auto decisionDurationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - decisionStartedAt).count();
        const auto placementElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - placementStartedAt).count();
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("part_placed")},
            {"taskId", common::json_string(context.taskId)},
            {"morder_no", common::json_string(instance.morder_no)},
            {"instanceId", common::json_string(instance.instanceId)},
            {"sheetId", common::json_string(targetSheet->sheetId)},
            {"rotationDeg", common::json_value(bestCandidate->rotationDeg)},
            {"placementElapsedMs", common::json_value(placementElapsedMs)},
            {"decisionDurationMs", common::json_value(decisionDurationMs)},
            {"selectedPath", common::json_string(bestCandidate->createNewSheet ? "new_sheet" : "existing_sheet")},
            {"parallelPoolActive", common::json_value(parallelPool != nullptr)},
            {"existingSearchDurationMs", common::json_value(existingDiagnostics.searchDurationMs)},
            {"existingEnumerateSheetCandidatesDurationMs", common::json_value(existingDiagnostics.enumerateSheetCandidatesDurationMs)},
            {"existingCachedGeometryBuildDurationMs", common::json_value(existingDiagnostics.cachedGeometryBuildDurationMs)},
            {"existingLegalLoopDurationMs", common::json_value(existingDiagnostics.legalLoopDurationMs)},
            {"existingParallelDispatchBatches", common::json_value(existingDiagnostics.parallelDispatchBatches)},
            {"existingParallelTasksSubmitted", common::json_value(existingDiagnostics.parallelTasksSubmitted)},
            {"newSheetSearchDurationMs", common::json_value(newSheetDiagnostics.searchDurationMs)},
            {"newSheetParallelDispatchBatches", common::json_value(newSheetDiagnostics.parallelDispatchBatches)},
            {"newSheetParallelTasksSubmitted", common::json_value(newSheetDiagnostics.parallelTasksSubmitted)});

        const auto committed = targetSheet->placements.back();
        if (context.enableHoleNesting) {
            ScopedStrategyTimer holeTimer(timingDetail == nullptr ? nullptr : &timingDetail->holeNesting);
            place_into_holes(context, *targetSheet, committed, remaining, cache);
        }
    }
    }  // mainLoopTimer

    std::size_t sparseMerged = 0;
    {
    ScopedStrategyTimer postPassTimer(timingDetail == nullptr ? nullptr : &timingDetail->postPass);
    {
        ScopedStrategyTimer backfillTimer(timingDetail == nullptr ? nullptr : &timingDetail->backfill);
        backfill_to_earlier_sheets(
            context, plan, instancesById, cache, libnestEngine, parallelPool.get());
    }

    // Snap every sheet to the margin corner (relative gaps unchanged).
    {
        ScopedStrategyTimer snapTimer(timingDetail == nullptr ? nullptr : &timingDetail->snapMargins);
        for (std::size_t sheetIndex = 0; sheetIndex < plan.sheets.size(); ++sheetIndex) {
            auto &sheet = plan.sheets[sheetIndex];
            if (sheet.placements.empty()) {
                continue;
            }
            snap_sheet_placements_to_margins(sheet);
        }
    }

    // Re-nest the last sheet alone with full legal gap checks so parts cluster
    // tightly without the physics-compactor gap violations.
    if (!lightPass) {
        {
            ScopedStrategyTimer tailTimer(timingDetail == nullptr ? nullptr : &timingDetail->tailReplan);
            if (plan.sheets.size() >= 2) {
                auto &tailSheet = plan.sheets.back();
                const auto layoutAreaBefore = [&]() {
                    if (tailSheet.placements.empty()) {
                        return 0.0;
                    }
                    double minX = tailSheet.placements.front().x;
                    double minY = tailSheet.placements.front().y;
                    double maxX = minX + tailSheet.placements.front().rotatedWidth;
                    double maxY = minY + tailSheet.placements.front().rotatedHeight;
                    for (const auto &p : tailSheet.placements) {
                        minX = std::min(minX, p.x);
                        minY = std::min(minY, p.y);
                        maxX = std::max(maxX, p.x + p.rotatedWidth);
                        maxY = std::max(maxY, p.y + p.rotatedHeight);
                    }
                    return std::max(0.0, maxX - minX) * std::max(0.0, maxY - minY);
                }();
                if (auto replanned = try_replan_tail_on_spec(context, cache, tailSheet, tailSheet.spec); replanned.has_value()) {
                    double minX = replanned->placements.front().x;
                    double minY = replanned->placements.front().y;
                    double maxX = minX + replanned->placements.front().rotatedWidth;
                    double maxY = minY + replanned->placements.front().rotatedHeight;
                    for (const auto &p : replanned->placements) {
                        minX = std::min(minX, p.x);
                        minY = std::min(minY, p.y);
                        maxX = std::max(maxX, p.x + p.rotatedWidth);
                        maxY = std::max(maxY, p.y + p.rotatedHeight);
                    }
                    const auto layoutAreaAfter =
                        std::max(0.0, maxX - minX) * std::max(0.0, maxY - minY);
                    // Strict improvement only: '<= + epsilon' (with equal) allowed a no-op
                    // replan to replace the sheet every call, re-triggering the same-spec
                    // replan path inside the recursive place_parts_heuristic. Require a real
                    // shrink so the recursion is strictly area-monotone.
                    if (layoutAreaAfter + kEpsilon < layoutAreaBefore) {
                        replanned->sheetId = tailSheet.sheetId;
                        replanned->seqNo = tailSheet.seqNo;
                        tailSheet = std::move(*replanned);
                    }
                }
            }
        }

        // Gap-safe densify every sheet: NFP reseat (no dense — too slow), then BL slide.
        {
            ScopedStrategyTimer reseatTimer(timingDetail == nullptr ? nullptr : &timingDetail->reseatTighten);
            for (std::size_t sheetIndex = 0; sheetIndex < plan.sheets.size(); ++sheetIndex) {
                auto &sheet = plan.sheets[sheetIndex];
                if (sheet.placements.size() < 2) {
                    continue;
                }
                reseat_sheet_parts_denser(context, sheet, cache, libnestEngine);
                gap_safe_tighten_sheet(context, sheet);
            }
        }

        std::size_t filledAfterTighten = 0;
        {
            ScopedStrategyTimer fillTimer(timingDetail == nullptr ? nullptr : &timingDetail->continueFill);
            filledAfterTighten = continue_fill_unplaced_after_tighten(
                context, plan, cache, libnestEngine, parallelPool.get());
        }

        std::size_t consolidated = 0;
        {
            ScopedStrategyTimer consolidateTimer(timingDetail == nullptr ? nullptr : &timingDetail->consolidate);
            // skipReseat: every sheet was just reseated in the loop above.
            consolidated = consolidate_later_parts_to_earlier_sheets(
                context, plan, cache, libnestEngine, parallelPool.get(), /*skipReseat=*/true);
        }
        if (filledAfterTighten > 0 || consolidated > 0) {
            for (auto &sheet : plan.sheets) {
                if (sheet.placements.size() < 2) {
                    continue;
                }
                gap_safe_tighten_sheet(context, sheet);
            }
        }

        {
            {
                ScopedStrategyTimer mergeTimer(timingDetail == nullptr ? nullptr : &timingDetail->mergeSparse);
                sparseMerged = merge_sparse_sheets_by_replan(context, plan, cache);
            }
            // Rematerialize (AABB onto a smaller blank) is cheap and always runs.
            // Nested Screen replan is capped (kTailReplanBudgetMs wall + attempt
            // caps) and skipped when rematerialize already found a smaller spec.
            // Merge stays on its own 4-attempt cap.
            {
                ScopedStrategyTimer optimizeTimer(timingDetail == nullptr ? nullptr : &timingDetail->optimizeTail);
                optimize_tail_sheet_spec_for_utilization(context, plan, &cache, kTailReplanBudgetMs);
            }
            // Tail rematerialize isolates leftovers onto a smaller blank AFTER the
            // first consolidate. Only retry when the tail is a true leftover
            // (≤2 parts); larger tails are too expensive for a dense backfill.
            {
                ScopedStrategyTimer leftoverTimer(timingDetail == nullptr ? nullptr : &timingDetail->consolidate);
                if (!plan.sheets.empty() && plan.sheets.back().placements.size() <= 2) {
                    consolidate_later_parts_to_earlier_sheets(
                        context, plan, cache, libnestEngine, parallelPool.get(),
                        /*skipReseat=*/true, /*lastSheetOnly=*/true);
                }
            }
        }
    }
    }  // postPassTimer

    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - placementStartedAt).count();
    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("placement_heuristic_path_completed")},
        {"taskId", common::json_string(context.taskId)},
        {"durationMs", common::json_value(elapsedMs)},
        {"sheetCount", common::json_value(plan.sheets.size())},
        {"unplacedCount", common::json_value(plan.unplacedInstances.size())},
        {"sparseSheetsMerged", common::json_value(sparseMerged)},
        {"parallelPoolCreated", common::json_value(parallelPool != nullptr)},
        {"parallelWorkerCount", common::json_value(parallelPool == nullptr ? 0U : parallelPool->worker_count())});

    return plan;
}

namespace {

std::vector<PartInstance> part_instances_from_sheet_placements(
    const TaskContext &context,
    const SheetRuntime &sheet) {
    std::vector<PartInstance> parts;
    parts.reserve(sheet.placements.size());
    for (const auto &placement : sheet.placements) {
        PartInstance instance;
        instance.instanceId = placement.instanceId;
        instance.morder_no = placement.morder_no;
        instance.model = placement.model;
        instance.contour_id = placement.contour_id;
        instance.blankAllowance = placement.blankAllowance;
        instance.frontToolList = placement.frontToolList;
        instance.backToolList = placement.backToolList;
        instance.outerArea = placement.area;
        instance.netArea = placement.netArea;
        instance.symmetryFold = 1;
        const auto contourIt = context.contourRecords.find(placement.contour_id);
        if (contourIt != context.contourRecords.end()) {
            instance.bboxWidth = contourIt->second.boundingBox.width;
            instance.bboxHeight = contourIt->second.boundingBox.height;
        } else {
            instance.bboxWidth = placement.rotatedWidth;
            instance.bboxHeight = placement.rotatedHeight;
        }
        for (const auto &order : context.orderContexts) {
            if (order.morder_no == placement.morder_no) {
                instance.symmetryFold = std::max(1, order.symmetryFold);
                break;
            }
        }
        parts.push_back(std::move(instance));
    }
    std::sort(parts.begin(), parts.end(), [](const PartInstance &lhs, const PartInstance &rhs) {
        if (std::abs(lhs.outerArea - rhs.outerArea) > kEpsilon) {
            return lhs.outerArea > rhs.outerArea;
        }
        return lhs.instanceId < rhs.instanceId;
    });
    return parts;
}

std::optional<SheetRuntime> try_replan_tail_on_spec(
    TaskContext &context,
    NfpCacheManager &cache,
    const SheetRuntime &tailSheet,
    const SheetSpec &spec) {
    // Guard against unbounded recursion: try_replan_tail_on_spec -> place_parts_heuristic
    // -> try_replan_tail_on_spec. Without this, the same-spec tail replan at the end of
    // place_parts_heuristic could re-enter indefinitely (only area-monotonicity, not depth,
    // bounded it). replan_parts_onto_spec / merge_sparse / try_absorb already check this.
    if (g_sheet_replan_depth > 0) {
        return std::nullopt;
    }
    ++g_sheet_replan_depth;
    struct DepthGuard {
        ~DepthGuard() { --g_sheet_replan_depth; }
    } guard;

    auto parts = part_instances_from_sheet_placements(context, tailSheet);
    if (parts.empty()) {
        return std::nullopt;
    }

    auto runOnce = [&](std::vector<PartInstance> ordered) -> std::optional<SheetRuntime> {
        const auto savedSpecs = context.sheetSpecs;
        context.sheetSpecs = {spec};
        PlacementPlan replanned;
        try {
            replanned = place_parts_heuristic(
                context, ordered, cache, {}, nullptr, PlacementPassMode::Screen);
        } catch (...) {
            context.sheetSpecs = savedSpecs;
            throw;
        }
        context.sheetSpecs = savedSpecs;
        if (replanned.sheets.size() != 1 || !replanned.unplacedInstances.empty()) {
            return std::nullopt;
        }
        if (!sheet_layout_satisfies_part_gap(
                context, replanned.sheets.front(), effective_part_gap(spec, context.partGap))) {
            return std::nullopt;
        }
        return replanned.sheets.front();
    };

    // Area-desc first (stable with main strategy). Only fall back to min-side-desc when
    // the primary order fails — dual success-path packing doubled wall time in profiles
    // (merge/optimize/absorb) with little benefit once a legal single-sheet pack exists.
    auto byArea = parts;
    std::sort(byArea.begin(), byArea.end(), [](const PartInstance &lhs, const PartInstance &rhs) {
        if (std::abs(lhs.outerArea - rhs.outerArea) > kEpsilon) {
            return lhs.outerArea > rhs.outerArea;
        }
        return lhs.instanceId < rhs.instanceId;
    });
    if (auto candidate = runOnce(byArea); candidate.has_value()) {
        return candidate;
    }
    auto byMinSide = parts;
    std::sort(byMinSide.begin(), byMinSide.end(), [](const PartInstance &lhs, const PartInstance &rhs) {
        const double lMin = std::min(lhs.bboxWidth, lhs.bboxHeight);
        const double rMin = std::min(rhs.bboxWidth, rhs.bboxHeight);
        if (std::abs(lMin - rMin) > kEpsilon) {
            return lMin > rMin;
        }
        return lhs.instanceId < rhs.instanceId;
    });
    return runOnce(byMinSide);
}

std::optional<SheetRuntime> replan_parts_onto_spec(
    TaskContext &context,
    NfpCacheManager &cache,
    std::vector<PartInstance> parts,
    const SheetSpec &spec,
    PlacementPassMode mode = PlacementPassMode::Screen) {
    if (parts.empty() || g_sheet_replan_depth > 0) {
        return std::nullopt;
    }
    ++g_sheet_replan_depth;
    struct DepthGuard {
        ~DepthGuard() { --g_sheet_replan_depth; }
    } guard;

    auto runOnce = [&](std::vector<PartInstance> ordered) -> std::optional<SheetRuntime> {
        const auto savedSpecs = context.sheetSpecs;
        context.sheetSpecs = {spec};
        PlacementPlan replanned;
        try {
            replanned = place_parts_heuristic(
                context, ordered, cache, {}, nullptr, mode);
        } catch (...) {
            context.sheetSpecs = savedSpecs;
            throw;
        }
        context.sheetSpecs = savedSpecs;
        if (replanned.sheets.size() != 1 || !replanned.unplacedInstances.empty()) {
            return std::nullopt;
        }
        if (!sheet_layout_satisfies_part_gap(
                context, replanned.sheets.front(), effective_part_gap(spec, context.partGap))) {
            return std::nullopt;
        }
        return replanned.sheets.front();
    };

    auto byArea = parts;
    std::sort(byArea.begin(), byArea.end(), [](const PartInstance &lhs, const PartInstance &rhs) {
        if (std::abs(lhs.outerArea - rhs.outerArea) > kEpsilon) {
            return lhs.outerArea > rhs.outerArea;
        }
        return lhs.instanceId < rhs.instanceId;
    });
    if (auto candidate = runOnce(byArea); candidate.has_value()) {
        return candidate;
    }
    auto byMinSide = parts;
    std::sort(byMinSide.begin(), byMinSide.end(), [](const PartInstance &lhs, const PartInstance &rhs) {
        const double lMin = std::min(lhs.bboxWidth, lhs.bboxHeight);
        const double rMin = std::min(rhs.bboxWidth, rhs.bboxHeight);
        if (std::abs(lMin - rMin) > kEpsilon) {
            return lMin > rMin;
        }
        return lhs.instanceId < rhs.instanceId;
    });
    return runOnce(byMinSide);
}

bool try_absorb_instance_into_underfilled_sheets(
    TaskContext &context,
    std::vector<SheetRuntime> &sheets,
    const PartInstance &instance,
    NfpCacheManager &cache,
    std::size_t *absorbedSheetIndex) {
    if (sheets.empty() || absorbedSheetIndex == nullptr || g_sheet_replan_depth > 0) {
        return false;
    }

    std::vector<std::size_t> order(sheets.size());
    std::iota(order.begin(), order.end(), 0);
    // Prefer sparsest boards first (lowest util / highest free area).
    std::sort(order.begin(), order.end(), [&](std::size_t lhs, std::size_t rhs) {
        const double lArea = sheet_area(sheets[lhs].spec);
        const double rArea = sheet_area(sheets[rhs].spec);
        const double lUtil = lArea > 0.0 ? sheets[lhs].grossAreaUsed / lArea : 0.0;
        const double rUtil = rArea > 0.0 ? sheets[rhs].grossAreaUsed / rArea : 0.0;
        if (std::abs(lUtil - rUtil) > kEpsilon) {
            return lUtil < rUtil;
        }
        const double lFree = std::max(0.0, lArea - sheets[lhs].grossAreaUsed);
        const double rFree = std::max(0.0, rArea - sheets[rhs].grossAreaUsed);
        if (std::abs(lFree - rFree) > kEpsilon) {
            return lFree > rFree;
        }
        return lhs < rhs;
    });

    // Prefer sparsest boards first. Screen replan only — Full/dense absorb is too
    // expensive; complex-part row fill is handled by reserved cartesian candidates.
    constexpr std::size_t kMaxAbsorbReplanAttempts = 2;
    std::size_t absorbAttempts = 0;
    for (const auto sheetIndex : order) {
        auto &sheet = sheets[sheetIndex];
        const double area = sheet_area(sheet.spec);
        if (area <= 0.0 || sheet.grossAreaUsed + instance.outerArea > area + kEpsilon) {
            continue;
        }
        if (!can_fit_on_empty_sheet(context, sheet.spec, instance)) {
            continue;
        }
        if (absorbAttempts >= kMaxAbsorbReplanAttempts) {
            break;
        }
        auto parts = part_instances_from_sheet_placements(context, sheet);
        parts.push_back(instance);
        ++absorbAttempts;
        auto replanned = replan_parts_onto_spec(
            context, cache, std::move(parts), sheet.spec, PlacementPassMode::Screen);
        if (!replanned.has_value()) {
            continue;
        }
        replanned->sheetId = sheet.sheetId;
        replanned->seqNo = sheet.seqNo;
        sheet = std::move(*replanned);
        *absorbedSheetIndex = sheetIndex;
        return true;
    }
    return false;
}

std::size_t merge_sparse_sheets_by_replan(
    TaskContext &context,
    PlacementPlan &plan,
    NfpCacheManager &cache) {
    if (plan.sheets.size() < 2 || g_sheet_replan_depth > 0) {
        return 0;
    }

    std::size_t merges = 0;
    bool progress = true;
    while (progress && plan.sheets.size() >= 2) {
        progress = false;
        struct PairCandidate {
            std::size_t earlier = 0;
            std::size_t later = 0;
            double sparsityScore = 0.0;
        };
        std::vector<PairCandidate> pairs;
        for (std::size_t later = 1; later < plan.sheets.size(); ++later) {
            for (std::size_t earlier = 0; earlier < later; ++earlier) {
                const auto &a = plan.sheets[earlier];
                const auto &b = plan.sheets[later];
                if (a.spec.material != b.spec.material ||
                    std::abs(a.spec.thickness - b.spec.thickness) > kEpsilon) {
                    continue;
                }
                const double combined = a.grossAreaUsed + b.grossAreaUsed;
                const bool fitsA = combined <= sheet_area(a.spec) + kEpsilon;
                const bool fitsB = combined <= sheet_area(b.spec) + kEpsilon;
                if (!fitsA && !fitsB) {
                    continue;
                }
                const double aArea = sheet_area(a.spec);
                const double bArea = sheet_area(b.spec);
                const double aUtil = aArea > 0.0 ? a.grossAreaUsed / aArea : 0.0;
                const double bUtil = bArea > 0.0 ? b.grossAreaUsed / bArea : 0.0;
                pairs.push_back({earlier, later, std::min(aUtil, bUtil)});
            }
        }
        std::sort(pairs.begin(), pairs.end(), [](const PairCandidate &lhs, const PairCandidate &rhs) {
            if (std::abs(lhs.sparsityScore - rhs.sparsityScore) > kEpsilon) {
                return lhs.sparsityScore < rhs.sparsityScore;
            }
            if (lhs.later != rhs.later) {
                return lhs.later > rhs.later;
            }
            return lhs.earlier < rhs.earlier;
        });

        // Profiles showed merge_sparse burning tens of seconds on failed pair replans.
        // Keep the sparsity-ordered search but stop after a few unsuccessful attempts.
        constexpr std::size_t kMaxMergeReplanAttemptsPerRound = 4;
        std::size_t replanAttempts = 0;
        for (const auto &pair : pairs) {
            if (replanAttempts >= kMaxMergeReplanAttemptsPerRound) {
                break;
            }
            auto &earlierSheet = plan.sheets[pair.earlier];
            auto &laterSheet = plan.sheets[pair.later];
            const double combined = earlierSheet.grossAreaUsed + laterSheet.grossAreaUsed;
            const SheetSpec *targetSpec = &earlierSheet.spec;
            if (combined > sheet_area(earlierSheet.spec) + kEpsilon) {
                targetSpec = &laterSheet.spec;
            } else if (combined <= sheet_area(laterSheet.spec) + kEpsilon &&
                       sheet_area(laterSheet.spec) + kEpsilon < sheet_area(earlierSheet.spec)) {
                // Prefer the smaller blank that still fits — higher util after merge.
                targetSpec = &laterSheet.spec;
            }

            auto parts = part_instances_from_sheet_placements(context, earlierSheet);
            auto laterParts = part_instances_from_sheet_placements(context, laterSheet);
            parts.insert(parts.end(), laterParts.begin(), laterParts.end());

            ++replanAttempts;
            auto replanned = replan_parts_onto_spec(context, cache, std::move(parts), *targetSpec);
            if (!replanned.has_value()) {
                continue;
            }

            common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                {"msg", common::json_string("placement_sparse_sheets_merged")},
                {"taskId", common::json_string(context.taskId)},
                {"earlierIndex", common::json_value(pair.earlier)},
                {"laterIndex", common::json_value(pair.later)},
                {"partCount", common::json_value(replanned->placements.size())},
                {"sheetCountAfter", common::json_value(plan.sheets.size() - 1)});

            replanned->sheetId = earlierSheet.sheetId;
            replanned->seqNo = earlierSheet.seqNo;
            earlierSheet = std::move(*replanned);
            plan.sheets.erase(plan.sheets.begin() + static_cast<std::ptrdiff_t>(pair.later));
            ++merges;
            progress = true;
            break;
        }
    }
    return merges;
}

void optimize_tail_sheet_spec_for_utilization(
    TaskContext &context,
    PlacementPlan &plan,
    NfpCacheManager *cache,
    std::uint64_t replanBudgetMs) {
    if (plan.sheets.empty()) {
        return;
    }

    auto &tailSheet = plan.sheets.back();
    if (tailSheet.placements.empty()) {
        return;
    }

    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    double maxX = std::numeric_limits<double>::lowest();
    double maxY = std::numeric_limits<double>::lowest();
    for (const auto &placement : tailSheet.placements) {
        minX = std::min(minX, placement.x);
        minY = std::min(minY, placement.y);
        maxX = std::max(maxX, placement.x + placement.rotatedWidth);
        maxY = std::max(maxY, placement.y + placement.rotatedHeight);
    }

    const auto layoutWidth = std::max(0.0, maxX - minX);
    const auto layoutHeight = std::max(0.0, maxY - minY);
    const SheetSpec *bestSpec = &tailSheet.spec;
    bool bestNeedsRotation = false;
    std::optional<SheetRuntime> bestReplanned;
    const auto originalSizeType = tailSheet.spec.sizeType;
    const auto originalArea = sheet_area(tailSheet.spec);
    const auto originalUtilization = originalArea > 0.0 ? tailSheet.grossAreaUsed / originalArea : 0.0;
    const auto preferredSizeTypes = highest_tail_layout_utilization_size_types(
        context.sheetSpecs,
        tailSheet.spec,
        layoutWidth,
        layoutHeight,
        tailSheet.grossAreaUsed);

    // Post-trim cost of a sheet: the board the trimmer will actually produce
    // (cluster AABB + margin, floored at the machine minimum per axis). This is
    // the REAL objective of the whole tail optimization.
    const auto postTrimCost = [&](const SheetRuntime &sheet) {
        double clusterMaxX = 0.0;
        double clusterMaxY = 0.0;
        for (const auto &p : sheet.placements) {
            clusterMaxX = std::max(clusterMaxX, p.x + p.rotatedWidth);
            clusterMaxY = std::max(clusterMaxY, p.y + p.rotatedHeight);
        }
        const double w = std::max(clusterMaxX + sheet.spec.marginRight, context.trimmingMinLength);
        const double h = std::max(clusterMaxY + sheet.spec.marginTop, context.trimmingMinWidth);
        return w * h;
    };
    const double baselinePostTrimCost = postTrimCost(tailSheet);

    nlohmann::ordered_json consideredSpecsJson = nlohmann::ordered_json::array();
    struct ReplanCandidate {
        const SheetSpec *spec = nullptr;
        bool isPreferred = false;
    };
    std::vector<ReplanCandidate> replanCandidates;
    for (const auto &spec : context.sheetSpecs) {
        const auto region = usable_region(spec);
        const auto availableWidth = std::max(0.0, region.maxX - region.minX);
        const auto availableHeight = std::max(0.0, region.maxY - region.minY);
        const bool fitsUpright =
            layoutWidth <= availableWidth + kEpsilon && layoutHeight <= availableHeight + kEpsilon;
        const bool fitsRotated =
            layoutHeight <= availableWidth + kEpsilon && layoutWidth <= availableHeight + kEpsilon;
        // Rotation is only a downsize aid: never use it to swap equal-area sizeTypes
        // (e.g. 90x35 WIDE 鈫?35x90 TALL), which would break min-waste combinations.
        const bool allowRotated =
            fitsRotated && sheet_area(spec) + kEpsilon < sheet_area(tailSheet.spec);
        const bool fits = fitsUpright || allowRotated;
        const bool needsRotation = !fitsUpright && allowRotated;
        const bool materialCompatible = spec.material == tailSheet.spec.material &&
            std::abs(spec.thickness - tailSheet.spec.thickness) < kEpsilon;
        const auto candidateArea = sheet_area(spec);
        const auto candidateUtil = candidateArea > 0.0 ? tailSheet.grossAreaUsed / candidateArea : 0.0;
        const bool isPreferred = std::find(preferredSizeTypes.begin(), preferredSizeTypes.end(), spec.sizeType) != preferredSizeTypes.end();
        const auto candidateGap = effective_part_gap(spec, context.partGap);
        const bool gapSatisfied = sheet_layout_satisfies_part_gap(context, tailSheet, candidateGap);

        // Rematerialize when AABB fits and current gaps already meet the target blank's spacing.
        if (fits && materialCompatible && gapSatisfied) {
            consideredSpecsJson.push_back({
                {"sizeType", spec.sizeType},
                {"width", spec.width},
                {"height", spec.height},
                {"partSpacing", spec.partSpacing},
                {"candidateGap", candidateGap},
                {"gapSatisfied", true},
                {"mode", "rematerialize"},
                {"fits", fits},
                {"materialCompatible", materialCompatible},
                {"candidateUtilization", candidateUtil},
                {"preferredByTailUtilization", isPreferred},
            });
            if (better_tail_sheet_spec(spec, *bestSpec, tailSheet.grossAreaUsed)) {
                bestSpec = &spec;
                bestNeedsRotation = needsRotation;
                bestReplanned.reset();
            }
            continue;
        }

        // Defer expensive replan until after rematerialize scan; only blanks that can
        // beat the current best area are worth a full place_parts_heuristic.
        if (cache != nullptr &&
            context.sheetSpecs.size() > 1 &&
            materialCompatible &&
            candidateArea + kEpsilon < sheet_area(tailSheet.spec)) {
            replanCandidates.push_back({&spec, isPreferred});
        } else {
            consideredSpecsJson.push_back({
                {"sizeType", spec.sizeType},
                {"width", spec.width},
                {"height", spec.height},
                {"partSpacing", spec.partSpacing},
                {"candidateGap", candidateGap},
                {"gapSatisfied", gapSatisfied},
                {"mode", "skipped"},
                {"replanOk", false},
                {"fits", fits},
                {"materialCompatible", materialCompatible},
                {"candidateUtilization", candidateUtil},
                {"preferredByTailUtilization", isPreferred},
            });
        }
    }

    // Prefer smaller blanks / preferred sizeTypes. Rematerialize already ran; nested
    // Screen replan is expensive so: skip if AABB already downsized, skip blanks that
    // cannot hold tail area, 1 attempt, and a wall-clock budget.
    constexpr std::size_t kMaxTailReplanAttempts = 1;
    const bool rematerializedSmaller = sheet_area(*bestSpec) + kEpsilon < originalArea;
    const std::size_t maxTailReplanAttempts = kMaxTailReplanAttempts;
    std::sort(replanCandidates.begin(), replanCandidates.end(), [](const ReplanCandidate &lhs, const ReplanCandidate &rhs) {
        if (lhs.isPreferred != rhs.isPreferred) {
            return lhs.isPreferred;
        }
        const double lArea = sheet_area(*lhs.spec);
        const double rArea = sheet_area(*rhs.spec);
        if (std::abs(lArea - rArea) > kEpsilon) {
            return lArea > rArea;
        }
        return lhs.spec->sizeType < rhs.spec->sizeType;
    });
    std::size_t replanAttempts = 0;
    const auto replanBudgetStartedAt = std::chrono::steady_clock::now();
    for (const auto &candidate : replanCandidates) {
        const auto &spec = *candidate.spec;
        const auto candidateArea = sheet_area(spec);
        const auto candidateGap = effective_part_gap(spec, context.partGap);
        const bool gapSatisfied = sheet_layout_satisfies_part_gap(context, tailSheet, candidateGap);
        const auto skipReason = [&]() -> const char * {
            if (rematerializedSmaller) {
                return "skipped_already_rematerialized";
            }
            if (cache == nullptr || replanBudgetMs == 0) {
                return "skipped_replan_disabled";
            }
            if (candidateArea + kEpsilon < tailSheet.grossAreaUsed) {
                return "skipped_area_too_small";
            }
            if (candidateArea + kEpsilon >= sheet_area(*bestSpec)) {
                return "skipped_not_better_than_best";
            }
            if (elapsed_ms_since(replanBudgetStartedAt) >= replanBudgetMs) {
                return "skipped_replan_budget";
            }
            if (replanAttempts >= maxTailReplanAttempts) {
                return "skipped_replan_budget";
            }
            return nullptr;
        }();
        if (skipReason != nullptr) {
            consideredSpecsJson.push_back({
                {"sizeType", spec.sizeType},
                {"width", spec.width},
                {"height", spec.height},
                {"partSpacing", spec.partSpacing},
                {"candidateGap", candidateGap},
                {"gapSatisfied", gapSatisfied},
                {"mode", skipReason},
                {"replanOk", false},
                {"fits", false},
                {"materialCompatible", true},
                {"candidateUtilization", candidateArea > 0.0 ? tailSheet.grossAreaUsed / candidateArea : 0.0},
                {"preferredByTailUtilization", candidate.isPreferred},
            });
            continue;
        }
        ++replanAttempts;
        auto replanned = try_replan_tail_on_spec(context, *cache, tailSheet, spec);
        const bool replanOk = replanned.has_value();
        const double replanGross = replanOk ? replanned->grossAreaUsed : tailSheet.grossAreaUsed;
        consideredSpecsJson.push_back({
            {"sizeType", spec.sizeType},
            {"width", spec.width},
            {"height", spec.height},
            {"partSpacing", spec.partSpacing},
            {"candidateGap", candidateGap},
            {"gapSatisfied", gapSatisfied},
            {"mode", replanOk ? "replan" : "skipped"},
            {"replanOk", replanOk},
            {"fits", false},
            {"materialCompatible", true},
            {"candidateUtilization", candidateArea > 0.0 ? replanGross / candidateArea : 0.0},
            {"preferredByTailUtilization", candidate.isPreferred},
        });
        if (!replanOk) {
            continue;
        }
        if (better_tail_sheet_spec(spec, *bestSpec, replanGross)) {
            bestSpec = &spec;
            bestNeedsRotation = false;
            bestReplanned = std::move(replanned);
        }
    }

    // Deterministic trim-aware tail reshape (replaces the former virtualMin /
    // strip replan candidates): construct a shelf layout directly on the tail
    // parts — no engine call, no failure path. The trim cost only floors the
    // width at trimmingMinLength, so the objective is: pack the parts into
    // rows at a width <= that floor and minimize the total height. The layout
    // is built on a draft copy, validated once (bounds + pairwise gap), and
    // adopted only when it strictly improves the post-trim cost.
    if (context.trimming == 1 &&
        context.trimmingMinLength > 0.0 &&
        context.trimmingMinWidth > 0.0 &&
        bestReplanned.has_value() == false) {
        const double shelfGap = effective_part_gap(tailSheet.spec, context.partGap);
        // Hole-nested children travel with their parent; a shelf layout cannot
        // express that, so bail out when any placement is hole-hosted.
        bool hasHolePlacement = false;
        for (const auto &p : tailSheet.placements) {
            if (p.placedInsideHole || !p.parentPlacementId.empty()) {
                hasHolePlacement = true;
                break;
            }
        }
        if (!hasHolePlacement) {
            // Per-part best orientation for the shelf: prefer the pose whose
            // WIDTH fits the trim floor; among fitting poses keep the current
            // one when possible (stability), else the narrower pose. Parts that
            // exceed the floor in BOTH poses do not fail the construction — the
            // row width below widens on demand so they still fit upright.
            struct ShelfPart {
                double width = 0.0;
                double height = 0.0;
                std::size_t index = 0;
                bool rotated90 = false;
            };
            std::vector<ShelfPart> shelfParts;
            shelfParts.reserve(tailSheet.placements.size());
            const double floorUsableW = std::max(0.0,
                context.trimmingMinLength - tailSheet.spec.marginLeft - tailSheet.spec.marginRight);
            for (std::size_t index = 0; index < tailSheet.placements.size(); ++index) {
                const auto &p = tailSheet.placements[index];
                ShelfPart part{p.rotatedWidth, p.rotatedHeight, index, false};
                const bool fitsAsIs = part.width <= floorUsableW + kEpsilon;
                const bool fitsRotated = p.rotatedHeight <= floorUsableW + kEpsilon;
                if (!fitsAsIs && fitsRotated) {
                    // Only the 90-deg pose fits the trim floor — rotate.
                    part = {p.rotatedHeight, p.rotatedWidth, index, true};
                }
                shelfParts.push_back(part);
            }
            // Row width: the trim floor when every part fits it, otherwise the
            // widest (already orientation-optimized) part widens the rows. The
            // post-trim cost floors the WIDTH at trimmingMinLength anyway, so a
            // wider row only matters when a part physically demands it.
            double usableW = floorUsableW;
            for (const auto &part : shelfParts) {
                usableW = std::max(usableW, part.width);
            }
            // Same-contour marker for diagnostics (homogeneous batch).
            std::string sharedContour;
            bool allSameContour = !tailSheet.placements.empty();
            for (const auto &p : tailSheet.placements) {
                if (sharedContour.empty()) {
                    sharedContour = p.contour_id;
                } else if (p.contour_id != sharedContour) {
                    allSameContour = false;
                    break;
                }
            }
            if (usableW > kEpsilon) {
            const double usableH = std::max(0.0,
                tailSheet.spec.height - tailSheet.spec.marginTop - tailSheet.spec.marginBottom);
            // FFD by decreasing height into rows of the given width. Returns
            // nullopt when the layout cannot be built at that width — either a
            // part is wider than the row, or the rows stack past the sheet
            // height. The caller retries with a wider row instead of giving up.
            auto buildShelf = [&](const std::vector<ShelfPart> &parts,
                                  double rowWidth) -> std::optional<SheetRuntime> {
                SheetRuntime draft = tailSheet;
                draft.spec = tailSheet.spec;
                draft.placements.clear();
                double cursorX = 0.0;
                double cursorY = 0.0;
                double rowMaxHeight = 0.0;
                for (const auto &part : parts) {
                    if (part.width > rowWidth + kEpsilon) {
                        return std::nullopt;
                    }
                    if (cursorX > 0.0 && cursorX + shelfGap + part.width > rowWidth + kEpsilon) {
                        // NEW ROW: the row above closes; the next one must still
                        // fit the sheet height or the shelf is infeasible.
                        const double nextRowBottom = cursorY + rowMaxHeight + shelfGap;
                        if (nextRowBottom + part.height > usableH + kEpsilon) {
                            return std::nullopt;
                        }
                        cursorY = nextRowBottom;
                        cursorX = 0.0;
                        rowMaxHeight = 0.0;
                    } else if (cursorX <= 0.0 && cursorY + part.height > usableH + kEpsilon) {
                        // First part of the (first) row is already too tall.
                        return std::nullopt;
                    }
                    PlacementRuntime placement = tailSheet.placements[part.index];
                    if (part.rotated90) {
                        placement.rotationDeg = normalize_rotation(placement.rotationDeg + 90.0);
                        placement.rotatedWidth = part.width;
                        placement.rotatedHeight = part.height;
                    }
                    placement.x = tailSheet.spec.marginLeft + cursorX;
                    placement.y = tailSheet.spec.marginBottom + cursorY;
                    draft.placements.push_back(std::move(placement));
                    cursorX += part.width + shelfGap;
                    rowMaxHeight = std::max(rowMaxHeight, part.height);
                }
                // Single legality pass: bounds + pairwise AABB-gap (parts are
                // axis-aligned rectangles in the shelf; contour-level checks
                // would reject rotated irregular shapes the shelf never emits).
                for (std::size_t i = 0; i < draft.placements.size(); ++i) {
                    for (std::size_t j = i + 1; j < draft.placements.size(); ++j) {
                        if (!placements_satisfy_min_gap(
                                context, draft.placements[i], draft.placements[j], shelfGap)) {
                            return std::nullopt;
                        }
                    }
                }
                rebuild_sheet_totals_from_placements(draft);
                return draft;
            };
            // Sort FFD: decreasing height, then decreasing width, stable by index.
            std::sort(shelfParts.begin(), shelfParts.end(), [](const ShelfPart &a, const ShelfPart &b) {
                if (std::abs(a.height - b.height) > kEpsilon) {
                    return a.height > b.height;
                }
                if (std::abs(a.width - b.width) > kEpsilon) {
                    return a.width > b.width;
                }
                return a.index < b.index;
            });
            // Candidate row widths, ascending. Narrow rows keep the trimmed
            // width at the machine floor but stack tall; when the rows overflow
            // the sheet height the width is widened a notch and retried (the
            // post-trim cost floors the WIDTH at trimmingMinLength, so trading
            // height for width pays off until the cluster is short enough).
            const double maxRowWidth = std::max(0.0,
                tailSheet.spec.width - tailSheet.spec.marginLeft - tailSheet.spec.marginRight);
            std::vector<double> candidateRowWidths;
            candidateRowWidths.push_back(usableW);
            if (usableH > kEpsilon) {
                double paddedArea = 0.0;
                for (const auto &part : shelfParts) {
                    paddedArea += (part.width + shelfGap) * (part.height + shelfGap);
                }
                // Minimal width that fits the padded area inside the usable
                // height, with a 10% packing allowance.
                const double areaWidth = paddedArea / usableH * 1.10;
                if (areaWidth > usableW + kEpsilon && areaWidth < maxRowWidth - kEpsilon) {
                    candidateRowWidths.push_back(areaWidth);
                }
            }
            if (maxRowWidth > candidateRowWidths.back() + kEpsilon) {
                candidateRowWidths.push_back(maxRowWidth);
            }
            std::optional<SheetRuntime> shelfDraft;
            double chosenRowWidth = usableW;
            for (const auto rowWidth : candidateRowWidths) {
                auto attempt = buildShelf(shelfParts, rowWidth);
                if (!attempt.has_value()) {
                    continue;
                }
                if (!shelfDraft.has_value() ||
                    postTrimCost(*attempt) < postTrimCost(*shelfDraft) - kEpsilon) {
                    shelfDraft = std::move(attempt);
                    chosenRowWidth = rowWidth;
                }
            }
            const double shelfCost = shelfDraft.has_value() ? postTrimCost(*shelfDraft) : 0.0;
            const bool shelfWins = shelfDraft.has_value() &&
                (bestReplanned.has_value()
                     ? shelfCost < postTrimCost(*bestReplanned) - kEpsilon
                     : shelfCost < baselinePostTrimCost - kEpsilon);
            if (shelfWins) {
                consideredSpecsJson.push_back({
                    {"sizeType", tailSheet.spec.sizeType},
                    {"width", tailSheet.spec.width},
                    {"height", tailSheet.spec.height},
                    {"mode", "shelf_reshape"},
                    {"replanOk", true},
                    {"fits", true},
                    {"materialCompatible", true},
                    {"candidateUtilization", 0.0},
                    {"preferredByTailUtilization", true},
                    {"shelfPostTrimCost", common::json_value(shelfCost)},
                    {"baselinePostTrimCost", common::json_value(baselinePostTrimCost)},
                    {"homogeneous", common::json_value(allSameContour)},
                    {"shelfRowWidth", common::json_value(chosenRowWidth)},
                });
                bestReplanned = std::move(*shelfDraft);
                // Keep bestSpec pointing at the ORIGINAL tail spec (the shelf
                // does not change the blank; the trimmer cuts the cluster).
                bestSpec = &tailSheet.spec;
                bestNeedsRotation = false;
            } else if (shelfDraft.has_value()) {
                consideredSpecsJson.push_back({
                    {"sizeType", tailSheet.spec.sizeType},
                    {"mode", "shelf_reshape_skipped_no_gain"},
                    {"shelfPostTrimCost", common::json_value(shelfCost)},
                    {"baselinePostTrimCost", common::json_value(baselinePostTrimCost)},
                });
            }
            }  // usableW > kEpsilon
        }
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("tail_sheet_spec_optimization_evaluated")},
        {"taskId", common::json_string(context.taskId)},
        {"sheetId", common::json_string(tailSheet.sheetId)},
        {"originalSizeType", common::json_string(originalSizeType)},
        {"originalArea", common::json_value(originalArea)},
        {"originalUtilization", common::json_value(originalUtilization)},
        {"layoutWidth", common::json_value(layoutWidth)},
        {"layoutHeight", common::json_value(layoutHeight)},
        {"grossAreaUsed", common::json_value(tailSheet.grossAreaUsed)},
        {"specsConsidered", consideredSpecsJson.dump()},
        {"selectedSizeType", common::json_string(bestSpec->sizeType)},
        {"selectedWidth", common::json_value(bestSpec->width)},
        {"selectedHeight", common::json_value(bestSpec->height)},
        {"selectedArea", common::json_value(sheet_area(*bestSpec))},
        {"baselinePostTrimCost", common::json_value(baselinePostTrimCost)},
        {"selectedNeedsLayoutRotation", common::json_value(bestNeedsRotation)},
        {"selectedViaReplan", common::json_value(bestReplanned.has_value())},
        {"selectionPolicy", common::json_string("highest_tail_layout_utilization_across_all_sheet_types")});

    const bool samePhysicalSpec =
        std::abs(bestSpec->width - tailSheet.spec.width) <= kEpsilon &&
        std::abs(bestSpec->height - tailSheet.spec.height) <= kEpsilon &&
        std::abs(bestSpec->thickness - tailSheet.spec.thickness) <= kEpsilon &&
        bestSpec->material == tailSheet.spec.material;
    if ((bestSpec == &tailSheet.spec || samePhysicalSpec) && !bestReplanned.has_value()) {
        return;
    }

    const auto previousSizeType = tailSheet.spec.sizeType;
    const auto previousArea = originalArea;
    const auto previousWidth = tailSheet.spec.width;
    const auto previousHeight = tailSheet.spec.height;
    const auto previousPartSpacing = tailSheet.spec.partSpacing;


    if (bestReplanned.has_value()) {
        const auto keepId = tailSheet.sheetId;
        const auto keepSeq = tailSheet.seqNo;
        tailSheet = std::move(*bestReplanned);
        tailSheet.sheetId = keepId;
        tailSheet.seqNo = keepSeq;
        for (auto &placement : tailSheet.placements) {
            placement.sheetId = keepId;
            placement.sheetSeqNo = keepSeq;
        }
        const auto newArea = sheet_area(tailSheet.spec);
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("tail_sheet_spec_downsized")},
            {"taskId", common::json_string(context.taskId)},
            {"sheetId", common::json_string(tailSheet.sheetId)},
            {"fromSizeType", common::json_string(previousSizeType)},
            {"toSizeType", common::json_string(tailSheet.spec.sizeType)},
            {"fromWidth", common::json_value(previousWidth)},
            {"fromHeight", common::json_value(previousHeight)},
            {"toWidth", common::json_value(tailSheet.spec.width)},
            {"toHeight", common::json_value(tailSheet.spec.height)},
            {"layoutRotated90", common::json_value(false)},
            {"viaReplan", common::json_value(true)},
            {"fromPartSpacing", common::json_value(previousPartSpacing)},
            {"toPartSpacing", common::json_value(tailSheet.spec.partSpacing)},
            {"fromArea", common::json_value(previousArea)},
            {"toArea", common::json_value(newArea)},
            {"newUtilization", common::json_value(newArea > 0.0 ? tailSheet.grossAreaUsed / newArea : 0.0)});
        return;
    }

    // P1.3: Rematerialize draft-then-swap. Apply the spec swap + rotation/shift
    // on a draft copy first, then validate (a) every placement's contour still
    // fits inside usable_region(draft.spec) and (b) the new blank's partSpacing
    // is satisfied. Only commit the draft back to tailSheet when both hold —
    // otherwise leave the tail sheet untouched and fall through (the next pass
    // or try_replan_tail_on_spec handles the smaller blank).
    SheetRuntime draft = tailSheet;
    draft.spec = *bestSpec;

    if (bestNeedsRotation) {
        for (auto &placement : draft.placements) {
            const auto lx = placement.x - minX;
            const auto ly = placement.y - minY;
            const auto rw = placement.rotatedWidth;
            const auto rh = placement.rotatedHeight;
            const auto newLx = layoutHeight - ly - rh;
            const auto newLy = lx;
            placement.x = bestSpec->marginLeft + newLx;
            placement.y = bestSpec->marginBottom + newLy;
            placement.rotatedWidth = rh;
            placement.rotatedHeight = rw;
            placement.rotationDeg = normalize_rotation(placement.rotationDeg + 90.0);
        }
    } else {
        const auto dx = bestSpec->marginLeft - minX;
        const auto dy = bestSpec->marginBottom - minY;
        for (auto &placement : draft.placements) {
            placement.x += dx;
            placement.y += dy;
        }
    }

    // Validate the rematerialized draft before committing it.
    const auto draftRegion = usable_region(draft.spec);
    bool draftValid = true;
    for (const auto &placement : draft.placements) {
        if (!placement_contour_inside_bounds(
                context,
                placement,
                draftRegion.minX,
                draftRegion.minY,
                draftRegion.maxX,
                draftRegion.maxY,
                kGeometryTolerance)) {
            draftValid = false;
            break;
        }
    }
    if (draftValid) {
        const auto draftGap = effective_part_gap(draft.spec, context.partGap);
        if (!sheet_layout_satisfies_part_gap(context, draft, draftGap)) {
            draftValid = false;
        }
    }
    if (!draftValid) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("tail_sheet_spec_rematerialize_aborted")},
            {"taskId", common::json_string(context.taskId)},
            {"sheetId", common::json_string(tailSheet.sheetId)},
            {"fromSizeType", common::json_string(previousSizeType)},
            {"attemptedSizeType", common::json_string(bestSpec->sizeType)},
            {"reason", common::json_string("draft_layout_exceeds_usable_region_or_gap")});
        return;
    }

    tailSheet = std::move(draft);
    const auto newArea = sheet_area(tailSheet.spec);
    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("tail_sheet_spec_downsized")},
        {"taskId", common::json_string(context.taskId)},
        {"sheetId", common::json_string(tailSheet.sheetId)},
        {"fromSizeType", common::json_string(previousSizeType)},
        {"toSizeType", common::json_string(tailSheet.spec.sizeType)},
        {"fromWidth", common::json_value(previousWidth)},
        {"fromHeight", common::json_value(previousHeight)},
        {"toWidth", common::json_value(tailSheet.spec.width)},
        {"toHeight", common::json_value(tailSheet.spec.height)},
        {"layoutRotated90", common::json_value(bestNeedsRotation)},
        {"viaReplan", common::json_value(false)},
        {"fromPartSpacing", common::json_value(previousPartSpacing)},
        {"toPartSpacing", common::json_value(tailSheet.spec.partSpacing)},
        {"fromArea", common::json_value(previousArea)},
        {"toArea", common::json_value(newArea)},
        {"newUtilization", common::json_value(newArea > 0.0 ? tailSheet.grossAreaUsed / newArea : 0.0)});
}

}  // namespace

std::optional<PlacementPlan> try_place_with_min_waste_sheet_combination(
    TaskContext &context,
    const std::vector<PartInstance> &parts,
    NfpCacheManager &cache,
    const PlacementPlan &incumbentPlan) {
    if (parts.empty() || context.sheetSpecs.size() <= 1 || !plan_places_all_parts(incumbentPlan, parts.size())) {
        return std::nullopt;
    }

    const auto incumbentArea = plan_total_sheet_area(incumbentPlan);
    auto budgets = enumerate_sheet_combination_budgets(context, parts, incumbentArea);
    // Screen at most K cheaper combinations; polish only a Screen winner with Full.
    constexpr std::size_t kMaxComboScreenEvaluations = 5;
    // Profiles (NEST-0720-02): 5 Screen passes burned ~21 min and all rejected.
    // Cap wall time so combo search cannot dwarf the incumbent placement.
    constexpr std::uint64_t kDefaultComboScreenBudgetMs = 60000;
    constexpr std::uint64_t kMinComboScreenBudgetMs = 15000;
    constexpr std::uint64_t kMaxComboScreenBudgetMs = 90000;
    constexpr double kComboScreenTimeoutShare = 0.05;
    std::uint64_t comboScreenBudgetMs = kDefaultComboScreenBudgetMs;
    if (context.timeoutSeconds > 0) {
        const auto scaled = static_cast<std::uint64_t>(std::llround(
            static_cast<double>(context.timeoutSeconds) * 1000.0 * kComboScreenTimeoutShare));
        comboScreenBudgetMs = std::clamp(scaled, kMinComboScreenBudgetMs, kMaxComboScreenBudgetMs);
    }
    if (budgets.size() > kMaxComboScreenEvaluations) {
        budgets.resize(kMaxComboScreenEvaluations);
    }
    const auto comboStartedAt = std::chrono::steady_clock::now();
    std::size_t screenedCount = 0;
    bool stoppedByBudget = false;
    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("placement_sheet_combo_optimizer_started")},
        {"taskId", common::json_string(context.taskId)},
        {"incumbentSheetArea", common::json_value(incumbentArea)},
        {"candidateCombinationCount", common::json_value(budgets.size())},
        {"comboScreenBudgetMs", common::json_value(comboScreenBudgetMs)},
        {"passMode", common::json_string("screen_then_full")});

    for (const auto &budget : budgets) {
        const auto comboElapsedMs = elapsed_ms_since(comboStartedAt);
        if (comboElapsedMs >= comboScreenBudgetMs) {
            stoppedByBudget = true;
            common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                {"msg", common::json_string("placement_sheet_combo_optimizer_budget_cutoff")},
                {"taskId", common::json_string(context.taskId)},
                {"elapsedMs", common::json_value(comboElapsedMs)},
                {"budgetMs", common::json_value(comboScreenBudgetMs)},
                {"screenedCount", common::json_value(screenedCount)},
                {"remainingCombinations", common::json_value(budgets.size() - screenedCount)});
            break;
        }

        auto screened = place_parts_heuristic(
            context, parts, cache, {}, &budget, PlacementPassMode::Screen);
        ++screenedCount;
        const auto screenArea = plan_total_sheet_area(screened);
        const bool screenComplete = plan_places_all_parts(screened, parts.size());
        const bool screenFits = plan_fits_budget(screened, budget);
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_sheet_combo_optimizer_evaluated")},
            {"taskId", common::json_string(context.taskId)},
            {"combination", common::json_string(sheet_combination_signature(budget.specs))},
            {"combinationArea", common::json_value(budget.totalArea)},
            {"candidateSheetArea", common::json_value(screenArea)},
            {"sheetCount", common::json_value(screened.sheets.size())},
            {"unplacedCount", common::json_value(screened.unplacedInstances.size())},
            {"complete", common::json_value(screenComplete)},
            {"fitsBudget", common::json_value(screenFits)},
            {"passMode", common::json_string("screen")});
        if (!screenComplete || !screenFits || screenArea + kEpsilon >= incumbentArea) {
            continue;
        }

        // Screen found a cheaper feasible combo — polish once with Full for final quality.
        auto polished = place_parts_heuristic(
            context, parts, cache, {}, &budget, PlacementPassMode::Full);
        const auto polishedArea = plan_total_sheet_area(polished);
        const bool polishedComplete = plan_places_all_parts(polished, parts.size());
        const bool polishedFits = plan_fits_budget(polished, budget);
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_sheet_combo_optimizer_evaluated")},
            {"taskId", common::json_string(context.taskId)},
            {"combination", common::json_string(sheet_combination_signature(budget.specs))},
            {"combinationArea", common::json_value(budget.totalArea)},
            {"candidateSheetArea", common::json_value(polishedArea)},
            {"sheetCount", common::json_value(polished.sheets.size())},
            {"unplacedCount", common::json_value(polished.unplacedInstances.size())},
            {"complete", common::json_value(polishedComplete)},
            {"fitsBudget", common::json_value(polishedFits)},
            {"passMode", common::json_string("full")});
        if (polishedComplete && polishedFits && polishedArea + kEpsilon < incumbentArea) {
            common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                {"msg", common::json_string("placement_sheet_combo_optimizer_used")},
                {"taskId", common::json_string(context.taskId)},
                {"combination", common::json_string(sheet_combination_signature(budget.specs))},
                {"incumbentSheetArea", common::json_value(incumbentArea)},
                {"selectedSheetArea", common::json_value(polishedArea)},
                {"sheetCount", common::json_value(polished.sheets.size())});
            return polished;
        }
        // Full polish failed this budget; keep screening cheaper remaining combos.
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("placement_sheet_combo_optimizer_completed")},
        {"taskId", common::json_string(context.taskId)},
        {"incumbentSheetArea", common::json_value(incumbentArea)},
        {"selectedIncumbent", common::json_value(true)},
        {"screenedCount", common::json_value(screenedCount)},
        {"stoppedByBudget", common::json_value(stoppedByBudget)},
        {"comboElapsedMs", common::json_value(elapsed_ms_since(comboStartedAt))});
    return std::nullopt;
}

PlacementPlan place_parts(
    TaskContext &context,
    const std::vector<PartInstance> &parts,
    NfpCacheManager &cache,
    std::vector<SheetRuntime> initialSheets) {
    const auto placePartsStartedAt = std::chrono::steady_clock::now();
    StrategyTimingStats timingStats;
    struct TimingGuard {
        StrategyTimingStats *previous = nullptr;
        explicit TimingGuard(StrategyTimingStats *stats)
            : previous(g_active_strategy_timing) {
            g_active_strategy_timing = stats;
        }
        ~TimingGuard() { g_active_strategy_timing = previous; }
    } timingGuard(&timingStats);

    const bool hasInitialSheets = !initialSheets.empty();
    auto incumbentPlan = place_parts_heuristic(context, parts, cache, std::move(initialSheets));
    const auto incumbentMs = elapsed_ms_since(placePartsStartedAt);

    auto emit_summary = [&](const PlacementPlan &plan) {
        timingStats.totalMs = elapsed_ms_since(placePartsStartedAt);
        std::size_t placedCount = 0;
        for (const auto &sheet : plan.sheets) {
            placedCount += sheet.placements.size();
        }
        log_strategy_timing_summary(
            context.taskId,
            timingStats,
            plan.sheets.size(),
            plan.unplacedInstances.size(),
            placedCount);
    };

    if (hasInitialSheets || parts.empty() || !plan_places_all_parts(incumbentPlan, parts.size()) || context.sheetSpecs.size() <= 1) {
        emit_summary(incumbentPlan);
        return incumbentPlan;
    }

    // Combo Screen re-nests all parts under alternate blank mixes. When the incumbent
    // already dominated the request (NEST-0720-02: ~28 min incumbent + ~21 min rejected
    // screens), further screens cannot pay for themselves within a tight budget.
    constexpr std::uint64_t kDefaultComboScreenBudgetMs = 60000;
    constexpr std::uint64_t kMinComboScreenBudgetMs = 15000;
    constexpr std::uint64_t kMaxComboScreenBudgetMs = 90000;
    constexpr double kComboScreenTimeoutShare = 0.05;
    std::uint64_t comboScreenBudgetMs = kDefaultComboScreenBudgetMs;
    if (context.timeoutSeconds > 0) {
        const auto scaled = static_cast<std::uint64_t>(std::llround(
            static_cast<double>(context.timeoutSeconds) * 1000.0 * kComboScreenTimeoutShare));
        comboScreenBudgetMs = std::clamp(scaled, kMinComboScreenBudgetMs, kMaxComboScreenBudgetMs);
    }
    if (incumbentMs >= comboScreenBudgetMs) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("placement_sheet_combo_optimizer_skipped")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string("incumbent_exceeded_combo_budget")},
            {"incumbentMs", common::json_value(incumbentMs)},
            {"comboScreenBudgetMs", common::json_value(comboScreenBudgetMs)},
            {"instanceCount", common::json_value(parts.size())},
            {"sheetCount", common::json_value(incumbentPlan.sheets.size())});
        timingStats.sheetComboSkipped = true;
        emit_summary(incumbentPlan);
        return incumbentPlan;
    }

    {
        ScopedStrategyTimer comboTimer(&timingStats.sheetCombo);
        if (auto optimizedPlan = try_place_with_min_waste_sheet_combination(context, parts, cache, incumbentPlan); optimizedPlan.has_value()) {
            timingStats.sheetComboAccepted = true;
            emit_summary(*optimizedPlan);
            return *optimizedPlan;
        }
    }
    emit_summary(incumbentPlan);
    return incumbentPlan;
}

}  // namespace nesting
