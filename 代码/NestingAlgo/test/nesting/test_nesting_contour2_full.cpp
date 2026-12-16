// Regression for automatic trigger minimum-utilization enforcement:
// all non-final sheets must meet minUtilizationRate. The small synthetic
// scenario below hits the same rejection path that previously had an escape
// hatch:
//   * Sheet 250x250 holds only 4 contour_2 instances (geometry-limited).
//   * 5 instances are requested, with minUtilizationRate=0.6 and auto-trigger.
//   * Total area of all instances is below 1.2 * sheet area, so BOTH sheet 1
//     and a hypothetical new sheet 2 are "inevitably under threshold" by the
//     predictive heuristic; the tail-sheet budget therefore rejects every
//     new-sheet candidate. The correct behavior is to keep the non-tail sheet
//     rule strict and return a partial FAILED result instead of opening an
//     invalid low-utilization non-final sheet.
//
// The original 300x3000x1500 case can be run as an extended integration check
// by setting CONTOUR2_FULL_QUANTITY in the environment.

#include "../../src/nesting/geometry/contour_reference_loader.h"
#include "../../src/nesting/nesting_worker_main.h"

#include "../common/contour_cache_fixture.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <unordered_map>

using namespace nesting;

namespace {

int fail(const std::string &message) {
    std::cerr << message << '\n';
    return EXIT_FAILURE;
}

TaskContext build_context(
    std::string taskId,
    std::string triggerType,
    double minUtilizationRate,
    double partGap,
    std::vector<SheetSpec> sheets,
    std::vector<ProductionOrderInput> orders) {
    NormalizedRequest request;
    request.taskId = std::move(taskId);
    request.triggerType = std::move(triggerType);
    request.minUtilizationRate = minUtilizationRate;
    request.partGap = partGap;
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

std::optional<std::string> ingest_contour2(std::string *error) {
    const auto payloadPath = test_common::contour_fixture_dir() / "contour_2.ctr";
    if (!std::filesystem::exists(payloadPath)) {
        if (error != nullptr) {
            *error = "missing contour_2 fixture payload";
        }
        return std::nullopt;
    }

    return test_common::write_contour_cache_fixture_from_file(payloadPath, "repo-contour-2");
}

int run_min_utilization_guard_scenario() {
    std::string error;
    auto contourId = ingest_contour2(&error);
    if (!contourId.has_value()) return fail("min_utilization_guard: failed to load contour_2.dxf: " + error);

    constexpr int kQuantity = 5;
    auto context = build_context(
        "NEST-CONTOUR2-MIN-UTILIZATION-GUARD",
        "1",
        0.6,
        1.0,
        {{"S1", 250.0, 250.0, 14.0, "Q235", 20.0, 20.0, 15.0, 15.0}},
        {{"PO-001", "Contour2", kQuantity, *contourId, {0.0, 0.0}, {"T1"}, {"T2"}}});

    error.clear();
    if (!load_contour_reference(context, &error)) return fail("min_utilization_guard: hydrate failed: " + error);

    const auto t0 = std::chrono::steady_clock::now();
    const auto result = run_nesting_worker(context);
    const auto elapsedSec = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count() / 1000.0;

    std::cout << "[min_utilization_guard] status=" << result.taskStatus
              << " placed=" << result.placedPartCount
              << " unplaced=" << result.unplacedPartCount
              << " sheets=" << result.sheets.size()
              << " elapsedSec=" << elapsedSec
              << '\n' << std::flush;

    if (result.taskStatus != "FAILED") {
        return fail("[min_utilization_guard] expected FAILED task status, got " + result.taskStatus);
    }
    if (result.placedPartCount >= kQuantity || result.unplacedPartCount == 0) {
        return fail("[min_utilization_guard] expected partial placement once opening another under-threshold non-tail sheet is disallowed");
    }
    if (result.sheets.size() != 1) {
        return fail("[min_utilization_guard] expected the solver to stop before creating a second under-threshold non-tail sheet");
    }
    return EXIT_SUCCESS;
}

int run_full_scenario() {
    const char *env = std::getenv("CONTOUR2_FULL_QUANTITY");
    if (env == nullptr || *env == '\0') return EXIT_SUCCESS;
    int quantity = 0;
    for (const char *p = env; *p >= '0' && *p <= '9'; ++p) quantity = quantity * 10 + (*p - '0');
    if (quantity <= 0) return EXIT_SUCCESS;

    std::string error;
    auto contourId = ingest_contour2(&error);
    if (!contourId.has_value()) return fail("full: failed to load contour_2.dxf: " + error);

    auto context = build_context(
        "NEST-CONTOUR2-FULL-" + std::to_string(quantity),
        "1",
        0.6,
        1.0,
        {{"S1", 3000.0, 1500.0, 14.0, "Q235", 20.0, 20.0, 15.0, 15.0}},
        {{"PO-001", "Contour2", quantity, *contourId, {0.0, 0.0}, {"T1"}, {"T2"}}});
    error.clear();
    if (!load_contour_reference(context, &error)) return fail("full: hydrate failed: " + error);

    std::cout << "[full] starting quantity=" << quantity << "...\n" << std::flush;
    const auto t0 = std::chrono::steady_clock::now();
    const auto result = run_nesting_worker(context);
    const auto elapsedSec = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count() / 1000.0;

    std::cout << "[full] status=" << result.taskStatus
              << " placed=" << result.placedPartCount
              << " unplaced=" << result.unplacedPartCount
              << " sheets=" << result.sheets.size()
              << " elapsedSec=" << elapsedSec
              << '\n' << std::flush;

    if (result.placedPartCount != quantity || result.unplacedPartCount != 0) {
        return fail("[full] expected all " + std::to_string(quantity) + " instances placed");
    }
    if (result.taskStatus != "SUCCESS") {
        return fail("[full] expected SUCCESS task status, got " + result.taskStatus);
    }
    return EXIT_SUCCESS;
}

}  // namespace

int main() {
    if (auto rc = run_min_utilization_guard_scenario(); rc != EXIT_SUCCESS) return rc;
    if (auto rc = run_full_scenario(); rc != EXIT_SUCCESS) return rc;
    return EXIT_SUCCESS;
}
