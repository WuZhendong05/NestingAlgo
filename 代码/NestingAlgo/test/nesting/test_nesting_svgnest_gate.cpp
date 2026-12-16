#include "../../src/nesting/solver/placement_engine.h"
#include "../../src/nesting/geometry/contour_reference_loader.h"
#include "../../src/nesting/geometry/nfp_cache_manager.h"
#include "../../src/3rd/SVGNest/svgnest_engine.h"
#include "../../src/3rd/SVGNest/svgnest_geometry.h"
#include "../common/contour_cache_fixture.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <unordered_map>

using namespace nesting;

namespace {

int fail(const char *message) {
    std::cerr << message << '\n';
    return EXIT_FAILURE;
}

std::string store_octagon(double radius) {
    common::ContourDocument document;
    document.outer_contours.push_back({
        "CUT",
        {
            {0.0, radius * 0.5},
            {radius * 0.35, radius * 0.15},
            {radius * 0.85, 0.0},
            {radius * 1.2, radius * 0.35},
            {radius * 1.35, radius * 0.85},
            {radius, radius * 1.2},
            {radius * 0.5, radius * 1.35},
            {radius * 0.15, radius},
        }});
    return test_common::write_contour_cache_fixture(std::move(document), "octagon-" + std::to_string(radius));
}

TaskContext build_context(int quantity, const std::string &contourId) {
    NormalizedRequest request;
    request.taskId = "SVGNEST-GATE-" + std::to_string(quantity);
    request.triggerType = "2";
    request.minUtilizationRate = 0.0;
    request.partGap = 2.0;
    request.sheets = {{"S1", 400.0, 400.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}};
    request.productionOrders = {{"PO-001", "Gate", quantity, contourId, {0.0, 0.0}, {"T1"}, {"T2"}}};

    std::unordered_map<std::string, std::string> orderContourMap;
    orderContourMap["PO-001"] = contourId;
    TaskContext context = build_task_context(std::move(request), std::move(orderContourMap), {});
    context.requestHash = "hash-" + context.taskId;
    context.contourCacheDir = (std::filesystem::temp_directory_path() / "NestingAlgo" / "contour_cache").string();
    return context;
}

}  // namespace

int main() {
    const auto contourId = store_octagon(20.0);

    {
        auto context = build_context(16, contourId);
        std::string error;
        if (!load_contour_reference(context, &error)) {
            return fail(("small gate setup failed: " + error).c_str());
        }
        const auto instances = expand_part_instances(context);
        if (!can_try_svgnest_fast_path(context, instances, {})) {
            return fail("small repeated complex contour task should still allow SVGNest fast path");
        }
    }

    {
        // SVGNest fast path is allowed for moderately large identical-contour batches because
        // per-rotation NFPs are cached once and reused; a 100x octagon batch should still go
        // through SVGNest to enable interlocking placements.
        auto context = build_context(100, contourId);
        std::string error;
        if (!load_contour_reference(context, &error)) {
            return fail(("medium gate setup failed: " + error).c_str());
        }
        const auto instances = expand_part_instances(context);
        if (!can_try_svgnest_fast_path(context, instances, {})) {
            return fail("medium repeated complex contour task should allow SVGNest fast path");
        }
    }

    {
        // Extremely large batches still skip SVGNest to keep worst-case cost bounded.
        auto context = build_context(512, contourId);
        std::string error;
        if (!load_contour_reference(context, &error)) {
            return fail(("large gate setup failed: " + error).c_str());
        }
        const auto instances = expand_part_instances(context);
        if (can_try_svgnest_fast_path(context, instances, {})) {
            return fail("extremely large repeated complex contour task should skip SVGNest fast path");
        }
    }

    {
        // Direct engine check: spacing must not shrink the bin. With the old
        // bin-shrink + part-expand model, a single part sat ~spacing away from
        // the usable origin; after the fix it should be well below full spacing
        // (residual half-spacing from part expansion is corrected by the
        // placement_engine margin snap on the full path).
        constexpr double kSpacing = 7.0;
        svgnest::Shape part;
        part.id = "direct-oct";
        part.outerContours = {{
            {0.0, 10.0}, {7.0, 3.0}, {17.0, 0.0}, {24.0, 7.0},
            {27.0, 17.0}, {20.0, 24.0}, {10.0, 27.0}, {3.0, 20.0},
        }};
        part.bounds = svgnest::bounds_of_shape(part);
        part.outerArea = 500.0;
        part.netArea = 500.0;

        svgnest::Shape bin;
        bin.id = "bin";
        bin.outerContours = {{{0.0, 0.0}, {200.0, 0.0}, {200.0, 200.0}, {0.0, 200.0}}};
        bin.bounds = {0.0, 0.0, 200.0, 200.0};
        bin.outerArea = 40000.0;
        bin.netArea = 40000.0;

        svgnest::Config config;
        config.spacing = kSpacing;
        config.rotations = 4;
        config.populationSize = 1;
        svgnest::Engine engine(config);
        const auto result = engine.nest(bin, {part});
        if (result.sheets.empty() || result.sheets.front().placements.empty()) {
            return fail("direct SVGNest spacing probe should place one part");
        }
        const auto &placement = result.sheets.front().placements.front();
        // Old bug: bin shrink + part expand => ~kSpacing from origin.
        // New behavior: no bin shrink => residual inset is about half spacing.
        if (placement.x >= kSpacing - 1e-3 && placement.y >= kSpacing - 1e-3) {
            std::ostringstream message;
            message << "SVGNest engine must not inset first part by full spacing; got ("
                    << placement.x << "," << placement.y << ") with spacing=" << kSpacing;
            return fail(message.str().c_str());
        }
    }

    {
        // Regression: SVGNest must not treat partSpacing as extra sheet-edge inset.
        // With margin=8 and partSpacing=7, the layout envelope must sit at (8,8),
        // not at (15,15). Use a single part so SVGNest is accepted (multi-part
        // expanded-shape remapping can still be rejected by geometry validation
        // and fall back to BLF, which would hide this regression).
        constexpr double kMargin = 8.0;
        constexpr double kSpacing = 7.0;
        NormalizedRequest request;
        request.taskId = "SVGNEST-MARGIN-NOT-SPACING";
        request.triggerType = "2";
        request.minUtilizationRate = 0.0;
        request.partGap = 0.0;
        request.sheets = {{
            "S1", "S1", 0.0, kSpacing, 400.0, 300.0, 1.0, "Q235",
            kMargin, kMargin, kMargin, kMargin}};
        request.productionOrders = {{"PO-001", "Octagon", 1, contourId, {0.0, 0.0}, {"T1"}, {"T2"}}};

        std::unordered_map<std::string, std::string> orderContourMap;
        orderContourMap["PO-001"] = contourId;
        TaskContext context = build_task_context(std::move(request), std::move(orderContourMap), {});
        context.requestHash = "hash-" + context.taskId;
        context.rotationAngleStep = 90;
        context.contourCacheDir = (std::filesystem::temp_directory_path() / "NestingAlgo" / "contour_cache").string();

        std::string error;
        if (!load_contour_reference(context, &error)) {
            return fail(("margin regression setup failed: " + error).c_str());
        }
        const auto instances = expand_part_instances(context);
        if (!can_try_svgnest_fast_path(context, instances, {})) {
            return fail("margin regression should qualify for SVGNest fast path");
        }

        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.empty() || plan.sheets.front().placements.empty()) {
            return fail("margin regression should place parts");
        }

        double minX = plan.sheets.front().placements.front().x;
        double minY = plan.sheets.front().placements.front().y;
        for (const auto &placement : plan.sheets.front().placements) {
            minX = std::min(minX, placement.x);
            minY = std::min(minY, placement.y);
        }
        if (std::abs(minX - kMargin) > 1e-3 || std::abs(minY - kMargin) > 1e-3) {
            std::ostringstream message;
            message << "SVGNest layout should sit on sheet margins (" << kMargin << "," << kMargin
                    << "), got (" << minX << "," << minY
                    << "); must not be margin+partSpacing ("
                    << (kMargin + kSpacing) << "," << (kMargin + kSpacing) << ")";
            return fail(message.str().c_str());
        }

        std::string invalidReason;
        if (!placement_plan_geometry_valid(context, plan, &invalidReason)) {
            return fail(("margin regression plan invalid: " + invalidReason).c_str());
        }
    }

    {
        // Pair Tile preferred over SVGNest: same-contour even L batch should interlock 0/180.
        constexpr double kMargin = 0.0;
        NormalizedRequest request;
        request.taskId = "PAIR-TILE-PREFERRED-L";
        request.triggerType = "2";
        request.minUtilizationRate = 0.0;
        request.partGap = 0.0;
        request.sheets = {{"S1", 400.0, 300.0, 1.0, "Q235", kMargin, kMargin, kMargin, kMargin}};
        request.productionOrders = {{"PO-L", "LShape", 4, contourId, {0.0, 0.0}, {"T1"}, {"T2"}}};

        // Use a dedicated interlocking L contour (not the gate octagon).
        common::ContourDocument document;
        document.outer_contours.push_back({
            "CUT",
            {{0.0, 0.0}, {60.0, 0.0}, {60.0, 30.0}, {30.0, 30.0}, {30.0, 100.0}, {0.0, 100.0}},
        });
        const auto lContourId = test_common::write_contour_cache_fixture(std::move(document), "pair-l");
        request.productionOrders.front().contour_id = lContourId;

        std::unordered_map<std::string, std::string> orderContourMap;
        orderContourMap["PO-L"] = lContourId;
        TaskContext context = build_task_context(std::move(request), std::move(orderContourMap), {});
        context.requestHash = "hash-" + context.taskId;
        context.rotationAngleStep = 90;
        context.contourCacheDir = (std::filesystem::temp_directory_path() / "NestingAlgo" / "contour_cache").string();

        std::string error;
        if (!load_contour_reference(context, &error)) {
            return fail(("pair-tile preferred setup failed: " + error).c_str());
        }
        const auto instances = expand_part_instances(context);
        NfpCacheManager cache(128);
        const auto plan = place_parts(context, instances, cache);
        if (plan.sheets.empty() || !plan.unplacedInstances.empty()) {
            return fail("pair-tile preferred L batch should place all parts");
        }
        bool has180 = false;
        bool has0 = false;
        for (const auto &sheet : plan.sheets) {
            for (const auto &placement : sheet.placements) {
                const auto rot = std::fmod(placement.rotationDeg + 360.0, 360.0);
                if (std::abs(rot - 180.0) <= 1e-3) {
                    has180 = true;
                }
                if (std::abs(rot) <= 1e-3 || std::abs(rot - 360.0) <= 1e-3) {
                    has0 = true;
                }
            }
        }
        if (!has180 || !has0) {
            return fail("pair-tile preferred L batch should include both ~0 and ~180 deg placements");
        }
    }

    return EXIT_SUCCESS;
}