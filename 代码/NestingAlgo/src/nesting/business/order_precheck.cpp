#include "order_precheck.h"

#include "min_sheet_estimator.h"
#include "../../common/logging.h"

#include <algorithm>

namespace nesting {

namespace {

void fail_order(TaskContext &context, OrderContext &order, const std::string &errorId, const std::string &message) {
    order.status = OrderStatus::Failed;
    order.failureDetail = FailureDetail{errorId, message};
    context.failureDetails[order.morder_no] = *order.failureDetail;
    common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
        {"msg", common::json_string("order_precheck_failed")},
        {"taskId", common::json_string(context.taskId)},
        {"morder_no", common::json_string(order.morder_no)},
        {"errorId", common::json_string(errorId)},
        {"reason", common::json_string(message)});
}

}  // namespace

bool precheck_order(TaskContext &context, std::string *error) {
    if (context.sheetSpecs.empty()) {
        if (error != nullptr) {
            *error = "missing sheet specifications";
        }
        common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
            {"msg", common::json_string("sheet_spec_missing")},
            {"taskId", common::json_string(context.taskId)});
        return false;
    }

    for (const auto &sheet : context.sheetSpecs) {
        if (sheet.width <= 0.0 || sheet.height <= 0.0 || sheet.width <= sheet.marginLeft + sheet.marginRight ||
            sheet.height <= sheet.marginTop + sheet.marginBottom) {
            if (error != nullptr) {
                *error = "invalid sheet specification";
            }
            common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                {"msg", common::json_string("sheet_spec_invalid")},
                {"taskId", common::json_string(context.taskId)},
                {"sizeType", common::json_string(sheet.sizeType)});
            return false;
        }
    }

    for (auto &order : context.orderContexts) {
        if (order.quantity <= 0) {
            fail_order(context, order, "INVALID_QUANTITY", "Production order quantity must be positive.");
            continue;
        }
        if (order.status == OrderStatus::Failed) {
            if (order.failureDetail.has_value()) {
                context.failureDetails[order.morder_no] = *order.failureDetail;
            }
            continue;
        }

        const auto mergedTools = merge_unique_tools(order.frontToolList, order.backToolList);
        if (mergedTools.size() > context.maxToolMerge) {
            fail_order(context, order, "TOOL_LIMIT_EXCEEDED", "The merged tool list exceeds the board limit.");
            continue;
        }

        if (order.boundingBox.width <= 0.0 || order.boundingBox.height <= 0.0) {
            if (error != nullptr) {
                *error = "missing contour dimensions for order " + order.morder_no;
            }
            common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                {"msg", common::json_string("order_contour_missing")},
                {"taskId", common::json_string(context.taskId)},
                {"morder_no", common::json_string(order.morder_no)});
            return false;
        }

        const auto minSheetCount = estimate_order_min_sheet_count(context, order);
        if (minSheetCount == 0) {
            fail_order(context, order, "PART_CANNOT_FIT", "The part cannot fit on the largest available sheet.");
            continue;
        }

        order.minSheetCount = minSheetCount;
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("order_precheck_completed")},
        {"taskId", common::json_string(context.taskId)},
        {"failedCount", common::json_value(context.failureDetails.size())});
    return true;
}

}  // namespace nesting
