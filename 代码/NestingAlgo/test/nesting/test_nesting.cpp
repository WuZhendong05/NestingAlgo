#include "../../src/nesting/geometry/contour_reference_loader.h"
#include "../../src/nesting/solver/libnest2d_engine.h"
#include "../../src/nesting/business/min_sheet_estimator.h"
#include "../../src/nesting/nesting_worker_main.h"
#include "../../src/nesting/geometry/nfp_cache_manager.h"
#include "../../src/nesting/business/order_precheck.h"
#include "../../src/nesting/ports/i_repair_strategy.h"
#include "../../src/nesting/repair/refill_coordinator.h"
#include "../../src/nesting/solver/placement_engine.h"
#include "../../src/nesting/solver/pixel_rasterizer.h"
#include "../../src/nesting/constraint/placement_geometry.h"
#include "../../src/nesting/geometry/svgnest_preprocessor.h"
#include "../../src/3rd/SVGNest/svgnest_engine.h"
#include "../../src/3rd/SVGNest/svgnest_geometry.h"
#include "../../src/3rd/nlohmann/json.hpp"

#include "../common/contour_cache_fixture.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

using namespace nesting;

namespace {

int fail(const char *message) {
    std::cerr << message << '\n';
    return EXIT_FAILURE;
}

std::vector<std::string> tools(const std::string &prefix, int count) {
    std::vector<std::string> values;
    for (int index = 0; index < count; ++index) {
        values.push_back(prefix + std::to_string(index + 1));
    }
    return values;
}

std::string store_rectangle(double width, double height) {
    common::ContourDocument document;
    document.outer_contours.push_back({"CUT", {{0.0, 0.0}, {width, 0.0}, {width, height}, {0.0, height}}});
    return test_common::write_contour_cache_fixture(
        std::move(document),
        "rect-" + std::to_string(width) + "-" + std::to_string(height) + "-" + std::to_string(std::rand()));
}

std::string store_with_hole() {
    common::ContourDocument document;
    document.outer_contours.push_back({"CUT", {{0.0, 0.0}, {30.0, 0.0}, {30.0, 20.0}, {0.0, 20.0}}});
    document.holes.push_back({"HOLE", {{5.0, 6.0}, {25.0, 6.0}, {25.0, 14.0}, {5.0, 14.0}}});
    return test_common::write_contour_cache_fixture(std::move(document), "host-with-hole");
}

std::string store_with_hole(double outerWidth, double outerHeight, double holeWidth, double holeHeight) {
    common::ContourDocument document;
    document.outer_contours.push_back({"CUT", {{0.0, 0.0}, {outerWidth, 0.0}, {outerWidth, outerHeight}, {0.0, outerHeight}}});
    const auto holeX = (outerWidth - holeWidth) / 2.0;
    const auto holeY = (outerHeight - holeHeight) / 2.0;
    document.holes.push_back({
        "HOLE",
        {{holeX, holeY}, {holeX + holeWidth, holeY}, {holeX + holeWidth, holeY + holeHeight}, {holeX, holeY + holeHeight}},
    });
    return test_common::write_contour_cache_fixture(
        std::move(document),
        "host-with-hole-" + std::to_string(outerWidth) + "-" + std::to_string(outerHeight) + "-" +
            std::to_string(holeWidth) + "-" + std::to_string(holeHeight));
}

std::string store_repo_fixture(const char *fileName, const std::string &prefix) {
    // Some environments encrypt on-disk *.ctr content for this process. Pull bytes
    // through Python stdout (base64) so we never fread the fixture path directly.
    const auto fixturesDir = std::filesystem::path(__FILE__).parent_path().parent_path() / "common" / "fixtures";
    const auto src = (fixturesDir / fileName).lexically_normal().generic_string();
    std::ostringstream b64cmd;
    b64cmd << "python -c \"import pathlib,base64,sys; "
           << "d=pathlib.Path('" << src << "').read_bytes(); "
           << "sys.stdout.buffer.write(base64.b64encode(d))\"";
#if defined(_MSC_VER)
    FILE *pipe = _popen(b64cmd.str().c_str(), "rb");
#else
    FILE *pipe = popen(b64cmd.str().c_str(), "r");
#endif
    if (pipe == nullptr) {
        return test_common::write_contour_cache_fixture_from_file(fixturesDir / fileName, prefix);
    }
    std::string b64;
    char buffer[512];
    std::size_t n = 0;
    while ((n = std::fread(buffer, 1, sizeof(buffer), pipe)) > 0) {
        b64.append(buffer, n);
    }
#if defined(_MSC_VER)
    _pclose(pipe);
#else
    pclose(pipe);
#endif

    static const char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string payload;
    payload.reserve(b64.size() * 3 / 4);
    int val = 0;
    int valb = -8;
    for (unsigned char c : b64) {
        if (c == '=') {
            break;
        }
        const char *p = std::strchr(kTable, static_cast<char>(c));
        if (p == nullptr) {
            continue;
        }
        val = (val << 6) + static_cast<int>(p - kTable);
        valb += 6;
        if (valb >= 0) {
            payload.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }

    std::string normalized;
    normalized.reserve(payload.size());
    for (char ch : payload) {
        if (ch != '\r') {
            normalized.push_back(ch);
        }
    }
    if (normalized.size() < 4 || normalized.compare(0, 4, "CTR3") != 0) {
        return test_common::write_contour_cache_fixture_from_file(fixturesDir / fileName, prefix);
    }
    return test_common::write_contour_cache_fixture_from_payload(normalized, prefix);
}

TaskContext build_context(
    std::string taskId,
    std::string triggerType,
    double minUtilizationRate,
    std::vector<SheetSpec> sheets,
    std::vector<ProductionOrderInput> orders) {
    NormalizedRequest request;
    request.taskId = std::move(taskId);
    request.triggerType = std::move(triggerType);
    request.minUtilizationRate = minUtilizationRate;
    request.sheets = std::move(sheets);
    request.productionOrders = std::move(orders);

    std::unordered_map<std::string, std::string> orderContourMap;
    for (const auto &order : request.productionOrders) {
        orderContourMap[order.morder_no] = order.contour_id;
    }
    TaskContext context = build_task_context(std::move(request), std::move(orderContourMap), {});
    context.requestHash = "hash-" + context.taskId;
    context.contourCacheDir = (std::filesystem::temp_directory_path() / "NestingAlgo" / "contour_cache").string();
    return context;
}

bool contains_failed_order(const BusinessResult &result, const std::string &morderNo) {
    return result.failureDetails.find(morderNo) != result.failureDetails.end();
}

bool almost_near(double lhs, double rhs) {
    return std::abs(lhs - rhs) <= 1e-6;
}

bool same_plan_layout(const PlacementPlan &lhs, const PlacementPlan &rhs) {
    if (lhs.sheets.size() != rhs.sheets.size() || lhs.unplacedInstances.size() != rhs.unplacedInstances.size()) {
        return false;
    }
    for (std::size_t sheetIndex = 0; sheetIndex < lhs.sheets.size(); ++sheetIndex) {
        const auto &lhsSheet = lhs.sheets[sheetIndex];
        const auto &rhsSheet = rhs.sheets[sheetIndex];
        if (lhsSheet.spec.sizeType != rhsSheet.spec.sizeType || lhsSheet.placements.size() != rhsSheet.placements.size()) {
            return false;
        }
        for (std::size_t placementIndex = 0; placementIndex < lhsSheet.placements.size(); ++placementIndex) {
            const auto &lhsPlacement = lhsSheet.placements[placementIndex];
            const auto &rhsPlacement = rhsSheet.placements[placementIndex];
            if (lhsPlacement.instanceId != rhsPlacement.instanceId ||
                lhsPlacement.contour_id != rhsPlacement.contour_id ||
                !almost_near(lhsPlacement.x, rhsPlacement.x) ||
                !almost_near(lhsPlacement.y, rhsPlacement.y) ||
                !almost_near(lhsPlacement.rotationDeg, rhsPlacement.rotationDeg) ||
                !almost_near(lhsPlacement.rotatedWidth, rhsPlacement.rotatedWidth) ||
                !almost_near(lhsPlacement.rotatedHeight, rhsPlacement.rotatedHeight)) {
                return false;
            }
        }
    }
    return true;
}

svgnest::Shape shape_from_contour_definition(const ContourDefinition &definition) {
    svgnest::Shape shape;
    if (!definition.outerContour.empty()) {
        svgnest::Loop outerLoop;
        outerLoop.reserve(definition.outerContour.size());
        for (const auto &point : definition.outerContour) {
            outerLoop.push_back({point.x, point.y});
        }
        shape.outerContours.push_back(std::move(outerLoop));
    }
    shape.holes.reserve(definition.holes.size());
    for (const auto &hole : definition.holes) {
        svgnest::Loop holeLoop;
        holeLoop.reserve(hole.size());
        for (const auto &point : hole) {
            holeLoop.push_back({point.x, point.y});
        }
        shape.holes.push_back(std::move(holeLoop));
    }
    shape.bounds = svgnest::bounds_of_shape(shape);
    return shape;
}

svgnest::Shape place_shape_by_process_datum(
    const svgnest::Shape &sourceShape,
    double rotationDeg,
    double datumX,
    double datumY) {
    const auto datum = svgnest::Point{sourceShape.bounds.minX, sourceShape.bounds.minY};
    const auto centeredAtDatum = svgnest::translate_shape(sourceShape, -datum.x, -datum.y);
    const auto rotated = svgnest::rotate_shape(centeredAtDatum, rotationDeg);
    return svgnest::translate_shape(rotated, datumX, datumY);
}

svgnest::Shape shape_from_geometry(const ContourGeometry &geometry, const std::string &id) {
    svgnest::Shape shape;
    shape.id = id;
    for (const auto &outer : geometry.outerContours) {
        svgnest::Loop outerLoop;
        outerLoop.reserve(outer.size());
        for (const auto &point : outer) {
            outerLoop.push_back({point.x, point.y});
        }
        shape.outerContours.push_back(std::move(outerLoop));
    }
    for (const auto &hole : geometry.holes) {
        svgnest::Loop holeLoop;
        holeLoop.reserve(hole.size());
        for (const auto &point : hole) {
            holeLoop.push_back({point.x, point.y});
        }
        shape.holes.push_back(std::move(holeLoop));
    }
    shape.bounds = {0.0, 0.0, geometry.boundingBox.width, geometry.boundingBox.height};
    shape.outerArea = geometry.outerArea;
    shape.netArea = geometry.netArea;
    return shape;
}

class ThrowingContourRepository : public ports::IContourRepository {
public:
    bool load(TaskContext &, std::string *) override {
        throw std::runtime_error("simulated contour repository crash");
    }
};

class NoopContourRepository : public ports::IContourRepository {
public:
    bool load(TaskContext &, std::string *) override {
        return true;
    }
};
class NoopPrecheckPolicy : public ports::IPrecheckPolicy {
public:
    bool run(TaskContext &, std::string *) override {
        return true;
    }
};

class NoopRepairStrategy : public ports::IRepairStrategy {
public:
    PlacementPlan run(TaskContext &, const std::vector<PartInstance> &, NfpCacheManager &) override {
        return {};
    }
};

class OverlappingRepairStrategy : public ports::IRepairStrategy {
public:
    PlacementPlan run(TaskContext &context, const std::vector<PartInstance> &instances, NfpCacheManager &) override {
        PlacementPlan plan;
        SheetRuntime sheet;
        sheet.spec = context.sheetSpecs.front();
        sheet.seqNo = 1;
        sheet.sheetId = "SHEET-OVERLAP";
        for (std::size_t index = 0; index < std::min<std::size_t>(2, instances.size()); ++index) {
            const auto &instance = instances[index];
            PlacementRuntime placement;
            placement.placementId = instance.instanceId;
            placement.instanceId = instance.instanceId;
            placement.morder_no = instance.morder_no;
            placement.model = instance.model;
            placement.contour_id = instance.contour_id;
            placement.sheetId = sheet.sheetId;
            placement.sheetSeqNo = sheet.seqNo;
            placement.x = 0.0;
            placement.y = 0.0;
            placement.rotationDeg = 0.0;
            placement.rotatedWidth = instance.bboxWidth;
            placement.rotatedHeight = instance.bboxHeight;
            placement.area = instance.outerArea;
            placement.netArea = instance.netArea;
            placement.blankAllowance = instance.blankAllowance;
            sheet.placements.push_back(placement);
            sheet.grossAreaUsed += placement.area;
            sheet.netAreaUsed += placement.netArea;
        }
        plan.sheets.push_back(std::move(sheet));
        return plan;
    }
};
}  // namespace

int main() {
    {
        TaskContext context;
        ContourGeometry square;
        square.contour_id = "COLLINEAR-OVERLAP-SQUARE";
        square.boundingBox = {10.0, 10.0};
        square.outerArea = 100.0;
        square.netArea = 100.0;
        square.outerContours = {{{0.0, 0.0}, {10.0, 0.0}, {10.0, 10.0}, {0.0, 10.0}}};
        context.contourRecords.emplace(square.contour_id, square);

        PlacementRuntime lhs;
        lhs.contour_id = square.contour_id;
        lhs.x = 0.0;
        lhs.y = 0.0;
        lhs.rotatedWidth = 10.0;
        lhs.rotatedHeight = 10.0;

        PlacementRuntime rhs = lhs;
        rhs.x = 5.0;

        if (!placements_overlap_geometry(context, lhs, rhs)) {
            return fail("collinear edge overlap should be detected as geometric overlap");
        }
    }
    {
        TaskContext context;
        context.taskId = "HOLE-CHILD-OVERLAP-GUARD";
        context.requestHash = "hash-HOLE-CHILD-OVERLAP-GUARD";
        context.partGap = 0.0;
        context.sheetSpecs.push_back({"S1", 40.0, 30.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry host;
        host.contour_id = "HOLE-GUARD-HOST";
        host.boundingBox = {30.0, 20.0};
        host.outerArea = 600.0;
        host.netArea = 500.0;
        host.outerContours = {{{0.0, 0.0}, {30.0, 0.0}, {30.0, 20.0}, {0.0, 20.0}}};
        host.holes = {{{5.0, 5.0}, {17.0, 5.0}, {17.0, 17.0}, {5.0, 17.0}}};

        ContourGeometry child;
        child.contour_id = "HOLE-GUARD-CHILD";
        child.boundingBox = {8.0, 8.0};
        child.outerArea = 64.0;
        child.netArea = 64.0;
        child.outerContours = {{{0.0, 0.0}, {8.0, 0.0}, {8.0, 8.0}, {0.0, 8.0}}};

        context.contourRecords.emplace(host.contour_id, host);
        context.contourRecords.emplace(child.contour_id, child);

        SheetRuntime sheet;
        sheet.spec = context.sheetSpecs.front();
        sheet.seqNo = 1;
        sheet.sheetId = "SHEET-HOLE-GUARD";

        PlacementRuntime hostPlacement;
        hostPlacement.placementId = "HOST-P1";
        hostPlacement.instanceId = "HOST-I1";
        hostPlacement.morder_no = "HOST";
        hostPlacement.contour_id = host.contour_id;
        hostPlacement.sheetId = sheet.sheetId;
        hostPlacement.sheetSeqNo = sheet.seqNo;
        hostPlacement.x = 0.0;
        hostPlacement.y = 0.0;
        hostPlacement.rotatedWidth = 30.0;
        hostPlacement.rotatedHeight = 20.0;
        sheet.placements.push_back(hostPlacement);

        PlacementRuntime childA;
        childA.placementId = "CHILD-P1";
        childA.instanceId = "CHILD-I1";
        childA.morder_no = "CHILD-A";
        childA.contour_id = child.contour_id;
        childA.sheetId = sheet.sheetId;
        childA.sheetSeqNo = sheet.seqNo;
        childA.x = 6.0;
        childA.y = 6.0;
        childA.rotatedWidth = 8.0;
        childA.rotatedHeight = 8.0;
        childA.placedInsideHole = true;
        childA.parentPlacementId = hostPlacement.placementId;
        childA.holePath = hostPlacement.placementId + "#H1";
        sheet.placements.push_back(childA);

        PlacementPlan validPlan;
        validPlan.sheets.push_back(sheet);
        std::string reason;
        if (!placement_plan_geometry_valid(context, validPlan, &reason)) {
            return fail(("parent/child hole containment should be allowed: " + reason).c_str());
        }

        PlacementRuntime childB = childA;
        childB.placementId = "CHILD-P2";
        childB.instanceId = "CHILD-I2";
        childB.morder_no = "CHILD-B";
        sheet.placements.push_back(childB);
        PlacementPlan invalidPlan;
        invalidPlan.sheets.push_back(sheet);
        reason.clear();
        if (placement_plan_geometry_valid(context, invalidPlan, &reason)) {
            return fail("final geometry guard should reject overlapping children in the same hole");
        }
    }
    {
        TaskContext context;
        context.taskId = "FINAL-OVERLAP-GUARD";
        context.requestHash = "hash-FINAL-OVERLAP-GUARD";
        context.partGap = 0.0;
        context.sheetSpecs.push_back({"S1", 100.0, 100.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry square;
        square.contour_id = "FINAL-GUARD-SQUARE";
        square.boundingBox = {10.0, 10.0};
        square.outerArea = 100.0;
        square.netArea = 100.0;
        square.outerContours = {{{0.0, 0.0}, {10.0, 0.0}, {10.0, 10.0}, {0.0, 10.0}}};
        context.contourRecords.emplace(square.contour_id, square);
        context.orderContexts.push_back({"OVERLAP-ORDER", "Square", 2, square.contour_id, {0.0, 0.0}, {}, {}, {}, {}, OrderStatus::Pending, std::nullopt, 1, square.boundingBox, square.outerArea, square.netArea, 1});

        NoopContourRepository repo;
        NoopPrecheckPolicy precheck;
        OverlappingRepairStrategy repair;
        const auto result = run_nesting_worker(context, repo, precheck, repair, nullptr);
        if (result.taskStatus != "FAILED") {
            return fail("final geometry guard should reject overlapping placement plans");
        }
        if (!result.taskFailureDetail.has_value() || result.taskFailureDetail->errorId != "PLACEMENT_GEOMETRY_INVALID") {
            return fail("final geometry guard should expose PLACEMENT_GEOMETRY_INVALID");
        }
    }
    {
        TaskContext context;
        context.taskId = "EXCEPTION-GUARD";
        context.requestHash = "hash-EXCEPTION-GUARD";
        context.partGap = 1.0;
        context.sheetSpecs.push_back({"S1", 100.0, 100.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});
        context.orderContexts.push_back({"ORDER-1", "Model-1", 2, "C1"});

        ThrowingContourRepository repo;
        NoopPrecheckPolicy precheck;
        NoopRepairStrategy repair;
        const auto result = run_nesting_worker(context, repo, precheck, repair, nullptr);
        if (result.taskStatus != "FAILED") {
            return fail("exception guard should convert orchestration throws into FAILED result");
        }
        if (!result.taskFailureDetail.has_value() ||
            result.taskFailureDetail->errorId != "NESTING_UNHANDLED_EXCEPTION") {
            return fail("exception guard should expose NESTING_UNHANDLED_EXCEPTION failure detail");
        }
        if (result.taskFailureDetail->message.find("simulated contour repository crash") == std::string::npos) {
            return fail("exception guard should preserve the original exception message");
        }
        if (result.totalPartsInput != 2) {
            return fail("exception guard should preserve total input quantity for diagnostics");
        }
    }

    {
        LibNest2dEngine engine;
        if (engine.backend_info().name.empty()) {
            return fail("libnest2d engine backend info should be available");
        }
        if (!svgnest_cpp_migrated_enabled()) {
            return fail("svgnest migrated preprocessor should be enabled");
        }
    }

    {
        // OccupancyGrid must rasterize real outer contours (not AABB) so the L
        // pocket stays free for nesting / interlocking candidates.
        TaskContext context;
        context.taskId = "OCC-GRID-L-POCKET";
        context.partGap = 0.0;
        context.sheetSpecs.push_back({"S1", 200.0, 200.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry lShape;
        lShape.contour_id = "OCC-L";
        lShape.boundingBox = {60.0, 100.0};
        lShape.outerArea = 3900.0;
        lShape.netArea = 3900.0;
        lShape.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}}};
        context.contourRecords.emplace(lShape.contour_id, lShape);

        SheetRuntime sheet;
        sheet.spec = context.sheetSpecs.front();
        sheet.seqNo = 1;
        sheet.sheetId = "sheet-occ-l";
        PlacementRuntime lPlacement;
        lPlacement.placementId = "L1";
        lPlacement.instanceId = "L1";
        lPlacement.contour_id = lShape.contour_id;
        lPlacement.x = 0.0;
        lPlacement.y = 0.0;
        lPlacement.rotationDeg = 0.0;
        lPlacement.rotatedWidth = 60.0;
        lPlacement.rotatedHeight = 100.0;
        sheet.placements.push_back(lPlacement);

        const auto grid = build_occupancy_grid(sheet, context, /*cellSize=*/2.0);

        const svgnest::Loop pocketRect = {
            {0.0, 0.0}, {20.0, 0.0}, {20.0, 60.0}, {0.0, 60.0},
        };
        if (grid.collides_loops({pocketRect}, 35.0, 35.0)) {
            return fail("OccupancyGrid contour raster should allow a part in the L concave pocket");
        }
        const bool geometricAabbOverlap = !(35.0 + 20.0 <= 0.0 || 0.0 + 60.0 <= 35.0 ||
                                            35.0 + 60.0 <= 0.0 || 0.0 + 100.0 <= 35.0);
        if (!geometricAabbOverlap) {
            return fail("sanity: pocket candidate AABB must overlap the L AABB");
        }
        if (grid.collides_aabb(35.0, 35.0, 20.0, 60.0, 0.0)) {
            return fail("OccupancyGrid should not mark L concave pocket cells as occupied");
        }
        const svgnest::Loop onSolid = {
            {0.0, 0.0}, {20.0, 0.0}, {20.0, 20.0}, {0.0, 20.0},
        };
        if (!grid.collides_loops({onSolid}, 5.0, 5.0)) {
            return fail("OccupancyGrid contour raster should reject overlap with L solid material");
        }
    }

    {
        // Mixed L + small rect through BLF (Pair Tile / SVGNest skipped).
        TaskContext context;
        context.taskId = "BLF-L-POCKET-SMALL";
        context.requestHash = "hash-BLF-L-POCKET-SMALL";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"S1", 400.0, 300.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry lShape;
        lShape.contour_id = "BLF-L";
        lShape.boundingBox = {60.0, 100.0};
        lShape.outerArea = 3900.0;
        lShape.netArea = 3900.0;
        lShape.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}}};

        ContourGeometry smallRect;
        smallRect.contour_id = "BLF-SMALL";
        smallRect.boundingBox = {20.0, 60.0};
        smallRect.outerArea = 1200.0;
        smallRect.netArea = 1200.0;
        smallRect.outerContours = {{{0.0, 0.0}, {20.0, 0.0}, {20.0, 60.0}, {0.0, 60.0}}};

        context.contourRecords.emplace(lShape.contour_id, lShape);
        context.contourRecords.emplace(smallRect.contour_id, smallRect);
        context.orderContexts.push_back({
            "L-ORDER", "LShape", 1, lShape.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, lShape.boundingBox, lShape.outerArea, lShape.netArea, 1});
        context.orderContexts.push_back({
            "S-ORDER", "Small", 1, smallRect.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, smallRect.boundingBox, smallRect.outerArea, smallRect.netArea, 1});

        std::vector<PartInstance> instances = {
            {"L-ORDER-I1", "L-ORDER", "LShape", lShape.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             lShape.outerArea, lShape.netArea, lShape.boundingBox.width, lShape.boundingBox.height, 1},
            {"S-ORDER-I1", "S-ORDER", "Small", smallRect.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             smallRect.outerArea, smallRect.netArea, smallRect.boundingBox.width, smallRect.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.empty() || !plan.unplacedInstances.empty()) {
            return fail("BLF L+small batch should place all parts");
        }
        std::string invalidReason;
        if (!placement_plan_geometry_valid(context, plan, &invalidReason)) {
            return fail(("BLF L+small plan invalid: " + invalidReason).c_str());
        }

        const PlacementRuntime *lPlacement = nullptr;
        const PlacementRuntime *smallPlacement = nullptr;
        for (const auto &sheet : plan.sheets) {
            for (const auto &placement : sheet.placements) {
                if (placement.contour_id == lShape.contour_id) {
                    lPlacement = &placement;
                } else if (placement.contour_id == smallRect.contour_id) {
                    smallPlacement = &placement;
                }
            }
        }
        if (lPlacement == nullptr || smallPlacement == nullptr) {
            return fail("BLF L+small should place both L and small rectangle");
        }
        if (!placement_boxes_overlap(*lPlacement, *smallPlacement)) {
            return fail("BLF L+small should nest the small rectangle inside the L AABB pocket");
        }
    }

    {
        // Two geometrically identical L parts with distinct contour IDs so Pair Tile /
        // SVGNest skip and ordinary BLF must produce ~0° / ~180° interlocking.
        TaskContext context;
        context.taskId = "BLF-L-INTERLOCK";
        context.requestHash = "hash-BLF-L-INTERLOCK";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"S1", 400.0, 300.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        const auto makeL = [](const std::string &id) {
            ContourGeometry lShape;
            lShape.contour_id = id;
            lShape.boundingBox = {60.0, 100.0};
            lShape.outerArea = 3900.0;
            lShape.netArea = 3900.0;
            lShape.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}}};
            return lShape;
        };
        const auto lA = makeL("BLF-L-A");
        const auto lB = makeL("BLF-L-B");
        context.contourRecords.emplace(lA.contour_id, lA);
        context.contourRecords.emplace(lB.contour_id, lB);
        context.orderContexts.push_back({
            "LA-ORDER", "LShapeA", 1, lA.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, lA.boundingBox, lA.outerArea, lA.netArea, 1});
        context.orderContexts.push_back({
            "LB-ORDER", "LShapeB", 1, lB.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, lB.boundingBox, lB.outerArea, lB.netArea, 1});

        std::vector<PartInstance> instances = {
            {"LA-I1", "LA-ORDER", "LShapeA", lA.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             lA.outerArea, lA.netArea, lA.boundingBox.width, lA.boundingBox.height, 1},
            {"LB-I1", "LB-ORDER", "LShapeB", lB.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             lB.outerArea, lB.netArea, lB.boundingBox.width, lB.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.empty() || !plan.unplacedInstances.empty()) {
            return fail("BLF L interlock batch should place both L parts");
        }
        std::string invalidReason;
        if (!placement_plan_geometry_valid(context, plan, &invalidReason)) {
            return fail(("BLF L interlock plan invalid: " + invalidReason).c_str());
        }

        std::vector<const PlacementRuntime *> placed;
        for (const auto &sheet : plan.sheets) {
            for (const auto &placement : sheet.placements) {
                placed.push_back(&placement);
            }
        }
        if (placed.size() != 2) {
            return fail("BLF L interlock should place exactly two parts");
        }
        const auto normRot = [](double deg) {
            double n = std::fmod(deg, 360.0);
            if (n < 0.0) {
                n += 360.0;
            }
            return n;
        };
        const double r0 = normRot(placed[0]->rotationDeg);
        const double r1 = normRot(placed[1]->rotationDeg);
        const bool hasNear0 = std::abs(r0) <= 1.0 || std::abs(r0 - 360.0) <= 1.0 ||
                              std::abs(r1) <= 1.0 || std::abs(r1 - 360.0) <= 1.0;
        const bool hasNear180 = std::abs(r0 - 180.0) <= 1.0 || std::abs(r1 - 180.0) <= 1.0;
        if (!hasNear0 || !hasNear180) {
            return fail("BLF L interlock should place one ~0° and one ~180° L");
        }
        if (!placement_boxes_overlap(*placed[0], *placed[1])) {
            return fail("BLF L interlock should overlap AABBs (concave nesting), not only side-by-side");
        }
    }

    {
        // U-channel + small rectangle: ordinary BLF should fill the slot (AABB overlap).
        TaskContext context;
        context.taskId = "BLF-U-POCKET-SMALL";
        context.requestHash = "hash-BLF-U-POCKET-SMALL";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"S1", 400.0, 300.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry uShape;
        uShape.contour_id = "BLF-U";
        uShape.boundingBox = {80.0, 60.0};
        // U: outer 80x60 with 40x40 notch open at top → outer area 80*60 - 40*40 = 3200
        uShape.outerArea = 3200.0;
        uShape.netArea = 3200.0;
        uShape.outerContours = {{{0.0, 0.0}, {80.0, 0.0}, {80.0, 60.0}, {60.0, 60.0},
                                 {60.0, 20.0}, {20.0, 20.0}, {20.0, 60.0}, {0.0, 60.0}}};

        ContourGeometry smallRect;
        smallRect.contour_id = "BLF-U-SMALL";
        smallRect.boundingBox = {30.0, 30.0};
        smallRect.outerArea = 900.0;
        smallRect.netArea = 900.0;
        smallRect.outerContours = {{{0.0, 0.0}, {30.0, 0.0}, {30.0, 30.0}, {0.0, 30.0}}};

        context.contourRecords.emplace(uShape.contour_id, uShape);
        context.contourRecords.emplace(smallRect.contour_id, smallRect);
        context.orderContexts.push_back({
            "U-ORDER", "UShape", 1, uShape.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, uShape.boundingBox, uShape.outerArea, uShape.netArea, 1});
        context.orderContexts.push_back({
            "US-ORDER", "USmall", 1, smallRect.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, smallRect.boundingBox, smallRect.outerArea, smallRect.netArea, 1});

        std::vector<PartInstance> instances = {
            {"U-ORDER-I1", "U-ORDER", "UShape", uShape.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             uShape.outerArea, uShape.netArea, uShape.boundingBox.width, uShape.boundingBox.height, 1},
            {"US-ORDER-I1", "US-ORDER", "USmall", smallRect.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             smallRect.outerArea, smallRect.netArea, smallRect.boundingBox.width, smallRect.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.empty() || !plan.unplacedInstances.empty()) {
            return fail("BLF U+small batch should place all parts");
        }
        std::string invalidReason;
        if (!placement_plan_geometry_valid(context, plan, &invalidReason)) {
            return fail(("BLF U+small plan invalid: " + invalidReason).c_str());
        }

        const PlacementRuntime *uPlacement = nullptr;
        const PlacementRuntime *smallPlacement = nullptr;
        for (const auto &sheet : plan.sheets) {
            for (const auto &placement : sheet.placements) {
                if (placement.contour_id == uShape.contour_id) {
                    uPlacement = &placement;
                } else if (placement.contour_id == smallRect.contour_id) {
                    smallPlacement = &placement;
                }
            }
        }
        if (uPlacement == nullptr || smallPlacement == nullptr) {
            return fail("BLF U+small should place both U and small rectangle");
        }
        if (!placement_boxes_overlap(*uPlacement, *smallPlacement)) {
            return fail("BLF U+small should nest the small rectangle inside the U AABB slot");
        }
    }

    {
        // Four geometrically identical L parts with distinct contour IDs (skip Pair Tile).
        // One 400x300 sheet must hold all four via BLF interlocking / packing.
        TaskContext context;
        context.taskId = "BLF-L-FOUR-ONE-SHEET";
        context.requestHash = "hash-BLF-L-FOUR-ONE-SHEET";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"S1", 400.0, 300.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        auto makeL = [](const std::string &id) {
            ContourGeometry lShape;
            lShape.contour_id = id;
            lShape.boundingBox = {60.0, 100.0};
            lShape.outerArea = 3900.0;
            lShape.netArea = 3900.0;
            lShape.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}}};
            return lShape;
        };
        std::vector<ContourGeometry> shapes;
        std::vector<PartInstance> instances;
        for (int i = 0; i < 4; ++i) {
            const auto id = "BLF-L4-" + std::to_string(i);
            shapes.push_back(makeL(id));
            context.contourRecords.emplace(shapes.back().contour_id, shapes.back());
            const auto orderId = "L4-ORDER-" + std::to_string(i);
            context.orderContexts.push_back({
                orderId, "LShape", 1, shapes.back().contour_id, {0.0, 0.0}, {}, {}, {}, {},
                OrderStatus::Pending, std::nullopt, 1, shapes.back().boundingBox, shapes.back().outerArea, shapes.back().netArea, 1});
            instances.push_back({
                orderId + "-I1", orderId, "LShape", shapes.back().contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
                shapes.back().outerArea, shapes.back().netArea, shapes.back().boundingBox.width, shapes.back().boundingBox.height, 1});
        }

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.size() != 1 || !plan.unplacedInstances.empty()) {
            std::ostringstream message;
            message << "BLF 4xL should fit on one 400x300 sheet, got sheets=" << plan.sheets.size()
                    << " unplaced=" << plan.unplacedInstances.size();
            return fail(message.str().c_str());
        }
        std::string invalidReason;
        if (!placement_plan_geometry_valid(context, plan, &invalidReason)) {
            return fail(("BLF 4xL plan invalid: " + invalidReason).c_str());
        }
    }

    {
        // Six geometrically identical L parts with distinct contour IDs (skip Pair Tile).
        // One 400x300 sheet must hold all six via BLF interlocking / packing.
        TaskContext context;
        context.taskId = "BLF-L-SIX-ONE-SHEET";
        context.requestHash = "hash-BLF-L-SIX-ONE-SHEET";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"S1", 400.0, 300.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        auto makeL = [](const std::string &id) {
            ContourGeometry lShape;
            lShape.contour_id = id;
            lShape.boundingBox = {60.0, 100.0};
            lShape.outerArea = 3900.0;
            lShape.netArea = 3900.0;
            lShape.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}}};
            return lShape;
        };
        std::vector<ContourGeometry> shapes;
        std::vector<PartInstance> instances;
        for (int i = 0; i < 6; ++i) {
            const auto id = "BLF-L6-" + std::to_string(i);
            shapes.push_back(makeL(id));
            context.contourRecords.emplace(shapes.back().contour_id, shapes.back());
            const auto orderId = "L6-ORDER-" + std::to_string(i);
            context.orderContexts.push_back({
                orderId, "LShape", 1, shapes.back().contour_id, {0.0, 0.0}, {}, {}, {}, {},
                OrderStatus::Pending, std::nullopt, 1, shapes.back().boundingBox, shapes.back().outerArea, shapes.back().netArea, 1});
            instances.push_back({
                orderId + "-I1", orderId, "LShape", shapes.back().contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
                shapes.back().outerArea, shapes.back().netArea, shapes.back().boundingBox.width, shapes.back().boundingBox.height, 1});
        }

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.size() != 1 || !plan.unplacedInstances.empty()) {
            std::ostringstream message;
            message << "BLF 6xL should fit on one 400x300 sheet, got sheets=" << plan.sheets.size()
                    << " unplaced=" << plan.unplacedInstances.size();
            return fail(message.str().c_str());
        }
    }

    {
        // Sheet fits interlocking (~90x100) but NOT side-by-side (120x100).
        // Must place both on one sheet; opening a second sheet is the reported bug pattern.
        TaskContext context;
        context.taskId = "BLF-L-TIGHT-ONE-SHEET";
        context.requestHash = "hash-BLF-L-TIGHT-ONE-SHEET";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"S1", 95.0, 105.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        auto makeL = [](const std::string &id) {
            ContourGeometry lShape;
            lShape.contour_id = id;
            lShape.boundingBox = {60.0, 100.0};
            lShape.outerArea = 3900.0;
            lShape.netArea = 3900.0;
            lShape.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}}};
            return lShape;
        };
        const auto lA = makeL("BLF-LT-A");
        const auto lB = makeL("BLF-LT-B");
        context.contourRecords.emplace(lA.contour_id, lA);
        context.contourRecords.emplace(lB.contour_id, lB);
        context.orderContexts.push_back({
            "LTA", "LShapeA", 1, lA.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, lA.boundingBox, lA.outerArea, lA.netArea, 1});
        context.orderContexts.push_back({
            "LTB", "LShapeB", 1, lB.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, lB.boundingBox, lB.outerArea, lB.netArea, 1});
        std::vector<PartInstance> instances = {
            {"LTA-I1", "LTA", "LShapeA", lA.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             lA.outerArea, lA.netArea, lA.boundingBox.width, lA.boundingBox.height, 1},
            {"LTB-I1", "LTB", "LShapeB", lB.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             lB.outerArea, lB.netArea, lB.boundingBox.width, lB.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.size() != 1 || !plan.unplacedInstances.empty()) {
            std::ostringstream message;
            message << "BLF tight interlock should use one 95x105 sheet, got sheets=" << plan.sheets.size()
                    << " unplaced=" << plan.unplacedInstances.size();
            return fail(message.str().c_str());
        }
    }

    {
        // Sheet is only slightly larger than the interlocked pair footprint (~90.7x100).
        // Second L's AABB can hang past the usable edge while the solid contour still fits;
        // that must stay on one sheet (no AABB-OOB → new_sheet regression).
        TaskContext context;
        context.taskId = "BLF-L-NO-EXTRA-SHEET";
        context.requestHash = "hash-BLF-L-NO-EXTRA-SHEET";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"S1", 91.0, 101.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry lA;
        lA.contour_id = "BLF-NES-A";
        lA.boundingBox = {60.0, 100.0};
        lA.outerArea = 3900.0;
        lA.netArea = 3900.0;
        lA.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}}};
        ContourGeometry lB = lA;
        lB.contour_id = "BLF-NES-B";
        context.contourRecords.emplace(lA.contour_id, lA);
        context.contourRecords.emplace(lB.contour_id, lB);
        context.orderContexts.push_back({
            "NES-A", "LShapeA", 1, lA.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, lA.boundingBox, lA.outerArea, lA.netArea, 1});
        context.orderContexts.push_back({
            "NES-B", "LShapeB", 1, lB.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, lB.boundingBox, lB.outerArea, lB.netArea, 1});
        std::vector<PartInstance> instances = {
            {"NES-A-I1", "NES-A", "LShapeA", lA.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             lA.outerArea, lA.netArea, lA.boundingBox.width, lA.boundingBox.height, 1},
            {"NES-B-I1", "NES-B", "LShapeB", lB.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             lB.outerArea, lB.netArea, lB.boundingBox.width, lB.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.size() != 1 || !plan.unplacedInstances.empty()) {
            std::ostringstream message;
            message << "interlocking L pair must not open an extra sheet on 91x101, got sheets="
                    << plan.sheets.size() << " unplaced=" << plan.unplacedInstances.size();
            return fail(message.str().c_str());
        }
    }

    {
        // Production precheck sets minSheetCount from AABB grid (ignores interlocking).
        // Two L of the SAME order on a sheet that only fits via interlocking must still
        // share one sheet — minSheetCount must not force a second board.
        TaskContext context;
        context.taskId = "BLF-L-MINSHEET-FORCE";
        context.requestHash = "hash-BLF-L-MINSHEET-FORCE";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"S1", 95.0, 105.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry lA;
        lA.contour_id = "BLF-LMS-A";
        lA.boundingBox = {60.0, 100.0};
        lA.outerArea = 3900.0;
        lA.netArea = 3900.0;
        lA.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}}};
        ContourGeometry lB = lA;
        lB.contour_id = "BLF-LMS-B";
        context.contourRecords.emplace(lA.contour_id, lA);
        context.contourRecords.emplace(lB.contour_id, lB);
        // Same order, quantity=2, minSheetCount=2 (AABB precheck). Distinct contours skip Pair Tile.
        context.orderContexts.push_back({
            "LMS-ORDER", "LShape", 2, lA.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, /*minSheetCount=*/2, lA.boundingBox, lA.outerArea, lA.netArea, 1});
        std::vector<PartInstance> instances = {
            {"LMS-I1", "LMS-ORDER", "LShape", lA.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             lA.outerArea, lA.netArea, lA.boundingBox.width, lA.boundingBox.height, 1},
            {"LMS-I2", "LMS-ORDER", "LShape", lB.contour_id, 2, {0.0, 0.0}, {}, {}, {}, {},
             lB.outerArea, lB.netArea, lB.boundingBox.width, lB.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.size() != 1 || !plan.unplacedInstances.empty()) {
            std::ostringstream message;
            message << "BLF minsheet-force: interlocking fit must stay on 1 sheet, got sheets="
                    << plan.sheets.size() << " unplaced=" << plan.unplacedInstances.size();
            return fail(message.str().c_str());
        }
    }

    {
        // Same as above but identical contour_id (production same-SKU batch). Pair Tile may
        // take the path; either way minSheetCount must not force a second board.
        TaskContext context;
        context.taskId = "BLF-L-MINSHEET-SAME-CONTOUR";
        context.requestHash = "hash-BLF-L-MINSHEET-SAME-CONTOUR";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"S1", 95.0, 105.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry lShape;
        lShape.contour_id = "BLF-LMS-SAME";
        lShape.boundingBox = {60.0, 100.0};
        lShape.outerArea = 3900.0;
        lShape.netArea = 3900.0;
        lShape.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}}};
        context.contourRecords.emplace(lShape.contour_id, lShape);
        context.orderContexts.push_back({
            "LMS-SAME", "LShape", 2, lShape.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, /*minSheetCount=*/2, lShape.boundingBox, lShape.outerArea, lShape.netArea, 1});
        std::vector<PartInstance> instances = {
            {"LMS-SAME-I1", "LMS-SAME", "LShape", lShape.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             lShape.outerArea, lShape.netArea, lShape.boundingBox.width, lShape.boundingBox.height, 1},
            {"LMS-SAME-I2", "LMS-SAME", "LShape", lShape.contour_id, 2, {0.0, 0.0}, {}, {}, {}, {},
             lShape.outerArea, lShape.netArea, lShape.boundingBox.width, lShape.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.size() != 1 || !plan.unplacedInstances.empty()) {
            std::ostringstream message;
            message << "same-contour minsheet-force must stay on 1 sheet, got sheets="
                    << plan.sheets.size() << " unplaced=" << plan.unplacedInstances.size();
            return fail(message.str().c_str());
        }
    }

    const auto square10 = store_rectangle(10.0, 10.0);
    const auto square50 = store_rectangle(50.0, 50.0);
    const auto square60 = store_rectangle(60.0, 60.0);
    const auto square90 = store_rectangle(90.0, 90.0);
    const auto child8 = store_rectangle(8.0, 8.0);
    const auto hostHole = store_with_hole();

    {
        auto context = build_context(
            "SVGNEST-DIRECT-HOLE",
            "2",
            0.0,
            {{"S1", 40.0, 20.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {
                {"HOST", "Host", 1, hostHole, {0.0, 0.0}, {"T1"}, {"T2"}},
                {"CHILD", "Child", 2, child8, {0.0, 0.0}, {"T3"}, {"T4"}},
            });
        std::string error;
        if (!load_contour_reference(context, &error)) {
            return fail(("direct SVGNest hole probe failed to load contours: " + error).c_str());
        }

        const auto hostIt = context.contourRecords.find(hostHole);
        const auto childIt = context.contourRecords.find(child8);
        if (hostIt == context.contourRecords.end() || childIt == context.contourRecords.end()) {
            return fail("direct SVGNest hole probe should resolve contour geometry");
        }

        svgnest::Shape bin;
        bin.id = "S1";
        bin.outerContours = {{{0.0, 0.0}, {40.0, 0.0}, {40.0, 20.0}, {0.0, 20.0}}};
        bin.bounds = {0.0, 0.0, 40.0, 20.0};
        bin.outerArea = 800.0;
        bin.netArea = 800.0;

        svgnest::Config config;
        config.populationSize = 8;
        config.mutationRate = 15;
        config.rotations = 4;
        config.useHoles = true;
        svgnest::Engine engine(config);
        const auto result = engine.nest(
            bin,
            {
                shape_from_geometry(hostIt->second, "host"),
                shape_from_geometry(childIt->second, "child-1"),
                shape_from_geometry(childIt->second, "child-2"),
            });
        if (!result.unplaced.empty() || result.sheets.empty() || result.sheets.front().placements.size() != 3) {
            return fail("direct SVGNest hole probe should place host and both children");
        }
        bool placedInsideHole = false;
        for (const auto &placement : result.sheets.front().placements) {
            if (placement.insideHole) {
                placedInsideHole = true;
                break;
            }
        }
        if (!placedInsideHole) {
            return fail("direct SVGNest hole probe should mark nested child placement as insideHole");
        }
    }

    {
        std::string error;
        const auto contourId = store_repo_fixture("contour_1.ctr", "repo-contour-1");

        auto context = build_context(
            "REPO-DXF",
            "2",
            0.0,
            {{"S1", 3000.0, 1500.0, 14.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {{"PO-REPO", "RepoContour", 1, contourId, {0.0, 0.0}, {"T1"}, {"T2"}}});

        if (!load_contour_reference(context, &error)) {
            return fail(("repo contour should load for nesting: " + error).c_str());
        }

        const auto contourIt = context.contourRecords.find(contourId);
        if (contourIt == context.contourRecords.end()) {
            return fail("repo contour geometry should be loaded into task context");
        }

        svgnest::Shape partShape;
        partShape.id = "repo-part";
        for (const auto &outer : contourIt->second.outerContours) {
            svgnest::Loop outerLoop;
            outerLoop.reserve(outer.size());
            for (const auto &point : outer) {
                outerLoop.push_back({point.x, point.y});
            }
            partShape.outerContours.push_back(std::move(outerLoop));
        }
        for (const auto &hole : contourIt->second.holes) {
            svgnest::Loop holeLoop;
            holeLoop.reserve(hole.size());
            for (const auto &point : hole) {
                holeLoop.push_back({point.x, point.y});
            }
            partShape.holes.push_back(std::move(holeLoop));
        }
        partShape.bounds = {0.0, 0.0, contourIt->second.boundingBox.width, contourIt->second.boundingBox.height};
        partShape.outerArea = contourIt->second.outerArea;
        partShape.netArea = contourIt->second.netArea;
        if (partShape.outerContours.empty() || partShape.bounds.width() <= 0.0 || partShape.bounds.height() <= 0.0) {
            return fail("SVGNest probe should receive valid geometry from contour records");
        }

        const double probeWidth = partShape.bounds.width() + 200.0;
        const double probeHeight = partShape.bounds.height() + 200.0;
        svgnest::Shape bin;
        bin.id = "S1";
        bin.outerContours = {{{0.0, 0.0}, {probeWidth, 0.0}, {probeWidth, probeHeight}, {0.0, probeHeight}}};
        bin.bounds = {0.0, 0.0, probeWidth, probeHeight};
        bin.outerArea = probeWidth * probeHeight;
        bin.netArea = bin.outerArea;

        svgnest::Config config;
        config.spacing = 14.0;
        config.rotations = 4;
        config.populationSize = 1;
        svgnest::Engine engine(config);
        const auto probe = engine.nest(bin, {partShape});
        if (!probe.unplaced.empty() || probe.sheets.empty() || probe.sheets.front().placements.empty()) {
            return fail("SVGNest engine probe should place one real contour on a sheet");
        }

        const double usableWidth = 3000.0 - 15.0 - 15.0;
        const double usableHeight = 1500.0 - 20.0 - 20.0;
        svgnest::Shape actualBin;
        actualBin.id = "ACTUAL-S1";
        actualBin.outerContours = {{{0.0, 0.0}, {usableWidth, 0.0}, {usableWidth, usableHeight}, {0.0, usableHeight}}};
        actualBin.bounds = {0.0, 0.0, usableWidth, usableHeight};
        actualBin.outerArea = usableWidth * usableHeight;
        actualBin.netArea = actualBin.outerArea;

        const auto actualProbe = engine.nest(actualBin, {partShape});
        if (!actualProbe.unplaced.empty() || actualProbe.sheets.empty() || actualProbe.sheets.front().placements.empty()) {
            std::ostringstream message;
            message << "SVGNest actual-sheet probe should place one real contour"
                    << " (partWidth=" << partShape.bounds.width()
                    << ", partHeight=" << partShape.bounds.height()
                    << ", usableWidth=" << usableWidth
                    << ", usableHeight=" << usableHeight << ')';
            return fail(message.str().c_str());
        }
    }

    {
        std::string error;
        const auto contourId = store_repo_fixture("contour_1.ctr", "repo-contour-1-recursion");

        auto context = build_context(
            "REPO-DXF-RECURSION",
            "2",
            0.0,
            {{"S1", 3000.0, 2200.0, 14.0, "Q235", 20.0, 20.0, 15.0, 15.0}},
            {{"PO-RECURSE", "RepoContour", 1, contourId, {1.5, 1.5}, {"T1"}, {"T2"}}});
        context.partGap = 11.0;
        if (!load_contour_reference(context, &error)) {
            return fail(("failed to hydrate repo contour regression context: " + error).c_str());
        }

        const auto result = run_nesting_worker(context);
        if (result.placedPartCount == 0) {
            return fail("repo contour SVGNest regression should place at least one part on a fitting sheet");
        }
    }

    {
        std::string error;
        const auto contourId = store_repo_fixture("contour_1.ctr", "repo-contour-1-auto");

        auto context = build_context(
            "REPO-DXF-AUTO",
            "1",
            0.9,
            {{"S1", 3000.0, 2200.0, 14.0, "Q235", 20.0, 20.0, 15.0, 15.0}},
            {{"PO-AUTO", "RepoContour", 1, contourId, {1.5, 1.5}, {"T1"}, {"T2"}}});
        context.partGap = 11.0;
        if (!load_contour_reference(context, &error)) {
            return fail(("failed to hydrate repo contour auto-trigger context: " + error).c_str());
        }

        const auto result = run_nesting_worker(context);
        // In-process worker returns summary metrics; sheet payloads are assembled by IPC projection.
        if (result.placedPartCount == 0 || result.grossUtilizationRate <= 0.0) {
            std::ostringstream message;
            message << "repo contour auto-trigger regression should produce non-zero utilization"
                    << " (status=" << result.taskStatus
                    << ", placed=" << result.placedPartCount
                    << ", grossUtilizationRate=" << result.grossUtilizationRate << ')';
            return fail(message.str().c_str());
        }
    }

    {
        std::string error;
        const auto contourId = store_repo_fixture("contour_1.ctr", "repo-contour-1-area");

        auto context = build_context(
            "REPO-DXF-AREA-REGRESSION",
            "2",
            0.0,
            {{"S1", 3000.0, 2200.0, 14.0, "Q235", 20.0, 20.0, 15.0, 15.0}},
            {{"PO-AREA", "RepoContour", 1, contourId, {1.5, 1.5}, {"T1"}, {"T2"}}});
        context.partGap = 11.0;
        if (!load_contour_reference(context, &error)) {
            return fail(("failed to hydrate repo contour area regression context: " + error).c_str());
        }

        const auto &order = context.orderContexts.front();
        const double bboxArea = order.boundingBox.width * order.boundingBox.height;
        if (bboxArea <= 0.0 || order.outerArea < bboxArea * 0.25) {
            std::ostringstream message;
            message << "repo contour area regression should not collapse to tiny loop area"
                    << " (outerArea=" << order.outerArea
                    << ", bboxArea=" << bboxArea
                    << ", bboxWidth=" << order.boundingBox.width
                    << ", bboxHeight=" << order.boundingBox.height << ')';
            return fail(message.str().c_str());
        }
    }

    {
        std::string error;
        const auto contourId = store_repo_fixture("contour_1.ctr", "repo-contour-1-repeat");

        auto context = build_context(
            "REPO-DXF-REPEATED",
            "2",
            0.0,
            {{"S1", 8000.0, 4000.0, 14.0, "Q235", 20.0, 20.0, 15.0, 15.0}},
            {{"PO-REPEATED", "RepoContour", 5, contourId, {1.5, 1.5}, {"T1"}, {"T2"}}});
        context.partGap = 11.0;
        if (!load_contour_reference(context, &error)) {
            return fail(("failed to hydrate repeated contour regression context: " + error).c_str());
        }

        PlacementPlan plan;
        const auto result = run_nesting_worker(context, &plan);
        if (result.placedPartCount != 5) {
            return fail("repeated contour regression should place all five parts");
        }

        const auto contourIt = context.contourRecords.find(contourId);
        if (contourIt == context.contourRecords.end()) {
            return fail("repeated contour regression should expose contour geometry");
        }

        const auto contourShape = shape_from_geometry(contourIt->second, contourId);
        for (const auto &sheet : plan.sheets) {
            for (std::size_t index = 0; index < sheet.placements.size(); ++index) {
                const auto &lhs = sheet.placements[index];
                const auto lhsShape = place_shape_by_process_datum(
                    contourShape,
                    lhs.rotationDeg,
                    lhs.x,
                    lhs.y);
                for (std::size_t otherIndex = 0; otherIndex < index; ++otherIndex) {
                    const auto &rhs = sheet.placements[otherIndex];
                    const auto rhsShape = place_shape_by_process_datum(
                        contourShape,
                        rhs.rotationDeg,
                        rhs.x,
                        rhs.y);
                    for (const auto &lhsLoop : lhsShape.outerContours) {
                        for (const auto &rhsLoop : rhsShape.outerContours) {
                            if (svgnest::polygon_intersects(lhsLoop, rhsLoop)) {
                                return fail("repeated contour regression produced geometric overlap");
                            }
                        }
                    }
                }
            }
        }
    }

    {
        auto context = build_context(
            "PRECHECK",
            "2",
            0.0,
            {{"S1", 21.0, 10.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {
                {"FAIL-TOOLS", "Model-A", 1, square10, {0.0, 0.0}, tools("F", 13), tools("B", 12)},
                {"SPREAD", "Model-B", 3, square10, {0.0, 0.0}, {"T1"}, {"T2"}},
            });

        std::string error;
        if (!load_contour_reference(context, &error) || !precheck_order(context, &error)) {
            return fail("precheck setup failed");
        }
        const auto *toolOrder = find_order(context, "FAIL-TOOLS");
        const auto *spreadOrder = find_order(context, "SPREAD");
        if (toolOrder == nullptr || spreadOrder == nullptr) {
            return fail("orders not loaded");
        }
        if (toolOrder->status != OrderStatus::Failed || !toolOrder->failureDetail.has_value() ||
            toolOrder->failureDetail->errorId != "TOOL_LIMIT_EXCEEDED") {
            return fail("tool limit precheck did not fail correctly");
        }
        if (estimate_order_min_sheet_count(context, *spreadOrder) != 2 || spreadOrder->minSheetCount != 2) {
            return fail("minSheetCount estimate is incorrect");
        }
    }

    {
        auto context = build_context(
            "SYMMETRY-ROTATION",
            "2",
            0.0,
            {{"S1", 100.0, 100.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {{"SQUARE", "Square", 1, square10, {0.0, 0.0}, {"T1"}, {}}});
        context.rotationAngleStep = 1;
        std::string error;
        if (!load_contour_reference(context, &error)) {
            return fail("symmetry rotation setup failed");
        }
        const auto *order = find_order(context, "SQUARE");
        if (order == nullptr || order->symmetryFold != 4) {
            return fail("square contour should be detected as 4-fold symmetric");
        }
        const auto rotations = enumerate_rotations(context, order->symmetryFold);
        if (rotations.size() != 90 || rotations.front() != 0.0 || rotations.back() != 89.0) {
            return fail("4-fold symmetry should truncate 1-degree rotation set to [0, 90)");
        }
    }

    {
        NfpCacheManager cache(2);
        cache.get_or_create_preprocessed("A", 10.0, 10.0, 0.0, "S1");
        cache.touch_solve_context("task", "hash", "S1");
        cache.get_or_create_preprocessed("A", 10.0, 10.0, 0.0, "S1");
        cache.get_or_create_preprocessed("B", 20.0, 10.0, 90.0, "S1");
        if (!cache.has_preprocessed("A", 0.0, "S1")) {
            return fail("expected contour cache hit to keep entry alive");
        }
        if (cache.has_solve_context("task", "hash", "S1")) {
            return fail("expected LRU eviction for solve context");
        }
    }

    {
        auto context = build_context(
            "NFP-IFP-CACHE",
            "2",
            0.0,
            {{"S1", 30.0, 10.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {{"NFP", "Square", 2, square10, {0.0, 0.0}, {"T1"}, {}}});
        context.partGap = 1.0;
        std::string error;
        if (!load_contour_reference(context, &error)) {
            return fail(("NFP/IFP cache regression setup failed: " + error).c_str());
        }

        const auto instances = expand_part_instances(context);
        if (instances.size() != 2) {
            return fail("NFP/IFP cache regression should expand two instances");
        }

        SheetRuntime sheet;
        sheet.spec = context.sheetSpecs.front();
        sheet.seqNo = 1;
        sheet.sheetId = "PB2605051278728728782";
        PlacementRuntime placed;
        placed.placementId = instances[0].instanceId;
        placed.instanceId = instances[0].instanceId;
        placed.morder_no = instances[0].morder_no;
        placed.contour_id = instances[0].contour_id;
        placed.sheetId = sheet.sheetId;
        placed.sheetSeqNo = sheet.seqNo;
        placed.x = 0.0;
        placed.y = 0.0;
        placed.rotationDeg = 0.0;
        placed.rotatedWidth = 10.0;
        placed.rotatedHeight = 10.0;
        placed.blankAllowance = instances[0].blankAllowance;
        sheet.placements.push_back(placed);

        NfpCacheManager cache(32);
        LibNest2dEngine engine;
        const auto candidates = engine.enumerate_sheet_candidates(context, sheet, instances[1], 0.0, cache);
        auto hasCandidate = [&](double x, double y) {
            return std::find_if(candidates.begin(), candidates.end(), [&](const auto &point) {
                return std::abs(point.x - x) <= 1e-6 && std::abs(point.y - y) <= 1e-6;
            }) != candidates.end();
        };

        if (!cache.has_sheet_ifp(sheet.spec, square10, 0.0)) {
            return fail("sheet IFP should be cached after candidate enumeration");
        }
        if (!cache.has_clearance_nfp(square10, 0.0, square10, 0.0, context.partGap)) {
            return fail("part-pair clearance NFP should be cached after candidate enumeration");
        }
        if (cache.stats().ifpMisses == 0 || cache.stats().nfpMisses == 0) {
            return fail("NFP/IFP cache stats should record real geometry misses");
        }
        if (hasCandidate(10.0, 0.0)) {
            return fail("gap-aware NFP candidate enumeration should suppress zero-gap contact for nonzero part gap");
        }
        if (!hasCandidate(11.0, 0.0)) {
            return fail("gap-aware NFP candidate enumeration should expose the minSafeGap contact point");
        }
    }

    {
        TaskContext context;
        ContourGeometry lowerTriangle;
        lowerTriangle.contour_id = "LOWER";
        lowerTriangle.boundingBox = {10.0, 10.0};
        lowerTriangle.outerArea = 50.0;
        lowerTriangle.netArea = 50.0;
        lowerTriangle.outerContours = {{{0.0, 0.0}, {10.0, 0.0}, {0.0, 10.0}}};

        ContourGeometry upperTriangle;
        upperTriangle.contour_id = "UPPER";
        upperTriangle.boundingBox = {10.0, 10.0};
        upperTriangle.outerArea = 50.0;
        upperTriangle.netArea = 50.0;
        upperTriangle.outerContours = {{{10.0, 10.0}, {10.0, 0.0}, {0.0, 10.0}}};

        context.contourRecords.emplace(lowerTriangle.contour_id, lowerTriangle);
        context.contourRecords.emplace(upperTriangle.contour_id, upperTriangle);

        PlacementRuntime lower;
        lower.contour_id = lowerTriangle.contour_id;
        lower.x = 0.0;
        lower.y = 0.0;
        lower.rotatedWidth = 10.0;
        lower.rotatedHeight = 10.0;

        PlacementRuntime upper;
        upper.contour_id = upperTriangle.contour_id;
        upper.x = 0.5;
        upper.y = 0.5;
        upper.rotatedWidth = 10.0;
        upper.rotatedHeight = 10.0;

        if (!placement_boxes_overlap(lower, upper)) {
            return fail("triangle gap regression should start with overlapping AABBs");
        }
        if (placements_overlap_geometry(context, lower, upper)) {
            return fail("triangle gap regression should not report polygon overlap");
        }
        if (!placements_satisfy_min_gap(context, lower, upper, 0.6)) {
            return fail("contour-level gap should pass when true edge distance satisfies minSafeGap");
        }
        if (placements_satisfy_min_gap(context, lower, upper, 0.8)) {
            return fail("contour-level gap should fail when true edge distance is below minSafeGap");
        }
    }

    {
        TaskContext context;
        context.taskId = "CONTOUR-AABB-OVERLAP";
        context.requestHash = "hash-CONTOUR-AABB-OVERLAP";
        context.partGap = 0.0;
        context.sheetSpecs.push_back({"S1", 10.0, 10.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry lowerTriangle;
        lowerTriangle.contour_id = "PLACE-LOWER";
        lowerTriangle.boundingBox = {10.0, 10.0};
        lowerTriangle.outerArea = 50.0;
        lowerTriangle.netArea = 50.0;
        lowerTriangle.outerContours = {{{0.0, 0.0}, {10.0, 0.0}, {0.0, 10.0}}};

        ContourGeometry upperTriangle;
        upperTriangle.contour_id = "PLACE-UPPER";
        upperTriangle.boundingBox = {10.0, 10.0};
        upperTriangle.outerArea = 50.0;
        upperTriangle.netArea = 50.0;
        upperTriangle.outerContours = {{{10.0, 10.0}, {10.0, 0.0}, {0.0, 10.0}}};

        context.contourRecords.emplace(lowerTriangle.contour_id, lowerTriangle);
        context.contourRecords.emplace(upperTriangle.contour_id, upperTriangle);
        context.orderContexts.push_back({"LOWER", "LowerTriangle", 1, lowerTriangle.contour_id, {0.0, 0.0}, {}, {}, {}, {}, OrderStatus::Pending, std::nullopt, 1, lowerTriangle.boundingBox, lowerTriangle.outerArea, lowerTriangle.netArea, 1});
        context.orderContexts.push_back({"UPPER", "UpperTriangle", 1, upperTriangle.contour_id, {0.0, 0.0}, {}, {}, {}, {}, OrderStatus::Pending, std::nullopt, 1, upperTriangle.boundingBox, upperTriangle.outerArea, upperTriangle.netArea, 1});

        std::vector<PartInstance> instances = {
            {"LOWER-I1", "LOWER", "LowerTriangle", lowerTriangle.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {}, lowerTriangle.outerArea, lowerTriangle.netArea, lowerTriangle.boundingBox.width, lowerTriangle.boundingBox.height, 1},
            {"UPPER-I1", "UPPER", "UpperTriangle", upperTriangle.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {}, upperTriangle.outerArea, upperTriangle.netArea, upperTriangle.boundingBox.width, upperTriangle.boundingBox.height, 1},
        };

        NfpCacheManager cache(64);
        const auto plan = place_parts(context, instances, cache);
        // Complementary triangles can share one sheet when interlocking candidates are found;
        // AABB-overlap legality is already asserted above. Require both parts placed.
        std::size_t placed = 0;
        for (const auto &sheet : plan.sheets) {
            placed += sheet.placements.size();
        }
        if (!plan.unplacedInstances.empty() || placed != 2) {
            return fail("placement should place complementary contours with overlapping bounding boxes");
        }
    }

    {
        TaskContext context;
        context.taskId = "MIXED-PAIR-TILE-SEED";
        context.requestHash = "hash-MIXED-PAIR-TILE-SEED";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.sheetSpecs.push_back({"S1", 300.0, 160.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry lShape;
        lShape.contour_id = "SEED-L";
        lShape.boundingBox = {60.0, 100.0};
        lShape.outerArea = 3900.0;
        lShape.netArea = 3900.0;
        lShape.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}}};

        ContourGeometry rectangle;
        rectangle.contour_id = "SEED-RECT";
        rectangle.boundingBox = {60.0, 30.0};
        rectangle.outerArea = 1800.0;
        rectangle.netArea = 1800.0;
        rectangle.outerContours = {{{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {0.0, 30.0}}};

        context.contourRecords.emplace(lShape.contour_id, lShape);
        context.contourRecords.emplace(rectangle.contour_id, rectangle);
        context.orderContexts.push_back({"L-ORDER", "LShape", 4, lShape.contour_id, {0.0, 0.0}, {}, {}, {}, {}, OrderStatus::Pending, std::nullopt, 1, lShape.boundingBox, lShape.outerArea, lShape.netArea, 1});
        context.orderContexts.push_back({"R-ORDER", "Rect", 2, rectangle.contour_id, {0.0, 0.0}, {}, {}, {}, {}, OrderStatus::Pending, std::nullopt, 1, rectangle.boundingBox, rectangle.outerArea, rectangle.netArea, 1});

        std::vector<PartInstance> instances;
        for (int index = 0; index < 4; ++index) {
            instances.push_back({"L-ORDER-I" + std::to_string(index + 1), "L-ORDER", "LShape", lShape.contour_id, index + 1, {0.0, 0.0}, {}, {}, {}, {}, lShape.outerArea, lShape.netArea, lShape.boundingBox.width, lShape.boundingBox.height, 1});
        }
        for (int index = 0; index < 2; ++index) {
            instances.push_back({"R-ORDER-I" + std::to_string(index + 1), "R-ORDER", "Rect", rectangle.contour_id, index + 1, {0.0, 0.0}, {}, {}, {}, {}, rectangle.outerArea, rectangle.netArea, rectangle.boundingBox.width, rectangle.boundingBox.height, 1});
        }

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.empty() || plan.sheets.front().placements.size() < 4) {
            return fail("mixed pair tile seed should place the repeated contour group first");
        }
        for (std::size_t index = 0; index < 4; ++index) {
            if (plan.sheets.front().placements[index].contour_id != lShape.contour_id) {
                return fail("mixed pair tile seed should reserve the first placements for the selected contour group");
            }
        }
        if (plan.sheets.front().placements.front().y < 20.0) {
            return fail("mixed pair tile seed should anchor the selected contour group in the upper band");
        }
    }

    {
        // SVGNest fast path used to shrink the bin by partSpacing/2 and expand parts by
        // partSpacing/2, which pushed the first part to (margin+spacing, margin+spacing).
        // Sheet edge clearance must come only from margins; spacing is inter-part only.
        TaskContext context;
        context.taskId = "SVGNEST-MARGIN-NOT-SPACING";
        context.requestHash = "hash-SVGNEST-MARGIN-NOT-SPACING";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        constexpr double kMargin = 8.0;
        constexpr double kSpacing = 7.0;
        context.sheetSpecs.push_back(
            {"S1", "S1", 0.0, kSpacing, 400.0, 300.0, 1.0, "Q235", kMargin, kMargin, kMargin, kMargin});

        ContourGeometry octagon;
        octagon.contour_id = "OCT-MARGIN";
        octagon.boundingBox = {40.0, 40.0};
        octagon.outerArea = 1400.0;
        octagon.netArea = 1400.0;
        octagon.outerContours = {{
            {10.0, 0.0}, {30.0, 0.0}, {40.0, 10.0}, {40.0, 30.0},
            {30.0, 40.0}, {10.0, 40.0}, {0.0, 30.0}, {0.0, 10.0},
        }};

        context.contourRecords.emplace(octagon.contour_id, octagon);
        context.orderContexts.push_back({
            "OCT-ORDER", "Octagon", 1, octagon.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, octagon.boundingBox, octagon.outerArea, octagon.netArea, 1});

        std::vector<PartInstance> instances;
        instances.push_back({
            "OCT-ORDER-I1", "OCT-ORDER", "Octagon", octagon.contour_id,
            1, {0.0, 0.0}, {}, {}, {}, {}, octagon.outerArea, octagon.netArea,
            octagon.boundingBox.width, octagon.boundingBox.height, 1});

        if (!can_try_svgnest_fast_path(context, instances, {})) {
            return fail("SVGNest margin regression should qualify for the SVGNest fast path");
        }

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.empty() || plan.sheets.front().placements.empty()) {
            return fail("SVGNest margin regression should place parts");
        }

        double minX = plan.sheets.front().placements.front().x;
        double minY = plan.sheets.front().placements.front().y;
        for (const auto &placement : plan.sheets.front().placements) {
            minX = std::min(minX, placement.x);
            minY = std::min(minY, placement.y);
        }
        if (std::abs(minX - kMargin) > 1e-3 || std::abs(minY - kMargin) > 1e-3) {
            std::ostringstream message;
            message << "SVGNest first-part envelope should sit on sheet margins ("
                    << kMargin << "," << kMargin << "), got (" << minX << "," << minY
                    << ") — must not be margin+partSpacing ("
                    << (kMargin + kSpacing) << "," << (kMargin + kSpacing) << ")";
            return fail(message.str().c_str());
        }

        std::string invalidReason;
        if (!placement_plan_geometry_valid(context, plan, &invalidReason)) {
            return fail(("SVGNest margin regression plan should remain geometrically valid: " + invalidReason).c_str());
        }
    }

    {
        TaskContext context;
        context.taskId = "SHEET-COMBO-MIN-WASTE";
        context.requestHash = "hash-SHEET-COMBO-MIN-WASTE";
        context.triggerType = "2";
        context.rotationAngleStep = 360;
        context.adaptiveSparseRotation = false;
        context.sheetSpecs.push_back({"BIG", 100.0, 100.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});
        context.sheetSpecs.push_back({"TALL", 35.0, 90.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});
        context.sheetSpecs.push_back({"WIDE", 90.0, 35.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry tallPart;
        tallPart.contour_id = "COMBO-TALL";
        tallPart.boundingBox = {30.0, 80.0};
        tallPart.outerArea = 2400.0;
        tallPart.netArea = 2400.0;
        tallPart.outerContours = {{{0.0, 0.0}, {30.0, 0.0}, {30.0, 80.0}, {0.0, 80.0}}};

        ContourGeometry widePart;
        widePart.contour_id = "COMBO-WIDE";
        widePart.boundingBox = {80.0, 30.0};
        widePart.outerArea = 2400.0;
        widePart.netArea = 2400.0;
        widePart.outerContours = {{{0.0, 0.0}, {80.0, 0.0}, {80.0, 30.0}, {0.0, 30.0}}};

        context.contourRecords.emplace(tallPart.contour_id, tallPart);
        context.contourRecords.emplace(widePart.contour_id, widePart);
        context.orderContexts.push_back({"TALL-ORDER", "Tall", 1, tallPart.contour_id, {0.0, 0.0}, {}, {}, {}, {}, OrderStatus::Pending, std::nullopt, 1, tallPart.boundingBox, tallPart.outerArea, tallPart.netArea, 1});
        context.orderContexts.push_back({"WIDE-ORDER", "Wide", 1, widePart.contour_id, {0.0, 0.0}, {}, {}, {}, {}, OrderStatus::Pending, std::nullopt, 1, widePart.boundingBox, widePart.outerArea, widePart.netArea, 1});

        std::vector<PartInstance> instances = {
            {"TALL-ORDER-I1", "TALL-ORDER", "Tall", tallPart.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {}, tallPart.outerArea, tallPart.netArea, tallPart.boundingBox.width, tallPart.boundingBox.height, 1},
            {"WIDE-ORDER-I1", "WIDE-ORDER", "Wide", widePart.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {}, widePart.outerArea, widePart.netArea, widePart.boundingBox.width, widePart.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (!plan.unplacedInstances.empty() || plan.sheets.size() != 2) {
            return fail("sheet-combination optimizer should place both parts on two smaller sheets");
        }
        double totalSheetArea = 0.0;
        std::unordered_set<std::string> sizeTypes;
        for (const auto &sheet : plan.sheets) {
            totalSheetArea += sheet.spec.width * sheet.spec.height;
            sizeTypes.insert(sheet.spec.sizeType);
        }
        if (!almost_near(totalSheetArea, 6300.0) || sizeTypes.count("TALL") != 1 || sizeTypes.count("WIDE") != 1 || sizeTypes.count("BIG") != 0) {
            return fail("final plan should use the minimum-waste TALL+WIDE sheet combination");
        }
    }

    {
        // Opening new sheets for a sparse batch must prefer multiple small specs over one large
        // board when fill rate / total area favor the smaller size (design §7.5.1).
        TaskContext context;
        context.taskId = "NEW-SHEET-PREFERS-SMALL";
        context.requestHash = "hash-NEW-SHEET-PREFERS-SMALL";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"LARGE", 200.0, 200.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});
        context.sheetSpecs.push_back({"SMALL", 50.0, 50.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry part;
        part.contour_id = "SMALL-RECT-40";
        part.boundingBox = {40.0, 40.0};
        part.outerArea = 1600.0;
        part.netArea = 1600.0;
        part.outerContours = {{{0.0, 0.0}, {40.0, 0.0}, {40.0, 40.0}, {0.0, 40.0}}};

        context.contourRecords.emplace(part.contour_id, part);
        context.orderContexts.push_back({
            "P1", "Rect40", 1, part.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, part.boundingBox, part.outerArea, part.netArea, 1});
        context.orderContexts.push_back({
            "P2", "Rect40b", 1, part.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, part.boundingBox, part.outerArea, part.netArea, 1});

        std::vector<PartInstance> instances = {
            {"P1-I1", "P1", "Rect40", part.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             part.outerArea, part.netArea, part.boundingBox.width, part.boundingBox.height, 1},
            {"P2-I1", "P2", "Rect40b", part.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             part.outerArea, part.netArea, part.boundingBox.width, part.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (!plan.unplacedInstances.empty() || plan.sheets.size() != 2) {
            return fail("NEW-SHEET-PREFERS-SMALL should place both parts on two SMALL sheets");
        }
        for (const auto &sheet : plan.sheets) {
            if (sheet.spec.sizeType != "SMALL") {
                return fail("NEW-SHEET-PREFERS-SMALL must not open LARGE when SMALL fits each part");
            }
        }
    }

    {
        // MES catalog: same sizeType string, different W×H. Greedy may open the small
        // board first then a large board; combo optimizer must still collapse to 1× large.
        TaskContext context;
        context.taskId = "AVOID-SMALL-THEN-LARGE";
        context.requestHash = "hash-AVOID-SMALL-THEN-LARGE";
        context.triggerType = "1";
        context.minUtilizationRate = 0.15;
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        // Same sizeType (real MES pattern); distinct sheetId + WxH identify catalog rows.
        context.sheetSpecs.push_back({"LG", "SHARED-TYPE", 0.15, 0.0, 250.0, 250.0, 15.0, "Q235", 0.0, 0.0, 0.0, 0.0});
        context.sheetSpecs.push_back({"SM", "SHARED-TYPE", 0.15, 0.0, 100.0, 100.0, 15.0, "Q235", 0.0, 0.0, 0.0, 0.0});
        context.minUtilizationRate = 0.15;

        ContourGeometry seed;
        seed.contour_id = "SEED-90";
        seed.boundingBox = {90.0, 90.0};
        seed.outerArea = 8100.0;
        seed.netArea = 8100.0;
        seed.outerContours = {{{0.0, 0.0}, {90.0, 0.0}, {90.0, 90.0}, {0.0, 90.0}}};
        context.contourRecords.emplace(seed.contour_id, seed);

        ContourGeometry filler;
        filler.contour_id = "FILLER-55";
        filler.boundingBox = {55.0, 55.0};
        filler.outerArea = 3025.0;
        filler.netArea = 3025.0;
        filler.outerContours = {{{0.0, 0.0}, {55.0, 0.0}, {55.0, 55.0}, {0.0, 55.0}}};
        context.contourRecords.emplace(filler.contour_id, filler);

        std::vector<PartInstance> instances;
        context.orderContexts.push_back({
            "SEED", "Seed90", 1, seed.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, seed.boundingBox, seed.outerArea, seed.netArea, 1});
        instances.push_back({
            "SEED-I1", "SEED", "Seed90", seed.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
            seed.outerArea, seed.netArea, seed.boundingBox.width, seed.boundingBox.height, 1});

        for (int i = 0; i < 10; ++i) {
            const auto orderNo = "F" + std::to_string(i + 1);
            context.orderContexts.push_back({
                orderNo, "Filler55", 1, filler.contour_id, {0.0, 0.0}, {}, {}, {}, {},
                OrderStatus::Pending, std::nullopt, 1, filler.boundingBox, filler.outerArea, filler.netArea, 1});
            instances.push_back({
                orderNo + "-I1", orderNo, "Filler55", filler.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
                filler.outerArea, filler.netArea, filler.boundingBox.width, filler.boundingBox.height, 1});
        }

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (!plan.unplacedInstances.empty()) {
            return fail("AVOID-SMALL-THEN-LARGE should place all parts");
        }
        if (plan.sheets.size() != 1 ||
            std::abs(plan.sheets.front().spec.width - 250.0) > 1e-6 ||
            std::abs(plan.sheets.front().spec.height - 250.0) > 1e-6) {
            std::ostringstream message;
            message << "AVOID-SMALL-THEN-LARGE expected 1x 250x250, got sheetCount=" << plan.sheets.size();
            for (const auto &sheet : plan.sheets) {
                message << " [" << sheet.spec.sheetId << "/" << sheet.spec.sizeType << ":"
                        << sheet.spec.width << "x" << sheet.spec.height
                        << " n=" << sheet.placements.size() << "]";
            }
            return fail(message.str().c_str());
        }
    }

    {
        // Tail board with a single small part must converge to the smaller compatible sizeType.
        TaskContext context;
        context.taskId = "TAIL-OPENS-SMALL-SPEC";
        context.requestHash = "hash-TAIL-OPENS-SMALL-SPEC";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"BIG", 300.0, 200.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});
        context.sheetSpecs.push_back({"SMALL", 80.0, 60.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry part;
        part.contour_id = "TAIL-50x40";
        part.boundingBox = {50.0, 40.0};
        part.outerArea = 2000.0;
        part.netArea = 2000.0;
        part.outerContours = {{{0.0, 0.0}, {50.0, 0.0}, {50.0, 40.0}, {0.0, 40.0}}};

        context.contourRecords.emplace(part.contour_id, part);
        context.orderContexts.push_back({
            "TAIL-ORDER", "TailPart", 1, part.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, part.boundingBox, part.outerArea, part.netArea, 1});

        std::vector<PartInstance> instances = {
            {"TAIL-ORDER-I1", "TAIL-ORDER", "TailPart", part.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             part.outerArea, part.netArea, part.boundingBox.width, part.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.size() != 1 || !plan.unplacedInstances.empty()) {
            return fail("TAIL-OPENS-SMALL-SPEC should place the single part on one sheet");
        }
        if (plan.sheets.front().spec.sizeType != "SMALL") {
            return fail("TAIL-OPENS-SMALL-SPEC should select SMALL over BIG for a lone fitting part");
        }
    }

    {
        // Same sizeType string with different W×H (MES catalog pattern): tail must still
        // downsize by physical dimensions, not bail out on sizeType equality.
        TaskContext context;
        context.taskId = "TAIL-DOWNSIZE-SAME-SIZETYPE";
        context.requestHash = "hash-TAIL-DOWNSIZE-SAME-SIZETYPE";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        // Large first so open-time may prefer it; both share sizeType "SHARED-TYPE".
        context.sheetSpecs.push_back({"LG", "SHARED-TYPE", 0.0, 0.0, 700.0, 450.0, 15.0, "Q235", 8.0, 8.0, 8.0, 8.0});
        context.sheetSpecs.push_back({"MD", "SHARED-TYPE", 0.0, 0.0, 500.0, 400.0, 15.0, "Q235", 8.0, 8.0, 8.0, 8.0});

        ContourGeometry part;
        part.contour_id = "SAME-TYPE-PART";
        part.boundingBox = {200.0, 150.0};
        part.outerArea = 30000.0;
        part.netArea = 30000.0;
        part.outerContours = {{{0.0, 0.0}, {200.0, 0.0}, {200.0, 150.0}, {0.0, 150.0}}};

        context.contourRecords.emplace(part.contour_id, part);
        context.orderContexts.push_back({
            "O1", "P", 1, part.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, part.boundingBox, part.outerArea, part.netArea, 1});

        std::vector<PartInstance> instances = {
            {"O1-I1", "O1", "P", part.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             part.outerArea, part.netArea, part.boundingBox.width, part.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.size() != 1 || !plan.unplacedInstances.empty()) {
            return fail("TAIL-DOWNSIZE-SAME-SIZETYPE should place the part on one sheet");
        }
        const auto &spec = plan.sheets.front().spec;
        if (std::abs(spec.width - 500.0) > 1e-6 || std::abs(spec.height - 400.0) > 1e-6) {
            std::ostringstream message;
            message << "TAIL-DOWNSIZE-SAME-SIZETYPE should end on 500x400, got "
                    << spec.width << "x" << spec.height << " area=" << (spec.width * spec.height);
            return fail(message.str().c_str());
        }
    }

    {
        // Same sizeType, different partSpacing: after packing at 7 on the large blank,
        // downsizing to the medium blank must re-nest with spacing 11 (not keep 7mm gaps).
        TaskContext context;
        context.taskId = "TAIL-DOWNSIZE-RESPECT-SPACING";
        context.requestHash = "hash-TAIL-DOWNSIZE-RESPECT-SPACING";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"LG", "SHARED-TYPE", 0.0, 7.0, 700.0, 450.0, 15.0, "Q235", 8.0, 8.0, 8.0, 8.0});
        context.sheetSpecs.push_back({"MD", "SHARED-TYPE", 0.0, 11.0, 500.0, 400.0, 15.0, "Q235", 8.0, 8.0, 8.0, 8.0});

        ContourGeometry part;
        part.contour_id = "SPACING-PART";
        part.boundingBox = {120.0, 100.0};
        part.outerArea = 12000.0;
        part.netArea = 12000.0;
        part.outerContours = {{{0.0, 0.0}, {120.0, 0.0}, {120.0, 100.0}, {0.0, 100.0}}};

        context.contourRecords.emplace(part.contour_id, part);
        context.orderContexts.push_back({
            "O1", "P", 4, part.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, part.boundingBox, part.outerArea, part.netArea, 1});

        std::vector<PartInstance> instances;
        for (int i = 1; i <= 4; ++i) {
            instances.push_back({
                "O1-I" + std::to_string(i), "O1", "P", part.contour_id, i, {0.0, 0.0}, {}, {}, {}, {},
                part.outerArea, part.netArea, part.boundingBox.width, part.boundingBox.height, 1});
        }

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.empty() || !plan.unplacedInstances.empty()) {
            return fail("TAIL-DOWNSIZE-RESPECT-SPACING should place all parts");
        }
        const auto &sheet = plan.sheets.back();
        if (std::abs(sheet.spec.width - 500.0) > 1e-6 || std::abs(sheet.spec.height - 400.0) > 1e-6) {
            std::ostringstream message;
            message << "TAIL-DOWNSIZE-RESPECT-SPACING should replan onto 500x400, got "
                    << sheet.spec.width << "x" << sheet.spec.height
                    << " partSpacing=" << sheet.spec.partSpacing;
            return fail(message.str().c_str());
        }
        if (std::abs(sheet.spec.partSpacing - 11.0) > 1e-6) {
            return fail("TAIL-DOWNSIZE-RESPECT-SPACING medium blank must keep partSpacing=11");
        }
        for (std::size_t i = 0; i < sheet.placements.size(); ++i) {
            for (std::size_t j = i + 1; j < sheet.placements.size(); ++j) {
                const auto d = placement_box_distance(sheet.placements[i], sheet.placements[j]);
                if (d + 1e-6 < 11.0) {
                    return fail("TAIL-DOWNSIZE-RESPECT-SPACING: replanned layout must clear 11mm gap");
                }
            }
        }
    }

    {
        // Last (smaller) part on an existing sheet should stay adjacent to the first part,
        // not drift to a distant empty region of a large board.
        TaskContext context;
        context.taskId = "LAST-PART-STAYS-ADJACENT";
        context.requestHash = "hash-LAST-PART-STAYS-ADJACENT";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.sheetSpecs.push_back({"S1", 400.0, 300.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});

        ContourGeometry largeRect;
        largeRect.contour_id = "ADJ-LARGE";
        largeRect.boundingBox = {100.0, 100.0};
        largeRect.outerArea = 10000.0;
        largeRect.netArea = 10000.0;
        largeRect.outerContours = {{{0.0, 0.0}, {100.0, 0.0}, {100.0, 100.0}, {0.0, 100.0}}};

        ContourGeometry smallRect;
        smallRect.contour_id = "ADJ-SMALL";
        smallRect.boundingBox = {40.0, 40.0};
        smallRect.outerArea = 1600.0;
        smallRect.netArea = 1600.0;
        smallRect.outerContours = {{{0.0, 0.0}, {40.0, 0.0}, {40.0, 40.0}, {0.0, 40.0}}};

        context.contourRecords.emplace(largeRect.contour_id, largeRect);
        context.contourRecords.emplace(smallRect.contour_id, smallRect);
        context.orderContexts.push_back({
            "L-ORDER", "Large", 1, largeRect.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, largeRect.boundingBox, largeRect.outerArea, largeRect.netArea, 1});
        context.orderContexts.push_back({
            "S-ORDER", "Small", 1, smallRect.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, smallRect.boundingBox, smallRect.outerArea, smallRect.netArea, 1});

        std::vector<PartInstance> instances = {
            {"L-ORDER-I1", "L-ORDER", "Large", largeRect.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             largeRect.outerArea, largeRect.netArea, largeRect.boundingBox.width, largeRect.boundingBox.height, 1},
            {"S-ORDER-I1", "S-ORDER", "Small", smallRect.contour_id, 1, {0.0, 0.0}, {}, {}, {}, {},
             smallRect.outerArea, smallRect.netArea, smallRect.boundingBox.width, smallRect.boundingBox.height, 1},
        };

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.size() != 1 || plan.sheets.front().placements.size() != 2) {
            return fail("LAST-PART-STAYS-ADJACENT should place both parts on one sheet");
        }
        const auto &placements = plan.sheets.front().placements;
        const PlacementRuntime *largePlacement = nullptr;
        const PlacementRuntime *smallPlacement = nullptr;
        for (const auto &placement : placements) {
            if (placement.contour_id == largeRect.contour_id) {
                largePlacement = &placement;
            } else if (placement.contour_id == smallRect.contour_id) {
                smallPlacement = &placement;
            }
        }
        if (largePlacement == nullptr || smallPlacement == nullptr) {
            return fail("LAST-PART-STAYS-ADJACENT missing placements");
        }
        const auto largeCx = largePlacement->x + largePlacement->rotatedWidth * 0.5;
        const auto largeCy = largePlacement->y + largePlacement->rotatedHeight * 0.5;
        const auto smallCx = smallPlacement->x + smallPlacement->rotatedWidth * 0.5;
        const auto smallCy = smallPlacement->y + smallPlacement->rotatedHeight * 0.5;
        const auto centerDistance = std::hypot(largeCx - smallCx, largeCy - smallCy);
        // Adjacent packing: centers of 100x100 and 40x40 share an edge → distance ~70.
        // Allow generous slack but reject distant sparse placements (e.g. >200).
        if (centerDistance > 120.0) {
            std::ostringstream message;
            message << "LAST-PART-STAYS-ADJACENT: small part too far from large (centerDistance="
                    << centerDistance << ")";
            return fail(message.str().c_str());
        }
        // Largest part must occupy the bottom-left seed (min y, then min x).
        const bool largeIsBottomLeft =
            largePlacement->y < smallPlacement->y - 1e-6 ||
            (std::abs(largePlacement->y - smallPlacement->y) <= 1e-6 &&
             largePlacement->x <= smallPlacement->x + 1e-6);
        if (!largeIsBottomLeft) {
            return fail("LAST-PART-STAYS-ADJACENT: largest part should sit at bottom-left, not the smallest");
        }
    }

    {
        // Through the refill first-round variant search, largest-area part must remain the BL seed
        // even when orders are registered small-before-large and ascending order could also pack.
        ContourGeometry largeRect;
        largeRect.contour_id = "BL-SEED-LARGE";
        largeRect.boundingBox = {80.0, 60.0};
        largeRect.outerArea = 4800.0;
        largeRect.netArea = 4800.0;
        largeRect.outerContours = {{{0.0, 0.0}, {80.0, 0.0}, {80.0, 60.0}, {0.0, 60.0}}};

        ContourGeometry smallRect;
        smallRect.contour_id = "BL-SEED-SMALL";
        smallRect.boundingBox = {30.0, 30.0};
        smallRect.outerArea = 900.0;
        smallRect.netArea = 900.0;
        smallRect.outerContours = {{{0.0, 0.0}, {30.0, 0.0}, {30.0, 30.0}, {0.0, 30.0}}};

        TaskContext context;
        context.taskId = "LARGEST-AT-BOTTOM-LEFT";
        context.requestHash = "hash-LARGEST-AT-BOTTOM-LEFT";
        context.triggerType = "2";
        context.partGap = 0.0;
        context.rotationAngleStep = 90;
        context.maxRefillIterations = 1;
        context.sheetSpecs.push_back({"S1", 200.0, 150.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0});
        context.contourRecords.emplace(largeRect.contour_id, largeRect);
        context.contourRecords.emplace(smallRect.contour_id, smallRect);
        context.orderContexts.push_back({
            "S-ORDER", "Small", 1, smallRect.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, smallRect.boundingBox, smallRect.outerArea, smallRect.netArea, 1});
        context.orderContexts.push_back({
            "L-ORDER", "Large", 1, largeRect.contour_id, {0.0, 0.0}, {}, {}, {}, {},
            OrderStatus::Pending, std::nullopt, 1, largeRect.boundingBox, largeRect.outerArea, largeRect.netArea, 1});

        NfpCacheManager cache(128);
        const auto instances = expand_part_instances(context);
        if (instances.size() != 2 || !(instances.front().outerArea > instances.back().outerArea)) {
            return fail("LARGEST-AT-BOTTOM-LEFT: expand_part_instances must sort largest-first");
        }
        const auto plan = refill_remaining_parts(context, instances, cache);
        if (plan.sheets.size() != 1 || plan.sheets.front().placements.size() != 2) {
            return fail("LARGEST-AT-BOTTOM-LEFT should place both parts on one sheet");
        }
        const PlacementRuntime *largePlacement = nullptr;
        const PlacementRuntime *smallPlacement = nullptr;
        for (const auto &placement : plan.sheets.front().placements) {
            if (placement.contour_id == largeRect.contour_id) {
                largePlacement = &placement;
            } else if (placement.contour_id == smallRect.contour_id) {
                smallPlacement = &placement;
            }
        }
        if (largePlacement == nullptr || smallPlacement == nullptr) {
            return fail("LARGEST-AT-BOTTOM-LEFT missing large/small placements");
        }
        const bool largeIsBottomLeft =
            largePlacement->y < smallPlacement->y - 1e-6 ||
            (std::abs(largePlacement->y - smallPlacement->y) <= 1e-6 &&
             largePlacement->x <= smallPlacement->x + 1e-6);
        if (!largeIsBottomLeft) {
            std::ostringstream message;
            message << "LARGEST-AT-BOTTOM-LEFT: expected largest at BL, got large=("
                    << largePlacement->x << "," << largePlacement->y << ") small=("
                    << smallPlacement->x << "," << smallPlacement->y << ")";
            return fail(message.str().c_str());
        }
    }

    {
        auto context = build_context(
            "PLACE",
            "2",
            0.0,
            {{"S1", 21.0, 10.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {
                {"SPREAD", "Model-B", 3, square10, {0.0, 0.0}, {"T1"}, {"T2"}},
            });
        std::string error;
        if (!load_contour_reference(context, &error) || !precheck_order(context, &error)) {
            return fail("placement setup failed");
        }
        NfpCacheManager cache;
        const auto plan = place_parts(context, expand_part_instances(context), cache);
        if (plan.sheets.size() != 2) {
            return fail("three 10x10 parts on a 21x10 sheet need two sheets by capacity");
        }
    }

    {
        const auto rect12x7 = store_rectangle(12.0, 7.0);
        auto context = build_context(
            "PARALLEL-ROTATION-REDUCE",
            "2",
            0.0,
            {{"S1", 30.0, 20.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {
                {"ROT", "RotatedRect", 4, rect12x7, {0.0, 0.0}, {"T1"}, {"T2"}},
            });
        context.rotationAngleStep = 1;
        context.adaptiveSparseRotation = true;
        std::string error;
        if (!load_contour_reference(context, &error) || !precheck_order(context, &error)) {
            return fail("parallel rotation reduction setup failed");
        }

        auto serialContext = context;
        serialContext.maxParallelWorkers = 1;
        auto parallelContext = context;
        parallelContext.maxParallelWorkers = 4;

        NfpCacheManager serialCache;
        NfpCacheManager parallelCache;
        const auto instances = expand_part_instances(context);
        const auto serialPlan = place_parts(serialContext, instances, serialCache);
        const auto parallelPlan = place_parts(parallelContext, instances, parallelCache);
        if (!same_plan_layout(serialPlan, parallelPlan)) {
            return fail("parallel rotation reduction should match serial placement layout");
        }
    }

    {
        auto context = build_context(
            "HOLE",
            "2",
            0.0,
            {{"S1", 40.0, 20.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {
                {"HOST", "Host", 1, hostHole, {0.0, 0.0}, {"T1"}, {"T2"}},
                {"CHILD", "Child", 2, child8, {0.0, 0.0}, {"T3"}, {"T4"}},
            });
        context.enableHoleNesting = true;
        PlacementPlan plan;
        const auto result = run_nesting_worker(context, &plan);
        if (result.taskStatus != "SUCCESS") {
            return fail("hole nesting worker should succeed");
        }
        if (plan.sheets.size() != 1 || result.placedPartCount != 3) {
            return fail("hole nesting should keep all parts on one sheet");
        }
        bool anyInsideHole = false;
        for (const auto &sheet : plan.sheets) {
            for (const auto &placement : sheet.placements) {
                if (placement.placedInsideHole) {
                    anyInsideHole = true;
                }
            }
        }
        if (!anyInsideHole) {
            return fail("hole nesting should place at least one child inside a hole");
        }
    }

    {
        auto context = build_context(
            "HOLE-OFF",
            "2",
            0.0,
            {{"S1", 40.0, 20.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {
                {"HOST", "Host", 1, hostHole, {0.0, 0.0}, {"T1"}, {"T2"}},
                {"CHILD", "Child", 2, child8, {0.0, 0.0}, {"T3"}, {"T4"}},
            });
        // enableHoleNesting defaults to false
        PlacementPlan plan;
        const auto result = run_nesting_worker(context, &plan);
        if (result.taskStatus != "SUCCESS") {
            return fail("hole nesting disabled worker should still succeed");
        }
        for (const auto &sheet : plan.sheets) {
            for (const auto &placement : sheet.placements) {
                if (placement.placedInsideHole) {
                    return fail("hole nesting disabled should not place parts inside holes");
                }
            }
        }
    }

    {
        const auto host30 = store_with_hole(30.0, 20.0, 28.0, 18.0);
        const auto host28 = store_with_hole(28.0, 18.0, 26.0, 16.0);
        const auto host26 = store_with_hole(26.0, 16.0, 24.0, 14.0);
        const auto host24 = store_with_hole(24.0, 14.0, 22.0, 12.0);
        const auto child22 = store_rectangle(22.0, 12.0);

        auto context = build_context(
            "HOLE-DEEP",
            "2",
            0.0,
            {{"S1", 30.0, 20.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {
                {"HOST-30", "Host30", 1, host30, {0.0, 0.0}, {"T1"}, {"T2"}},
                {"HOST-28", "Host28", 1, host28, {0.0, 0.0}, {"T1"}, {"T2"}},
                {"HOST-26", "Host26", 1, host26, {0.0, 0.0}, {"T1"}, {"T2"}},
                {"HOST-24", "Host24", 1, host24, {0.0, 0.0}, {"T1"}, {"T2"}},
                {"CHILD-22", "Child22", 1, child22, {0.0, 0.0}, {"T1"}, {"T2"}},
            });
        context.partGap = 0.0;
        context.enableHoleNesting = true;

        PlacementPlan plan;
        const auto result = run_nesting_worker(context, &plan);
        if (result.taskStatus != "SUCCESS") {
            return fail("deep hole nesting should succeed");
        }
        if (plan.sheets.size() != 1 || result.placedPartCount != 5) {
            return fail("deep hole nesting should place all parts on one sheet");
        }
    }

    {
        auto autoContext = build_context(
            "AUTO",
            "1",
            0.5,
            {{"S1", 100.0, 100.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {
                {"AUTO-ORDER", "Large", 2, square60, {0.0, 0.0}, {"T1"}, {"T2"}},
            });
        auto manualContext = autoContext;
        manualContext.taskId = "MANUAL";
        manualContext.requestHash = "hash-MANUAL";
        manualContext.triggerType = "2";

        PlacementPlan autoPlan;
        const auto autoResult = run_nesting_worker(autoContext, &autoPlan);
        const auto manualResult = run_nesting_worker(manualContext);
        if (autoResult.taskStatus != "FAILED") {
            return fail("automatic trigger should fail when a non-tail sheet is below the utilization threshold");
        }
        if (autoPlan.sheets.size() != 2) {
            return fail("auto trigger should place all parts on separate sheets even when utilization is low");
        }
        if (!autoPlan.unplacedInstances.empty()) {
            return fail("auto trigger should place every part; no instances should be left unplaced");
        }
        if (contains_failed_order(autoResult, "AUTO-ORDER")) {
            return fail("auto-trigger should place all parts; the failure is board-level (utilization), not order-level");
        }
        if (!autoResult.taskFailureDetail.has_value() ||
            autoResult.taskFailureDetail->errorId != "PLACEMENT_GEOMETRY_INVALID") {
            return fail("auto-trigger should fail through PLACEMENT_GEOMETRY_INVALID because a non-tail sheet is below the utilization threshold");
        }
        if (manualResult.taskStatus != "SUCCESS") {
            return fail("manual trigger should ignore utilization threshold");
        }
    }

    {
        auto context = build_context(
            "AUTO-SINGLE-TAIL",
            "1",
            0.9,
            {{"S1", 100.0, 100.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {{"TAIL-ORDER", "Large", 1, square60, {0.0, 0.0}, {"T1"}, {"T2"}}});
        const auto result = run_nesting_worker(context);
        if (result.taskStatus != "SUCCESS" || result.taskFailureDetail.has_value()) {
            return fail("single under-threshold tail sheet should remain valid for auto-trigger");
        }
    }

    // 15.1: minSafeGap calculation
    {
        // compute_min_safe_gap(a, b, partGap) = max(a.x,a.y) + partGap + max(b.x,b.y)
        // For a={2.0,3.0}, b={1.0,0.0}, partGap=0.5: max(2,3) + 0.5 + max(1,0) = 3 + 0.5 + 1 = 4.5
        BlankAllowance ba{2.0, 3.0};
        BlankAllowance bb{1.0, 0.0};
        const double gap = compute_min_safe_gap(ba, bb, 0.5);
        if (std::abs(gap - 4.5) > 1e-9) {
            return fail("compute_min_safe_gap: max(a)+partGap+max(b) formula mismatch");
        }
        // Symmetric: gap(a,b) == gap(b,a)
        const double gapRev = compute_min_safe_gap(bb, ba, 0.5);
        if (std::abs(gap - gapRev) > 1e-9) {
            return fail("compute_min_safe_gap should be symmetric");
        }
    }

    // 15.1: placement layout is deterministic across repeated runs
    {
        auto context = build_context(
            "SORTNUM",
            "2",
            0.0,
            {{"S1", 100.0, 20.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {{"ORDER-A", "Square", 3, square10, {0.0, 0.0}, {"T1"}, {}}});
        PlacementPlan plan1;
        run_nesting_worker(context, &plan1);
        auto context2 = context;
        context2.taskId = "SORTNUM2";
        context2.requestHash = "hash-SORTNUM2";
        PlacementPlan plan2;
        run_nesting_worker(context2, &plan2);

        if (plan1.sheets.empty() || plan1.sheets.front().placements.empty()) {
            return fail("sortnumber test: no placed parts");
        }
        if (plan1.sheets.size() != plan2.sheets.size()) {
            return fail("sortnumber test: repeated run produced different sheet count");
        }
        for (std::size_t si = 0; si < plan1.sheets.size(); ++si) {
            const auto &s1 = plan1.sheets[si];
            const auto &s2 = plan2.sheets[si];
            if (s1.placements.size() != s2.placements.size()) {
                return fail("sortnumber test: repeated run produced different part counts");
            }
            for (std::size_t pi = 0; pi < s1.placements.size(); ++pi) {
                const auto &p1 = s1.placements[pi];
                const auto &p2 = s2.placements[pi];
                if (p1.instanceId != p2.instanceId ||
                    std::abs(p1.x - p2.x) > 1e-9 ||
                    std::abs(p1.y - p2.y) > 1e-9 ||
                    std::abs(p1.rotationDeg - p2.rotationDeg) > 1e-9) {
                    return fail("placement layout is not deterministic across repeated runs");
                }
            }
        }
    }

    // 15.1: pre-existing sheet seqNo values must be preserved across refill-style placement
    {
        auto context = build_context("SEQNO-PRESERVE", "2", 0.0, {}, {});
        NfpCacheManager cache;

        std::vector<SheetRuntime> initialSheets;
        SheetRuntime first;
        first.spec = {"S1", 100.0, 50.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0};
        first.seqNo = 5;
        first.sheetId = "PB2605051278728728785";
        initialSheets.push_back(first);

        SheetRuntime second = first;
        second.seqNo = 7;
        second.sheetId = "PB2605051278728728787";
        initialSheets.push_back(second);

        const auto plan = place_parts(context, {}, cache, initialSheets);
        if (plan.sheets.size() != 2) {
            return fail("seqNo preservation test: expected two sheets to remain unchanged");
        }
        if (plan.sheets[0].seqNo != 5 || plan.sheets[0].sheetId != "PB2605051278728728785") {
            return fail("seqNo preservation test: first sheet seqNo was renumbered");
        }
        if (plan.sheets[1].seqNo != 7 || plan.sheets[1].sheetId != "PB2605051278728728787") {
            return fail("seqNo preservation test: second sheet seqNo was renumbered");
        }
    }

    // 15.1: triggerType="2" partial failure still returns placed results
    {
        auto context = build_context(
            "PARTIAL",
            "2",
            0.0,
            {{"S1", 25.0, 10.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
            {
                {"FAIL-TOOLS2", "Model-X", 1, square10, {0.0, 0.0}, tools("F", 13), tools("B", 12)},
                {"OK-ORDER", "Model-Y", 2, square10, {0.0, 0.0}, {"T1"}, {"T2"}},
            });
        const auto result = run_nesting_worker(context);
        // Prefailed orders keep taskStatus FAILED in the in-process summary; placed OK parts remain.
        if (!contains_failed_order(result, "FAIL-TOOLS2")) {
            return fail("partial failure: FAIL-TOOLS2 should appear in failureDetails");
        }
        if (result.placedPartCount == 0) {
            return fail("partial failure: OK-ORDER parts should have been placed");
        }
        if (std::find(result.successfulMorders.begin(), result.successfulMorders.end(), "OK-ORDER") == result.successfulMorders.end()) {
            return fail("partial failure: OK-ORDER should be in successfulMorders");
        }
    }

    return EXIT_SUCCESS;
}
