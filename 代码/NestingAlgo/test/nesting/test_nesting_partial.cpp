#include "../../src/nesting/nesting_worker_main.h"
#include "../common/contour_cache_fixture.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <unordered_map>

using namespace nesting;

namespace {

int fail(const char *message) {
    std::cerr << message << '\n';
    return EXIT_FAILURE;
}

std::string store_rectangle(double width, double height) {
    common::ContourDocument document;
    document.outer_contours.push_back({"CUT", {{0.0, 0.0}, {width, 0.0}, {width, height}, {0.0, height}}});
    return test_common::write_contour_cache_fixture(std::move(document),
        "rect-" + std::to_string(width) + "-" + std::to_string(height) + "-partial");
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
    request.partGap = 1.0;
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

}  // namespace

int main() {
    const auto square60 = store_rectangle(60.0, 60.0);

    auto context = build_context(
        "AUTO-PARTIAL",
        "1",
        0.5,
        {{"S1", 100.0, 100.0, 1.0, "Q235", 0.0, 0.0, 0.0, 0.0}},
        {{"AUTO-ORDER", "Large", 2, square60, {0.0, 0.0}, {"T1"}, {"T2"}}});

    const auto result = run_nesting_worker(context);
    if (result.taskStatus != "FAILED") {
        return fail("auto-trigger with unavoidable low per-sheet utilization should fail overall task status");
    }
    if (result.placedPartCount != 1 || result.unplacedPartCount != 1) {
        return fail("auto-trigger should preserve the first valid sheet and stop before creating an invalid non-tail sheet");
    }
    if (result.sheets.size() != 1) {
        return fail("auto-trigger partial result should contain only the valid tail sheet");
    }
    if (result.sheets.front().parts.size() != 1) {
        return fail("the remaining valid sheet should contain exactly one placed part");
    }
    if (result.failedMorders.empty()) {
        return fail("partial auto-trigger result should report the incomplete order as failed");
    }
    if (result.taskFailureDetail.has_value() &&
        result.taskFailureDetail->errorId == "AUTO_TRIGGER_LOW_UTILIZATION") {
        return fail("failure should come from incomplete placement, not from creating a low-utilization non-tail sheet");
    }

    return EXIT_SUCCESS;
}