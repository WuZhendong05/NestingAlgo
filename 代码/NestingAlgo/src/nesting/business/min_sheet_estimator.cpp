#include "min_sheet_estimator.h"

#include <algorithm>
#include <cmath>

#include "../../common/logging.h"

namespace nesting {

namespace {

double usable_width(const SheetSpec &spec) {
    return std::max(0.0, spec.width - spec.marginLeft - spec.marginRight);
}

double usable_height(const SheetSpec &spec) {
    return std::max(0.0, spec.height - spec.marginTop - spec.marginBottom);
}

std::pair<double, double> rotated_dimensions(const BoundingBox &box, double rotationDeg) {
    const auto radians = rotationDeg * 3.14159265358979323846 / 180.0;
    const auto cosine = std::abs(std::cos(radians));
    const auto sine = std::abs(std::sin(radians));
    return {
        box.width * cosine + box.height * sine,
        box.width * sine + box.height * cosine,
    };
}

const SheetSpec *largest_sheet(const TaskContext &context) {
    const auto it = std::max_element(context.sheetSpecs.begin(), context.sheetSpecs.end(), [](const SheetSpec &lhs, const SheetSpec &rhs) {
        return lhs.width * lhs.height < rhs.width * rhs.height;
    });
    return it == context.sheetSpecs.end() ? nullptr : &(*it);
}

std::size_t max_placements_on_sheet(const TaskContext &context, const OrderContext &order, const SheetSpec &sheet) {
    const double availableWidth = usable_width(sheet);
    const double availableHeight = usable_height(sheet);
    if (availableWidth <= 0.0 || availableHeight <= 0.0) {
        return 0;
    }

    const double sameOrderGap = effective_part_gap(sheet, context.partGap);
    std::size_t best = 0;
    for (const auto rotation : enumerate_rotations(context, order.symmetryFold)) {
        const auto [rotatedWidth, rotatedHeight] = rotated_dimensions(order.boundingBox, rotation);
        if (rotatedWidth <= 0.0 || rotatedHeight <= 0.0) {
            continue;
        }
        if (rotatedWidth > availableWidth || rotatedHeight > availableHeight) {
            continue;
        }
        const auto columns = static_cast<std::size_t>(std::floor((availableWidth + sameOrderGap) / (rotatedWidth + sameOrderGap)));
        const auto rows = static_cast<std::size_t>(std::floor((availableHeight + sameOrderGap) / (rotatedHeight + sameOrderGap)));
        best = std::max(best, columns * rows);
    }
    return best;
}

}  // namespace

std::size_t estimate_order_max_placements_on_largest_sheet(const TaskContext &context, const OrderContext &order) {
    const auto *sheet = largest_sheet(context);
    if (sheet == nullptr) {
        return 0;
    }
    return max_placements_on_sheet(context, order, *sheet);
}

std::size_t estimate_order_min_sheet_count(const TaskContext &context, const OrderContext &order) {
    const auto maxPlacementsGeom = estimate_order_max_placements_on_largest_sheet(context, order);
    std::size_t maxPlacementsArea = 0;
    if (const auto *sheet = largest_sheet(context); sheet != nullptr) {
        const double availableArea = usable_width(*sheet) * usable_height(*sheet);
        const double sameOrderGap = effective_part_gap(*sheet, context.partGap);
        const double baseArea = order.outerArea > 0.0 ? order.outerArea : order.boundingBox.width * order.boundingBox.height;
        const double footprintArea = baseArea + sameOrderGap * (order.boundingBox.width + order.boundingBox.height) + sameOrderGap * sameOrderGap;
        if (availableArea > 0.0 && footprintArea > 0.0) {
            maxPlacementsArea = static_cast<std::size_t>(std::floor(availableArea / footprintArea));
        }
    }

    const auto maxPlacements = std::max(maxPlacementsGeom, maxPlacementsArea);
    if (maxPlacements == 0) {
        common::log_json(common::logger_or_default("nesting"), spdlog::level::warn,
            {"msg", common::json_string("min_sheet_estimate_zero")},
            {"taskId", common::json_string(context.taskId)},
            {"morder_no", common::json_string(order.morder_no)});
        return 0;
    }
    const auto count = static_cast<std::size_t>(std::ceil(static_cast<double>(order.quantity) / static_cast<double>(maxPlacements)));
    common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
        {"msg", common::json_string("min_sheet_estimated")},
        {"taskId", common::json_string(context.taskId)},
        {"morder_no", common::json_string(order.morder_no)},
        {"maxPlacementsGeom", common::json_value(maxPlacementsGeom)},
        {"maxPlacementsArea", common::json_value(maxPlacementsArea)},
        {"minSheetCount", common::json_value(count)});
    return count;
}

std::size_t estimate_min_sheet_count(const TaskContext &context) {
    std::size_t required = 0;
    for (const auto &order : context.orderContexts) {
        if (order.status != OrderStatus::Pending) {
            continue;
        }
        required = std::max(required, estimate_order_min_sheet_count(context, order));
    }
    return required;
}

}  // namespace nesting
