#include "result_assembler.h"
#include "sheet_artifact_export.h"
#include "svg_preview.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <ctime>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "../common/logging.h"

namespace projection
{
  using namespace nesting;

  namespace
  {

    const std::string& placement_sort_key(const PlacementRuntime& placement)
    {
      return placement.instanceId.empty() ? placement.placementId : placement.instanceId;
    }

    std::string generate_sheet_no(int index)
    {
      auto    now       = std::chrono::system_clock::now();
      auto    in_time_t = std::chrono::system_clock::to_time_t(now);
      std::tm bt{};
#if defined(_MSC_VER)
      localtime_s(&bt, &in_time_t);
#else
      localtime_r(&in_time_t, &bt);
#endif
      std::ostringstream ss;
      ss << "PB" << std::put_time(&bt, "%y%m%d");

      auto duration = now.time_since_epoch();
      auto nanos =
          std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count() % 1000000000;
      ss << std::setw(9) << std::setfill('0') << (nanos + index);
      return ss.str();
    }

    double normalize_nonnegative(double value) { return value < 0.0 ? 0.0 : value; }

    using Json = nlohmann::ordered_json;

    std::vector<contour::Point> closed_loop(const std::vector<contour::Point>& loop)
    {
      if (loop.empty()) {
        return {};
      }
      std::vector<contour::Point> closed = loop;
      if (closed.front().x != closed.back().x || closed.front().y != closed.back().y) {
        closed.push_back(closed.front());
      }
      return closed;
    }

    std::vector<std::string>
    sorted_keys(const std::unordered_map<std::string, FailureDetail>& details)
    {
      std::vector<std::string> keys;
      keys.reserve(details.size());
      for (const auto& entry : details) {
        keys.push_back(entry.first);
      }
      std::sort(keys.begin(), keys.end());
      return keys;
    }

    contour::Point rotate_point(const contour::Point& point, double rotationDeg)
    {
      const auto radians = normalize_rotation(rotationDeg) * 3.14159265358979323846 / 180.0;
      const auto cosine  = std::cos(radians);
      const auto sine    = std::sin(radians);
      return {point.x * cosine - point.y * sine, point.x * sine + point.y * cosine};
    }

    std::pair<double, double> contour_min_after_rotation(const ContourGeometry& geometry,
                                                         double                 rotationDeg)
    {
      double minX = std::numeric_limits<double>::max();
      double minY = std::numeric_limits<double>::max();
      for (const auto& loop : geometry.outerContours) {
        for (const auto& point : loop) {
          const auto rotated = rotate_point(point, rotationDeg);
          minX               = std::min(minX, rotated.x);
          minY               = std::min(minY, rotated.y);
        }
      }
      if (minX == std::numeric_limits<double>::max()) {
        return {0.0, 0.0};
      }
      return {minX, minY};
    }

    std::pair<double, double>
    contour_local_min_after_rotation(const ContourGeometry& geometry, double rotationDeg)
    {
      double sourceMinX = std::numeric_limits<double>::max();
      double sourceMinY = std::numeric_limits<double>::max();
      for (const auto& loop : geometry.outerContours) {
        for (const auto& point : loop) {
          sourceMinX = std::min(sourceMinX, point.x);
          sourceMinY = std::min(sourceMinY, point.y);
        }
      }
      if (sourceMinX == std::numeric_limits<double>::max()) {
        return {0.0, 0.0};
      }

      double minX = std::numeric_limits<double>::max();
      double minY = std::numeric_limits<double>::max();
      for (const auto& loop : geometry.outerContours) {
        for (const auto& point : loop) {
          const auto rotated = rotate_point({point.x - sourceMinX, point.y - sourceMinY}, rotationDeg);
          minX               = std::min(minX, rotated.x);
          minY               = std::min(minY, rotated.y);
        }
      }
      return {minX, minY};
    }

    std::pair<double, double> rotated_geometry_dimensions(const ContourGeometry& geometry,
                                                          double                 rotationDeg)
    {
      double minX = std::numeric_limits<double>::max();
      double minY = std::numeric_limits<double>::max();
      double maxX = std::numeric_limits<double>::lowest();
      double maxY = std::numeric_limits<double>::lowest();
      for (const auto& loop : geometry.outerContours) {
        for (const auto& point : loop) {
          const auto rotated = rotate_point(point, rotationDeg);
          minX               = std::min(minX, rotated.x);
          minY               = std::min(minY, rotated.y);
          maxX               = std::max(maxX, rotated.x);
          maxY               = std::max(maxY, rotated.y);
        }
      }
      if (minX == std::numeric_limits<double>::max()) {
        return {0.0, 0.0};
      }
      return {std::max(0.0, maxX - minX), std::max(0.0, maxY - minY)};
    }

    const SheetSpec* find_sheet_spec_for_result(const TaskContext& context,
                                                const SheetResult& sheet)
    {
      for (const auto& spec : context.sheetSpecs) {
        if (spec.sheetId == sheet.sheetId) {
          return &spec;
        }
      }
      for (const auto& spec : context.sheetSpecs) {
        if (spec.sizeType == sheet.sizeType && std::abs(spec.width - sheet.width) <= 1e-9 &&
            std::abs(spec.height - sheet.height) <= 1e-9 &&
            std::abs(spec.thickness - sheet.thickness) <= 1e-9) {
          return &spec;
        }
      }
      return nullptr;
    }

    std::pair<double, double> sheet_layout_dimensions(const TaskContext& context,
                                                      const SheetResult& sheet)
    {
      double minX = std::numeric_limits<double>::max();
      double minY = std::numeric_limits<double>::max();
      double maxX = std::numeric_limits<double>::lowest();
      double maxY = std::numeric_limits<double>::lowest();
      for (const auto& part : sheet.parts) {
        const auto geometryIt = context.contourRecords.find(part.contour_id);
        if (geometryIt == context.contourRecords.end()) {
          continue;
        }
        const auto [rotW, rotH] =
            rotated_geometry_dimensions(geometryIt->second, part.front.rotation);
        const auto [rotMinX, rotMinY] =
            contour_local_min_after_rotation(geometryIt->second, part.front.rotation);
        const auto x = part.front.x + rotMinX;
        const auto y = part.front.y + rotMinY;
        minX         = std::min(minX, x);
        minY         = std::min(minY, y);
        maxX         = std::max(maxX, x + rotW);
        maxY         = std::max(maxY, y + rotH);
      }
      if (minX == std::numeric_limits<double>::max()) {
        return {0.0, 0.0};
      }
      return {std::max(0.0, maxX - minX), std::max(0.0, maxY - minY)};
    }

    Json serialize_semantic_loop(const std::vector<contour::Point>& loop)
    {
      Json primitive = Json::array();
      primitive.push_back("P");
      primitive.push_back(1);

      Json points = Json::array();
      if (!loop.empty()) {
        const bool isClosed =
            loop.size() > 1 && loop.front().x == loop.back().x && loop.front().y == loop.back().y;
        const std::size_t pointLimit = isClosed ? loop.size() - 1 : loop.size();
        for (std::size_t index = 0; index < pointLimit; ++index) {
          points.push_back(loop[index].x);
          points.push_back(loop[index].y);
        }
      }
      primitive.push_back(std::move(points));
      return primitive;
    }

    Json build_semantic_contour_geometry(const ContourDefinition& definition)
    {
      if (definition.geometry.is_object()) {
        return definition.geometry;
      }
      Json geometry  = Json::object();
      geometry["v"]  = 1;
      geometry["q"]  = 3;
      geometry["qa"] = 3;

      Json rings     = Json::array();
      if (!definition.outerContour.empty()) {
        Json outerRing = Json::array();
        outerRing.push_back(0);
        Json primitives = Json::array();
        primitives.push_back(serialize_semantic_loop(definition.outerContour));
        outerRing.push_back(std::move(primitives));
        rings.push_back(std::move(outerRing));
      }
      for (const auto& hole : definition.holes) {
        Json holeRing = Json::array();
        holeRing.push_back(1);
        Json primitives = Json::array();
        primitives.push_back(serialize_semantic_loop(hole));
        holeRing.push_back(std::move(primitives));
        rings.push_back(std::move(holeRing));
      }

      geometry["r"] = std::move(rings);
      return geometry;
    }

    const OrderContext* find_order_context(const TaskContext& context,
                                           const std::string& morderNo)
    {
      const auto orderIt =
          std::find_if(context.orderContexts.begin(), context.orderContexts.end(),
                       [&](const OrderContext& order) { return order.morder_no == morderNo; });
      return orderIt == context.orderContexts.end() ? nullptr : &*orderIt;
    }

    double normalize_result_rotation(double rotationDeg)
    {
      double normalized = normalize_rotation(rotationDeg);
      if (normalized == 180.0 && rotationDeg < 0.0) {
        return -180.0;
      }
      if (normalized > 180.0) {
        normalized -= 360.0;
      }
      return normalized;
    }

    contour::Point rotated_blank_allowance(const BlankAllowance& allowance, double rotationDeg)
    {
      return rotate_point({allowance.x, allowance.y}, rotationDeg);
    }

    void apply_front_margin_offset_for_result(const TaskContext& context, SheetResult& sheet)
    {
      for (auto& part : sheet.parts) {
        const auto* order = find_order_context(context, part.morder_no);
        if (order == nullptr) {
          continue;
        }
        const auto offset = rotated_blank_allowance(order->blankAllowance, part.front.rotation);
        part.front.x -= offset.x;
        part.front.y -= offset.y;
      }
    }

    void normalize_result_rotations(SheetResult& sheet)
    {
      for (auto& part : sheet.parts) {
        part.front.rotation = normalize_result_rotation(part.front.rotation);
        part.back.rotation  = normalize_result_rotation(part.back.rotation);
      }
    }

  }  // namespace

  BusinessResult assemble_result(const TaskContext& context, const PlacementPlan& plan,
                                 double nestingDurationSeconds, int trimmingApplied)
  {
    BusinessResult result;
    result.taskId          = context.taskId;
    result.taskStatus      = "SUCCESS";
    result.trimmingApplied = trimmingApplied ? 1 : 0;
    result.nestingDuration = nestingDurationSeconds;
    result.partGap         = context.partGap;
    bool partGapResolved   = false;
    for (const auto& sheet : plan.sheets) {
      if (!sheet.placements.empty()) {
        result.partGap  = effective_part_gap(sheet.spec, context.partGap);
        partGapResolved = true;
        break;
      }
    }
    if (!partGapResolved && !context.sheetSpecs.empty()) {
      result.partGap = effective_part_gap(context.sheetSpecs.front(), context.partGap);
    }

    for (const auto& order : context.orderContexts) {
      result.totalPartsInput += static_cast<std::size_t>(std::max(order.quantity, 0));
    }

    result.failureDetails = context.failureDetails;
    result.failedMorders  = sorted_keys(result.failureDetails);

    std::unordered_map<std::string, int> sortCounters;
    double                               totalGrossArea = 0.0;
    double                               totalNetArea   = 0.0;
    double                               totalSheetArea = 0.0;

    std::vector<SheetRuntime>            sheets         = plan.sheets;
    std::sort(sheets.begin(), sheets.end(), [](const SheetRuntime& lhs, const SheetRuntime& rhs) {
      return lhs.seqNo < rhs.seqNo;
    });

    std::unordered_map<std::string, std::vector<const PlacementRuntime*>> placementsByOrder;
    for (const auto& sheet : sheets) {
      for (const auto& placement : sheet.placements) {
        placementsByOrder[placement.morder_no].push_back(&placement);
      }
    }
    for (auto& [morderNo, placements] : placementsByOrder) {
      std::sort(placements.begin(), placements.end(),
                [](const PlacementRuntime* lhs, const PlacementRuntime* rhs) {
                  if (lhs->sheetSeqNo != rhs->sheetSeqNo) {
                    return lhs->sheetSeqNo < rhs->sheetSeqNo;
                  }
                  if (lhs->y != rhs->y) {
                    return lhs->y < rhs->y;
                  }
                  return lhs->x < rhs->x;
                });
      for (std::size_t index = 0; index < placements.size(); ++index) {
        sortCounters[placement_sort_key(*placements[index])] = static_cast<int>(index + 1);
      }
    }

    std::size_t tailSheetIndex = sheets.size();
    for (std::size_t index = sheets.size(); index-- > 0;) {
      if (!sheets[index].placements.empty()) {
        tailSheetIndex = index;
        break;
      }
    }

    std::size_t sheetIndex = 0;
    for (std::size_t planIndex = 0; planIndex < sheets.size(); ++planIndex) {
      auto& sheet = sheets[planIndex];
      if (sheet.placements.empty()) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("empty_sheet_skipped")},
            {"taskId", common::json_string(context.taskId)},
            {"sheetId", common::json_string(sheet.sheetId)},
            {"seqNo", common::json_value(sheet.seqNo)});
        continue;
      }
      // Tail-sheet trimming shrinks spec.width/height in the nesting plan. Keep
      // those cut sizes when assembling; overwriting them with the original
      // request dimensions would make the HTTP result look untrimmed.
      const bool preserveTrimmedSize = result.trimmingApplied != 0 && planIndex == tailSheetIndex;
      // Authoritatively normalize sheet.spec against context.sheetSpecs so that
      // downstream reads (sheetResult fields, back.y = height - front.y, area)
      // use the authoritative input dimensions rather than the values parsed
      // from nesting_worker's old-format JSON output (see parse_sheet_runtime
      // width/height/thickness fallback).
      // Match priority: sheetId (exact) > sizeType+dimensions > sizeType (first match)
      bool normalized = false;
      // Pass 1: match by sheetId (exact)
      for (const auto& inputSpec : context.sheetSpecs) {
        if (!inputSpec.sheetId.empty() && inputSpec.sheetId == sheet.spec.sheetId) {
          if (!preserveTrimmedSize) {
            sheet.spec.width  = inputSpec.width;
            sheet.spec.height = inputSpec.height;
          }
          sheet.spec.thickness    = inputSpec.thickness;
          sheet.spec.material     = inputSpec.material;
          sheet.spec.marginTop    = inputSpec.marginTop;
          sheet.spec.marginBottom = inputSpec.marginBottom;
          sheet.spec.marginLeft   = inputSpec.marginLeft;
          sheet.spec.marginRight  = inputSpec.marginRight;
          normalized = true;
          break;
        }
      }
      // Pass 2: match by sizeType + dimensions (when sheetId not found in specs)
      if (!normalized) {
        for (const auto& inputSpec : context.sheetSpecs) {
          if (inputSpec.sizeType == sheet.spec.sizeType &&
              std::abs(inputSpec.width - sheet.spec.width) <= 1e-9 &&
              std::abs(inputSpec.height - sheet.spec.height) <= 1e-9 &&
              std::abs(inputSpec.thickness - sheet.spec.thickness) <= 1e-9) {
            sheet.spec.sheetId      = inputSpec.sheetId;
            sheet.spec.material     = inputSpec.material;
            sheet.spec.marginTop    = inputSpec.marginTop;
            sheet.spec.marginBottom = inputSpec.marginBottom;
            sheet.spec.marginLeft   = inputSpec.marginLeft;
            sheet.spec.marginRight  = inputSpec.marginRight;
            normalized = true;
            break;
          }
        }
      }
      // Pass 3: fallback by sizeType only (first match, legacy behavior)
      if (!normalized) {
        for (const auto& inputSpec : context.sheetSpecs) {
          if (inputSpec.sizeType == sheet.spec.sizeType) {
            sheet.spec.sheetId = inputSpec.sheetId;
            if (!preserveTrimmedSize) {
              sheet.spec.width  = inputSpec.width;
              sheet.spec.height = inputSpec.height;
            }
            sheet.spec.thickness    = inputSpec.thickness;
            sheet.spec.material     = inputSpec.material;
            sheet.spec.marginTop    = inputSpec.marginTop;
            sheet.spec.marginBottom = inputSpec.marginBottom;
            sheet.spec.marginLeft   = inputSpec.marginLeft;
            sheet.spec.marginRight  = inputSpec.marginRight;
            normalized = true;
            break;
          }
        }
      }
      SheetResult sheetResult;
      sheetResult.sheetId            = sheet.spec.sheetId;
      if (!normalized && sheetResult.sheetId.empty()) {
        // Fallback: sizeType not found in input specs; recover sheetId by
        // dimension match so the empty-sheetId recovery path still works.
        for (const auto& inputSpec : context.sheetSpecs) {
          if (inputSpec.sizeType == sheet.spec.sizeType &&
              std::abs(inputSpec.width - sheet.spec.width) <= 1e-9 &&
              std::abs(inputSpec.height - sheet.spec.height) <= 1e-9 &&
              std::abs(inputSpec.thickness - sheet.spec.thickness) <= 1e-9) {
            sheetResult.sheetId = inputSpec.sheetId;
            break;
          }
        }
      }
      sheetResult.sheetNo            = generate_sheet_no(static_cast<int>(sheetIndex++));
      sheetResult.sizeType           = sheet.spec.sizeType;
      sheetResult.materialCode       = sheet.spec.material;
      sheetResult.length             = sheet.spec.width;
      sheetResult.width              = sheet.spec.height;
      sheetResult.height             = sheet.spec.thickness;
      sheetResult.thickness          = sheet.spec.thickness;
      sheetResult.partCount          = sheet.placements.size();
      sheetResult.totalFrontToolList = sheet.totalFrontToolList;
      sheetResult.totalBackToolList  = sheet.totalBackToolList;

      double                               sheetProjectedAreaUsed   = 0.0;
      double                               sheetBoundingBoxAreaUsed = 0.0;
      std::vector<const PlacementRuntime*> topLevel;
      std::vector<const PlacementRuntime*> nested;
      for (const auto& placement : sheet.placements) {
        (placement.placedInsideHole ? nested : topLevel).push_back(&placement);
        const auto contourIt = context.contourRecords.find(placement.contour_id);
        const double projectedArea = contourIt != context.contourRecords.end()
                                         ? contourIt->second.outerArea
                                         : placement.area;
        const auto [boundingBoxWidth, boundingBoxHeight] =
            contourIt != context.contourRecords.end()
                ? rotated_geometry_dimensions(contourIt->second, placement.rotationDeg)
                : std::pair<double, double>{placement.rotatedWidth, placement.rotatedHeight};
        const double boundingBoxArea = boundingBoxWidth * boundingBoxHeight;
        totalGrossArea += projectedArea;
        totalNetArea += boundingBoxArea;
        sheetProjectedAreaUsed += projectedArea;
        sheetBoundingBoxAreaUsed += boundingBoxArea;
      }

      auto by_processing_order = [](const PlacementRuntime* lhs, const PlacementRuntime* rhs) {
        if (lhs->y != rhs->y) {
          return lhs->y < rhs->y;
        }
        if (lhs->x != rhs->x) {
          return lhs->x < rhs->x;
        }
        return placement_sort_key(*lhs) < placement_sort_key(*rhs);
      };
      std::sort(topLevel.begin(), topLevel.end(), by_processing_order);
      std::sort(nested.begin(), nested.end(), by_processing_order);

      int  initialProcessingSequence = 1;
      auto append_part        = [&](const PlacementRuntime& placement) {
        const auto contourIt = context.contourRecords.find(placement.contour_id);
        const auto [rotatedMinX, rotatedMinY] =
            contourIt != context.contourRecords.end()
                ? contour_local_min_after_rotation(contourIt->second, placement.rotationDeg)
                : std::pair<double, double>{0.0, 0.0};

        PartPlacement part;
        part.sheetNo             = sheetResult.sheetNo;
        part.morder_no           = placement.morder_no;
        part.sortnumber          = sortCounters[placement_sort_key(placement)];
        part.processing_sequence = initialProcessingSequence++;
        part.area                = contourIt != context.contourRecords.end()
                                       ? contourIt->second.outerArea
                                       : placement.area;
        const auto [boundingBoxWidth, boundingBoxHeight] =
            contourIt != context.contourRecords.end()
                ? rotated_geometry_dimensions(contourIt->second, placement.rotationDeg)
                : std::pair<double, double>{placement.rotatedWidth, placement.rotatedHeight};
        part.projectedArea       = boundingBoxWidth * boundingBoxHeight;
        part.contour_id          = placement.contour_id;
        part.frontToolList       = placement.frontToolList;
        part.backToolList        = placement.backToolList;
        part.blankAllowance      = placement.blankAllowance;
        part.front               = {
            placement.x - rotatedMinX,
            placement.y - rotatedMinY,
            placement.rotationDeg,
        };
        part.back = {
            part.front.x,
            sheet.spec.height - part.front.y,
            -placement.rotationDeg,
        };
        sheetResult.parts.push_back(std::move(part));
      };

      for (const auto* placement : topLevel) {
        append_part(*placement);
      }
      for (const auto* placement : nested) {
        append_part(*placement);
      }

      // Keep the API array and processingSequence aligned with SVG preview labels:
      // group nearby parts into rows, then number each row from left to right.
      struct PreviewSequenceEntry {
        PartPlacement part;
        double minX = 0.0;
        double minY = 0.0;
        double height = 1.0;
      };
      std::vector<PreviewSequenceEntry> previewSequenceEntries;
      previewSequenceEntries.reserve(sheetResult.parts.size());
      for (auto &part : sheetResult.parts) {
        double minX = part.front.x;
        double minY = part.front.y;
        double height = 1.0;
        const auto contourIt = context.contourRecords.find(part.contour_id);
        if (contourIt != context.contourRecords.end()) {
          const auto [rotatedMinX, rotatedMinY] =
              contour_local_min_after_rotation(contourIt->second, part.front.rotation);
          minX += rotatedMinX;
          minY += rotatedMinY;
          height = std::max(1.0, rotated_geometry_dimensions(contourIt->second, part.front.rotation).second);
        }
        previewSequenceEntries.push_back({std::move(part), minX, minY, height});
      }
      std::stable_sort(previewSequenceEntries.begin(), previewSequenceEntries.end(),
          [](const PreviewSequenceEntry &lhs, const PreviewSequenceEntry &rhs) {
            if (std::abs(lhs.minY - rhs.minY) > 1e-9) {
              return lhs.minY < rhs.minY;
            }
            if (std::abs(lhs.minX - rhs.minX) > 1e-9) {
              return lhs.minX < rhs.minX;
            }
            if (lhs.part.processing_sequence != rhs.part.processing_sequence) {
              return lhs.part.processing_sequence < rhs.part.processing_sequence;
            }
            if (lhs.part.sortnumber != rhs.part.sortnumber) {
              return lhs.part.sortnumber < rhs.part.sortnumber;
            }
            return lhs.part.morder_no < rhs.part.morder_no;
          });

      const double sheetShortest = std::max(1.0, std::min(sheetResult.length, sheetResult.width));
      int processingSequence = 1;
      for (std::size_t rowStart = 0; rowStart < previewSequenceEntries.size();) {
        std::size_t rowEnd = rowStart + 1;
        const double rowBaseY = previewSequenceEntries[rowStart].minY;
        double rowHeight = previewSequenceEntries[rowStart].height;
        while (rowEnd < previewSequenceEntries.size()) {
          const double entryHeight = previewSequenceEntries[rowEnd].height;
          const double rowTolerance = std::max(1.0, std::max(sheetShortest * 0.01, std::min(rowHeight, entryHeight) * 0.5));
          if (previewSequenceEntries[rowEnd].minY - rowBaseY > rowTolerance) {
            break;
          }
          rowHeight = std::max(rowHeight, entryHeight);
          ++rowEnd;
        }
        std::stable_sort(previewSequenceEntries.begin() + static_cast<std::ptrdiff_t>(rowStart),
            previewSequenceEntries.begin() + static_cast<std::ptrdiff_t>(rowEnd),
            [](const PreviewSequenceEntry &lhs, const PreviewSequenceEntry &rhs) {
              if (std::abs(lhs.minX - rhs.minX) > 1e-9) {
                return lhs.minX < rhs.minX;
              }
              if (std::abs(lhs.minY - rhs.minY) > 1e-9) {
                return lhs.minY < rhs.minY;
              }
              if (lhs.part.processing_sequence != rhs.part.processing_sequence) {
                return lhs.part.processing_sequence < rhs.part.processing_sequence;
              }
              if (lhs.part.sortnumber != rhs.part.sortnumber) {
                return lhs.part.sortnumber < rhs.part.sortnumber;
              }
              return lhs.part.morder_no < rhs.part.morder_no;
            });
        rowStart = rowEnd;
      }
      // See .agents/notes/single-sheet-processing-sequence.md. The first spatial
      // occurrence orders the groups; insertion order orders parts within each group.
      std::unordered_map<std::string, std::size_t> groupByOrder;
      std::vector<std::vector<PartPlacement *>> groups;
      for (auto &entry : previewSequenceEntries) {
        const auto [it, inserted] = groupByOrder.try_emplace(entry.part.morder_no, groups.size());
        if (inserted) {
          groups.emplace_back();
        }
        groups[it->second].push_back(&entry.part);
      }
      sheetResult.parts.clear();
      for (const auto &group : groups) {
        for (auto *part : group) {
          part->processing_sequence = processingSequence++;
          sheetResult.parts.push_back(std::move(*part));
        }
      }

      const auto sheetArea = sheet.spec.width * sheet.spec.height;
      totalSheetArea += sheetArea;
      sheetResult.utilization = sheetArea > 0.0
                                    ? normalize_nonnegative(sheetProjectedAreaUsed / sheetArea)
                                    : 0.0;
      sheetResult.packageUtilizationRate = sheetArea > 0.0
                                                ? normalize_nonnegative(sheetBoundingBoxAreaUsed / sheetArea)
                                                : 0.0;

      // Populate orderResults
      std::unordered_map<std::string, SheetOrderResult> orderResultsMap;
      for (const auto& part : sheetResult.parts) {
        auto& orderResult    = orderResultsMap[part.morder_no];
        orderResult.sheetNo  = sheetResult.sheetNo;
        orderResult.morderNo = part.morder_no;
        orderResult.quantity += 1;
        orderResult.area += part.area;
      }
      for (auto& entry : orderResultsMap) {
        sheetResult.orderResults.push_back(std::move(entry.second));
      }
      std::sort(sheetResult.orderResults.begin(), sheetResult.orderResults.end(),
                [](const SheetOrderResult& lhs, const SheetOrderResult& rhs) {
                  return lhs.morderNo < rhs.morderNo;
                });

      const auto  preview = build_sheet_preview_svg_pair(context, sheetResult);
      std::string artifactError;
      if (!export_sheet_artifacts(context, sheetResult, preview, &result.sheetArtifacts,
                                  &artifactError)) {
        throw std::runtime_error("sheet artifact export failed: " + artifactError);
      }
      apply_front_margin_offset_for_result(context, sheetResult);
      normalize_result_rotations(sheetResult);
      result.placedPartCount += sheetResult.parts.size();
      result.sheets.push_back(std::move(sheetResult));
    }

    result.utilization =
        totalSheetArea > 0.0 ? normalize_nonnegative(totalGrossArea / totalSheetArea) : 0.0;
    result.packageUtilizationRate =
        totalSheetArea > 0.0 ? normalize_nonnegative(totalNetArea / totalSheetArea) : 0.0;

    std::unordered_map<std::string, int> unplacedCounts;
    for (const auto& instance : plan.unplacedInstances) {
      ++unplacedCounts[instance.morder_no];
    }

    for (const auto& order : context.orderContexts) {
      const bool hasFailure = result.failureDetails.find(order.morder_no) != result.failureDetails.end();
      const bool hasUnplaced = unplacedCounts.find(order.morder_no) != unplacedCounts.end();

      if (!hasFailure && !hasUnplaced) {
        result.successfulMorders.push_back(order.morder_no);
        continue;
      }

      UnplacedPart unplaced;
      unplaced.morder_no      = order.morder_no;
      unplaced.model          = order.model;
      unplaced.contour_id     = order.contour_id;
      // 优先用 unplacedCounts（来自 placementPlan.unplacedInstances）
      // 其次用 failureDetails 中的原始数量
      unplaced.quantity       = hasUnplaced
                                    ? unplacedCounts[order.morder_no]
                                    : order.quantity;
      unplaced.frontToolList  = order.frontToolList;
      unplaced.backToolList   = order.backToolList;
      unplaced.blankAllowance = order.blankAllowance;
      // failureReason 优先取 failureDetails，如果没有则用通用原因
      if (hasFailure) {
        unplaced.failureReason = result.failureDetails.at(order.morder_no);
      } else {
        const FailureDetail incomplete{"PLACEMENT_INCOMPLETE", "not all instances were placed"};
        unplaced.failureReason = incomplete;
        // 同步写入 failureDetails，使 failedMorders 也能正确反映
        result.failureDetails.emplace(order.morder_no, incomplete);
      }
      result.unplacedPartCount += static_cast<std::size_t>(std::max(unplaced.quantity, 0));
      result.unplacedParts.push_back(std::move(unplaced));
    }

    // 重新派生 failedMorders（循环中可能向 failureDetails 新增了条目）
    result.failedMorders = sorted_keys(result.failureDetails);

    std::sort(result.successfulMorders.begin(), result.successfulMorders.end());
    result.successfulMorders.erase(
        std::unique(result.successfulMorders.begin(), result.successfulMorders.end()),
        result.successfulMorders.end());

    for (const auto& order : context.orderContexts) {
      const auto contourIt = context.contourRecords.find(order.contour_id);
      if (contourIt == context.contourRecords.end()) {
        continue;
      }
      const auto alreadyPresent = std::find_if(result.contours.begin(), result.contours.end(),
                                               [&](const ContourDefinition& definition) {
                                                 return definition.contour_id == order.contour_id;
                                               });
      if (alreadyPresent != result.contours.end()) {
        continue;
      }

      ContourDefinition definition;
      definition.contour_id  = order.contour_id;
      definition.morder_no   = order.morder_no;
      definition.model       = order.model;
      definition.boundingBox = contourIt->second.boundingBox;
      definition.geometry    = contourIt->second.geometry;
      if (!contourIt->second.outerContours.empty()) {
        definition.outerContour = closed_loop(contourIt->second.outerContours.front());
      }
      for (const auto& hole : contourIt->second.holes) {
        definition.holes.push_back(closed_loop(hole));
      }
      definition.geometry = build_semantic_contour_geometry(definition);
      result.contours.push_back(std::move(definition));
    }

    // §13.3: Per-order precheck failures (TOOL_LIMIT_EXCEEDED, etc.) record to failedMorders but
    // the overall task only becomes FAILED when ALL orders failed (no successful placement at all).
    if (!result.failureDetails.empty() && result.successfulMorders.empty()) {
      result.taskStatus = "FAILED";
    }


    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
                     {"msg", common::json_string("nesting_result_assembled")},
                     {"taskId", common::json_string(context.taskId)},
                     {"status", common::json_string(result.taskStatus)},
                     {"sheetCount", common::json_value(result.sheets.size())},
                     {"placed", common::json_value(result.placedPartCount)},
                     {"unplaced", common::json_value(result.unplacedPartCount)});

    return result;
  }

}  // namespace projection
