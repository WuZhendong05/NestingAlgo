#include "nesting_model.h"

#include "../../common/logging.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>
#include <utility>

namespace nesting {

namespace {

double longest_side(const BoundingBox &box) {
    return std::max(box.width, box.height);
}

}  // namespace

TaskContext build_task_context(
    NormalizedRequest request,
    std::unordered_map<std::string, std::string> orderContourMap,
    std::unordered_map<std::string, FailureDetail> prefailedMorders) {
    TaskContext context;
    context.taskId = request.taskId;
    context.requestHash = {};
    context.triggerType = request.triggerType.empty() ? "1" : request.triggerType;
    context.timeoutSeconds = request.timeoutSeconds;
    context.sheetSpecs = std::move(request.sheets);
    if (!context.sheetSpecs.empty() && context.sheetSpecs.front().utilization > 0.0) {
        context.minUtilizationRate = context.sheetSpecs.front().utilization;
    } else {
        context.minUtilizationRate = request.minUtilizationRate;
    }
    // context.partGap stores the REQUEST-LEVEL default part gap. It is used as the
    // fallback inside effective_part_gap(sheet, context.partGap) for sheets that
    // don't specify their own partSpacing, and for code paths without sheet access.
    // Per-sheet partSpacing always takes priority via effective_part_gap() at each
    // placement call site — this value must NOT be aggregated (e.g. max-of-sheets)
    // because that would incorrectly inflate the gap for sheets relying on the default.
    context.partGap = request.partGap;
    context.trimming = request.trimming;
    context.trimmingGap = request.trimmingGap;
    context.trimmingMinWidth = request.trimmingMinWidth;
    context.trimmingMinLength = request.trimmingMinLength;
    context.prefailedMorders = std::move(prefailedMorders);
    context.failureDetails = context.prefailedMorders;

    for (const auto &order : request.productionOrders) {
        if (order.quantity <= 0) {
            continue;
        }

        OrderContext orderContext;
        orderContext.morder_no = order.morder_no;
        orderContext.model = order.model;
        orderContext.quantity = order.quantity;
        orderContext.blankAllowance = order.blankAllowance;
        orderContext.frontToolList = order.frontToolList;
        orderContext.backToolList = order.backToolList;

        const auto contourIt = orderContourMap.find(order.morder_no);
        orderContext.contour_id = contourIt != orderContourMap.end() ? contourIt->second : order.contour_id;

        const auto failureIt = context.prefailedMorders.find(orderContext.morder_no);
        if (failureIt != context.prefailedMorders.end()) {
            orderContext.status = OrderStatus::Failed;
            orderContext.failureDetail = failureIt->second;
        }

        context.orderContexts.push_back(std::move(orderContext));
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("task_context_built")},
        {"taskId", common::json_string(context.taskId)},
        {"orderCount", common::json_value(context.orderContexts.size())},
        {"sheetCount", common::json_value(context.sheetSpecs.size())});
    return context;
}

std::vector<PartInstance> expand_part_instances(const TaskContext &context) {
    std::vector<PartInstance> instances;
    for (const auto &order : context.orderContexts) {
        if (order.status != OrderStatus::Pending) {
            continue;
        }
        for (int index = 0; index < order.quantity; ++index) {
            PartInstance instance;
            instance.instanceId = order.morder_no + "-I" + std::to_string(index + 1);
            instance.morder_no = order.morder_no;
            instance.model = order.model;
            instance.contour_id = order.contour_id;
            instance.instanceSeq = index + 1;
            instance.blankAllowance = order.blankAllowance;
            instance.frontToolList = order.frontToolList;
            instance.backToolList = order.backToolList;
            instance.outerArea = order.outerArea;
            instance.netArea = order.netArea;
            instance.bboxWidth = order.boundingBox.width;
            instance.bboxHeight = order.boundingBox.height;
            instance.symmetryFold = std::max(1, order.symmetryFold);
            instances.push_back(std::move(instance));
        }
    }

    std::sort(instances.begin(), instances.end(), [](const PartInstance &lhs, const PartInstance &rhs) {
        if (lhs.outerArea != rhs.outerArea) {
            return lhs.outerArea > rhs.outerArea;
        }
        const auto lhsLongest = std::max(lhs.bboxWidth, lhs.bboxHeight);
        const auto rhsLongest = std::max(rhs.bboxWidth, rhs.bboxHeight);
        if (lhsLongest != rhsLongest) {
            return lhsLongest > rhsLongest;
        }
        if (lhs.symmetryFold != rhs.symmetryFold) {
            return lhs.symmetryFold < rhs.symmetryFold;
        }
        if (lhs.morder_no != rhs.morder_no) {
            return lhs.morder_no < rhs.morder_no;
        }
        return lhs.instanceSeq < rhs.instanceSeq;
    });

    common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
        {"msg", common::json_string("part_instances_expanded")},
        {"taskId", common::json_string(context.taskId)},
        {"instanceCount", common::json_value(instances.size())});
    return instances;
}

std::vector<double> enumerate_rotations(const TaskContext &context) {
    return enumerate_rotations(context, 1);
}

std::vector<double> enumerate_rotations(const TaskContext &context, int symmetryFold) {
    std::vector<double> rotations;
    const int step = context.rotationAngleStep <= 0 ? 360 : context.rotationAngleStep;
    const int fold = std::max(1, symmetryFold);
    const int angleLimit = std::max(1, 360 / fold);
    for (int degree = 0; degree < angleLimit; degree += step) {
        const auto normalized = normalize_rotation(static_cast<double>(degree));
        if (std::find(rotations.begin(), rotations.end(), normalized) == rotations.end()) {
            rotations.push_back(normalized);
        }
    }
    if (rotations.empty()) {
        rotations.push_back(0.0);
    }
    return rotations;
}

const OrderContext *find_order(const TaskContext &context, const std::string &morder_no) {
    const auto it = std::find_if(context.orderContexts.begin(), context.orderContexts.end(), [&](const OrderContext &order) {
        return order.morder_no == morder_no;
    });
    return it == context.orderContexts.end() ? nullptr : &(*it);
}

OrderContext *find_order(TaskContext &context, const std::string &morder_no) {
    const auto it = std::find_if(context.orderContexts.begin(), context.orderContexts.end(), [&](const OrderContext &order) {
        return order.morder_no == morder_no;
    });
    return it == context.orderContexts.end() ? nullptr : &(*it);
}

}  // namespace nesting
