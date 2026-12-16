#include "projection_worker_main.h"

#include "result_assembler.h"
#include "result_validator.h"
#include "../common/logging.h"

#include <chrono>

namespace projection {

using namespace nesting;

BusinessResult run_projection_worker(
    const TaskContext &context,
    const PlacementPlan &plan,
    double nestingDurationSeconds,
    int trimmingApplied,
    std::string *validationError) {
    const auto started_at = std::chrono::steady_clock::now();

    common::log_json(common::logger_or_default("projection"), spdlog::level::info,
        {"msg", common::json_string("projection_worker_started")},
        {"taskId", common::json_string(context.taskId)},
        {"requestHash", common::json_string(context.requestHash)},
        {"sheetCount", common::json_value(context.sheetSpecs.size())},
        {"orderCount", common::json_value(context.orderContexts.size())},
        {"contourCount", common::json_value(context.contourRecords.size())},
        {"nestingDurationSeconds", common::json_value(nestingDurationSeconds)},
        {"trimmingApplied", common::json_value(trimmingApplied ? 1 : 0)});

    auto result = assemble_result(context, plan, nestingDurationSeconds, trimmingApplied ? 1 : 0);

    const auto assemble_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started_at).count();
    common::log_json(common::logger_or_default("projection"), spdlog::level::info,
        {"msg", common::json_string("projection_worker_assemble_completed")},
        {"taskId", common::json_string(context.taskId)},
        {"assembleElapsedMs", common::json_value(assemble_elapsed)},
        {"totalPartsInput", common::json_value(result.totalPartsInput)},
        {"placedPartCount", common::json_value(result.placedPartCount)},
        {"unplacedPartCount", common::json_value(result.unplacedPartCount)},
        {"sheetCount", common::json_value(result.sheets.size())});

    std::string error;
    std::string validation_error_id;
    bool validation_passed = false;
    if (!validate_result(context, result, &error, &validation_error_id)) {
        if (validationError != nullptr) {
            *validationError = error;
        }
        common::log_json(common::logger_or_default("projection"), spdlog::level::err,
            {"msg", common::json_string("projection_worker_validation_failed")},
            {"taskId", common::json_string(context.taskId)},
            {"reason", common::json_string(error)});
        result.taskStatus = "FAILED";
        result.taskFailureDetail = FailureDetail{
            validation_error_id.empty() ? "RESULT_VALIDATION_FAILED" : validation_error_id, error};
    } else {
        if (validationError != nullptr) {
            validationError->clear();
        }
        validation_passed = true;
        common::log_json(common::logger_or_default("projection"), spdlog::level::info,
            {"msg", common::json_string("projection_worker_validation_passed")},
            {"taskId", common::json_string(context.taskId)});
    }

    const auto total_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started_at).count();
    common::log_json(common::logger_or_default("projection"), spdlog::level::info,
        {"msg", common::json_string("projection_worker_completed")},
        {"taskId", common::json_string(context.taskId)},
        {"totalElapsedMs", common::json_value(total_elapsed)},
        {"taskStatus", common::json_string(result.taskStatus)},
        {"trimmingApplied", common::json_value(result.trimmingApplied)},
        {"validationPassed", common::json_value(validation_passed)});

    return result;
}

}  // namespace projection
