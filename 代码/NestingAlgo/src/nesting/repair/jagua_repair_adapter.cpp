#include "jagua_repair_adapter.h"

#include "../../3rd/SVGNest/svgnest_geometry.h"
#include "../../common/core/server_config.hpp"
#include "../../common/logging.h"
#include "../solver/placement_engine.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nesting {

namespace {

std::atomic<std::uint64_t> gJaguaSheetCounter{0};

std::string make_jagua_sheet_id(std::size_t seqNo) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto seq = gJaguaSheetCounter.fetch_add(1);
    std::ostringstream oss;
    oss << "PBJG" << (now % 1000000000LL) << "_" << seq << "_" << seqNo;
    return oss.str();
}

void append_unique_tools(std::vector<std::string> &target, const std::vector<std::string> &source) {
    for (const auto &tool : source) {
        if (std::find(target.begin(), target.end(), tool) == target.end()) {
            target.push_back(tool);
        }
    }
}

// Shift the whole sheet rigidly toward (marginLeft, marginBottom) to remove
// jagua_solver's internal ~0.04 mm edge safety inset while keeping all
// inter-part clearances and upper/right margins strictly valid.
void snap_sheet_placements_to_margins(SheetRuntime &sheet) {
    if (sheet.placements.empty()) {
        return;
    }
    double minX = sheet.placements.front().x;
    double minY = sheet.placements.front().y;
    for (const auto &placement : sheet.placements) {
        minX = std::min(minX, placement.x);
        minY = std::min(minY, placement.y);
    }
    constexpr double kSnapEps = 1e-9;
    const double dx = minX - sheet.spec.marginLeft;
    const double dy = minY - sheet.spec.marginBottom;
    const double shiftX = dx > kSnapEps ? dx : 0.0;
    const double shiftY = dy > kSnapEps ? dy : 0.0;
    if (shiftX <= 0.0 && shiftY <= 0.0) {
        return;
    }
    for (auto &placement : sheet.placements) {
        placement.x -= shiftX;
        placement.y -= shiftY;
        if (std::abs(placement.x - sheet.spec.marginLeft) <= 1e-12) {
            placement.x = sheet.spec.marginLeft;
        }
        if (std::abs(placement.y - sheet.spec.marginBottom) <= 1e-12) {
            placement.y = sheet.spec.marginBottom;
        }
    }
}

std::vector<std::string> merge_sorted_unique_tools(
    const std::vector<std::string> &front,
    const std::vector<std::string> &back) {
    std::vector<std::string> merged;
    merged.reserve(front.size() + back.size());
    merged.insert(merged.end(), front.begin(), front.end());
    merged.insert(merged.end(), back.begin(), back.end());
    std::sort(merged.begin(), merged.end());
    merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
    return merged;
}

std::string build_item_group_key(const std::string &contourId, const std::vector<std::string> &mergedTools) {
    std::string key = contourId;
    key.push_back('\x1f');
    for (std::size_t i = 0; i < mergedTools.size(); ++i) {
        if (i > 0) {
            key.push_back('\x1e');
        }
        key += mergedTools[i];
    }
    return key;
}

std::pair<double, double> compute_rotated_outer_dims(
    const ContourGeometry &geometry,
    double rotationDeg) {
    double minX = std::numeric_limits<double>::infinity();
    double minY = std::numeric_limits<double>::infinity();
    double maxX = -std::numeric_limits<double>::infinity();
    double maxY = -std::numeric_limits<double>::infinity();
    for (const auto &loop : geometry.outerContours) {
        for (const auto &pt : loop) {
            const auto r = svgnest::rotate_point(svgnest::Point{pt.x, pt.y}, rotationDeg);
            minX = std::min(minX, r.x);
            minY = std::min(minY, r.y);
            maxX = std::max(maxX, r.x);
            maxY = std::max(maxY, r.y);
        }
    }
    if (!std::isfinite(minX) || !std::isfinite(maxX)) {
        return {geometry.boundingBox.width, geometry.boundingBox.height};
    }
    return {std::max(0.0, maxX - minX), std::max(0.0, maxY - minY)};
}

const std::vector<contour::Point> *select_largest_outer_loop(const ContourGeometry &geometry) {
    const std::vector<contour::Point> *best = nullptr;
    double bestAbsArea = -1.0;
    for (const auto &loop : geometry.outerContours) {
        if (loop.size() < 3) {
            continue;
        }
        svgnest::Loop sl;
        sl.reserve(loop.size());
        for (const auto &p : loop) {
            sl.push_back({p.x, p.y});
        }
        const double area = std::abs(svgnest::polygon_area(sl));
        if (area > bestAbsArea) {
            bestAbsArea = area;
            best = &loop;
        }
    }
    return best;
}

std::filesystem::path resolve_jagua_solver_path() {
    if (const char *envPath = std::getenv("NESTING_JAGUA_SOLVER_PATH"); envPath != nullptr && *envPath != '\0') {
        const std::filesystem::path p(envPath);
        if (std::filesystem::exists(p)) {
            return p;
        }
    }
    const auto exeDir = common::server_config_detail::current_executable_directory();
#ifdef _WIN32
    const auto candidate = exeDir / "jagua_solver.exe";
#else
    const auto candidate = exeDir / "jagua_solver";
#endif
    return candidate;
}

bool run_external_solver(
    const std::filesystem::path &solverExe,
    const std::filesystem::path &inputJson,
    const std::filesystem::path &outputJson,
    int timeoutMs,
    std::string *error) {
#ifdef _WIN32
    auto quote = [](const std::wstring &s) -> std::wstring {
        return L"\"" + s + L"\"";
    };
    std::wstring cmd = quote(solverExe.wstring()) + L" " +
                       quote(inputJson.wstring()) + L" " +
                       quote(outputJson.wstring());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(
            nullptr,
            cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            solverExe.parent_path().wstring().c_str(),
            &si,
            &pi)) {
        if (error != nullptr) {
            *error = "CreateProcessW failed for jagua_solver";
        }
        return false;
    }
    const DWORD waitMs = static_cast<DWORD>(std::max(timeoutMs, 5000));
    const DWORD waitRes = WaitForSingleObject(pi.hProcess, waitMs);
    if (waitRes == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (error != nullptr) {
            *error = "jagua_solver timed out";
        }
        return false;
    }
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exitCode != 0) {
        if (error != nullptr) {
            *error = "jagua_solver exited with code " + std::to_string(exitCode);
        }
        return false;
    }
    return true;
#else
    const std::string cmd = "\"" + solverExe.string() + "\" \"" +
                            inputJson.string() + "\" \"" +
                            outputJson.string() + "\"";
    const int rc = std::system(cmd.c_str());
    if (rc != 0) {
        if (error != nullptr) {
            *error = "jagua_solver exited with code " + std::to_string(rc);
        }
        return false;
    }
    return true;
#endif
}

}  // namespace

PlacementPlan JaguaRepairStrategyAdapter::run(
    TaskContext &context,
    const std::vector<PartInstance> &instances,
    NfpCacheManager &cache) {
    auto fallback = [&](const std::string &reason) -> PlacementPlan {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
            {"msg", common::json_string("jagua_solver_fallback_to_legacy")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string(reason)});
        DefaultRepairStrategyAdapter legacy;
        return legacy.run(context, instances, cache);
    };

    const auto solverPath = resolve_jagua_solver_path();
    if (!std::filesystem::exists(solverPath)) {
        if (fallbackToLegacy_) {
            return fallback("jagua_solver binary not found: " + solverPath.string());
        }
        PlacementPlan empty;
        empty.unplacedInstances = instances;
        return empty;
    }

    int effectiveBudgetMs = timeBudgetMs_;
    if (const char *envBudget = std::getenv("NESTING_JAGUA_TIME_MS"); envBudget != nullptr && *envBudget != '\0') {
        const int parsed = std::atoi(envBudget);
        if (parsed >= 200 && parsed <= 600000) {
            effectiveBudgetMs = parsed;
        }
    }
    int maxNoImprove = -1;
    if (const char *envNoImprove = std::getenv("NESTING_JAGUA_MAX_NO_IMPROVE");
        envNoImprove != nullptr && *envNoImprove != '\0') {
        const int parsed = std::atoi(envNoImprove);
        if (parsed >= 0 && parsed <= 100000) {
            maxNoImprove = parsed;
        }
    }
    int threads = 0;
    if (const char *envThreads = std::getenv("NESTING_JAGUA_THREADS");
        envThreads != nullptr && *envThreads != '\0') {
        const int parsed = std::atoi(envThreads);
        if (parsed >= 1 && parsed <= 16) {
            threads = parsed;
        }
    }
    double spreadAreaTolerance = 0.03;
    bool hasSpreadAreaTolerance = false;
    if (const char *envSpreadEps = std::getenv("NESTING_JAGUA_SPREAD_EPS");
        envSpreadEps != nullptr && *envSpreadEps != '\0') {
        char *endPtr = nullptr;
        const double parsed = std::strtod(envSpreadEps, &endPtr);
        if (endPtr != envSpreadEps && std::isfinite(parsed) && parsed >= -1.0 && parsed <= 0.5) {
            spreadAreaTolerance = parsed;
            hasSpreadAreaTolerance = true;
        }
    }
    double spreadPhaseRatio = 0.25;
    bool hasSpreadPhaseRatio = false;
    if (const char *envPhaseRatio = std::getenv("NESTING_JAGUA_SPREAD_PHASE_RATIO");
        envPhaseRatio != nullptr && *envPhaseRatio != '\0') {
        char *endPtr = nullptr;
        const double parsed = std::strtod(envPhaseRatio, &endPtr);
        if (endPtr != envPhaseRatio && std::isfinite(parsed) && parsed >= 0.05 && parsed <= 0.6) {
            spreadPhaseRatio = parsed;
            hasSpreadPhaseRatio = true;
        }
    }

    // Build JSON request
    nlohmann::ordered_json req;
    req["taskId"] = context.taskId;
    req["timeBudgetMs"] = effectiveBudgetMs;
    if (maxNoImprove >= 0) {
        req["maxNoImprove"] = maxNoImprove;
    }
    if (threads > 0) {
        req["threads"] = threads;
    }
    if (hasSpreadAreaTolerance) {
        req["spreadAreaTolerance"] = spreadAreaTolerance;
    }
    if (hasSpreadPhaseRatio) {
        req["spreadPhaseRatio"] = spreadPhaseRatio;
    }
    req["trimming"] = context.trimming;
    req["trimmingGap"] = context.trimmingGap;
    req["trimmingMinWidth"] = context.trimmingMinWidth;
    req["trimmingMinLength"] = context.trimmingMinLength;
    req["maxToolMerge"] = context.maxToolMerge;

    nlohmann::ordered_json sheetsJson = nlohmann::ordered_json::array();
    for (std::size_t i = 0; i < context.sheetSpecs.size(); ++i) {
        const auto &spec = context.sheetSpecs[i];
        sheetsJson.push_back({
            {"specIndex", i},
            {"sheetId", spec.sheetId},
            {"sizeType", spec.sizeType},
            {"width", spec.width},
            {"height", spec.height},
            {"marginLeft", spec.marginLeft},
            {"marginRight", spec.marginRight},
            {"marginBottom", spec.marginBottom},
            {"marginTop", spec.marginTop},
            {"partSpacing", effective_part_gap(spec, context.partGap)},
        });
    }
    req["sheets"] = std::move(sheetsJson);

    // Group instances by (contour_id, mergedTools) while preserving deterministic order
    struct ItemGroup {
        std::string contourId;
        std::vector<std::string> instanceIds;
        std::vector<std::string> instanceMorders;
        std::vector<std::string> tools;
        double outerArea = 0.0;
        int symmetryFold = 1;
    };
    std::unordered_map<std::string, const PartInstance *> instanceById;
    std::vector<std::string> groupOrder;
    std::unordered_map<std::string, ItemGroup> groups;

    for (const auto &inst : instances) {
        instanceById[inst.instanceId] = &inst;
        auto mergedTools = merge_sorted_unique_tools(inst.frontToolList, inst.backToolList);
        const std::string gkey = build_item_group_key(inst.contour_id, mergedTools);
        auto it = groups.find(gkey);
        if (it == groups.end()) {
            groupOrder.push_back(gkey);
            ItemGroup grp;
            grp.contourId = inst.contour_id;
            grp.tools = std::move(mergedTools);
            grp.outerArea = inst.outerArea;
            grp.symmetryFold = inst.symmetryFold;
            it = groups.emplace(gkey, std::move(grp)).first;
        }
        it->second.instanceIds.push_back(inst.instanceId);
        it->second.instanceMorders.push_back(inst.morder_no);
    }

    nlohmann::ordered_json itemsJson = nlohmann::ordered_json::array();
    for (const auto &gkey : groupOrder) {
        const auto &grp = groups.at(gkey);
        const std::string &cid = grp.contourId;
        const auto cit = context.contourRecords.find(cid);
        if (cit == context.contourRecords.end()) {
            if (fallbackToLegacy_) {
                return fallback("missing contour geometry for " + cid);
            }
            continue;
        }
        const auto *outerLoop = select_largest_outer_loop(cit->second);
        if (outerLoop == nullptr) {
            if (fallbackToLegacy_) {
                return fallback("empty outer loop for " + cid);
            }
            continue;
        }
        nlohmann::ordered_json polyJson = nlohmann::ordered_json::array();
        for (const auto &pt : *outerLoop) {
            polyJson.push_back(nlohmann::ordered_json::array({pt.x, pt.y}));
        }
        const auto rots = enumerate_rotations(context, grp.symmetryFold);
        nlohmann::ordered_json rotsJson = nlohmann::ordered_json::array();
        for (const double r : rots) {
            rotsJson.push_back(r);
        }
        itemsJson.push_back({
            {"contourId", cid},
            {"instanceIds", grp.instanceIds},
            {"instanceMorders", grp.instanceMorders},
            {"outerPolygon", std::move(polyJson)},
            {"allowedRotations", std::move(rotsJson)},
            {"outerArea", grp.outerArea},
            {"tools", grp.tools},
        });
    }
    req["items"] = std::move(itemsJson);

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto tempDir = std::filesystem::temp_directory_path();
    const auto inPath = tempDir / ("jagua-in-" + std::to_string(stamp) + ".json");
    const auto outPath = tempDir / ("jagua-out-" + std::to_string(stamp) + ".json");
    auto cleanup = [&]() {
        std::error_code ec;
        std::filesystem::remove(inPath, ec);
        std::filesystem::remove(outPath, ec);
    };

    {
        std::ofstream out(inPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            cleanup();
            return fallbackToLegacy_ ? fallback("failed to write jagua input JSON") : PlacementPlan{{}, instances};
        }
        out << req.dump();
    }

    std::string runError;
    const int procTimeoutMs = std::max(effectiveBudgetMs + 15000, 20000);
    if (!run_external_solver(solverPath, inPath, outPath, procTimeoutMs, &runError)) {
        cleanup();
        return fallbackToLegacy_ ? fallback(runError) : PlacementPlan{{}, instances};
    }

    std::string respText;
    {
        std::ifstream in(outPath, std::ios::binary);
        respText.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    cleanup();

    const auto resp = nlohmann::ordered_json::parse(respText, nullptr, false);
    if (resp.is_discarded() || !resp.is_object() || resp.value("status", "") != "ok") {
        const std::string err = resp.is_object() ? resp.value("error", "invalid response") : "invalid json";
        return fallbackToLegacy_ ? fallback("jagua response error: " + err) : PlacementPlan{{}, instances};
    }

    PlacementPlan plan;
    std::unordered_set<std::string> placedIds;
    std::size_t sheetSeq = 1;
    std::size_t placementCounter = 1;

    for (const auto &sheetJson : resp["sheets"]) {
        const std::size_t specIndex = sheetJson.value("specIndex", std::size_t{0});
        if (specIndex >= context.sheetSpecs.size()) {
            continue;
        }
        SheetRuntime sheet;
        sheet.spec = context.sheetSpecs[specIndex];
        sheet.seqNo = sheetSeq++;
        sheet.sheetId = make_jagua_sheet_id(sheet.seqNo);

        for (const auto &pJson : sheetJson["placements"]) {
            const std::string instId = pJson.value("instanceId", "");
            const auto instIt = instanceById.find(instId);
            if (instIt == instanceById.end()) {
                continue;
            }
            const PartInstance &inst = *instIt->second;
            const double x = pJson.value("x", 0.0);
            const double y = pJson.value("y", 0.0);
            const double rotDeg = normalize_rotation(pJson.value("rotationDeg", 0.0));

            double rw = inst.bboxWidth;
            double rh = inst.bboxHeight;
            if (const auto cit = context.contourRecords.find(inst.contour_id); cit != context.contourRecords.end()) {
                const auto dims = compute_rotated_outer_dims(cit->second, rotDeg);
                rw = dims.first;
                rh = dims.second;
            }

            PlacementRuntime pr;
            pr.placementId = "JG-P" + std::to_string(placementCounter++);
            pr.instanceId = inst.instanceId;
            pr.morder_no = inst.morder_no;
            pr.model = inst.model;
            pr.contour_id = inst.contour_id;
            pr.sheetId = sheet.sheetId;
            pr.sheetSeqNo = sheet.seqNo;
            pr.x = x;
            pr.y = y;
            pr.rotationDeg = rotDeg;
            pr.rotatedWidth = rw;
            pr.rotatedHeight = rh;
            pr.area = inst.outerArea;
            pr.netArea = inst.netArea;
            pr.blankAllowance = inst.blankAllowance;
            pr.frontToolList = inst.frontToolList;
            pr.backToolList = inst.backToolList;
            pr.frontToolIdentityList = inst.frontToolIdentityList;
            pr.backToolIdentityList = inst.backToolIdentityList;

            sheet.grossAreaUsed += inst.outerArea;
            sheet.netAreaUsed += inst.netArea;
            append_unique_tools(sheet.totalFrontToolList, inst.frontToolList);
            append_unique_tools(sheet.totalBackToolList, inst.backToolList);
            append_unique_tools(sheet.totalFrontToolIdentityList, inst.frontToolIdentityList);
            append_unique_tools(sheet.totalBackToolIdentityList, inst.backToolIdentityList);

            sheet.placements.push_back(std::move(pr));
            placedIds.insert(instId);
        }

        if (!sheet.placements.empty()) {
            snap_sheet_placements_to_margins(sheet);
            plan.sheets.push_back(std::move(sheet));
        }
    }

    for (const auto &inst : instances) {
        if (placedIds.find(inst.instanceId) == placedIds.end()) {
            plan.unplacedInstances.push_back(inst);
        }
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("jagua_solver_completed")},
        {"taskId", common::json_string(context.taskId)},
        {"elapsedMs", common::json_value(resp.value("elapsedMs", 0))},
        {"iterations", common::json_value(resp["stats"].value("iterations", 0))},
        {"improvements", common::json_value(resp["stats"].value("improvements", 0))},
        {"noImproveLimit", common::json_value(resp["stats"].value("noImproveLimit", 0))},
        {"noImproveStreak", common::json_value(resp["stats"].value("noImproveStreak", 0))},
        {"stoppedEarly", common::json_value(resp["stats"].value("stoppedEarly", false))},
        {"lastImproveIter", common::json_value(resp["stats"].value("lastImproveIter", 0))},
        {"lastImproveMs", common::json_value(resp["stats"].value("lastImproveMs", 0))},
        {"threadsUsed", common::json_value(resp["stats"].value("threadsUsed", 1))},
        {"winningWorker", common::json_value(resp["stats"].value("winningWorker", 0))},
        {"winningStrategy", common::json_string(resp["stats"].value("winningStrategy", ""))},
        {"phase1BilledAreaMm2", common::json_value(resp["stats"].value("phase1BilledAreaMm2", 0LL))},
        {"phase1ExtraSpread", common::json_value(resp["stats"].value("phase1ExtraSpread", 0))},
        {"finalExtraSpread", common::json_value(resp["stats"].value("finalExtraSpread", 0))},
        {"phase2Iterations", common::json_value(resp["stats"].value("phase2Iterations", 0))},
        {"phase2Improvements", common::json_value(resp["stats"].value("phase2Improvements", 0))},
        {"sheetCount", common::json_value(plan.sheets.size())},
        {"placed", common::json_value(placedIds.size())},
        {"unplaced", common::json_value(plan.unplacedInstances.size())});

    if (fallbackToLegacy_) {
        std::string invalidReason;
        if (!plan.unplacedInstances.empty() || !placement_plan_geometry_valid(context, plan, &invalidReason)) {
            return fallback(
                !plan.unplacedInstances.empty()
                    ? ("jagua left " + std::to_string(plan.unplacedInstances.size()) + " unplaced parts")
                    : ("jagua geometry invalid: " + invalidReason));
        }
    }

    return plan;
}

}  // namespace nesting
