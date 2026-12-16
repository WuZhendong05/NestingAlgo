#pragma once

#include "domain/nesting_model.h"

#include <cstddef>
#include <string>
#include <vector>

namespace nesting {

class NfpCacheManager;

struct Libnest2dBackendInfo {
    bool available = false;
    std::string name;
};

struct Libnest2dRectRegion {
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;
};

struct CandidateEnumerationDiagnostics {
    std::size_t calls = 0;
    std::size_t sheetIfpDurationMs = 0;
    std::size_t forbiddenRegionDurationMs = 0;
    std::size_t allowedRegionDurationMs = 0;
    std::size_t allowedIfpVertexDurationMs = 0;
    std::size_t allowedForbiddenVertexDurationMs = 0;
    std::size_t allowedForbiddenVertexIfpDurationMs = 0;
    std::size_t allowedForbiddenVertexForbiddenStateDurationMs = 0;
    std::size_t allowedEdgeIntersectionDurationMs = 0;
    std::size_t fallbackDurationMs = 0;
    std::size_t fallbackAnchorSortDurationMs = 0;
    std::size_t fallbackCartesianDurationMs = 0;
    std::size_t finalizeDurationMs = 0;
    std::size_t placementsScanned = 0;
    std::size_t forbiddenRegions = 0;
    std::size_t allowedRegionCandidates = 0;
    std::size_t allowedIfpVertexPoints = 0;
    std::size_t allowedForbiddenVertexPoints = 0;
    std::size_t allowedEdgeIntersectionPairs = 0;
    std::size_t allowedEdgeIntersectionBoundsSkipped = 0;
    std::size_t allowedEdgeIntersections = 0;
    std::size_t fallbackXAnchors = 0;
    std::size_t fallbackYAnchors = 0;
    std::size_t fallbackCartesianCandidates = 0;
    std::size_t rawCandidates = 0;
    std::size_t finalCandidates = 0;
    std::size_t dedupedCandidates = 0;
    std::size_t maxFallbackCartesianCandidates = 0;
    std::size_t maxFinalCandidates = 0;
    std::size_t skipExactCalls = 0;
    std::size_t exactNfpCalls = 0;
    std::size_t maxContourVertices = 0;
    std::size_t reservedCartesianPoints = 0;
    std::size_t truncatedDropped = 0;
};

Libnest2dBackendInfo libnest2d_backend_info();

class LibNest2dEngine {
public:
    Libnest2dBackendInfo backend_info() const;
    std::vector<contour::Point> enumerate_sheet_candidates(
        const TaskContext &context,
        const SheetRuntime &sheet,
        const PartInstance &instance,
        double rotationDeg,
        NfpCacheManager &cache,
        CandidateEnumerationDiagnostics *diagnostics = nullptr) const;
    std::vector<contour::Point> enumerate_hole_candidates(
        const TaskContext &context,
        const PlacementRuntime &hostPlacement,
        std::size_t holeIndex,
        const Libnest2dRectRegion &region,
        const std::vector<PlacementRuntime> &siblings,
        const PartInstance &instance,
        double rotationDeg,
        NfpCacheManager &cache,
        double partGap = 0.0) const;
};

}  // namespace nesting
