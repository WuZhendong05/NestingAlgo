#include "result_validator.h"

#include "../3rd/SVGNest/svgnest_geometry.h"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <limits>
#include <unordered_map>
#include <unordered_set>

#include "../common/logging.h"

namespace projection {
using namespace nesting;

namespace {

constexpr double kGeometryTolerance = 1e-3;
using ContourLoops = std::vector<std::vector<contour::Point>>;

std::size_t count_occurrences(const std::string &text, const std::string &needle) {
    if (needle.empty()) {
        return 0;
    }
    std::size_t count = 0;
    std::size_t position = 0;
    while ((position = text.find(needle, position)) != std::string::npos) {
        ++count;
        position += needle.size();
    }
    return count;
}

struct RuntimePart {
    std::string morder_no;
    std::string contour_id;
    std::string sheetId;
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;
    double rotation = 0.0;
    BlankAllowance blankAllowance;
};

contour::Point rotate_point(const contour::Point &point, double rotationDeg) {
    const auto radians = normalize_rotation(rotationDeg) * 3.14159265358979323846 / 180.0;
    const auto cosine = std::cos(radians);
    const auto sine = std::sin(radians);
    return {point.x * cosine - point.y * sine, point.x * sine + point.y * cosine};
}

svgnest::Loop to_svgnest_loop(const std::vector<contour::Point> &loop) {
    svgnest::Loop converted;
    converted.reserve(loop.size());
    for (const auto &point : loop) {
        converted.push_back({point.x, point.y});
    }
    return converted;
}

svgnest::Bounds outer_bounds_of_shape(const svgnest::Shape &shape) {
    svgnest::Shape outerOnly;
    outerOnly.outerContours = shape.outerContours;
    return svgnest::bounds_of_shape(outerOnly);
}

std::vector<svgnest::Loop> transform_loops(const ContourLoops &loops, double x, double y, double rotationDeg) {
    std::vector<svgnest::Loop> transformed;
    transformed.reserve(loops.size());
    for (const auto &loop : loops) {
        if (loop.size() >= 3) {
            transformed.push_back(svgnest::rotate_loop(to_svgnest_loop(loop), rotationDeg));
        }
    }
    svgnest::Shape boundsShape;
    boundsShape.outerContours = transformed;
    const auto bounds = svgnest::bounds_of_shape(boundsShape);
    for (auto &loop : transformed) {
        loop = svgnest::translate_loop(loop, x - bounds.minX, y - bounds.minY);
    }
    return transformed;
}

bool loops_intersect(const std::vector<svgnest::Loop> &lhsLoops, const std::vector<svgnest::Loop> &rhsLoops) {
    for (const auto &lhsLoop : lhsLoops) {
        for (const auto &rhsLoop : rhsLoops) {
            if (svgnest::polygon_intersects(lhsLoop, rhsLoop) ||
                svgnest::polygon_contains_polygon(lhsLoop, rhsLoop) ||
                svgnest::polygon_contains_polygon(rhsLoop, lhsLoop)) {
                return true;
            }
        }
    }
    return false;
}

double squared_distance(const svgnest::Point &lhs, const svgnest::Point &rhs) {
    const auto dx = lhs.x - rhs.x;
    const auto dy = lhs.y - rhs.y;
    return dx * dx + dy * dy;
}

double point_segment_distance_squared(const svgnest::Point &point, const svgnest::Point &start, const svgnest::Point &end) {
    const auto dx = end.x - start.x;
    const auto dy = end.y - start.y;
    const auto lengthSquared = dx * dx + dy * dy;
    if (lengthSquared <= 1e-18) {
        return squared_distance(point, start);
    }

    const auto t = std::clamp(((point.x - start.x) * dx + (point.y - start.y) * dy) / lengthSquared, 0.0, 1.0);
    return squared_distance(point, {start.x + t * dx, start.y + t * dy});
}

double segment_distance_squared(
    const svgnest::Point &a1,
    const svgnest::Point &a2,
    const svgnest::Point &b1,
    const svgnest::Point &b2) {
    if (svgnest::segments_intersect(a1, a2, b1, b2) ||
        svgnest::point_on_segment(a1, b1, b2) ||
        svgnest::point_on_segment(a2, b1, b2) ||
        svgnest::point_on_segment(b1, a1, a2) ||
        svgnest::point_on_segment(b2, a1, a2)) {
        return 0.0;
    }

    return std::min({
        point_segment_distance_squared(a1, b1, b2),
        point_segment_distance_squared(a2, b1, b2),
        point_segment_distance_squared(b1, a1, a2),
        point_segment_distance_squared(b2, a1, a2),
    });
}

std::optional<double> loops_distance(const std::vector<svgnest::Loop> &lhsLoops, const std::vector<svgnest::Loop> &rhsLoops) {
    double bestSquared = std::numeric_limits<double>::max();
    for (const auto &lhsLoop : lhsLoops) {
        if (lhsLoop.size() < 2) {
            continue;
        }
        for (const auto &rhsLoop : rhsLoops) {
            if (rhsLoop.size() < 2) {
                continue;
            }
            for (std::size_t lhsIndex = 0; lhsIndex < lhsLoop.size(); ++lhsIndex) {
                const auto &a1 = lhsLoop[lhsIndex];
                const auto &a2 = lhsLoop[(lhsIndex + 1) % lhsLoop.size()];
                for (std::size_t rhsIndex = 0; rhsIndex < rhsLoop.size(); ++rhsIndex) {
                    const auto &b1 = rhsLoop[rhsIndex];
                    const auto &b2 = rhsLoop[(rhsIndex + 1) % rhsLoop.size()];
                    bestSquared = std::min(bestSquared, segment_distance_squared(a1, a2, b1, b2));
                    if (bestSquared <= 1e-18) {
                        return 0.0;
                    }
                }
            }
        }
    }

    if (bestSquared == std::numeric_limits<double>::max()) {
        return std::nullopt;
    }
    return std::sqrt(bestSquared);
}

bool transformed_outer_contours_intersect(
    const ContourLoops &lhsLoops,
    double lhsX,
    double lhsY,
    double lhsRotationDeg,
    const ContourLoops &rhsLoops,
    double rhsX,
    double rhsY,
    double rhsRotationDeg) {
    return loops_intersect(
        transform_loops(lhsLoops, lhsX, lhsY, lhsRotationDeg),
        transform_loops(rhsLoops, rhsX, rhsY, rhsRotationDeg));
}

std::optional<double> transformed_outer_contours_distance(
    const ContourLoops &lhsLoops,
    double lhsX,
    double lhsY,
    double lhsRotationDeg,
    const ContourLoops &rhsLoops,
    double rhsX,
    double rhsY,
    double rhsRotationDeg) {
    return loops_distance(
        transform_loops(lhsLoops, lhsX, lhsY, lhsRotationDeg),
        transform_loops(rhsLoops, rhsX, rhsY, rhsRotationDeg));
}

bool almost_equal(double lhs, double rhs) {
    return std::abs(lhs - rhs) <= kGeometryTolerance;
}

double normalize_result_rotation(double rotationDeg) {
    double normalized = normalize_rotation(rotationDeg);
    if (normalized > 180.0) {
        normalized -= 360.0;
    }
    return normalized;
}

contour::Point rotated_blank_allowance(const BlankAllowance &allowance, double rotationDeg) {
    return rotate_point({allowance.x, allowance.y}, rotationDeg);
}

const OrderContext *find_order_in_context(const TaskContext &context, const std::string &morder_no) {
    const auto orderIt = std::find_if(context.orderContexts.begin(), context.orderContexts.end(), [&](const OrderContext &order) {
        return order.morder_no == morder_no;
    });
    return orderIt == context.orderContexts.end() ? nullptr : &*orderIt;
}

Pose2D display_front_pose(const TaskContext &context, const PartPlacement &part) {
    Pose2D pose = part.front;
    if (const auto *order = find_order_in_context(context, part.morder_no); order != nullptr) {
        const auto offset = rotated_blank_allowance(order->blankAllowance, pose.rotation);
        pose.x += offset.x;
        pose.y += offset.y;
    }
    return pose;
}

std::pair<double, double> rotated_bbox_dimensions(const ContourDefinition &definition, double rotationDeg);
std::pair<double, double> rotated_geometry_dimensions(const ContourGeometry &geometry, double rotationDeg);
std::pair<double, double> contour_min_after_rotation(const ContourDefinition &definition, double rotationDeg);
std::pair<double, double> contour_min_after_rotation(const ContourGeometry &geometry, double rotationDeg);
std::pair<double, double> contour_local_min_after_rotation(const ContourDefinition &definition, double rotationDeg);
std::pair<double, double> contour_local_min_after_rotation(const ContourGeometry &geometry, double rotationDeg);

// Compute the rotated AABB dimensions of a contour for validation.
// Returns (width, height) of the bounding box after rotation.
std::pair<double, double> rotated_geometry_dimensions(const ContourGeometry &geometry, double rotationDeg) {
    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    double maxX = std::numeric_limits<double>::lowest();
    double maxY = std::numeric_limits<double>::lowest();
    for (const auto &loop : geometry.outerContours) {
        for (const auto &point : loop) {
            const auto rotated = rotate_point(point, rotationDeg);
            minX = std::min(minX, rotated.x);
            minY = std::min(minY, rotated.y);
            maxX = std::max(maxX, rotated.x);
            maxY = std::max(maxY, rotated.y);
        }
    }
    if (minX == std::numeric_limits<double>::max()) {
        return {geometry.boundingBox.width, geometry.boundingBox.height};
    }
    return {maxX - minX, maxY - minY};
}

std::pair<double, double> rotated_bbox_dimensions(const ContourDefinition &definition, double rotationDeg) {
    if (definition.outerContour.empty()) {
        return {definition.boundingBox.width, definition.boundingBox.height};
    }
    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    double maxX = std::numeric_limits<double>::lowest();
    double maxY = std::numeric_limits<double>::lowest();
    for (const auto &point : definition.outerContour) {
        const auto rotated = rotate_point(point, rotationDeg);
        minX = std::min(minX, rotated.x);
        minY = std::min(minY, rotated.y);
        maxX = std::max(maxX, rotated.x);
        maxY = std::max(maxY, rotated.y);
    }
    if (minX == std::numeric_limits<double>::max()) {
        return {definition.boundingBox.width, definition.boundingBox.height};
    }
    const auto contourWidth = maxX - minX;
    const auto contourHeight = maxY - minY;
    if (definition.boundingBox.width > contourWidth + 1e-6 || definition.boundingBox.height > contourHeight + 1e-6) {
        const auto radians = normalize_rotation(rotationDeg) * 3.14159265358979323846 / 180.0;
        const auto cosine = std::abs(std::cos(radians));
        const auto sine = std::abs(std::sin(radians));
        return {
            definition.boundingBox.width * cosine + definition.boundingBox.height * sine,
            definition.boundingBox.width * sine + definition.boundingBox.height * cosine,
        };
    }
    return {contourWidth, contourHeight};
}

std::pair<double, double> contour_min_after_rotation(const ContourDefinition &definition, double rotationDeg) {
    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    for (const auto &point : definition.outerContour) {
        const auto rotated = rotate_point(point, rotationDeg);
        minX = std::min(minX, rotated.x);
        minY = std::min(minY, rotated.y);
    }
    if (minX == std::numeric_limits<double>::max()) {
        return {0.0, 0.0};
    }
    return {minX, minY};
}

std::pair<double, double> contour_min_after_rotation(const ContourGeometry &geometry, double rotationDeg) {
    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    for (const auto &loop : geometry.outerContours) {
        for (const auto &point : loop) {
            const auto rotated = rotate_point(point, rotationDeg);
            minX = std::min(minX, rotated.x);
            minY = std::min(minY, rotated.y);
        }
    }
    if (minX == std::numeric_limits<double>::max()) {
        return {0.0, 0.0};
    }
    return {minX, minY};
}

std::pair<double, double> contour_local_min_after_rotation(const ContourDefinition &definition, double rotationDeg) {
    if (definition.outerContour.empty()) {
        return {0.0, 0.0};
    }
    double sourceMinX = std::numeric_limits<double>::max();
    double sourceMinY = std::numeric_limits<double>::max();
    for (const auto &point : definition.outerContour) {
        sourceMinX = std::min(sourceMinX, point.x);
        sourceMinY = std::min(sourceMinY, point.y);
    }
    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    for (const auto &point : definition.outerContour) {
        const auto rotated = rotate_point({point.x - sourceMinX, point.y - sourceMinY}, rotationDeg);
        minX = std::min(minX, rotated.x);
        minY = std::min(minY, rotated.y);
    }
    return {minX, minY};
}

std::pair<double, double> contour_local_min_after_rotation(const ContourGeometry &geometry, double rotationDeg) {
    double sourceMinX = std::numeric_limits<double>::max();
    double sourceMinY = std::numeric_limits<double>::max();
    for (const auto &loop : geometry.outerContours) {
        for (const auto &point : loop) {
            sourceMinX = std::min(sourceMinX, point.x);
            sourceMinY = std::min(sourceMinY, point.y);
        }
    }
    if (sourceMinX == std::numeric_limits<double>::max()) {
        return {0.0, 0.0};
    }
    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    for (const auto &loop : geometry.outerContours) {
        for (const auto &point : loop) {
            const auto rotated = rotate_point({point.x - sourceMinX, point.y - sourceMinY}, rotationDeg);
            minX = std::min(minX, rotated.x);
            minY = std::min(minY, rotated.y);
        }
    }
    return {minX, minY};
}

bool fits_inside_hole(
    const RuntimePart &inner,
    const PartPlacement &outerPlacement,
    const ContourDefinition &outerDefinition) {
    const auto [outerMinX, outerMinY] = contour_min_after_rotation(outerDefinition, outerPlacement.front.rotation);
    for (const auto &hole : outerDefinition.holes) {
        double minX = std::numeric_limits<double>::max();
        double minY = std::numeric_limits<double>::max();
        double maxX = std::numeric_limits<double>::lowest();
        double maxY = std::numeric_limits<double>::lowest();
        for (const auto &point : hole) {
            const auto rotated = rotate_point(point, outerPlacement.front.rotation);
            minX = std::min(minX, rotated.x - outerMinX);
            minY = std::min(minY, rotated.y - outerMinY);
            maxX = std::max(maxX, rotated.x - outerMinX);
            maxY = std::max(maxY, rotated.y - outerMinY);
        }
        const auto holeLeft = outerPlacement.front.x + minX;
        const auto holeBottom = outerPlacement.front.y + minY;
        const auto holeRight = outerPlacement.front.x + maxX;
        const auto holeTop = outerPlacement.front.y + maxY;
        if (inner.x >= holeLeft && inner.y >= holeBottom &&
            inner.x + inner.width <= holeRight &&
            inner.y + inner.height <= holeTop) {
            return true;
        }
    }
    return false;
}

double distance_between(const RuntimePart &lhs, const RuntimePart &rhs) {
    const auto dx = std::max({lhs.x - (rhs.x + rhs.width), rhs.x - (lhs.x + lhs.width), 0.0});
    const auto dy = std::max({lhs.y - (rhs.y + rhs.height), rhs.y - (lhs.y + lhs.height), 0.0});
    return std::sqrt(dx * dx + dy * dy);
}

bool runtime_boxes_overlap(const RuntimePart &lhs, const RuntimePart &rhs) {
    return !(lhs.x + lhs.width <= rhs.x ||
             rhs.x + rhs.width <= lhs.x ||
             lhs.y + lhs.height <= rhs.y ||
             rhs.y + rhs.height <= lhs.y);
}

ContourLoops outer_loops_for(const ContourDefinition &definition) {
    if (definition.outerContour.empty()) {
        return {};
    }
    return {definition.outerContour};
}

ContourLoops outer_loops_for(const ContourGeometry &geometry) {
    return geometry.outerContours;
}

bool runtime_parts_overlap_geometry(
    const RuntimePart &lhs,
    const ContourLoops &lhsLoops,
    const RuntimePart &rhs,
    const ContourLoops &rhsLoops) {
    if (!runtime_boxes_overlap(lhs, rhs)) {
        return false;
    }

    if (lhsLoops.empty() || rhsLoops.empty()) {
        return true;
    }

    return transformed_outer_contours_intersect(
        lhsLoops,
        lhs.x,
        lhs.y,
        lhs.rotation,
        rhsLoops,
        rhs.x,
        rhs.y,
        rhs.rotation);
}

bool runtime_parts_satisfy_min_gap(
    const RuntimePart &lhs,
    const ContourLoops &lhsLoops,
    const RuntimePart &rhs,
    const ContourLoops &rhsLoops,
    double minGap) {
    if (distance_between(lhs, rhs) + kGeometryTolerance >= minGap) {
        return true;
    }

    if (lhsLoops.empty() || rhsLoops.empty()) {
        return false;
    }

    const auto distance = transformed_outer_contours_distance(
        lhsLoops,
        lhs.x,
        lhs.y,
        lhs.rotation,
        rhsLoops,
        rhs.x,
        rhs.y,
        rhs.rotation);
    return distance.has_value() && *distance + kGeometryTolerance >= minGap;
}

std::string bounds_error_message(
    const char *phase,
    const SheetSpec &spec,
    const PartPlacement &part,
    double width,
    double height) {
    std::ostringstream stream;
    stream << "placement out of bounds: phase=" << phase
           << ", sheet=" << part.contour_id
           << ", morder=" << part.morder_no
           << ", contour=" << part.contour_id
           << ", x=" << part.front.x
           << ", y=" << part.front.y
           << ", width=" << width
           << ", height=" << height
           << ", usableMinX=" << spec.marginLeft
           << ", usableMinY=" << spec.marginBottom
           << ", usableMaxX=" << (spec.width - spec.marginRight)
           << ", usableMaxY=" << (spec.height - spec.marginTop);
    return stream.str();
}

}  // namespace

bool validate_result(const TaskContext &context, const BusinessResult &result, std::string *error,
    std::string *errorId) {
    if (errorId != nullptr) {
        errorId->clear();
    }
    std::unordered_map<std::string, const SheetSpec *> specsBySheetId;
    for (const auto &sheet : context.sheetSpecs) {
        specsBySheetId[sheet.sheetId] = &sheet;
    }
    std::unordered_map<std::string, const ContourDefinition *> contoursById;
    for (const auto &contour : result.contours) {
        contoursById[contour.contour_id] = &contour;
    }

    std::unordered_set<std::string> allSortnumbers;
    std::unordered_set<std::string> successfulOrders(result.successfulMorders.begin(), result.successfulMorders.end());
    std::unordered_map<std::string, std::unordered_set<std::string>> sheetsByOrder;

    for (const auto &sheet : result.sheets) {
        const auto specIt = specsBySheetId.find(sheet.sheetId);
        if (specIt == specsBySheetId.end()) {
            if (error != nullptr) {
                *error = "unknown sheet id";
            }
            common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                {"msg", common::json_string("result_validation_failed")},
                {"taskId", common::json_string(context.taskId)},
                {"reason", common::json_string("unknown sheet id")});
            return false;
        }

        const auto *spec = specIt->second;
        std::vector<RuntimePart> runtimeParts;
        std::unordered_set<std::string> frontTools;
        std::unordered_set<std::string> backTools;
        std::unordered_set<std::string> startedOrders;
        int expectedSequence = 1;

        for (const auto &part : sheet.parts) {
            const auto contourIt = std::find_if(result.contours.begin(), result.contours.end(), [&](const ContourDefinition &definition) {
                return definition.contour_id == part.contour_id;
            });
            if (contourIt == result.contours.end()) {
                if (error != nullptr) {
                    *error = "missing contour definition";
                }
                common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                    {"msg", common::json_string("result_validation_failed")},
                    {"taskId", common::json_string(context.taskId)},
                    {"reason", common::json_string("missing contour definition")});
                return false;
            }

            RuntimePart runtimePart;
            runtimePart.morder_no = part.morder_no;
            runtimePart.contour_id = part.contour_id;
            runtimePart.sheetId = sheet.sheetId;
            runtimePart.rotation = part.front.rotation;
            // Use rotation-aware bounding box so overlap/boundary checks are correct for
            // non-square parts at non-zero rotation angles.
            const auto geometryIt = context.contourRecords.find(part.contour_id);
            const auto [rotW, rotH] = geometryIt != context.contourRecords.end()
                ? rotated_geometry_dimensions(geometryIt->second, part.front.rotation)
                : rotated_bbox_dimensions(*contourIt, part.front.rotation);
            const auto [rotMinX, rotMinY] = geometryIt != context.contourRecords.end()
                ? contour_local_min_after_rotation(geometryIt->second, part.front.rotation)
                : contour_local_min_after_rotation(*contourIt, part.front.rotation);
            const auto displayFront = display_front_pose(context, part);
            runtimePart.x = displayFront.x + rotMinX;
            runtimePart.y = displayFront.y + rotMinY;
            runtimePart.width = rotW;
            runtimePart.height = rotH;
            if (const auto *order = find_order_in_context(context, part.morder_no); order != nullptr) {
                runtimePart.blankAllowance = order->blankAllowance;
            }
            const auto currentLoops = geometryIt != context.contourRecords.end()
                ? outer_loops_for(geometryIt->second)
                : outer_loops_for(*contourIt);

            if (runtimePart.x + kGeometryTolerance < spec->marginLeft ||
                runtimePart.y + kGeometryTolerance < spec->marginBottom ||
                runtimePart.x - kGeometryTolerance > spec->width - spec->marginRight ||
                runtimePart.y - kGeometryTolerance > spec->height - spec->marginTop) {
                const auto reason = bounds_error_message("origin", *spec, part, 0.0, 0.0);
                if (error != nullptr) {
                    *error = reason;
                }
                common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                    {"msg", common::json_string("result_validation_failed")},
                    {"taskId", common::json_string(context.taskId)},
                    {"reason", common::json_string(reason)});
                return false;
            }

            const double expectedBackX = displayFront.x;
            // Derive expectedBackY from the sheet result's own dimensions (the same
            // value the assembler used: sheetResult.width holds sheet.spec.height).
            // This keeps the check self-referential and independent of the sizeType
            // lookup agreeing between assembler and validator.
            const double expectedBackY = sheet.width - displayFront.y;
            const double expectedBackRotation = normalize_result_rotation(-part.front.rotation);
            if (!almost_equal(part.back.x, expectedBackX) || !almost_equal(part.back.y, expectedBackY) ||
                !almost_equal(normalize_result_rotation(part.back.rotation), expectedBackRotation)) {
                if (error != nullptr) {
                    *error = "back coordinate formula mismatch";
                }
                common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                    {"msg", common::json_string("result_validation_failed")},
                    {"taskId", common::json_string(context.taskId)},
                    {"reason", common::json_string("back coordinate formula mismatch")});
                return false;
            }

            if (runtimePart.x + runtimePart.width > spec->width - spec->marginRight + kGeometryTolerance ||
                runtimePart.y + runtimePart.height > spec->height - spec->marginTop + kGeometryTolerance) {
                const auto reason = bounds_error_message("extent", *spec, part, runtimePart.width, runtimePart.height);
                if (error != nullptr) {
                    *error = reason;
                }
                common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                    {"msg", common::json_string("result_validation_failed")},
                    {"taskId", common::json_string(context.taskId)},
                    {"reason", common::json_string(reason)});
                return false;
            }

            for (const auto &other : runtimeParts) {
                const auto otherContour = contoursById.find(other.contour_id);
                const auto otherGeometryIt = context.contourRecords.find(other.contour_id);
                const ContourLoops otherLoops = otherGeometryIt != context.contourRecords.end()
                    ? outer_loops_for(otherGeometryIt->second)
                    : (otherContour == contoursById.end() ? ContourLoops{} : outer_loops_for(*otherContour->second));
                const bool boxesOverlap = runtime_boxes_overlap(runtimePart, other);
                const bool overlap = otherContour == contoursById.end()
                                         ? boxesOverlap
                                         : runtime_parts_overlap_geometry(runtimePart, currentLoops, other, otherLoops);
                bool allowedHoleOverlap = false;
                if (boxesOverlap) {
                    if (otherContour != contoursById.end()) {
                        const auto otherPlacementIt = std::find_if(sheet.parts.begin(), sheet.parts.end(), [&](const PartPlacement &candidate) {
                            return candidate.morder_no == other.morder_no &&
                                   candidate.contour_id == other.contour_id &&
                                   candidate.front.x == other.x &&
                                   candidate.front.y == other.y;
                        });
                        if (otherPlacementIt != sheet.parts.end()) {
                            allowedHoleOverlap = fits_inside_hole(runtimePart, *otherPlacementIt, *otherContour->second) ||
                                                 fits_inside_hole(other, part, *contourIt);
                        }
                    }
                }
                if (overlap) {
                    if (!allowedHoleOverlap) {
                        if (error != nullptr) {
                            *error = "placement overlap";
                        }
                        common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                            {"msg", common::json_string("result_validation_failed")},
                            {"taskId", common::json_string(context.taskId)},
                            {"reason", common::json_string("placement overlap")});
                        return false;
                    }
                }
                if (!allowedHoleOverlap &&
                    (otherContour == contoursById.end() ||
                     !runtime_parts_satisfy_min_gap(runtimePart, currentLoops, other, otherLoops,
                         spec->partSpacing))) {
                    if (error != nullptr) {
                        *error = "placement gap violation";
                    }
                    common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                        {"msg", common::json_string("result_validation_failed")},
                        {"taskId", common::json_string(context.taskId)},
                        {"reason", common::json_string("placement gap violation")});
                    return false;
                }
            }

            runtimeParts.push_back(runtimePart);
            frontTools.insert(part.frontToolList.begin(), part.frontToolList.end());
            backTools.insert(part.backToolList.begin(), part.backToolList.end());
            const auto sortKey = part.morder_no + "#" + std::to_string(part.sortnumber);
            if (!allSortnumbers.insert(sortKey).second) {
                if (error != nullptr) {
                    *error = "duplicate sortnumber";
                }
                common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                    {"msg", common::json_string("result_validation_failed")},
                    {"taskId", common::json_string(context.taskId)},
                    {"reason", common::json_string("duplicate sortnumber")});
                return false;
            }
            const bool startsGroup = expectedSequence == 1 ||
                sheet.parts[expectedSequence - 2].morder_no != part.morder_no;
            if (part.processing_sequence != expectedSequence ||
                (startsGroup && !startedOrders.insert(part.morder_no).second)) {
                if (error != nullptr) {
                    *error = "invalid sheet processing order";
                }
                common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                    {"msg", common::json_string("result_validation_failed")},
                    {"taskId", common::json_string(context.taskId)},
                    {"reason", common::json_string("invalid sheet processing order")});
                return false;
            }
            ++expectedSequence;
            sheetsByOrder[part.morder_no].insert(sheet.sheetId);
        }

        std::unordered_set<std::string> mergedTools = frontTools;
        mergedTools.insert(backTools.begin(), backTools.end());
        if (mergedTools.size() > context.maxToolMerge) {
            if (error != nullptr) {
                *error = "sheet tool limit exceeded";
            }
            common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                {"msg", common::json_string("result_validation_failed")},
                {"taskId", common::json_string(context.taskId)},
                {"reason", common::json_string("sheet tool limit exceeded")});
            return false;
        }
    }

    for (const auto &order : context.orderContexts) {
        if (successfulOrders.find(order.morder_no) == successfulOrders.end()) {
            continue;
        }
        const auto sheetIt = sheetsByOrder.find(order.morder_no);
        const std::size_t actualSheetCount = sheetIt == sheetsByOrder.end() ? 0 : sheetIt->second.size();
        if (actualSheetCount < order.minSheetCount) {
            if (error != nullptr) {
                *error = "minSheetCount violation";
            }
            common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                {"msg", common::json_string("result_validation_failed")},
                {"taskId", common::json_string(context.taskId)},
                {"morder_no", common::json_string(order.morder_no)},
                {"reason", common::json_string("minSheetCount violation")});
            return false;
        }
    }

    if (context.triggerType == "1") {
        for (std::size_t index = 0; index < result.sheets.size(); ++index) {
            const auto &sheet = result.sheets[index];
            const auto specIt = specsBySheetId.find(sheet.sheetId);
            if (specIt == specsBySheetId.end()) {
                continue;
            }
            const bool isTailSheet = result.sheets.size() > 1 && index + 1 == result.sheets.size();
            const double minimumUtilization =
                isTailSheet ? specIt->second->tailSheetUtilization : specIt->second->utilization;
            if (sheet.utilization + 1e-9 < minimumUtilization) {
                if (error != nullptr) {
                    *error = isTailSheet ? "tail sheet utilization below minimum"
                                         : "non-tail sheet utilization below minimum";
                }
                if (errorId != nullptr) {
                    *errorId = isTailSheet ? "AUTO_TRIGGER_TAIL_SHEET_LOW_UTILIZATION"
                                           : "AUTO_TRIGGER_LOW_UTILIZATION";
                }
                return false;
            }
        }
    }


    common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
        {"msg", common::json_string("result_validation_passed")},
        {"taskId", common::json_string(context.taskId)});
    return true;
}

}  // namespace projection
