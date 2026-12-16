#pragma once

#include "contour_geometry.h"
#include "contour_types.h"
#include "nesting_math.h"
#include "../../3rd/nlohmann/json.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nesting {

using BoundingBox = common::BoundingBox;
using ContourGeometry = common::ContourGeometry;

struct BlankAllowance {
    double x = 0.0;
    double y = 0.0;
};

inline double compute_min_safe_gap(const BlankAllowance &a, const BlankAllowance &b, double partGap) {
    return std::max(a.x, a.y) + partGap + std::max(b.x, b.y);
}

struct FailureDetail {
    std::string errorId;
    std::string message;
};

struct SheetSpec {
    std::string sheetId;
    std::string sizeType;
    double utilization = 0.0;
    double tailSheetUtilization = 0.15;
    double partSpacing = 0.0;
    double width = 0.0;
    double height = 0.0;
    double thickness = 0.0;
    std::string material;
    double marginTop = 0.0;
    double marginBottom = 0.0;
    double marginLeft = 0.0;
    double marginRight = 0.0;

    SheetSpec() = default;

    SheetSpec(std::string id, std::string st, double util, double ps, double w, double h, double th, std::string mat, double mt, double mb, double ml, double mr)
        : sheetId(std::move(id)), sizeType(std::move(st)), utilization(util), partSpacing(ps), width(w), height(h), thickness(th), material(std::move(mat)), marginTop(mt), marginBottom(mb), marginLeft(ml), marginRight(mr) {}

    SheetSpec(std::string id, double w, double h, double th, std::string mat, double mt, double mb, double ml, double mr)
        : sheetId(id), sizeType(id), utilization(0.0), partSpacing(0.0), width(w), height(h), thickness(th), material(std::move(mat)), marginTop(mt), marginBottom(mb), marginLeft(ml), marginRight(mr) {}
};

// Returns the effective part gap for a specific sheet. Uses the per-sheet partSpacing
// when it is positive (>0), otherwise falls back to the global context.partGap default.
// This is critical because different sheets may have different partSpacing values and
// the global partGap is only a single-value fallback (set from the first sheet or the
// request default).
inline double effective_part_gap(const SheetSpec &spec, double globalPartGap) {
    return spec.partSpacing > 0.0 ? spec.partSpacing : globalPartGap;
}

struct ProductionOrderInput {
    std::string morder_no;
    std::string model;
    int quantity = 0;
    std::string contour_id;
    BlankAllowance blankAllowance;
    std::vector<std::string> frontToolList;
    std::vector<std::string> backToolList;
    // Empty means frontToolList/backToolList are the constraint ids.
    // Set when those visible ids (toolNo/toolName) do not uniquely identify a tool.
    std::vector<std::string> frontToolIdentityList;
    std::vector<std::string> backToolIdentityList;
};

struct NormalizedRequest {
    std::string taskId;
    std::string triggerType = "1";
    int timeoutSeconds = 300;
    double minUtilizationRate = 0.0;
    double partGap = 0.0;
    int trimming = 0;
    double trimmingGap = 0.0;
    double trimmingMinWidth = 0.0;
    double trimmingMinLength = 0.0;
    std::vector<SheetSpec> sheets;
    std::vector<ProductionOrderInput> productionOrders;
};

enum class OrderStatus {
    Pending,
    Failed,
};

struct OrderContext {
    std::string morder_no;
    std::string model;
    int quantity = 0;
    std::string contour_id;
    BlankAllowance blankAllowance;
    std::vector<std::string> frontToolList;
    std::vector<std::string> backToolList;
    std::vector<std::string> frontToolIdentityList;
    std::vector<std::string> backToolIdentityList;
    OrderStatus status = OrderStatus::Pending;
    std::optional<FailureDetail> failureDetail;
    std::size_t minSheetCount = 1;
    BoundingBox boundingBox;
    double outerArea = 0.0;
    double netArea = 0.0;
    int symmetryFold = 1;
};

struct PartInstance {
    std::string instanceId;
    std::string morder_no;
    std::string model;
    std::string contour_id;
    int instanceSeq = 0;
    BlankAllowance blankAllowance;
    std::vector<std::string> frontToolList;
    std::vector<std::string> backToolList;
    std::vector<std::string> frontToolIdentityList;
    std::vector<std::string> backToolIdentityList;
    double outerArea = 0.0;
    double netArea = 0.0;
    double bboxWidth = 0.0;
    double bboxHeight = 0.0;
    int symmetryFold = 1;
};

struct PlacementRuntime {
    std::string placementId;
    std::string instanceId;
    std::string morder_no;
    std::string model;
    std::string contour_id;
    std::string sheetId;
    std::size_t sheetSeqNo = 0;
    double x = 0.0;
    double y = 0.0;
    double rotationDeg = 0.0;
    double rotatedWidth = 0.0;
    double rotatedHeight = 0.0;
    double area = 0.0;
    double netArea = 0.0;
    bool placedInsideHole = false;
    std::string parentPlacementId;
    std::string holePath;
    BlankAllowance blankAllowance;
    std::vector<std::string> frontToolList;
    std::vector<std::string> backToolList;
    std::vector<std::string> frontToolIdentityList;
    std::vector<std::string> backToolIdentityList;
};

struct SheetRuntime {
    SheetSpec spec;
    std::size_t seqNo = 0;
    std::string sheetId;
    std::vector<PlacementRuntime> placements;
    double grossAreaUsed = 0.0;
    double netAreaUsed = 0.0;
    std::vector<std::string> totalFrontToolList;
    std::vector<std::string> totalBackToolList;
    std::vector<std::string> totalFrontToolIdentityList;
    std::vector<std::string> totalBackToolIdentityList;
};

struct PlacementPlan {
    std::vector<SheetRuntime> sheets;
    std::vector<PartInstance> unplacedInstances;
};

struct Pose2D {
    double x = 0.0;
    double y = 0.0;
    double rotation = 0.0;
};

struct PartPlacement {
    std::string sheetNo;
    std::string morder_no;
    int sortnumber = 0;
    int processing_sequence = 0;
    double area = 0.0;
    double projectedArea = 0.0;
    std::string contour_id;
    std::vector<std::string> frontToolList;
    std::vector<std::string> backToolList;
    BlankAllowance blankAllowance;
    Pose2D front;
    Pose2D back;
};

struct SheetOrderResult {
    std::string sheetNo;
    std::string morderNo;
    int quantity = 0;
    double area = 0.0;
};

struct SheetArtifactDescriptor {
    std::string sheetId;
    std::string sheetNo;
    std::string side;
    std::string format;
    std::string localPath;
    std::string contentType;
    std::string fileKey;
};

struct SheetResult {
    std::string sheetId;
    std::string sheetNo;
    std::string sizeType;
    std::string materialCode;
    double length = 0.0;
    double width = 0.0;
    double height = 0.0;
    double thickness = 0.0;
    double utilization = 0.0;
    double packageUtilizationRate = 0.0;
    std::size_t partCount = 0;
    std::string frontSvgFileKey;
    std::string backSvgFileKey;
    std::string frontDxfFileKey;
    std::string backDxfFileKey;
    std::vector<std::string> totalFrontToolList;
    std::vector<std::string> totalBackToolList;
    std::vector<PartPlacement> parts;
    std::vector<SheetOrderResult> orderResults;
};

struct ContourDefinition {
    std::string contour_id;
    std::string morder_no;
    std::string model;
    BoundingBox boundingBox;
    nlohmann::ordered_json geometry;
    std::vector<contour::Point> outerContour;
    std::vector<std::vector<contour::Point>> holes;
};

struct UnplacedPart {
    std::string morder_no;
    std::string model;
    std::string contour_id;
    int quantity = 0;
    std::vector<std::string> frontToolList;
    std::vector<std::string> backToolList;
    BlankAllowance blankAllowance;
    FailureDetail failureReason;
};

struct BusinessResult {
    std::string taskId;
    std::string taskStatus;
    int trimmingApplied = 0;
    std::optional<FailureDetail> taskFailureDetail;
    double utilization = 0.0;
    double packageUtilizationRate = 0.0;
    double grossUtilizationRate = 0.0;
    double netUtilizationRate = 0.0;
    double nestingDuration = 0.0;
    double partGap = 0.0;
    std::string coordinateOrigin = "bottom-left";
    std::size_t totalPartsInput = 0;
    std::size_t placedPartCount = 0;
    std::size_t unplacedPartCount = 0;
    std::vector<std::string> successfulMorders;
    std::vector<std::string> failedMorders;
    std::unordered_map<std::string, FailureDetail> failureDetails;
    std::vector<ContourDefinition> contours;
    std::vector<UnplacedPart> unplacedParts;
    std::vector<SheetResult> sheets;
    std::vector<SheetArtifactDescriptor> sheetArtifacts;
};

struct TaskContext {
    std::string taskId;
    std::string requestHash;
    std::string sourcePath;
    std::string triggerType = "1";
    int timeoutSeconds = 300;
    double minUtilizationRate = 0.0;
    double partGap = 0.0;
    int trimming = 0;
    double trimmingGap = 0.0;
    double trimmingMinWidth = 0.0;
    double trimmingMinLength = 0.0;
    std::vector<SheetSpec> sheetSpecs;
    std::vector<OrderContext> orderContexts;
    std::unordered_map<std::string, FailureDetail> prefailedMorders;
    std::unordered_map<std::string, FailureDetail> failureDetails;
    std::unordered_map<std::string, ContourGeometry> contourRecords;
    std::size_t maxToolMerge = 24;
    bool enableHoleNesting = false;  // 默认关闭空洞排样
    std::size_t maxHoleNestingDepth = 32;
    double minHoleInscribedCircleDiameter = 0.0;
    std::size_t maxRefillIterations = 10;
    std::size_t maxNfpCacheEntries = 8192;
    std::size_t maxCandidatesPerSheet = 4096;
    std::size_t maxParallelWorkers = 0;
    std::size_t cancelCheckStride = 256;
    bool adaptiveSparseRotation = true;
    int rotationAngleStep = 90;
    std::string contourCacheDir;   ///< Contour cache directory from server config; empty means use default
};

TaskContext build_task_context(
    NormalizedRequest request,
    std::unordered_map<std::string, std::string> orderContourMap = {},
    std::unordered_map<std::string, FailureDetail> prefailedMorders = {});

std::vector<PartInstance> expand_part_instances(const TaskContext &context);
std::vector<double> enumerate_rotations(const TaskContext &context);
std::vector<double> enumerate_rotations(const TaskContext &context, int symmetryFold);
const OrderContext *find_order(const TaskContext &context, const std::string &morder_no);
OrderContext *find_order(TaskContext &context, const std::string &morder_no);

}  // namespace nesting
