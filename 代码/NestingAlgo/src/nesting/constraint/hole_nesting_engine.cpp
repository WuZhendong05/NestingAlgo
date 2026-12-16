#include "hole_nesting_engine.h"

#include "solver/libnest2d_engine.h"
#include "placement_geometry.h"
#include "geometry/svgnest_preprocessor.h"
#include "../../common/logging.h"

#include <algorithm>
#include <deque>
#include <unordered_set>

namespace nesting {

namespace {

constexpr std::size_t kMaxHoleNestingHostVertices = 2048;
constexpr std::size_t kMaxHoleNestingHoleCount = 32;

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

std::vector<std::string> merged_board_tools(const SheetRuntime &sheet, const PlacementRuntime &candidate) {
    std::vector<std::string> merged = sheet.totalFrontToolList;
    merged.insert(merged.end(), sheet.totalBackToolList.begin(), sheet.totalBackToolList.end());
    merged.insert(merged.end(), candidate.frontToolList.begin(), candidate.frontToolList.end());
    merged.insert(merged.end(), candidate.backToolList.begin(), candidate.backToolList.end());
    std::sort(merged.begin(), merged.end());
    merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
    return merged;
}

bool min_sheet_count_ok(
    const TaskContext &context,
    const SheetRuntime & /*sheet*/,
    const PlacementRuntime &candidate) {
    // Same policy as placement_engine::can_still_reach_min_sheet_count: do not use
    // AABB-estimated minSheetCount to force spreading that blocks denser packing.
    return find_order(context, candidate.morder_no) != nullptr;
}

void update_sheet_totals(SheetRuntime &sheet, const PlacementRuntime &placement) {
    sheet.grossAreaUsed += placement.area;
    sheet.netAreaUsed += placement.netArea;
    sheet.totalFrontToolList.insert(sheet.totalFrontToolList.end(), placement.frontToolList.begin(), placement.frontToolList.end());
    sheet.totalBackToolList.insert(sheet.totalBackToolList.end(), placement.backToolList.begin(), placement.backToolList.end());
    std::sort(sheet.totalFrontToolList.begin(), sheet.totalFrontToolList.end());
    sheet.totalFrontToolList.erase(std::unique(sheet.totalFrontToolList.begin(), sheet.totalFrontToolList.end()), sheet.totalFrontToolList.end());
    std::sort(sheet.totalBackToolList.begin(), sheet.totalBackToolList.end());
    sheet.totalBackToolList.erase(std::unique(sheet.totalBackToolList.begin(), sheet.totalBackToolList.end()), sheet.totalBackToolList.end());
}

bool hole_bounds_valid_for_host(
    const SheetRuntime &sheet,
    const PlacementRuntime &hostPlacement,
    const SvgnestRectBounds &holeBounds) {
    const double usableMinX = sheet.spec.marginLeft;
    const double usableMinY = sheet.spec.marginBottom;
    const double usableMaxX = sheet.spec.width - sheet.spec.marginRight;
    const double usableMaxY = sheet.spec.height - sheet.spec.marginTop;
    const double hostMaxX = hostPlacement.x + hostPlacement.rotatedWidth;
    const double hostMaxY = hostPlacement.y + hostPlacement.rotatedHeight;

    return holeBounds.width > 0.0 &&
           holeBounds.height > 0.0 &&
           holeBounds.x >= hostPlacement.x &&
           holeBounds.y >= hostPlacement.y &&
           holeBounds.x + holeBounds.width <= hostMaxX &&
           holeBounds.y + holeBounds.height <= hostMaxY &&
           holeBounds.x >= usableMinX &&
           holeBounds.y >= usableMinY &&
           holeBounds.x + holeBounds.width <= usableMaxX &&
           holeBounds.y + holeBounds.height <= usableMaxY;
}

}  // namespace

void place_into_holes(
    TaskContext &context,
    SheetRuntime &sheet,
    const PlacementRuntime &hostPlacement,
    std::deque<PartInstance> &remaining,
    NfpCacheManager &cache,
    std::size_t depth) {
    if (!context.enableHoleNesting) {
        return;
    }
    if (depth > context.maxHoleNestingDepth) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
            {"msg", common::json_string("hole_depth_limit_exceeded")},
            {"taskId", common::json_string(context.taskId)},
            {"depth", common::json_value(depth)});
        return;
    }

    const auto contourIt = context.contourRecords.find(hostPlacement.contour_id);
    if (contourIt == context.contourRecords.end() || contourIt->second.holes.empty()) {
        return;
    }

    const auto &geometry = contourIt->second;
    const auto hostVertexCount = contour_vertex_count(geometry);
    if (hostVertexCount > kMaxHoleNestingHostVertices || geometry.holes.size() > kMaxHoleNestingHoleCount) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
            {"msg", common::json_string("hole_nesting_skipped_complex_host")},
            {"taskId", common::json_string(context.taskId)},
            {"sheetId", common::json_string(sheet.sheetId)},
            {"hostPlacementId", common::json_string(hostPlacement.placementId)},
            {"vertexCount", common::json_value(hostVertexCount)},
            {"holeCount", common::json_value(geometry.holes.size())},
            {"vertexLimit", common::json_value(kMaxHoleNestingHostVertices)},
            {"holeLimit", common::json_value(kMaxHoleNestingHoleCount)});
        return;
    }

    LibNest2dEngine libnestEngine;
    for (std::size_t holeIndex = 0; holeIndex < geometry.holes.size(); ++holeIndex) {
        const auto holeBounds = svgnest_transformed_hole_bounds(geometry, geometry.holes[holeIndex], hostPlacement);
        if (!hole_bounds_valid_for_host(sheet, hostPlacement, holeBounds)) {
            common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
                {"msg", common::json_string("hole_bounds_rejected")},
                {"taskId", common::json_string(context.taskId)},
                {"sheetId", common::json_string(sheet.sheetId)},
                {"hostPlacementId", common::json_string(hostPlacement.placementId)},
                {"holeIndex", common::json_value(holeIndex + 1)},
                {"holeX", common::json_value(holeBounds.x)},
                {"holeY", common::json_value(holeBounds.y)},
                {"holeWidth", common::json_value(holeBounds.width)},
                {"holeHeight", common::json_value(holeBounds.height)});
            continue;
        }
        if (std::min(holeBounds.width, holeBounds.height) < context.minHoleInscribedCircleDiameter) {
            continue;
        }

        const std::string holePath = hostPlacement.placementId + "#H" + std::to_string(holeIndex + 1);
        const double sheetGap = effective_part_gap(sheet.spec, context.partGap);
        bool placedSomething = true;
        while (placedSomething) {
            placedSomething = false;

            std::vector<PlacementRuntime> siblings;
            for (const auto &placement : sheet.placements) {
                if (placement.parentPlacementId == hostPlacement.placementId && placement.holePath == holePath) {
                    siblings.push_back(placement);
                }
            }

            for (auto it = remaining.begin(); it != remaining.end(); ++it) {
                const auto &instance = *it;
                const auto *order = find_order(context, instance.morder_no);
                if (order == nullptr) {
                    continue;
                }

                const auto preprocessed = cache.get_or_create_preprocessed_contour(context, instance.contour_id, 0.0);
                const auto fallbackDimensions = cache.get_or_create_preprocessed(
                    instance.contour_id,
                    instance.bboxWidth,
                    instance.bboxHeight,
                    0.0,
                    sheet.spec.sizeType);
                const auto rotatedWidth = preprocessed.has_value() ? preprocessed->rotatedWidth : fallbackDimensions.first;
                const auto rotatedHeight = preprocessed.has_value() ? preprocessed->rotatedHeight : fallbackDimensions.second;

                // Available interior size shrinks by 2*partGap (partGap on each side).
                const auto usableWidth = holeBounds.width - 2.0 * sheetGap;
                const auto usableHeight = holeBounds.height - 2.0 * sheetGap;
                if (rotatedWidth > usableWidth || rotatedHeight > usableHeight) {
                    continue;
                }

                const Libnest2dRectRegion holeRegion{holeBounds.x, holeBounds.y, holeBounds.width, holeBounds.height};
                for (const auto &candidatePoint : libnestEngine.enumerate_hole_candidates(context, hostPlacement, holeIndex, holeRegion, siblings, instance, 0.0, cache, sheetGap)) {
                    PlacementRuntime candidate;
                    candidate.placementId = instance.instanceId;
                    candidate.instanceId = instance.instanceId;
                    candidate.morder_no = instance.morder_no;
                    candidate.model = instance.model;
                    candidate.contour_id = instance.contour_id;
                    candidate.sheetId = sheet.sheetId;
                    candidate.sheetSeqNo = sheet.seqNo;
                    candidate.x = candidatePoint.x;
                    candidate.y = candidatePoint.y;
                    candidate.rotationDeg = 0.0;
                    candidate.rotatedWidth = rotatedWidth;
                    candidate.rotatedHeight = rotatedHeight;
                    candidate.area = instance.outerArea;
                    candidate.netArea = instance.netArea;
                    candidate.placedInsideHole = true;
                    candidate.parentPlacementId = hostPlacement.placementId;
                    candidate.holePath = holePath;
                    candidate.blankAllowance = instance.blankAllowance;
                    candidate.frontToolList = instance.frontToolList;
                    candidate.backToolList = instance.backToolList;

                    if (candidate.x + candidate.rotatedWidth > holeBounds.x + holeBounds.width ||
                        candidate.y + candidate.rotatedHeight > holeBounds.y + holeBounds.height) {
                        continue;
                    }
                    if (!placement_fits_host_hole(context, hostPlacement, holeIndex, candidate, sheetGap)) {
                        continue;
                    }

                    bool overlaps = false;
                    for (const auto &sibling : siblings) {
                        if (placements_overlap_geometry(context, candidate, sibling)) {
                            overlaps = true;
                            break;
                        }
                        if (!placements_satisfy_min_gap(context, candidate, sibling, sheetGap)) {
                            overlaps = true;
                            break;
                        }
                    }
                    if (overlaps) {
                        continue;
                    }

                    const auto boardTools = merged_board_tools(sheet, candidate);
                    if (boardTools.size() > context.maxToolMerge || !min_sheet_count_ok(context, sheet, candidate)) {
                        continue;
                    }

                    sheet.placements.push_back(candidate);
                    update_sheet_totals(sheet, candidate);
                    remaining.erase(it);
                    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                        {"msg", common::json_string("hole_part_placed")},
                        {"taskId", common::json_string(context.taskId)},
                        {"morder_no", common::json_string(candidate.morder_no)},
                        {"sheetId", common::json_string(sheet.sheetId)},
                        {"holePath", common::json_string(holePath)});
                    place_into_holes(context, sheet, candidate, remaining, cache, depth + 1);
                    placedSomething = true;
                    break;
                }

                if (placedSomething) {
                    break;
                }
            }
        }
    }
}

}  // namespace nesting
