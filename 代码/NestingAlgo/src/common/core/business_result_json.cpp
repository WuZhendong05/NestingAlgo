#include "business_result_json.h"

#include <algorithm>
#include <set>
#include <unordered_map>

namespace nesting {

using Json = nlohmann::ordered_json;

namespace {

template <typename Values, typename Serializer>
Json serialize_json_array(const Values &values, Serializer serializer) {
    Json array = Json::array();
    for (const auto &value : values) {
        array.push_back(serializer(value));
    }
    return array;
}

Json serialize_string_array(const std::vector<std::string> &values) {
    Json array = Json::array();
    for (const auto &value : values) {
        array.push_back(value);
    }
    return array;
}

Json serialize_blank_json(const BlankAllowance &ba) {
    return Json{{"x", ba.x}, {"y", ba.y}};
}

Json serialize_pose_json(const Pose2D &pose) {
    return Json{{"x", pose.x}, {"y", pose.y}, {"rotation", pose.rotation}};
}

Json serialize_failure_detail_json(const FailureDetail &detail) {
    return Json{{"errorId", detail.errorId}, {"message", detail.message}};
}

Json serialize_failure_details_json(const std::unordered_map<std::string, FailureDetail> &details) {
    std::vector<std::string> keys;
    keys.reserve(details.size());
    for (const auto &entry : details) {
        keys.push_back(entry.first);
    }
    std::sort(keys.begin(), keys.end());

    Json json = Json::object();
    for (const auto &key : keys) {
        json[key] = serialize_failure_detail_json(details.at(key));
    }
    return json;
}

std::string resolve_contour_display_id(
    const std::string &contour_id,
    const std::unordered_map<std::string, std::string> &contour_aliases) {
    const auto it = contour_aliases.find(contour_id);
    if (it != contour_aliases.end()) {
        return it->second;
    }
    return contour_id;
}

Json serialize_part_json(
    const PartPlacement &part,
    const std::unordered_map<std::string, std::string> &contour_aliases) {
    return Json{{"sheetNo", part.sheetNo},
        {"morderNo", part.morder_no},
        {"sortNumber", part.sortnumber},
        {"processingSequence", part.processing_sequence},
        {"area", part.area},
        {"projectedArea", part.projectedArea},
        {"contourId", resolve_contour_display_id(part.contour_id, contour_aliases)},
        {"marginX", part.blankAllowance.x},
        {"marginY", part.blankAllowance.y},
        {"frontToolList", serialize_string_array(part.frontToolList)},
        {"backToolList", serialize_string_array(part.backToolList)},
        {"front", serialize_pose_json(part.front)},
        {"back", serialize_pose_json(part.back)}};
}

Json serialize_sheet_order_result_json(const SheetOrderResult &orderResult) {
    return Json{{"sheetNo", orderResult.sheetNo},
        {"morderNo", orderResult.morderNo},
        {"quantity", orderResult.quantity},
        {"area", orderResult.area}};
}

Json serialize_sheet_json(
    const SheetResult &sheet,
    const std::unordered_map<std::string, std::string> &contour_aliases) {
    // Merge and deduplicate totalFrontToolList + totalBackToolList into pbTotalToolList
    std::set<std::string> merged_tools;
    for (const auto &tool : sheet.totalFrontToolList) {
        merged_tools.insert(tool);
    }
    for (const auto &tool : sheet.totalBackToolList) {
        merged_tools.insert(tool);
    }
    Json pb_total_tool_list = Json::array();
    for (const auto &tool : merged_tools) {
        pb_total_tool_list.push_back(tool);
    }

    return Json{{"sheetId", sheet.sheetId},
        {"sheetNo", sheet.sheetNo},
        {"sizeType", sheet.sizeType},
        {"materialCode", sheet.materialCode},
        {"length", sheet.length},
        {"width", sheet.width},
        {"height", sheet.height},
        {"thickness", sheet.thickness},
        {"utilization", sheet.utilization},
        {"packageUtilizationRate", sheet.packageUtilizationRate},
        {"partCount", sheet.partCount},
        {"panelFrontSvgFileKey", sheet.frontSvgFileKey},
        {"panelBackSvgFileKey", sheet.backSvgFileKey},
        {"panelFrontDxfFileKey", sheet.frontDxfFileKey},
        {"panelBackDxfFileKey", sheet.backDxfFileKey},
        {"pbTotalToolList", std::move(pb_total_tool_list)},
        {"parts", serialize_json_array(sheet.parts, [&](const PartPlacement &part) {
            return serialize_part_json(part, contour_aliases);
        })},
        {"orderResults", serialize_json_array(sheet.orderResults, [&](const SheetOrderResult &order_result) {
            return serialize_sheet_order_result_json(order_result);
        })}};
}

Json serialize_sheet_artifact_json(const SheetArtifactDescriptor &artifact) {
    return Json{{"sheetId", artifact.sheetId},
        {"sheetNo", artifact.sheetNo},
        {"side", artifact.side},
        {"format", artifact.format},
        {"localPath", artifact.localPath},
        {"contentType", artifact.contentType},
        {"fileKey", artifact.fileKey}};
}

Json serialize_unplaced_part_json(
    const UnplacedPart &part,
    const std::unordered_map<std::string, std::string> &contour_aliases) {
    std::set<std::string> unique_tools;
    for (const auto &tool : part.frontToolList) {
        unique_tools.insert(tool);
    }
    for (const auto &tool : part.backToolList) {
        unique_tools.insert(tool);
    }

    Json pb_tool_list = Json::array();
    for (const auto &tool : unique_tools) {
        pb_tool_list.push_back(tool);
    }

    return Json{{"morderNo", part.morder_no},
        {"materialSpecification", part.model},
        {"contourId", resolve_contour_display_id(part.contour_id, contour_aliases)},
        {"quantity", part.quantity},
        {"pbToolList", std::move(pb_tool_list)},
        {"marginX", part.blankAllowance.x},
        {"marginY", part.blankAllowance.y},
        {"failureReason", part.failureReason.message}};
}

Json serialize_contour_json(
    const ContourDefinition &contour_definition,
    const std::unordered_map<std::string, std::string> &contour_aliases) {
    auto serialize_semantic_loop = [](const std::vector<contour::Point> &loop) {
        Json primitive = Json::array();
        primitive.push_back("P");
        primitive.push_back(1);

        Json points = Json::array();
        if (!loop.empty()) {
            const bool is_closed = loop.size() > 1 && loop.front().x == loop.back().x && loop.front().y == loop.back().y;
            const std::size_t point_limit = is_closed ? loop.size() - 1 : loop.size();
            for (std::size_t index = 0; index < point_limit; ++index) {
                points.push_back(loop[index].x);
                points.push_back(loop[index].y);
            }
        }
        primitive.push_back(std::move(points));
        return primitive;
    };

    Json geometry = contour_definition.geometry;
    if (geometry.is_null() || !geometry.is_object()) {
        geometry = Json::object();
        geometry["v"] = 1;
        geometry["q"] = 3;
        geometry["qa"] = 3;

        Json rings = Json::array();
        if (!contour_definition.outerContour.empty()) {
            Json outer_ring = Json::array();
            outer_ring.push_back(0);
            Json primitives = Json::array();
            primitives.push_back(serialize_semantic_loop(contour_definition.outerContour));
            outer_ring.push_back(std::move(primitives));
            rings.push_back(std::move(outer_ring));
        }
        for (const auto &hole : contour_definition.holes) {
            Json hole_ring = Json::array();
            hole_ring.push_back(1);
            Json primitives = Json::array();
            primitives.push_back(serialize_semantic_loop(hole));
            hole_ring.push_back(std::move(primitives));
            rings.push_back(std::move(hole_ring));
        }
        geometry["r"] = std::move(rings);
    }

    return Json{{"morderNo", contour_definition.morder_no},
        {"materialSpecification", contour_definition.model},
        {"boundingBox", Json{{"width", contour_definition.boundingBox.width}, {"height", contour_definition.boundingBox.height}}},
        {"contourId", resolve_contour_display_id(contour_definition.contour_id, contour_aliases)},
        {"geometry", geometry}};
}

}  // namespace

std::string serialize_business_result_json(const BusinessResult &result, const PlacementPlan *plan) {
    std::unordered_map<std::string, std::string> contour_aliases;
    contour_aliases.reserve(result.contours.size());
    for (std::size_t index = 0; index < result.contours.size(); ++index) {
        contour_aliases[result.contours[index].contour_id] = std::to_string(index + 1);
    }

    Json json = Json::object();
    json["taskId"] = result.taskId;
    json["taskStatus"] = result.taskStatus;
    json["trimmingApplied"] = result.trimmingApplied;
    json["nestingDuration"] = result.nestingDuration;
    json["coordinateOrigin"] = result.coordinateOrigin;
    json["partGap"] = result.partGap;
    json["totalPartsInput"] = result.totalPartsInput;
    json["placedPartCount"] = result.placedPartCount;
    json["unplacedPartCount"] = result.unplacedPartCount;
    json["successfulMorders"] = serialize_string_array(result.successfulMorders);
    json["failedMorders"] = serialize_string_array(result.failedMorders);
    json["failureDetails"] = serialize_failure_details_json(result.failureDetails);
    if (result.taskFailureDetail.has_value()) {
        json["taskFailureDetail"] = serialize_failure_detail_json(*result.taskFailureDetail);
    }
    json["contours"] = serialize_json_array(result.contours, [&](const ContourDefinition &contour_definition) {
        return serialize_contour_json(contour_definition, contour_aliases);
    });
    json["unplacedParts"] = serialize_json_array(result.unplacedParts, [&](const UnplacedPart &part) {
        return serialize_unplaced_part_json(part, contour_aliases);
    });
    json["sheets"] = serialize_json_array(result.sheets, [&](const SheetResult &sheet) {
        return serialize_sheet_json(sheet, contour_aliases);
    });
    if (!result.sheetArtifacts.empty()) {
        json["_sheetArtifacts"] = serialize_json_array(result.sheetArtifacts, [&](const SheetArtifactDescriptor &artifact) {
            return serialize_sheet_artifact_json(artifact);
        });
    }
    if (plan != nullptr) {
        Json planJson = Json::object();
        Json planSheets = Json::array();
        for (const auto &sheet : plan->sheets) {
            Json s = Json::object();
            s["sheetId"] = sheet.sheetId;
            s["seqNo"] = sheet.seqNo;
            s["sizeType"] = sheet.spec.sizeType;
            s["spec"] = Json{
                {"sheetId", sheet.spec.sheetId},
                {"sizeType", sheet.spec.sizeType},
                {"utilization", sheet.spec.utilization},
                {"tailSheetUtilization", sheet.spec.tailSheetUtilization},
                {"partSpacing", sheet.spec.partSpacing},
                {"width", sheet.spec.width},
                {"height", sheet.spec.height},
                {"thickness", sheet.spec.thickness},
                {"material", sheet.spec.material},
                {"marginTop", sheet.spec.marginTop},
                {"marginBottom", sheet.spec.marginBottom},
                {"marginLeft", sheet.spec.marginLeft},
                {"marginRight", sheet.spec.marginRight},
            };
            Json placements = Json::array();
            for (const auto &p : sheet.placements) {
                placements.push_back(Json{
                    {"placementId", p.placementId},
                    {"instanceId", p.instanceId},
                    {"morderNo", p.morder_no},
                    {"morder_no", p.morder_no},
                    {"model", p.model},
                    {"contour_id", p.contour_id},
                    {"sheetId", p.sheetId},
                    {"sheetSeqNo", p.sheetSeqNo},
                    {"x", p.x},
                    {"y", p.y},
                    {"rotationDeg", p.rotationDeg},
                    {"rotatedWidth", p.rotatedWidth},
                    {"rotatedHeight", p.rotatedHeight},
                    {"area", p.area},
                    {"netArea", p.netArea},
                    {"placedInsideHole", p.placedInsideHole},
                    {"parentPlacementId", p.parentPlacementId},
                    {"holePath", p.holePath},
                    {"blankAllowance", serialize_blank_json(p.blankAllowance)},
                    {"frontToolList", serialize_string_array(p.frontToolList)},
                    {"backToolList", serialize_string_array(p.backToolList)},
                });
            }
            s["placements"] = std::move(placements);

            Json totalTools = Json::array();
            for (const auto &tool : sheet.totalFrontToolList) totalTools.push_back(tool);
            for (const auto &tool : sheet.totalBackToolList) {
                if (std::find(totalTools.begin(), totalTools.end(), tool) == totalTools.end())
                    totalTools.push_back(tool);
            }
            s["pbTotalToolList"] = std::move(totalTools);
            s["grossAreaUsed"] = sheet.grossAreaUsed;
            s["netAreaUsed"] = sheet.netAreaUsed;
            planSheets.push_back(std::move(s));
        }
        planJson["sheets"] = std::move(planSheets);

        Json unplacedArr = Json::array();
        for (const auto &inst : plan->unplacedInstances) {
            unplacedArr.push_back(Json{
                {"instanceId", inst.instanceId},
                {"morderNo", inst.morder_no},
                {"morder_no", inst.morder_no},
                {"model", inst.model},
                {"contour_id", inst.contour_id},
                {"instanceSeq", inst.instanceSeq},
                {"blankAllowance", serialize_blank_json(inst.blankAllowance)},
                {"frontToolList", serialize_string_array(inst.frontToolList)},
                {"backToolList", serialize_string_array(inst.backToolList)},
            });
        }
        planJson["unplacedInstances"] = std::move(unplacedArr);
        json["placementPlan"] = std::move(planJson);
    }
    return json.dump();
}

}  // namespace nesting
