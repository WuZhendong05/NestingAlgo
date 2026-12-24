#include "libnest2d_engine.h"

#include "geometry/nfp_cache_manager.h"

#include "../../3rd/SVGNest/svgnest_geometry.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace nesting {

namespace {

constexpr std::size_t kMaxExactCandidateContourVertices = 256;
constexpr std::size_t kMaxExactCandidateNfpVertexProduct = 20000;

std::vector<double> sorted_unique(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end(), [](double lhs, double rhs) {
        return std::abs(lhs - rhs) <= 1e-6;
    }), values.end());
    return values;
}

std::size_t elapsed_ms_since(const std::chrono::steady_clock::time_point &startedAt) {
    return static_cast<std::size_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startedAt).count());
}

std::uint64_t elapsed_ns_since(const std::chrono::steady_clock::time_point &startedAt) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - startedAt).count());
}

std::vector<contour::Point> finalize_candidates(std::vector<contour::Point> candidates) {
    std::sort(candidates.begin(), candidates.end(), [](const contour::Point &lhs, const contour::Point &rhs) {
        if (std::abs(lhs.y - rhs.y) > 1e-6) {
            return lhs.y < rhs.y;
        }
        return lhs.x < rhs.x;
    });
    candidates.erase(std::unique(candidates.begin(), candidates.end(), [](const contour::Point &lhs, const contour::Point &rhs) {
        return std::abs(lhs.x - rhs.x) <= 1e-6 && std::abs(lhs.y - rhs.y) <= 1e-6;
    }), candidates.end());
    return candidates;
}

bool near_point(const contour::Point &lhs, const contour::Point &rhs) {
    return std::abs(lhs.x - rhs.x) <= 1e-6 && std::abs(lhs.y - rhs.y) <= 1e-6;
}

// Keep high-value anchors (NFP / pocket) ahead of dense BL cartesian grids so
// maxCandidatesPerSheet truncation does not drop interlocking poses.
std::vector<contour::Point> finalize_candidates_prioritized(
    std::vector<contour::Point> priority,
    std::vector<contour::Point> secondary) {
    auto finalizedPriority = finalize_candidates(std::move(priority));
    auto finalizedSecondary = finalize_candidates(std::move(secondary));
    std::vector<contour::Point> merged;
    merged.reserve(finalizedPriority.size() + finalizedSecondary.size());
    merged.insert(merged.end(), finalizedPriority.begin(), finalizedPriority.end());
    for (const auto &point : finalizedSecondary) {
        const bool duplicate = std::any_of(finalizedPriority.begin(), finalizedPriority.end(), [&](const contour::Point &existing) {
            return near_point(existing, point);
        });
        if (!duplicate) {
            merged.push_back(point);
        }
    }
    return merged;
}

bool point_already_present(const std::vector<contour::Point> &points, const contour::Point &point) {
    return std::any_of(points.begin(), points.end(), [&](const contour::Point &existing) {
        return near_point(existing, point);
    });
}

void append_unique_points(
    std::vector<contour::Point> &out,
    const std::vector<contour::Point> &incoming,
    std::size_t maxCount) {
    for (const auto &point : incoming) {
        if (out.size() >= maxCount) {
            break;
        }
        if (!point_already_present(out, point)) {
            out.push_back(point);
        }
    }
}

// Complex concave parts generate huge NFP / reflex-pocket sets. The placement
// loop then keeps only maxCandidatesPerSheet (default 4096) from the front of
// that list, which used to drop the AABB BL grid — including the next-row
// pose (marginLeft, firstRowTop + gap). Reserve the cartesian grid so a second
// row can still be checked after NFP vertices fail as out-of-bounds.
std::vector<contour::Point> merge_sheet_candidates_preserving_row_fill(
    std::vector<contour::Point> nfp,
    std::vector<contour::Point> pockets,
    std::vector<contour::Point> cartesian,
    std::size_t maxCandidates,
    CandidateEnumerationDiagnostics *diagnostics) {
    auto finalizedNfp = finalize_candidates(std::move(nfp));
    auto finalizedPockets = finalize_candidates(std::move(pockets));
    auto finalizedCartesian = finalize_candidates(std::move(cartesian));
    const std::size_t uncapped =
        finalizedNfp.size() + finalizedPockets.size() + finalizedCartesian.size();
    const std::size_t limit = maxCandidates == 0 ? uncapped : maxCandidates;

    if (diagnostics != nullptr) {
        diagnostics->reservedCartesianPoints += finalizedCartesian.size();
        if (uncapped > limit) {
            diagnostics->truncatedDropped += uncapped - limit;
        }
    }

    std::vector<contour::Point> merged;
    merged.reserve(std::min(limit, uncapped));
    const std::size_t cartesianKeep = std::min(finalizedCartesian.size(), limit);
    const std::size_t prefixBudget = limit - cartesianKeep;
    append_unique_points(merged, finalizedNfp, prefixBudget);
    append_unique_points(merged, finalizedPockets, prefixBudget);
    append_unique_points(merged, finalizedCartesian, limit);
    append_unique_points(merged, finalizedPockets, limit);
    append_unique_points(merged, finalizedNfp, limit);
    return merged;
}

struct FallbackSheetCandidates {
    std::vector<contour::Point> pockets;
    std::vector<contour::Point> cartesian;
};

svgnest::Loop to_svgnest_loop_points(const std::vector<contour::Point> &loop) {
    svgnest::Loop converted;
    converted.reserve(loop.size());
    for (const auto &point : loop) {
        converted.push_back({point.x, point.y});
    }
    return converted;
}

svgnest::Loop world_outer_loop_for_placement(const TaskContext &context, const PlacementRuntime &placement) {
    const auto contourIt = context.contourRecords.find(placement.contour_id);
    if (contourIt == context.contourRecords.end() || contourIt->second.outerContours.empty()) {
        return {};
    }

    svgnest::Shape shape;
    for (const auto &loop : contourIt->second.outerContours) {
        if (loop.size() >= 3) {
            shape.outerContours.push_back(to_svgnest_loop_points(loop));
        }
    }
    for (const auto &hole : contourIt->second.holes) {
        if (hole.size() >= 3) {
            shape.holes.push_back(to_svgnest_loop_points(hole));
        }
    }
    if (shape.outerContours.empty()) {
        return {};
    }
    auto rotated = svgnest::rotate_shape(shape, placement.rotationDeg);
    if (rotated.outerContours.empty()) {
        return {};
    }
    const auto bounds = svgnest::bounds_of_shape(rotated);
    return svgnest::translate_loop(
        rotated.outerContours.front(),
        placement.x - bounds.minX,
        placement.y - bounds.minY);
}

void append_unit(double dx, double dy, double &ux, double &uy) {
    const double length = std::hypot(dx, dy);
    if (length <= 1e-12) {
        ux = 0.0;
        uy = 0.0;
        return;
    }
    ux = dx / length;
    uy = dy / length;
}

// Reflex (concave) corners of placed parts seed pocket / interlocking anchors
// inside the AABB but outside the solid — e.g. L upper-right notch, U slot.
void append_reflex_pocket_anchors(
    const TaskContext &context,
    const PlacementRuntime &placement,
    double partGap,
    std::vector<contour::Point> &out,
    std::vector<double> *reflexXAxis = nullptr,
    std::vector<double> *reflexYAxis = nullptr) {
    const auto loop = world_outer_loop_for_placement(context, placement);
    if (loop.size() < 3) {
        return;
    }

    const double signedArea = svgnest::polygon_area(loop);
    if (std::abs(signedArea) <= 1e-12) {
        return;
    }

    const std::size_t count = loop.size();
    const double safeGap = std::max(0.0, partGap);
    for (std::size_t index = 0; index < count; ++index) {
        const auto &prev = loop[(index + count - 1) % count];
        const auto &curr = loop[index];
        const auto &next = loop[(index + 1) % count];
        const double cross =
            (curr.x - prev.x) * (next.y - curr.y) - (curr.y - prev.y) * (next.x - curr.x);
        // Same winding as signedArea: reflex when turn goes the opposite way.
        if (cross * signedArea >= 0.0) {
            continue;
        }

        double toPrevX = 0.0;
        double toPrevY = 0.0;
        double toNextX = 0.0;
        double toNextY = 0.0;
        append_unit(prev.x - curr.x, prev.y - curr.y, toPrevX, toPrevY);
        append_unit(next.x - curr.x, next.y - curr.y, toNextX, toNextY);
        if ((toPrevX == 0.0 && toPrevY == 0.0) || (toNextX == 0.0 && toNextY == 0.0)) {
            continue;
        }

        // Seed ONLY the reflex vertex coordinate (+gap) into the AABB axes so
        // tight interlock BLs like (reflexX, sheetBottom) and (sheetLeft, reflexY)
        // appear in the cartesian product. Do NOT push bisector/slide offsets
        // here — those are floating-point-dense and caused axis explosion.
        const double axisGap = safeGap > 0.0 ? safeGap : 2e-3;
        if (reflexXAxis != nullptr) {
            reflexXAxis->push_back(curr.x);
            reflexXAxis->push_back(curr.x + axisGap);
        }
        if (reflexYAxis != nullptr) {
            reflexYAxis->push_back(curr.y);
            reflexYAxis->push_back(curr.y + axisGap);
        }

        double bisectorX = toPrevX + toNextX;
        double bisectorY = toPrevY + toNextY;
        const double bisectorLen = std::hypot(bisectorX, bisectorY);
        if (bisectorLen <= 1e-12) {
            continue;
        }
        bisectorX /= bisectorLen;
        bisectorY /= bisectorLen;

        const double edgeLenPrev = std::hypot(prev.x - curr.x, prev.y - curr.y);
        const double edgeLenNext = std::hypot(next.x - curr.x, next.y - curr.y);
        const double minEdge = std::min(edgeLenPrev, edgeLenNext);
        // partGap alone can land on the solid boundary; tolerant edge-touch is
        // treated as overlap, so also seed small inward clearances and fractions
        // of the local edge length for L/U pocket fill.
        const double offsets[] = {
            safeGap,
            safeGap + 1.0,
            safeGap + 2.0,
            safeGap + 0.25 * minEdge,
            safeGap + 0.5 * minEdge,
        };
        for (const double offset : offsets) {
            if (offset <= 1e-9) {
                continue;
            }
            const svgnest::Point probe{curr.x + bisectorX * offset, curr.y + bisectorY * offset};
            // Free side of a reflex corner is outside the solid polygon.
            if (!svgnest::point_in_polygon(probe, loop)) {
                out.push_back({probe.x, probe.y});
            }
        }

        // Edge-parallel slide candidates near the concave vertex.
        const double slideDistances[] = {safeGap, safeGap + 1.0, safeGap + 0.25 * minEdge, safeGap + 0.5 * minEdge};
        for (const double slide : slideDistances) {
            if (slide <= 1e-9) {
                continue;
            }
            for (const double sign : {-1.0, 1.0}) {
                out.push_back({curr.x + toPrevX * slide * sign, curr.y + toPrevY * slide * sign});
                out.push_back({curr.x + toNextX * slide * sign, curr.y + toNextY * slide * sign});
            }
        }
    }
}

FallbackSheetCandidates fallback_sheet_candidates(
    const TaskContext &context,
    const SheetRuntime &sheet,
    const PartInstance &instance,
    double partGap,
    CandidateEnumerationDiagnostics *diagnostics) {
    (void)instance;
    std::vector<double> xAnchors = {sheet.spec.marginLeft};
    std::vector<double> yAnchors = {sheet.spec.marginBottom};
    constexpr std::size_t kMaxFallbackGridPoints = 1024;
    std::vector<contour::Point> pocketAnchors;
    for (const auto &placement : sheet.placements) {
        if (placement.placedInsideHole) {
            continue;
        }
        const auto safeGap = partGap;
        xAnchors.push_back(placement.x);
        xAnchors.push_back(placement.x + placement.rotatedWidth + safeGap);
        yAnchors.push_back(placement.y);
        yAnchors.push_back(placement.y + placement.rotatedHeight + safeGap);
        // Reflex VERTEX coordinates are seeded into the axes (only 2 values
        // per axis per reflex corner) so tight interlock BLs like (reflexX,
        // sheetBottom) survive in the cartesian grid. Bisector/slide offsets
        // stay in pocketAnchors only — those are floating-point-dense and would
        // explode the axes if pushed back.
        append_reflex_pocket_anchors(context, placement, partGap, pocketAnchors, &xAnchors, &yAnchors);
    }

    const auto anchorSortStartedAt = std::chrono::steady_clock::now();
    xAnchors = sorted_unique(std::move(xAnchors));
    yAnchors = sorted_unique(std::move(yAnchors));
    if (diagnostics != nullptr) {
        diagnostics->fallbackAnchorSortDurationMs += elapsed_ms_since(anchorSortStartedAt);
        diagnostics->fallbackXAnchors += xAnchors.size();
        diagnostics->fallbackYAnchors += yAnchors.size();
        const auto cartesianCount = xAnchors.size() * yAnchors.size();
        diagnostics->fallbackCartesianCandidates += cartesianCount;
        diagnostics->maxFallbackCartesianCandidates = std::max(diagnostics->maxFallbackCartesianCandidates, cartesianCount);
    }

    std::vector<contour::Point> grid;
    grid.reserve(xAnchors.size() * yAnchors.size());
    const auto cartesianStartedAt = std::chrono::steady_clock::now();
    for (const auto x : xAnchors) {
        for (const auto y : yAnchors) {
            grid.push_back({x, y});
        }
    }
    if (diagnostics != nullptr) {
        diagnostics->fallbackCartesianDurationMs += elapsed_ms_since(cartesianStartedAt);
    }
    // Defense: when many parts are already placed, the AABB cartesian product
    // can still exceed the placement budget. Instead of letting the downstream
    // pointLimit (y-ascending) truncate away blank-region points, downsample the
    // grid here with stride sampling that preserves full y coverage from sheet
    // bottom to top. grid is already y-ascending because xAnchors/yAnchors went
    // through sorted_unique and the nested loop iterates y in the inner level.
    if (grid.size() > kMaxFallbackGridPoints) {
        std::vector<contour::Point> sampled;
        sampled.reserve(kMaxFallbackGridPoints + xAnchors.size());
        const double step = static_cast<double>(grid.size()) / static_cast<double>(kMaxFallbackGridPoints);
        for (std::size_t i = 0; i < kMaxFallbackGridPoints; ++i) {
            sampled.push_back(grid[static_cast<std::size_t>(i * step)]);
        }
        // Stride sampling can skip the highest y-anchor (the next-row BL).
        // Always keep that row so a second row remains representable.
        if (!yAnchors.empty()) {
            const double topY = yAnchors.back();
            for (const auto &point : grid) {
                if (std::abs(point.y - topY) <= 1e-6) {
                    sampled.push_back(point);
                }
            }
        }
        grid = finalize_candidates(std::move(sampled));
    }
    FallbackSheetCandidates result;
    result.pockets = std::move(pocketAnchors);
    result.cartesian = std::move(grid);
    return result;
}

std::vector<contour::Point> fallback_hole_candidates(
    const Libnest2dRectRegion &region,
    const std::vector<PlacementRuntime> &siblings,
    const PartInstance &instance,
    double partGap) {
    std::vector<double> xAnchors = {region.x};
    std::vector<double> yAnchors = {region.y};
    for (const auto &placement : siblings) {
        const auto safeGap = partGap;
        xAnchors.push_back(placement.x);
        xAnchors.push_back(placement.x + placement.rotatedWidth + safeGap);
        yAnchors.push_back(placement.y);
        yAnchors.push_back(placement.y + placement.rotatedHeight + safeGap);
    }

    xAnchors = sorted_unique(std::move(xAnchors));
    yAnchors = sorted_unique(std::move(yAnchors));

    std::vector<contour::Point> candidates;
    candidates.reserve(xAnchors.size() * yAnchors.size());
    for (const auto x : xAnchors) {
        for (const auto y : yAnchors) {
            candidates.push_back({x, y});
        }
    }
    return candidates;
}

std::size_t contour_vertex_count(const TaskContext &context, const std::string &contourId) {
    const auto found = context.contourRecords.find(contourId);
    if (found == context.contourRecords.end()) {
        return 0;
    }

    std::size_t count = 0;
    for (const auto &loop : found->second.outerContours) {
        count += loop.size();
    }
    for (const auto &hole : found->second.holes) {
        count += hole.size();
    }
    return count;
}

bool contour_too_complex_for_exact_candidates(std::size_t vertexCount) {
    return vertexCount > kMaxExactCandidateContourVertices;
}

bool pair_too_complex_for_exact_candidates(std::size_t lhsVertexCount, std::size_t rhsVertexCount) {
    if (contour_too_complex_for_exact_candidates(lhsVertexCount) ||
        contour_too_complex_for_exact_candidates(rhsVertexCount)) {
        return true;
    }
    return lhsVertexCount > 0 &&
        rhsVertexCount > kMaxExactCandidateNfpVertexProduct / lhsVertexCount;
}

bool should_skip_exact_sheet_candidates(
    const TaskContext &context,
    const SheetRuntime &sheet,
    const PartInstance &instance) {
    const auto candidateVertices = contour_vertex_count(context, instance.contour_id);
    if (contour_too_complex_for_exact_candidates(candidateVertices)) {
        return true;
    }
    for (const auto &placement : sheet.placements) {
        if (placement.placedInsideHole) {
            continue;
        }
        if (pair_too_complex_for_exact_candidates(
                contour_vertex_count(context, placement.contour_id),
                candidateVertices)) {
            return true;
        }
    }
    return false;
}

bool should_skip_exact_hole_candidates(
    const TaskContext &context,
    const PlacementRuntime &hostPlacement,
    const PartInstance &instance) {
    return pair_too_complex_for_exact_candidates(
        contour_vertex_count(context, hostPlacement.contour_id),
        contour_vertex_count(context, instance.contour_id));
}

bool point_in_or_on_loop(const svgnest::Loop &loop, const svgnest::Point &point) {
    if (svgnest::point_in_polygon(point, loop)) {
        return true;
    }
    for (std::size_t index = 0; index < loop.size(); ++index) {
        if (svgnest::point_on_segment(point, loop[index], loop[(index + 1) % loop.size()])) {
            return true;
        }
    }
    return false;
}

std::vector<int> build_loop_parents(const svgnest::Nfp &loops) {
    std::vector<int> parents(loops.size(), -1);
    std::vector<double> areas(loops.size(), 0.0);
    for (std::size_t index = 0; index < loops.size(); ++index) {
        areas[index] = std::abs(svgnest::polygon_area(loops[index]));
    }

    for (std::size_t child = 0; child < loops.size(); ++child) {
        int bestParent = -1;
        double bestArea = std::numeric_limits<double>::max();
        if (loops[child].size() < 3) {
            continue;
        }
        for (std::size_t candidate = 0; candidate < loops.size(); ++candidate) {
            if (candidate == child || loops[candidate].size() < 3 || areas[candidate] <= areas[child]) {
                continue;
            }
            if (!point_in_or_on_loop(loops[candidate], loops[child].front())) {
                continue;
            }
            if (areas[candidate] < bestArea) {
                bestArea = areas[candidate];
                bestParent = static_cast<int>(candidate);
            }
        }
        parents[child] = bestParent;
    }
    return parents;
}

std::vector<int> build_loop_depths(const std::vector<int> &parents) {
    std::vector<int> depths(parents.size(), 0);
    for (std::size_t index = 0; index < parents.size(); ++index) {
        int depth = 0;
        int current = parents[index];
        while (current >= 0) {
            ++depth;
            current = parents[static_cast<std::size_t>(current)];
        }
        depths[index] = depth;
    }
    return depths;
}

enum class RegionState {
    Outside,
    Boundary,
    Filled,
};

struct AxisAlignedRectangleBounds {
    double minX = 0.0;
    double maxX = 0.0;
    double minY = 0.0;
    double maxY = 0.0;
};

std::optional<AxisAlignedRectangleBounds> axis_aligned_rectangle_bounds(const svgnest::Loop &loop) {
    constexpr double kRectTolerance = 1e-9;
    if (loop.size() != 4) {
        return std::nullopt;
    }

    AxisAlignedRectangleBounds bounds;
    bounds.minX = loop.front().x;
    bounds.maxX = loop.front().x;
    bounds.minY = loop.front().y;
    bounds.maxY = loop.front().y;
    for (const auto &vertex : loop) {
        bounds.minX = std::min(bounds.minX, vertex.x);
        bounds.maxX = std::max(bounds.maxX, vertex.x);
        bounds.minY = std::min(bounds.minY, vertex.y);
        bounds.maxY = std::max(bounds.maxY, vertex.y);
    }
    if (bounds.maxX - bounds.minX <= kRectTolerance || bounds.maxY - bounds.minY <= kRectTolerance) {
        return std::nullopt;
    }

    for (std::size_t index = 0; index < loop.size(); ++index) {
        const auto &a = loop[index];
        const auto &b = loop[(index + 1) % loop.size()];
        const auto horizontal = std::abs(a.y - b.y) <= kRectTolerance;
        const auto vertical = std::abs(a.x - b.x) <= kRectTolerance;
        if (!horizontal && !vertical) {
            return std::nullopt;
        }
        if (!((std::abs(a.x - bounds.minX) <= kRectTolerance || std::abs(a.x - bounds.maxX) <= kRectTolerance) &&
              (std::abs(a.y - bounds.minY) <= kRectTolerance || std::abs(a.y - bounds.maxY) <= kRectTolerance))) {
            return std::nullopt;
        }
    }

    return bounds;
}

std::optional<AxisAlignedRectangleBounds> axis_aligned_rectangle_bounds(const svgnest::Nfp &loops) {
    if (loops.size() != 1) {
        return std::nullopt;
    }
    return axis_aligned_rectangle_bounds(loops.front());
}

RegionState classify_axis_aligned_rectangle(const AxisAlignedRectangleBounds &bounds, const svgnest::Point &point) {
    constexpr double kRectTolerance = 1e-9;
    if (point.x < bounds.minX - kRectTolerance || point.x > bounds.maxX + kRectTolerance ||
        point.y < bounds.minY - kRectTolerance || point.y > bounds.maxY + kRectTolerance) {
        return RegionState::Outside;
    }
    if (std::abs(point.x - bounds.minX) <= kRectTolerance || std::abs(point.x - bounds.maxX) <= kRectTolerance ||
        std::abs(point.y - bounds.minY) <= kRectTolerance || std::abs(point.y - bounds.maxY) <= kRectTolerance) {
        return RegionState::Boundary;
    }
    return RegionState::Filled;
}

RegionState point_in_region(const svgnest::Nfp &loops, const svgnest::Point &point) {
    if (loops.empty()) {
        return RegionState::Outside;
    }

    if (loops.size() == 1) {
        const auto &loop = loops.front();
        if (loop.size() < 3) {
            return RegionState::Outside;
        }
        if (svgnest::point_in_polygon(point, loop)) {
            return RegionState::Filled;
        }
        for (std::size_t index = 0; index < loop.size(); ++index) {
            if (svgnest::point_on_segment(point, loop[index], loop[(index + 1) % loop.size()])) {
                return RegionState::Boundary;
            }
        }
        return RegionState::Outside;
    }

    for (const auto &loop : loops) {
        if (!loop.empty() && point_in_or_on_loop(loop, point) && !svgnest::point_in_polygon(point, loop)) {
            return RegionState::Boundary;
        }
    }

    const auto parents = build_loop_parents(loops);
    const auto depths = build_loop_depths(parents);
    int owner = -1;
    double smallestArea = std::numeric_limits<double>::max();
    for (std::size_t index = 0; index < loops.size(); ++index) {
        if (loops[index].size() < 3 || !svgnest::point_in_polygon(point, loops[index])) {
            continue;
        }
        const auto area = std::abs(svgnest::polygon_area(loops[index]));
        if (area < smallestArea) {
            smallestArea = area;
            owner = static_cast<int>(index);
        }
    }

    if (owner < 0) {
        return RegionState::Outside;
    }
    return (depths[static_cast<std::size_t>(owner)] % 2) == 0 ? RegionState::Filled : RegionState::Outside;
}

bool point_fills_region(const svgnest::Nfp &loops, const svgnest::Point &point) {
    if (loops.empty()) {
        return false;
    }

    if (loops.size() == 1) {
        const auto &loop = loops.front();
        if (loop.size() < 3) {
            return false;
        }
        return svgnest::point_in_polygon(point, loop);
    }

    const auto parents = build_loop_parents(loops);
    const auto depths = build_loop_depths(parents);
    int owner = -1;
    double smallestArea = std::numeric_limits<double>::max();
    for (std::size_t index = 0; index < loops.size(); ++index) {
        if (loops[index].size() < 3 || !svgnest::point_in_polygon(point, loops[index])) {
            continue;
        }
        const auto area = std::abs(svgnest::polygon_area(loops[index]));
        if (area < smallestArea) {
            smallestArea = area;
            owner = static_cast<int>(index);
        }
    }

    return owner >= 0 && (depths[static_cast<std::size_t>(owner)] % 2) == 0;
}

bool add_unique_reference_point(std::vector<svgnest::Point> &points, const svgnest::Point &candidate) {
    for (const auto &existing : points) {
        if (std::abs(existing.x - candidate.x) <= 1e-6 && std::abs(existing.y - candidate.y) <= 1e-6) {
            return false;
        }
    }
    points.push_back(candidate);
    return true;
}

bool segment_bounds_overlap(
    const svgnest::Point &a,
    const svgnest::Point &b,
    const svgnest::Point &c,
    const svgnest::Point &d) {
    constexpr double kBoundsTolerance = 1e-6;
    const auto abMinX = std::min(a.x, b.x);
    const auto abMaxX = std::max(a.x, b.x);
    const auto abMinY = std::min(a.y, b.y);
    const auto abMaxY = std::max(a.y, b.y);
    const auto cdMinX = std::min(c.x, d.x);
    const auto cdMaxX = std::max(c.x, d.x);
    const auto cdMinY = std::min(c.y, d.y);
    const auto cdMaxY = std::max(c.y, d.y);
    return abMaxX + kBoundsTolerance >= cdMinX && cdMaxX + kBoundsTolerance >= abMinX &&
        abMaxY + kBoundsTolerance >= cdMinY && cdMaxY + kBoundsTolerance >= abMinY;
}

svgnest::Nfp translate_nfp(const svgnest::Nfp &source, double dx, double dy) {
    svgnest::Nfp translated;
    translated.reserve(source.size());
    for (const auto &loop : source) {
        translated.push_back(svgnest::translate_loop(loop, dx, dy));
    }
    return translated;
}

svgnest::Nfp placement_clearance_nfp(
    const TaskContext &context,
    const PlacementRuntime &placement,
    const PartInstance &candidate,
    double candidateRotationDeg,
    NfpCacheManager &cache,
    double partGap) {
    const auto safeGap = partGap;
    return cache.get_or_create_clearance_nfp(context, placement, candidate, candidateRotationDeg, safeGap);
}

std::vector<contour::Point> allowed_region_candidate_points(
    const svgnest::Nfp &ifp,
    const std::vector<svgnest::Nfp> &forbiddenRegions,
    const svgnest::Loop &partLoop,
    CandidateEnumerationDiagnostics *diagnostics) {
    std::vector<svgnest::Point> referencePoints;
    if (partLoop.empty()) {
        return {};
    }

    const double refx = partLoop.front().x;
    const double refy = partLoop.front().y;
    const auto ifpRectangle = axis_aligned_rectangle_bounds(ifp);
    auto ifp_state = [&](const svgnest::Point &point) {
        if (ifpRectangle.has_value()) {
            return classify_axis_aligned_rectangle(*ifpRectangle, point);
        }
        return point_in_region(ifp, point);
    };
    auto forbidden_state = [&](const svgnest::Point &point, const svgnest::Nfp *knownBoundaryRegion = nullptr) {
        RegionState strongest = knownBoundaryRegion == nullptr ? RegionState::Outside : RegionState::Boundary;
        for (const auto &region : forbiddenRegions) {
            if (&region == knownBoundaryRegion) {
                continue;
            }
            if (point_fills_region(region, point)) {
                return RegionState::Filled;
            }
        }
        return strongest;
    };

    const auto ifpVertexStartedAt = std::chrono::steady_clock::now();
    std::size_t ifpVertexPoints = 0;
    for (const auto &loop : ifp) {
        for (const auto &point : loop) {
            ++ifpVertexPoints;
            if (forbidden_state(point) != RegionState::Filled) {
                add_unique_reference_point(referencePoints, point);
            }
        }
    }
    if (diagnostics != nullptr) {
        diagnostics->allowedIfpVertexDurationMs += elapsed_ms_since(ifpVertexStartedAt);
        diagnostics->allowedIfpVertexPoints += ifpVertexPoints;
    }

    const auto forbiddenVertexStartedAt = std::chrono::steady_clock::now();
    std::size_t forbiddenVertexPoints = 0;
    std::uint64_t forbiddenVertexIfpNs = 0;
    std::uint64_t forbiddenVertexForbiddenStateNs = 0;
    for (const auto &region : forbiddenRegions) {
        for (const auto &loop : region) {
            for (const auto &point : loop) {
                ++forbiddenVertexPoints;
                const auto ifpCheckStartedAt = std::chrono::steady_clock::now();
                const auto ifpState = ifp_state(point);
                forbiddenVertexIfpNs += elapsed_ns_since(ifpCheckStartedAt);
                if (ifpState == RegionState::Outside) {
                    continue;
                }
                const auto forbiddenStateStartedAt = std::chrono::steady_clock::now();
                const auto forbiddenState = forbidden_state(point, &region);
                forbiddenVertexForbiddenStateNs += elapsed_ns_since(forbiddenStateStartedAt);
                if (forbiddenState != RegionState::Filled) {
                    add_unique_reference_point(referencePoints, point);
                }
            }
        }
    }
    if (diagnostics != nullptr) {
        diagnostics->allowedForbiddenVertexDurationMs += elapsed_ms_since(forbiddenVertexStartedAt);
        diagnostics->allowedForbiddenVertexIfpDurationMs += static_cast<std::size_t>(forbiddenVertexIfpNs / 1000000ULL);
        diagnostics->allowedForbiddenVertexForbiddenStateDurationMs += static_cast<std::size_t>(forbiddenVertexForbiddenStateNs / 1000000ULL);
        diagnostics->allowedForbiddenVertexPoints += forbiddenVertexPoints;
    }

    const auto edgeIntersectionStartedAt = std::chrono::steady_clock::now();
    std::size_t edgeIntersectionPairs = 0;
    std::size_t edgeIntersectionBoundsSkipped = 0;
    std::size_t edgeIntersections = 0;
    for (const auto &ifpLoop : ifp) {
        if (ifpLoop.size() < 2) {
            continue;
        }
        for (const auto &region : forbiddenRegions) {
            for (const auto &forbiddenLoop : region) {
                if (forbiddenLoop.size() < 2) {
                    continue;
                }
                for (std::size_t ifpIndex = 0; ifpIndex < ifpLoop.size(); ++ifpIndex) {
                    const auto &a = ifpLoop[ifpIndex];
                    const auto &b = ifpLoop[(ifpIndex + 1) % ifpLoop.size()];
                    for (std::size_t forbiddenIndex = 0; forbiddenIndex < forbiddenLoop.size(); ++forbiddenIndex) {
                        const auto &c = forbiddenLoop[forbiddenIndex];
                        const auto &d = forbiddenLoop[(forbiddenIndex + 1) % forbiddenLoop.size()];
                        ++edgeIntersectionPairs;
                        if (!segment_bounds_overlap(a, b, c, d)) {
                            ++edgeIntersectionBoundsSkipped;
                            continue;
                        }
                        const auto intersection = svgnest::line_intersect_point(a, b, c, d, false);
                        if (!intersection.has_value()) {
                            continue;
                        }
                        ++edgeIntersections;
                        if (ifp_state(*intersection) == RegionState::Outside || forbidden_state(*intersection, &region) == RegionState::Filled) {
                            continue;
                        }
                        add_unique_reference_point(referencePoints, *intersection);
                    }
                }
            }
        }
    }
    if (diagnostics != nullptr) {
        diagnostics->allowedEdgeIntersectionDurationMs += elapsed_ms_since(edgeIntersectionStartedAt);
        diagnostics->allowedEdgeIntersectionPairs += edgeIntersectionPairs;
        diagnostics->allowedEdgeIntersectionBoundsSkipped += edgeIntersectionBoundsSkipped;
        diagnostics->allowedEdgeIntersections += edgeIntersections;
    }

    std::vector<contour::Point> candidates;
    candidates.reserve(referencePoints.size());
    for (const auto &point : referencePoints) {
        candidates.push_back({point.x - refx, point.y - refy});
    }
    return candidates;
}

}  // namespace

Libnest2dBackendInfo libnest2d_backend_info() {
#if NESTING_WITH_LIBNEST2D
    return {true, "libnest2d"};
#else
    return {false, "libnest2d-adapter-fallback"};
#endif
}

Libnest2dBackendInfo LibNest2dEngine::backend_info() const {
    return libnest2d_backend_info();
}

std::vector<contour::Point> LibNest2dEngine::enumerate_sheet_candidates(
    const TaskContext &context,
    const SheetRuntime &sheet,
    const PartInstance &instance,
    double rotationDeg,
    NfpCacheManager &cache,
    CandidateEnumerationDiagnostics *diagnostics) const {
    if (diagnostics != nullptr) {
        ++diagnostics->calls;
    }
    const double sheetGap = effective_part_gap(sheet.spec, context.partGap);
    std::vector<contour::Point> candidates;
    const bool skipExactCandidates = should_skip_exact_sheet_candidates(context, sheet, instance);
    if (diagnostics != nullptr) {
        diagnostics->maxContourVertices = std::max(
            diagnostics->maxContourVertices,
            contour_vertex_count(context, instance.contour_id));
        if (skipExactCandidates) {
            ++diagnostics->skipExactCalls;
        } else {
            ++diagnostics->exactNfpCalls;
        }
    }
    const auto preprocessed = skipExactCandidates
        ? std::optional<PreprocessedContourCacheEntry>{}
        : cache.get_or_create_preprocessed_contour(context, instance.contour_id, rotationDeg);
    if (!skipExactCandidates && preprocessed.has_value() && !preprocessed->rotatedShape.outerContours.empty()) {
        const auto ifpStartedAt = std::chrono::steady_clock::now();
        const auto ifp = cache.get_or_create_sheet_ifp(context, sheet.spec, instance, rotationDeg);
        if (diagnostics != nullptr) {
            diagnostics->sheetIfpDurationMs += elapsed_ms_since(ifpStartedAt);
        }
        std::vector<svgnest::Nfp> forbiddenRegions;
        const auto forbiddenStartedAt = std::chrono::steady_clock::now();
        for (const auto &placement : sheet.placements) {
            if (diagnostics != nullptr) {
                ++diagnostics->placementsScanned;
            }
            if (placement.placedInsideHole) {
                continue;
            }
            const auto nfp = placement_clearance_nfp(context, placement, instance, rotationDeg, cache, sheetGap);
            if (!nfp.empty()) {
                forbiddenRegions.push_back(translate_nfp(nfp, placement.x, placement.y));
            }
        }
        if (diagnostics != nullptr) {
            diagnostics->forbiddenRegionDurationMs += elapsed_ms_since(forbiddenStartedAt);
            diagnostics->forbiddenRegions += forbiddenRegions.size();
        }
        const auto allowedStartedAt = std::chrono::steady_clock::now();
        candidates = allowed_region_candidate_points(ifp, forbiddenRegions, preprocessed->rotatedShape.outerContours.front(), diagnostics);
        if (diagnostics != nullptr) {
            diagnostics->allowedRegionDurationMs += elapsed_ms_since(allowedStartedAt);
            diagnostics->allowedRegionCandidates += candidates.size();
        }
    }

    const auto fallbackStartedAt = std::chrono::steady_clock::now();
    auto fallback = fallback_sheet_candidates(context, sheet, instance, sheetGap, diagnostics);
    if (diagnostics != nullptr) {
        diagnostics->fallbackDurationMs += elapsed_ms_since(fallbackStartedAt);
    }
    // NFP / pocket points still occupy the front of the list for interlocking,
    // but cartesian BL (next-row / beside-AABB) is reserved inside the cap so
    // complex-part NFP floods cannot drop the empty-region poses.
    const auto rawCandidateCount =
        candidates.size() + fallback.pockets.size() + fallback.cartesian.size();
    const auto finalizeStartedAt = std::chrono::steady_clock::now();
    auto finalized = merge_sheet_candidates_preserving_row_fill(
        std::move(candidates),
        std::move(fallback.pockets),
        std::move(fallback.cartesian),
        context.maxCandidatesPerSheet,
        diagnostics);
    if (diagnostics != nullptr) {
        diagnostics->finalizeDurationMs += elapsed_ms_since(finalizeStartedAt);
        diagnostics->rawCandidates += rawCandidateCount;
        diagnostics->finalCandidates += finalized.size();
        diagnostics->dedupedCandidates += rawCandidateCount > finalized.size() ? rawCandidateCount - finalized.size() : 0;
        diagnostics->maxFinalCandidates = std::max(diagnostics->maxFinalCandidates, finalized.size());
    }
    return finalized;
}

std::vector<contour::Point> LibNest2dEngine::enumerate_hole_candidates(
    const TaskContext &context,
    const PlacementRuntime &hostPlacement,
    std::size_t holeIndex,
    const Libnest2dRectRegion &region,
    const std::vector<PlacementRuntime> &siblings,
    const PartInstance &instance,
    double rotationDeg,
    NfpCacheManager &cache,
    double partGap) const {
    const double effectiveGap = partGap > 0.0 ? partGap : context.partGap;
    std::vector<contour::Point> candidates;
    const bool skipExactCandidates = should_skip_exact_hole_candidates(context, hostPlacement, instance);
    const auto preprocessed = skipExactCandidates
        ? std::optional<PreprocessedContourCacheEntry>{}
        : cache.get_or_create_preprocessed_contour(context, instance.contour_id, rotationDeg);
    if (!skipExactCandidates && preprocessed.has_value() && !preprocessed->rotatedShape.outerContours.empty()) {
        auto ifp = cache.get_or_create_hole_ifp(context, hostPlacement, holeIndex, instance, rotationDeg, effectiveGap);
        ifp = translate_nfp(ifp, hostPlacement.x, hostPlacement.y);
        std::vector<svgnest::Nfp> forbiddenRegions;
        for (const auto &placement : siblings) {
            const auto nfp = placement_clearance_nfp(context, placement, instance, rotationDeg, cache, effectiveGap);
            if (!nfp.empty()) {
                forbiddenRegions.push_back(translate_nfp(nfp, placement.x, placement.y));
            }
        }
        candidates = allowed_region_candidate_points(ifp, forbiddenRegions, preprocessed->rotatedShape.outerContours.front(), nullptr);
    }

    auto fallback = fallback_hole_candidates(region, siblings, instance, effectiveGap);
    candidates.insert(candidates.end(), fallback.begin(), fallback.end());
    return finalize_candidates(std::move(candidates));
}

}  // namespace nesting
