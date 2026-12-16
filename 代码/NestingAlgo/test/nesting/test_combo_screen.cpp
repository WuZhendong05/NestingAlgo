#include "../../src/nesting/solver/placement_engine.h"
#include "../../src/nesting/geometry/nfp_cache_manager.h"
#include "../../src/nesting/domain/nesting_model.h"

#include <chrono>
#include <cmath>
#include <iostream>

using namespace nesting;

namespace {

int fail(const char *message) {
    std::cerr << message << '\n';
    return 1;
}

}  // namespace

int main() {
    // Same scenario as AVOID-SMALL-THEN-LARGE: combo optimizer must prefer 1x 250x250.
    TaskContext context;
    context.taskId = "COMBO-SCREEN-VERIFY";
    context.requestHash = "hash-COMBO-SCREEN-VERIFY";
    context.triggerType = "1";
    context.minUtilizationRate = 0.15;
    context.partGap = 0.0;
    context.rotationAngleStep = 90;
    context.sheetSpecs.push_back({"LG", "SHARED-TYPE", 0.15, 0.0, 250.0, 250.0, 15.0, "Q235", 0.0, 0.0, 0.0, 0.0});
    context.sheetSpecs.push_back({"SM", "SHARED-TYPE", 0.15, 0.0, 100.0, 100.0, 15.0, "Q235", 0.0, 0.0, 0.0, 0.0});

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
    const auto started = std::chrono::steady_clock::now();
    const auto plan = place_parts(context, instances, cache);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();

    if (!plan.unplacedInstances.empty()) {
        return fail("COMBO-SCREEN-VERIFY should place all parts");
    }
    if (plan.sheets.size() != 1 ||
        std::abs(plan.sheets.front().spec.width - 250.0) > 1e-6 ||
        std::abs(plan.sheets.front().spec.height - 250.0) > 1e-6) {
        std::cerr << "COMBO-SCREEN-VERIFY expected 1x 250x250, got sheets=" << plan.sheets.size() << '\n';
        return 1;
    }

    std::cout << "COMBO-SCREEN-VERIFY ok sheets=1 area=250x250 durationMs=" << ms << '\n';
    return 0;
}
