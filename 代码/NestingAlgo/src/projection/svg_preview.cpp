#include "svg_preview.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <queue>
#include <sstream>
#include <string>
#include <string_view>

#include "../common/logging.h"
#include "../common/core/semantic_contour_utils.h"
#include "../3rd/SVGNest/svgnest_geometry.h"

namespace projection {
using namespace nesting;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kPreviewTolerance = 1e-9;

using Json = nlohmann::ordered_json;

struct LoopBounds {
    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    double maxX = std::numeric_limits<double>::lowest();
    double maxY = std::numeric_limits<double>::lowest();
};

struct WeightedCentroid {
    contour::Point point;
    double weight = 0.0;
};

struct PreviewPath {
    std::vector<contour::Point> points;
    bool closed = false;
    bool isHole = false;

    PreviewPath() = default;
    PreviewPath(std::vector<contour::Point> pointsIn, bool closedIn, bool isHoleIn)
        : points(std::move(pointsIn)), closed(closedIn), isHole(isHoleIn) {}
};

enum class PreviewRenderMode {
    Fill,
    Stroke,
};

contour::Point rotate_point(const contour::Point &point, double rotationDeg) {
    const auto radians = normalize_rotation(rotationDeg) * kPi / 180.0;
    const auto cosine = std::cos(radians);
    const auto sine = std::sin(radians);
    return {point.x * cosine - point.y * sine, point.x * sine + point.y * cosine};
}

std::vector<contour::Point> close_loop(const std::vector<contour::Point> &loop) {
    if (loop.empty()) {
        return {};
    }
    std::vector<contour::Point> closed = loop;
    if (closed.front().x != closed.back().x || closed.front().y != closed.back().y) {
        closed.push_back(closed.front());
    }
    return closed;
}

std::vector<contour::Point> transform_loop(const std::vector<contour::Point> &loop, const Pose2D &pose) {
    std::vector<contour::Point> transformed;
    transformed.reserve(loop.size());
    for (const auto &point : loop) {
        const auto rotated = rotate_point(point, pose.rotation);
        transformed.push_back({pose.x + rotated.x, pose.y + rotated.y});
    }
    return transformed;
}

bool point_on_loop(const std::vector<contour::Point> &loop, const contour::Point &point) {
    const auto closed = close_loop(loop);
    if (closed.size() < 2) {
        return false;
    }
    const svgnest::Point testPoint{point.x, point.y};
    for (std::size_t index = 0; index + 1 < closed.size(); ++index) {
        const auto &a = closed[index];
        const auto &b = closed[index + 1];
        if (std::abs(a.x - b.x) <= kPreviewTolerance && std::abs(a.y - b.y) <= kPreviewTolerance) {
            continue;
        }
        if (svgnest::point_on_segment(testPoint, svgnest::Point{a.x, a.y}, svgnest::Point{b.x, b.y})) {
            return true;
        }
    }
    return false;
}

bool point_in_loop(const std::vector<contour::Point> &loop, const contour::Point &point) {
    const auto closed = close_loop(loop);
    if (closed.size() < 4) {
        return false;
    }
    if (point_on_loop(loop, point)) {
        return true;
    }

    bool inside = false;
    for (std::size_t index = 0; index + 1 < closed.size(); ++index) {
        const auto &a = closed[index];
        const auto &b = closed[index + 1];
        const bool crosses = (a.y > point.y) != (b.y > point.y);
        if (!crosses) {
            continue;
        }
        const double x_intersection = a.x + (point.y - a.y) * (b.x - a.x) / (b.y - a.y);
        if (x_intersection >= point.x - kPreviewTolerance) {
            inside = !inside;
        }
    }
    return inside;
}

bool point_in_shape(
    const contour::Point &point,
    const std::vector<std::vector<contour::Point>> &outerLoops,
    const std::vector<std::vector<contour::Point>> &holeLoops) {
    bool insideOuter = false;
    for (const auto &loop : outerLoops) {
        if (point_in_loop(loop, point)) {
            insideOuter = true;
            break;
        }
    }
    if (!insideOuter) {
        return false;
    }
    for (const auto &hole : holeLoops) {
        if (point_in_loop(hole, point)) {
            return false;
        }
    }
    return true;
}

double distance_to_segment(const contour::Point &point, const contour::Point &start, const contour::Point &end) {
    const double dx = end.x - start.x;
    const double dy = end.y - start.y;
    const double segment_length_sq = dx * dx + dy * dy;
    if (segment_length_sq <= kPreviewTolerance * kPreviewTolerance) {
        return std::hypot(point.x - start.x, point.y - start.y);
    }
    const double projection = std::clamp(
        ((point.x - start.x) * dx + (point.y - start.y) * dy) / segment_length_sq,
        0.0,
        1.0);
    const double nearest_x = start.x + dx * projection;
    const double nearest_y = start.y + dy * projection;
    return std::hypot(point.x - nearest_x, point.y - nearest_y);
}

double distance_to_loop_boundary(const contour::Point &point, const std::vector<contour::Point> &loop) {
    if (loop.size() < 2) {
        return 0.0;
    }
    double best = std::numeric_limits<double>::infinity();
    for (std::size_t index = 0; index + 1 < loop.size(); ++index) {
        best = std::min(best, distance_to_segment(point, loop[index], loop[index + 1]));
    }
    if (std::isinf(best)) {
        return 0.0;
    }
    return best;
}

double anchor_clearance(
    const contour::Point &point,
    const std::vector<std::vector<contour::Point>> &outerLoops,
    const std::vector<std::vector<contour::Point>> &holeLoops) {
    if (!point_in_shape(point, outerLoops, holeLoops)) {
        return -1.0;
    }

    double best = std::numeric_limits<double>::infinity();
    for (const auto &loop : outerLoops) {
        best = std::min(best, distance_to_loop_boundary(point, close_loop(loop)));
    }
    for (const auto &loop : holeLoops) {
        best = std::min(best, distance_to_loop_boundary(point, close_loop(loop)));
    }
    if (std::isinf(best)) {
        return 0.0;
    }
    return best;
}

WeightedCentroid polygon_centroid(const std::vector<contour::Point> &loop) {
    WeightedCentroid result;
    const auto closed = close_loop(loop);
    if (closed.size() < 4) {
        return result;
    }

    double twiceArea = 0.0;
    double centroidX = 0.0;
    double centroidY = 0.0;
    for (std::size_t index = 0; index + 1 < closed.size(); ++index) {
        const auto &a = closed[index];
        const auto &b = closed[index + 1];
        const auto cross = a.x * b.y - b.x * a.y;
        twiceArea += cross;
        centroidX += (a.x + b.x) * cross;
        centroidY += (a.y + b.y) * cross;
    }

    const double area = twiceArea * 0.5;
    if (std::abs(area) <= kPreviewTolerance) {
        return result;
    }

    result.point = {centroidX / (3.0 * twiceArea), centroidY / (3.0 * twiceArea)};
    result.weight = std::abs(area);
    return result;
}

contour::Point average_point(const std::vector<std::vector<contour::Point>> &loops) {
    contour::Point sum;
    std::size_t count = 0;
    for (const auto &loop : loops) {
        for (const auto &point : loop) {
            sum.x += point.x;
            sum.y += point.y;
            ++count;
        }
    }
    if (count == 0) {
        return {};
    }
    return {sum.x / static_cast<double>(count), sum.y / static_cast<double>(count)};
}

LoopBounds bounds_for(const std::vector<std::vector<contour::Point>> &loops) {
    LoopBounds bounds;
    for (const auto &loop : loops) {
        for (const auto &point : loop) {
            bounds.minX = std::min(bounds.minX, point.x);
            bounds.minY = std::min(bounds.minY, point.y);
            bounds.maxX = std::max(bounds.maxX, point.x);
            bounds.maxY = std::max(bounds.maxY, point.y);
        }
    }
    if (bounds.minX == std::numeric_limits<double>::max()) {
        bounds = {};
    }
    return bounds;
}

// 点到线段的距离（平方）
double point_to_segment_sq(const contour::Point &p, const contour::Point &a, const contour::Point &b) {
    double dx = b.x - a.x;
    double dy = b.y - a.y;
    double lenSq = dx * dx + dy * dy;
    double t = 0.0;
    if (lenSq > 0.0) {
        t = ((p.x - a.x) * dx + (p.y - a.y) * dy) / lenSq;
        t = std::max(0.0, std::min(1.0, t));
    }
    const double cx = a.x + t * dx;
    const double cy = a.y + t * dy;
    const double ex = p.x - cx;
    const double ey = p.y - cy;
    return ex * ex + ey * ey;
}

// ray casting：点是否在单个环内
bool point_in_ring(const contour::Point &p, const std::vector<contour::Point> &ring) {
    bool inside = false;
    const std::size_t n = ring.size();
    for (std::size_t i = 0, j = n - 1; i < n; j = i, ++i) {
        const auto &ci = ring[i];
        const auto &cj = ring[j];
        const bool intersects = ((ci.y > p.y) != (cj.y > p.y))
            && (p.x < (cj.x - ci.x) * (p.y - ci.y) / ((cj.y - ci.y) != 0.0 ? (cj.y - ci.y) : 1e-9) + ci.x);
        if (intersects) {
            inside = !inside;
        }
    }
    return inside;
}

// 点到外轮廓的带符号距离：点在外轮廓内为正、外为负，数值为到外轮廓边的最小欧氏距离。
// 孔完全忽略：允许标签压在内部孔上，只保证不压外轮廓。
double point_to_polygon(
    const contour::Point &p,
    const std::vector<contour::Point> &outer) {
    const bool inside = point_in_ring(p, outer);
    double minSq = std::numeric_limits<double>::max();
    const std::size_t no = outer.size();
    for (std::size_t i = 0, j = no - 1; i < no; j = i, ++i) {
        minSq = std::min(minSq, point_to_segment_sq(p, outer[j], outer[i]));
    }
    const double dist = std::sqrt(minSq);
    return inside ? dist : -dist;
}

struct PoleCell {
    double x = 0.0;       // 中心 x
    double y = 0.0;       // 中心 y
    double half = 0.0;    // 半边长
    double dist = 0.0;    // 中心到外轮廓带符号距离
    double maxDist = 0.0; // cell 内可能的最大距离上界

    bool operator<(const PoleCell &other) const {
        return maxDist < other.maxDist; // 优先队列取最大
    }
};

PoleCell make_pole_cell(
    double x, double y, double half,
    const std::vector<contour::Point> &outer) {
    PoleCell cell;
    cell.x = x;
    cell.y = y;
    cell.half = half;
    cell.dist = point_to_polygon({x, y}, outer);
    cell.maxDist = cell.dist + half * std::sqrt(2.0);
    return cell;
}

// polylabel：返回外轮廓内部离外轮廓边最远的点（pole of inaccessibility）。孔不参与计算。
// outDist 输出该点的最大内切半径（到外轮廓边的距离）。
contour::Point polylabel(
    const std::vector<contour::Point> &outerRaw,
    double precision,
    double &outDist) {
    // NaN 防御：过滤外轮廓中含 NaN/Inf 的顶点，杜绝脏数据污染结果。
    std::vector<contour::Point> outer;
    outer.reserve(outerRaw.size());
    for (const auto &pt : outerRaw) {
        if (std::isfinite(pt.x) && std::isfinite(pt.y)) {
            outer.push_back(pt);
        }
    }

    LoopBounds b;
    for (const auto &pt : outer) {
        b.minX = std::min(b.minX, pt.x);
        b.minY = std::min(b.minY, pt.y);
        b.maxX = std::max(b.maxX, pt.x);
        b.maxY = std::max(b.maxY, pt.y);
    }

    // 清洗后有限点 < 3：无法构成多边形，回退到有限点包围盒中心（无有限点则 {0,0}）。
    if (outer.size() < 3) {
        outDist = 0.0;
        if (outer.empty()) {
            return {0.0, 0.0};
        }
        return {(b.minX + b.maxX) * 0.5, (b.minY + b.maxY) * 0.5};
    }

    const double width = b.maxX - b.minX;
    const double height = b.maxY - b.minY;
    const double cellSize = std::min(width, height);
    if (cellSize <= 0.0) {
        outDist = 0.0;
        return {b.minX, b.minY};
    }
    const double half = cellSize / 2.0;

    std::priority_queue<PoleCell> queue;
    for (double x = b.minX; x < b.maxX; x += cellSize) {
        for (double y = b.minY; y < b.maxY; y += cellSize) {
            queue.push(make_pole_cell(x + half, y + half, half, outer));
        }
    }

    // 初始最优：包围盒中心
    PoleCell best = make_pole_cell(b.minX + width / 2.0, b.minY + height / 2.0, 0.0, outer);

    while (!queue.empty()) {
        PoleCell cell = queue.top();
        queue.pop();
        if (cell.dist > best.dist) {
            best = cell;
        }
        if (cell.maxDist - best.dist <= precision) {
            continue;
        }
        const double h = cell.half / 2.0;
        queue.push(make_pole_cell(cell.x - h, cell.y - h, h, outer));
        queue.push(make_pole_cell(cell.x + h, cell.y - h, h, outer));
        queue.push(make_pole_cell(cell.x - h, cell.y + h, h, outer));
        queue.push(make_pole_cell(cell.x + h, cell.y + h, h, outer));
    }

    // 结果校验：坐标/距离非有限才回退到有限点包围盒中心（正常件永不触发）。
    if (!std::isfinite(best.x) || !std::isfinite(best.y) || !std::isfinite(best.dist)) {
        outDist = 0.0;
        return {(b.minX + b.maxX) * 0.5, (b.minY + b.maxY) * 0.5};
    }

    outDist = best.dist;
    return {best.x, best.y};
}

contour::Point choose_label_anchor(
    const std::vector<std::vector<contour::Point>> &outerLoops,
    const std::vector<std::vector<contour::Point>> &/*holeLoops*/,
    double labelRadius = 8.0,
    double *outInscribed = nullptr) {
    if (outerLoops.empty()) {
        if (outInscribed) {
            *outInscribed = 0.0;
        }
        return {};
    }

    // 多个外轮廓时取面积最大者作为主轮廓
    const std::vector<contour::Point> *mainOuter = &outerLoops.front();
    if (outerLoops.size() > 1) {
        double bestArea = -1.0;
        for (const auto &loop : outerLoops) {
            double twice = 0.0;
            const std::size_t n = loop.size();
            for (std::size_t i = 0, j = n - 1; i < n; j = i, ++i) {
                twice += (loop[j].x * loop[i].y) - (loop[i].x * loop[j].y);
            }
            const double area = std::abs(twice) * 0.5;
            if (area > bestArea) {
                bestArea = area;
                mainOuter = &loop;
            }
        }
    }
    if (mainOuter->size() < 3) {
        if (outInscribed) {
            *outInscribed = 0.0;
        }
        return {};
    }

    const double precision = std::max(1.0, labelRadius * 0.2);
    double dist = 0.0;
    contour::Point pole = polylabel(*mainOuter, precision, dist);
    if (outInscribed) {
        *outInscribed = dist;
    }
    return pole;
}

std::string format_number(double value) {
    std::ostringstream stream;
    stream << std::setprecision(6) << value;
    return stream.str();
}

std::string loop_to_path(const std::vector<contour::Point> &loop) {
    const auto closed = close_loop(loop);
    if (closed.size() < 2) {
        return {};
    }

    std::ostringstream stream;
    stream << "M " << format_number(closed.front().x) << ' ' << format_number(closed.front().y);
    for (std::size_t index = 1; index < closed.size(); ++index) {
        stream << " L " << format_number(closed[index].x) << ' ' << format_number(closed[index].y);
    }
    stream << ' ' << 'Z';
    return stream.str();
}

std::string loops_to_path_data(const std::vector<std::vector<contour::Point>> &loops) {
    std::ostringstream stream;
    bool hasPath = false;
    for (const auto &loop : loops) {
        const auto path = loop_to_path(loop);
        if (path.empty()) {
            continue;
        }
        if (hasPath) {
            stream << ' ';
        }
        stream << path;
        hasPath = true;
    }
    return stream.str();
}

struct SheetPreviewGeometry {
    std::vector<std::vector<contour::Point>> outerLoops;
    std::vector<std::vector<contour::Point>> holeLoops;
    std::vector<PreviewPath> paths;
    LoopBounds bounds;
    contour::Point labelAnchor;
    PreviewRenderMode renderMode = PreviewRenderMode::Fill;
    bool hasGeometry = false;
};

struct PreviewRenderEntry {
    const PartPlacement *part = nullptr;
    SheetPreviewGeometry geometry;
};

bool has_bounds(const LoopBounds &bounds) {
    return bounds.minX <= bounds.maxX && bounds.minY <= bounds.maxY;
}

double clamp_double(double value, double minValue, double maxValue) {
    return std::min(std::max(value, minValue), maxValue);
}

void extend_bounds(LoopBounds *bounds, const contour::Point &point) {
    if (bounds == nullptr) {
        return;
    }
    bounds->minX = std::min(bounds->minX, point.x);
    bounds->minY = std::min(bounds->minY, point.y);
    bounds->maxX = std::max(bounds->maxX, point.x);
    bounds->maxY = std::max(bounds->maxY, point.y);
}

LoopBounds bounds_for_paths(const std::vector<PreviewPath> &paths) {
    LoopBounds bounds;
    for (const auto &path : paths) {
        for (const auto &point : path.points) {
            extend_bounds(&bounds, point);
        }
    }
    if (!has_bounds(bounds)) {
        bounds = {};
    }
    return bounds;
}

LoopBounds bounds_for_loops(const std::vector<std::vector<contour::Point>> &loops) {
    LoopBounds bounds;
    for (const auto &loop : loops) {
        for (const auto &point : loop) {
            extend_bounds(&bounds, point);
        }
    }
    if (!has_bounds(bounds)) {
        bounds = {};
    }
    return bounds;
}

double path_length(const std::vector<contour::Point> &points) {
    double length = 0.0;
    for (std::size_t index = 1; index < points.size(); ++index) {
        length += std::hypot(points[index].x - points[index - 1].x, points[index].y - points[index - 1].y);
    }
    return length;
}

bool has_visible_path_extent(const PreviewPath &path) {
    if (path.points.size() < 2) {
        return false;
    }
    return path_length(path.points) > kPreviewTolerance;
}

std::vector<contour::Point> transform_points(const std::vector<contour::Point> &points, const Pose2D &pose) {
    std::vector<contour::Point> transformed;
    transformed.reserve(points.size());
    for (const auto &point : points) {
        const auto rotated = rotate_point(point, pose.rotation);
        transformed.push_back({pose.x + rotated.x, pose.y + rotated.y});
    }
    return transformed;
}

contour::Point bounds_datum(const LoopBounds &bounds) {
    return has_bounds(bounds) ? contour::Point{bounds.minX, bounds.minY} : contour::Point{};
}

contour::Point semantic_helper_datum(const LoopBounds &bounds, const BoundingBox &bounding_box) {
    if (!has_bounds(bounds) || bounding_box.width <= 0.0 || bounding_box.height <= 0.0) {
        return {};
    }
    const double width = bounds.maxX - bounds.minX;
    const double height = bounds.maxY - bounds.minY;
    if (width >= bounding_box.width * 0.75 && height >= bounding_box.height * 0.75) {
        return {bounds.minX, bounds.minY};
    }
    return {};
}

std::vector<contour::Point> transform_source_points(
    const std::vector<contour::Point> &points,
    const Pose2D &pose,
    const contour::Point &datum,
    bool flipY = false) {
    std::vector<contour::Point> transformed;
    transformed.reserve(points.size());
    for (const auto &point : points) {
        const double localY = flipY ? -(point.y - datum.y) : (point.y - datum.y);
        const auto rotated = rotate_point({point.x - datum.x, localY}, pose.rotation);
        transformed.push_back({pose.x + rotated.x, pose.y + rotated.y});
    }
    return transformed;
}

PreviewPath transform_path(const PreviewPath &path, const Pose2D &pose) {
    PreviewPath transformed = path;
    transformed.points = transform_points(path.points, pose);
    return transformed;
}

PreviewPath transform_source_path(const PreviewPath &path, const Pose2D &pose, const contour::Point &datum, bool flipY = false) {
    PreviewPath transformed = path;
    transformed.points = transform_source_points(path.points, pose, datum, flipY);
    return transformed;
}

double preview_label_radius(const SheetResult &sheet, const SheetPreviewGeometry &geometry) {
    const double sheetShortest = std::max(1.0, std::min(sheet.length, sheet.width));
    const double sheetScaledRadius = clamp_double(sheetShortest * 0.04, 6.0, 14.0);

    double partShortest = sheetShortest;
    if (has_bounds(geometry.bounds)) {
        partShortest = std::max(
            1.0,
            std::min(geometry.bounds.maxX - geometry.bounds.minX, geometry.bounds.maxY - geometry.bounds.minY));
    }
    const double partScaledRadius = clamp_double(partShortest * 0.22, 6.0, 14.0);
    return std::min(sheetScaledRadius, partScaledRadius);
}

double preview_label_font_size(double radius) {
    return clamp_double(radius * 1.08, 6.5, 15.0);
}

std::vector<contour::Point> scale_points(const std::vector<contour::Point> &points, double scale) {
    if (scale == 0.0 || std::abs(scale - 1.0) <= kPreviewTolerance) {
        return points;
    }
    std::vector<contour::Point> scaled;
    scaled.reserve(points.size());
    for (const auto &point : points) {
        scaled.push_back({point.x / scale, point.y / scale});
    }
    return scaled;
}

bool is_closed_primitive(const Json &primitive) {
    if (!primitive.is_array() || primitive.empty() || !primitive[0].is_string()) {
        return false;
    }
    const auto type = primitive[0].get<std::string>();
    if (type == "P") {
        return primitive.size() > 1 && common::semantic_contour::json_number(primitive[1], 0.0) != 0.0;
    }
    if (type == "C") {
        return true;
    }
    if (type == "E" && primitive.size() > 7) {
        const double sweep = std::abs(common::semantic_contour::json_number(primitive[7]) - common::semantic_contour::json_number(primitive[6]));
        const double full_turn = 2.0 * kPi;
        return std::abs(std::fmod(sweep, full_turn)) <= 1e-6 || std::abs(sweep - full_turn) <= 1e-6;
    }
    return false;
}

double score_geometry_against_bounding_box(const SheetPreviewGeometry &geometry, const BoundingBox &bounding_box) {
    if (!has_bounds(geometry.bounds) || bounding_box.width <= 0.0 || bounding_box.height <= 0.0) {
        return std::numeric_limits<double>::infinity();
    }
    const double width = std::max(geometry.bounds.maxX - geometry.bounds.minX, 1e-9);
    const double height = std::max(geometry.bounds.maxY - geometry.bounds.minY, 1e-9);
    return std::abs(width - bounding_box.width) / bounding_box.width +
           std::abs(height - bounding_box.height) / bounding_box.height;
}

std::optional<SheetPreviewGeometry> build_semantic_geometry_candidate(
    const Json &semantic_geometry,
    const BoundingBox &bounding_box,
    double length_scale) {
    if (!semantic_geometry.is_object() || !semantic_geometry.contains("r") || !semantic_geometry["r"].is_array()) {
        return std::nullopt;
    }

    SheetPreviewGeometry geometry;
    for (const auto &ring : semantic_geometry["r"]) {
        const bool is_hole = ring.is_array()
            ? (ring.size() > 0 && common::semantic_contour::json_number(ring[0], 0.0) != 0.0)
            : ring.value("isHole", false);
        const Json primitives = ring.is_array()
            ? (ring.size() > 1 && ring[1].is_array() ? ring[1] : Json::array())
            : ring.value("primitives", Json::array());

        std::vector<contour::Point> ring_points;
        bool inferred_closed = false;
        for (const auto &primitive : primitives) {
            std::string primitive_error;
            auto primitive_points = common::semantic_contour::primitive_to_points(primitive, &primitive_error);
            if (!primitive_error.empty()) {
                return std::nullopt;
            }
            primitive_points = scale_points(primitive_points, length_scale);
            for (const auto &point : primitive_points) {
                common::semantic_contour::append_distinct_point(ring_points, point);
            }
            inferred_closed = inferred_closed || is_closed_primitive(primitive);
        }

        if (ring_points.empty()) {
            continue;
        }

        const std::optional<bool> explicit_closed = ring.is_object() && ring.contains("closed") && ring["closed"].is_boolean()
            ? std::optional<bool>{ring["closed"].get<bool>()}
            : std::nullopt;
        const bool closed = explicit_closed.has_value()
            ? *explicit_closed
            : (inferred_closed || (ring_points.size() > 1 && common::semantic_contour::same_point(ring_points.front(), ring_points.back())));

        if (closed && ring_points.size() > 2) {
            common::semantic_contour::close_ring(ring_points);
        }

        geometry.paths.emplace_back(ring_points, closed, is_hole);
        if (closed && !is_hole) {
            geometry.outerLoops.push_back(ring_points);
        }
        if (closed && is_hole) {
            geometry.holeLoops.push_back(ring_points);
        }
    }

    if (geometry.paths.empty()) {
        return std::nullopt;
    }

    geometry.bounds = bounds_for_paths(geometry.paths);
    geometry.renderMode = geometry.outerLoops.empty()
        ? PreviewRenderMode::Stroke
        : std::any_of(geometry.paths.begin(), geometry.paths.end(), [](const PreviewPath &path) { return !path.closed; })
            ? PreviewRenderMode::Stroke
            : PreviewRenderMode::Fill;

    if (!geometry.outerLoops.empty()) {
        geometry.labelAnchor = choose_label_anchor(geometry.outerLoops, geometry.holeLoops);
    } else if (has_bounds(geometry.bounds)) {
        const double width = std::max(geometry.bounds.maxX - geometry.bounds.minX, 1.0);
        const double height = std::max(geometry.bounds.maxY - geometry.bounds.minY, 1.0);
        geometry.labelAnchor = {
            geometry.bounds.minX + std::min(width * 0.18, 14.0),
            geometry.bounds.minY + std::min(height * 0.18, 14.0),
        };
    }

    if (bounding_box.width > 0.0 && bounding_box.height > 0.0) {
        const auto score = score_geometry_against_bounding_box(geometry, bounding_box);
        if (!std::isfinite(score)) {
            return std::nullopt;
        }
    }
    geometry.hasGeometry = true;
    return geometry;
}

bool path_covered_by_topology_boundary(const PreviewPath &path, const std::vector<PreviewPath> &topology_paths);

std::optional<SheetPreviewGeometry> decode_semantic_geometry(const ContourGeometry &contour_geometry) {
    if (!contour_geometry.geometry.is_object()) {
        return std::nullopt;
    }

    const Json &geometry_root = contour_geometry.geometry;
    Json preferred = geometry_root;
    const bool has_topology = geometry_root.contains("topology") && geometry_root["topology"].is_object() &&
        geometry_root["topology"].contains("r") && geometry_root["topology"]["r"].is_array();
    if (has_topology) {
        for (auto it = geometry_root["topology"].begin(); it != geometry_root["topology"].end(); ++it) {
            preferred[it.key()] = it.value();
        }
    }

    const double quantized_length_scale = std::pow(10.0, std::max(0.0, common::semantic_contour::json_number(preferred.value("q", Json{}), 3.0)));
    std::vector<double> candidates{quantized_length_scale};
    if (std::abs(quantized_length_scale - 1.0) > kPreviewTolerance) {
        candidates.push_back(1.0);
    }

    std::optional<SheetPreviewGeometry> best_geometry;
    double best_score = std::numeric_limits<double>::infinity();
    for (const double candidate_scale : candidates) {
        const auto candidate = build_semantic_geometry_candidate(preferred, contour_geometry.boundingBox, candidate_scale);
        if (!candidate.has_value()) {
            continue;
        }
        const double score = score_geometry_against_bounding_box(*candidate, contour_geometry.boundingBox);
        if (!best_geometry.has_value() || score < best_score) {
            best_score = score;
            best_geometry = candidate;
        }
    }

    if (!best_geometry.has_value()) {
        return std::nullopt;
    }

    if (has_topology && geometry_root.contains("r") && geometry_root["r"].is_array()) {
        for (const double candidate_scale : candidates) {
            const auto raw_geometry = build_semantic_geometry_candidate(geometry_root, contour_geometry.boundingBox, candidate_scale);
            if (!raw_geometry.has_value()) {
                continue;
            }
            bool appended_open_path = false;
            for (const auto &path : raw_geometry->paths) {
                if (path.closed) {
                    continue;
                }
                // Filter paths covered by topology boundary (matches DXF)
                if (path_covered_by_topology_boundary(path, best_geometry->paths)) {
                    continue;
                }
                best_geometry->paths.push_back(path);
                appended_open_path = true;
            }
            if (appended_open_path) {
                best_geometry->bounds = bounds_for_paths(best_geometry->paths);
                best_geometry->renderMode = PreviewRenderMode::Stroke;
                break;
            }
        }
    }

    best_geometry->hasGeometry = true;
    return best_geometry;
}

struct SemanticOpenPaths {
    std::vector<PreviewPath> paths;
    LoopBounds bounds;
};

SemanticOpenPaths decode_semantic_open_paths(const ContourGeometry &contour_geometry) {
    SemanticOpenPaths open_paths;
    if (!contour_geometry.geometry.is_object() || !contour_geometry.geometry.contains("r") ||
        !contour_geometry.geometry["r"].is_array()) {
        return open_paths;
    }

    const double quantized_length_scale = std::pow(
        10.0,
        std::max(0.0, common::semantic_contour::json_number(contour_geometry.geometry.value("q", Json{}), 3.0)));
    std::vector<double> candidates{quantized_length_scale};
    if (std::abs(quantized_length_scale - 1.0) > kPreviewTolerance) {
        candidates.push_back(1.0);
    }

    std::optional<SheetPreviewGeometry> best_geometry;
    double best_score = std::numeric_limits<double>::infinity();
    for (const double candidate_scale : candidates) {
        const auto candidate = build_semantic_geometry_candidate(contour_geometry.geometry, contour_geometry.boundingBox, candidate_scale);
        if (!candidate.has_value()) {
            continue;
        }
        const double score = score_geometry_against_bounding_box(*candidate, contour_geometry.boundingBox);
        if (!best_geometry.has_value() || score < best_score) {
            best_score = score;
            best_geometry = candidate;
        }
    }

    if (!best_geometry.has_value()) {
        return open_paths;
    }

    open_paths.bounds = best_geometry->bounds;

    for (const auto &path : best_geometry->paths) {
        if (!path.closed && has_visible_path_extent(path)) {
            open_paths.paths.push_back(path);
        }
    }
    return open_paths;
}

bool path_covered_by_topology_boundary(const PreviewPath &path, const std::vector<PreviewPath> &topology_paths) {
    if (path.closed || path.points.size() < 2) {
        return false;
    }

    struct Segment {
        contour::Point start;
        contour::Point end;
    };

    std::vector<Segment> topology_segments;
    for (const auto &topology_path : topology_paths) {
        if (!topology_path.closed || topology_path.points.size() < 2) {
            continue;
        }
        for (std::size_t index = 1; index < topology_path.points.size(); ++index) {
            topology_segments.push_back({topology_path.points[index - 1], topology_path.points[index]});
        }
    }
    if (topology_segments.empty()) {
        return false;
    }

    const auto topology_bounds = bounds_for_paths(topology_paths);
    const double min_dimension = has_bounds(topology_bounds)
        ? std::min(topology_bounds.maxX - topology_bounds.minX, topology_bounds.maxY - topology_bounds.minY)
        : 0.0;
    const double boundary_tolerance = std::max(0.15, std::min(0.35, std::max(min_dimension * 0.01, 0.15)));
    const double endpoint_tolerance = std::max(0.15, boundary_tolerance * 0.75);
    const double relaxed_duplicate_tolerance = std::max(0.9, std::min(1.1, boundary_tolerance * 3.5));

    std::vector<contour::Point> probe_points;
    probe_points.reserve(path.points.size() * 2 - 1);
    for (std::size_t index = 0; index < path.points.size(); ++index) {
        probe_points.push_back(path.points[index]);
        if (index > 0) {
            const auto &start = path.points[index - 1];
            const auto &end = path.points[index];
            probe_points.push_back({(start.x + end.x) / 2.0, (start.y + end.y) / 2.0});
        }
    }

    auto min_distance_to_boundary = [&](const contour::Point &point) {
        double min_distance = std::numeric_limits<double>::infinity();
        for (const auto &segment : topology_segments) {
            min_distance = std::min(min_distance, distance_to_segment(point, segment.start, segment.end));
        }
        return min_distance;
    };

    std::vector<double> probe_distances;
    probe_distances.reserve(probe_points.size());
    for (const auto &point : probe_points) {
        probe_distances.push_back(min_distance_to_boundary(point));
    }
    if (!probe_distances.empty() && std::all_of(probe_distances.begin(), probe_distances.end(), [&](double distance) {
            return distance <= boundary_tolerance;
        })) {
        return true;
    }

    const double start_distance = min_distance_to_boundary(path.points.front());
    const double end_distance = min_distance_to_boundary(path.points.back());
    LoopBounds path_bounds;
    for (const auto &point : path.points) {
        extend_bounds(&path_bounds, point);
    }

    return start_distance <= endpoint_tolerance &&
           end_distance <= endpoint_tolerance &&
           std::all_of(probe_distances.begin(), probe_distances.end(), [&](double distance) {
               return distance <= relaxed_duplicate_tolerance;
           }) &&
           std::max(path_bounds.maxX - path_bounds.minX, path_bounds.maxY - path_bounds.minY) <= relaxed_duplicate_tolerance * 3.0 &&
           path_length(path.points) <= relaxed_duplicate_tolerance * 5.0;
}

std::optional<std::vector<PreviewPath>> build_semantic_path_candidate(
    const Json &semanticGeometry,
    const BoundingBox &boundingBox,
    double lengthScale) {
    if (!semanticGeometry.is_object() || !semanticGeometry.contains("r") || !semanticGeometry["r"].is_array()) {
        return std::nullopt;
    }

    std::vector<PreviewPath> paths;
    for (const auto &ring : semanticGeometry["r"]) {
        const bool isHole = ring.is_array()
            ? (ring.size() > 0 && common::semantic_contour::json_number(ring[0], 0.0) != 0.0)
            : ring.value("isHole", false);
        const Json primitives = ring.is_array()
            ? (ring.size() > 1 && ring[1].is_array() ? ring[1] : Json::array())
            : ring.value("primitives", Json::array());

        std::vector<contour::Point> ringPoints;
        bool inferredClosed = false;
        for (const auto &primitive : primitives) {
            std::string primitiveError;
            auto primitivePoints = common::semantic_contour::primitive_to_points(primitive, &primitiveError);
            if (!primitiveError.empty()) {
                return std::nullopt;
            }
            primitivePoints = scale_points(primitivePoints, lengthScale);
            for (const auto &point : primitivePoints) {
                common::semantic_contour::append_distinct_point(ringPoints, point);
            }
            inferredClosed = inferredClosed || is_closed_primitive(primitive);
        }

        if (ringPoints.empty()) {
            continue;
        }

        const std::optional<bool> explicitClosed = ring.is_object() && ring.contains("closed") && ring["closed"].is_boolean()
            ? std::optional<bool>{ring["closed"].get<bool>()}
            : std::nullopt;
        const bool closed = explicitClosed.has_value()
            ? *explicitClosed
            : (inferredClosed || (ringPoints.size() > 1 && common::semantic_contour::same_point(ringPoints.front(), ringPoints.back())));
        if (closed && ringPoints.size() > 2) {
            common::semantic_contour::close_ring(ringPoints);
        }
        paths.emplace_back(ringPoints, closed, isHole);
    }

    if (paths.empty()) {
        return std::nullopt;
    }
    if (boundingBox.width > 0.0 && boundingBox.height > 0.0) {
        const auto pathBounds = bounds_for_paths(paths);
        if (!has_bounds(pathBounds)) {
            return std::nullopt;
        }
        const double width = std::max(pathBounds.maxX - pathBounds.minX, 1e-9);
        const double height = std::max(pathBounds.maxY - pathBounds.minY, 1e-9);
        const double score = std::abs(width - boundingBox.width) / boundingBox.width +
                             std::abs(height - boundingBox.height) / boundingBox.height;
        if (!std::isfinite(score)) {
            return std::nullopt;
        }
    }
    return paths;
}

std::optional<std::vector<PreviewPath>> decode_semantic_paths_from_json(const ContourGeometry &contourGeometry, bool preferTopology) {
    if (!contourGeometry.geometry.is_object()) {
        return std::nullopt;
    }

    Json geometry = contourGeometry.geometry;
    if (preferTopology && contourGeometry.geometry.contains("topology") && contourGeometry.geometry["topology"].is_object() &&
        contourGeometry.geometry["topology"].contains("r") && contourGeometry.geometry["topology"]["r"].is_array()) {
        for (auto it = contourGeometry.geometry["topology"].begin(); it != contourGeometry.geometry["topology"].end(); ++it) {
            geometry[it.key()] = it.value();
        }
    }

    const double quantizedLengthScale = std::pow(10.0, std::max(0.0, common::semantic_contour::json_number(geometry.value("q", Json{}), 3.0)));
    std::vector<double> candidates{quantizedLengthScale};
    if (std::abs(quantizedLengthScale - 1.0) > kPreviewTolerance) {
        candidates.push_back(1.0);
    }

    std::optional<std::vector<PreviewPath>> bestPaths;
    double bestScore = std::numeric_limits<double>::infinity();
    for (const double candidateScale : candidates) {
        const auto candidate = build_semantic_path_candidate(geometry, contourGeometry.boundingBox, candidateScale);
        if (!candidate.has_value()) {
            continue;
        }
        const auto candidateBounds = bounds_for_paths(candidate.value());
        const double width = std::max(candidateBounds.maxX - candidateBounds.minX, 1e-9);
        const double height = std::max(candidateBounds.maxY - candidateBounds.minY, 1e-9);
        const double score = std::abs(width - contourGeometry.boundingBox.width) / contourGeometry.boundingBox.width +
                             std::abs(height - contourGeometry.boundingBox.height) / contourGeometry.boundingBox.height;
        if (!bestPaths.has_value() || score < bestScore) {
            bestScore = score;
            bestPaths = candidate;
        }
    }
    return bestPaths;
}

SheetPreviewGeometry build_part_geometry(
    const TaskContext &context,
    const PartPlacement &part,
    bool frontSide) {
    SheetPreviewGeometry geometry;
    const auto contourIt = context.contourRecords.find(part.contour_id);
    if (contourIt == context.contourRecords.end()) {
        return geometry;
    }

    const Pose2D &pose = frontSide ? part.front : part.back;
    const bool has_primary_contours = !contourIt->second.outerContours.empty();
    if (has_primary_contours) {
        // Source the closed loops from the same semantic decode that produces the datum,
        // matching the DXF export (build_export_paths) and the JS resolveContourGeometry.
        // Previously the geometry was taken from outerContours/holes (the svgnest-preprocessed
        // frame) while the datum came from the semantic topology frame; the mismatched frames
        // made transform_source_points push Stroke/open parts off-board (negative coords).
        const auto topoPaths = decode_semantic_paths_from_json(contourIt->second, true);
        const auto datum = topoPaths.has_value()
            ? bounds_datum(bounds_for_paths(topoPaths.value()))
            : bounds_datum(bounds_for_loops(contourIt->second.outerContours));

        geometry.renderMode = PreviewRenderMode::Fill;
        if (topoPaths.has_value()) {
            for (const auto &path : topoPaths.value()) {
                if (!path.closed) {
                    continue;
                }
                auto transformedPoints = transform_source_points(path.points, pose, datum, !frontSide);
                if (path.isHole) {
                    geometry.holeLoops.push_back(transformedPoints);
                } else {
                    geometry.outerLoops.push_back(transformedPoints);
                }
                geometry.paths.emplace_back(std::move(transformedPoints), true, path.isHole);
            }
        } else {
            for (const auto &loop : contourIt->second.outerContours) {
                auto transformedPoints = transform_source_points(loop, pose, datum, !frontSide);
                geometry.outerLoops.push_back(transformedPoints);
                geometry.paths.emplace_back(std::move(transformedPoints), true, false);
            }
            for (const auto &loop : contourIt->second.holes) {
                auto transformedPoints = transform_source_points(loop, pose, datum, !frontSide);
                geometry.holeLoops.push_back(transformedPoints);
                geometry.paths.emplace_back(std::move(transformedPoints), true, true);
            }
        }

        const auto semantic_open_paths = decode_semantic_open_paths(contourIt->second);
        for (const auto &path : semantic_open_paths.paths) {
            if (!path.closed && has_visible_path_extent(path) && !path_covered_by_topology_boundary(path, geometry.paths)) {
                geometry.paths.emplace_back(
                    transform_source_points(path.points, pose, datum, !frontSide), false, path.isHole);
            }
        }
        if (!semantic_open_paths.paths.empty()) {
            geometry.renderMode = PreviewRenderMode::Stroke;
        }

        geometry.bounds = bounds_for_paths(geometry.paths);
        geometry.labelAnchor = choose_label_anchor(geometry.outerLoops, geometry.holeLoops);
        geometry.hasGeometry = !geometry.paths.empty();
        return geometry;
    }

    if (const auto semantic_geometry = decode_semantic_geometry(contourIt->second); semantic_geometry.has_value()) {
        const auto datum = bounds_datum(semantic_geometry->bounds);
        geometry.renderMode = semantic_geometry->renderMode;
        geometry.outerLoops.reserve(semantic_geometry->outerLoops.size());
        geometry.holeLoops.reserve(semantic_geometry->holeLoops.size());
        geometry.paths.reserve(semantic_geometry->paths.size());
        for (const auto &loop : semantic_geometry->outerLoops) {
            geometry.outerLoops.push_back(transform_source_points(loop, pose, datum, !frontSide));
        }
        for (const auto &loop : semantic_geometry->holeLoops) {
            geometry.holeLoops.push_back(transform_source_points(loop, pose, datum, !frontSide));
        }
        for (const auto &path : semantic_geometry->paths) {
            geometry.paths.push_back(transform_source_path(path, pose, datum, !frontSide));
        }
        geometry.bounds = bounds_for_paths(geometry.paths);
        geometry.labelAnchor = geometry.outerLoops.empty()
            ? transform_source_points({semantic_geometry->labelAnchor}, pose, datum, !frontSide).front()
            : choose_label_anchor(geometry.outerLoops, geometry.holeLoops);
        geometry.hasGeometry = !geometry.paths.empty();
        return geometry;
    }

    for (const auto &loop : contourIt->second.outerContours) {
        auto transformedLoop = transform_loop(loop, pose);
        geometry.outerLoops.push_back(transformedLoop);
        geometry.paths.emplace_back(std::move(transformedLoop), true, false);
    }
    for (const auto &loop : contourIt->second.holes) {
        auto transformedLoop = transform_loop(loop, pose);
        geometry.holeLoops.push_back(transformedLoop);
        geometry.paths.emplace_back(std::move(transformedLoop), true, true);
    }
    geometry.bounds = bounds_for_paths(geometry.paths);
    geometry.labelAnchor = choose_label_anchor(geometry.outerLoops, geometry.holeLoops);
    geometry.hasGeometry = !geometry.paths.empty();
    return geometry;
}

std::string point_to_svg(const contour::Point &point, double boardHeight) {
    return format_number(point.x) + " " + format_number(boardHeight - point.y);
}

std::string path_to_svg_data(const std::vector<contour::Point> &points, double boardHeight, bool closed) {
    if (points.empty()) {
        return {};
    }
    std::ostringstream stream;
    stream << "M " << point_to_svg(points.front(), boardHeight);
    for (std::size_t index = 1; index < points.size(); ++index) {
        stream << " L " << point_to_svg(points[index], boardHeight);
    }
    if (closed) {
        stream << " Z";
    }
    return stream.str();
}

std::string build_side_svg(const TaskContext &context, const SheetResult &sheet, bool frontSide) {
    const auto sideName = frontSide ? "front" : "back";
    const auto frameFill = "#0f1824";
    const auto boardFill = "#edf1f5";
    const auto boardStroke = "#2958df";
    const auto partFill = "rgba(60,120,231,0.18)";
    const auto partStroke = "rgba(53,104,151,0.95)";
    const auto labelFill = "#2958df";
    const double boardLength = std::max(sheet.length, 1.0);
    const double boardWidth = std::max(sheet.width, 1.0);

    std::vector<PreviewRenderEntry> entries;
    entries.reserve(sheet.parts.size());
    for (const auto &part : sheet.parts) {
        auto geometry = build_part_geometry(context, part, frontSide);
        if (!geometry.hasGeometry) {
            continue;
        }
        entries.push_back({&part, std::move(geometry)});
    }
    std::ostringstream out;
    out << "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 "
        << format_number(boardLength) << ' ' << format_number(boardWidth) << "\""
        << " preserveAspectRatio=\"xMidYMid meet\" data-side=\"" << sideName << "\">\n";
    out << "  <rect width=\"100%\" height=\"100%\" fill=\"" << frameFill << "\"/>\n";
    out << "  <rect x=\"0\" y=\"0\" width=\"" << format_number(boardLength)
        << "\" height=\"" << format_number(boardWidth)
        << "\" fill=\"" << boardFill << "\" stroke=\"" << boardStroke
        << "\" stroke-width=\"1\"/>\n";

    // 第一阶段：绘制所有零件的几何路径（底层）
    out << "  <g class=\"parts-geometry\">\n";
    for (const auto &entry : entries) {
        const auto *part = entry.part;
        const auto &geometry = entry.geometry;

        if (geometry.renderMode == PreviewRenderMode::Stroke) {
            for (const auto &path : geometry.paths) {
                const auto path_data = path_to_svg_data(path.points, boardWidth, path.closed);
                if (path_data.empty()) {
                    continue;
                }
                out << "    <path data-part-seq=\"" << entry.part->processing_sequence
                    << "\" d=\"" << path_data
                    << "\" fill=\"none\" stroke=\"" << partStroke
                    << "\" stroke-width=\"0.8\" stroke-linejoin=\"round\" stroke-linecap=\"round\"/>\n";
            }
        } else {
            std::ostringstream fill_path;
            bool has_fill_path = false;
            for (const auto &loop : geometry.outerLoops) {
                const auto path_data = path_to_svg_data(loop, boardWidth, true);
                if (path_data.empty()) {
                    continue;
                }
                if (has_fill_path) {
                    fill_path << ' ';
                }
                fill_path << path_data;
                has_fill_path = true;
            }
            for (const auto &loop : geometry.holeLoops) {
                const auto path_data = path_to_svg_data(loop, boardWidth, true);
                if (path_data.empty()) {
                    continue;
                }
                if (has_fill_path) {
                    fill_path << ' ';
                }
                fill_path << path_data;
                has_fill_path = true;
            }
            if (has_fill_path) {
                out << "    <path data-part-seq=\"" << entry.part->processing_sequence
                    << "\" d=\"" << fill_path.str()
                    << "\" fill-rule=\"evenodd\" fill=\"" << partFill
                    << "\" stroke=\"" << partStroke
                    << "\" stroke-width=\"0.8\" stroke-linejoin=\"round\" stroke-linecap=\"round\"/>\n";
            }
        }
    }
    out << "  </g>\n";

    // 第二阶段：绘制所有零件的编号（顶层，不会被几何覆盖）
    out << "  <g class=\"parts-labels\">\n";
    for (const auto &entry : entries) {
        const auto *part = entry.part;
        const auto &geometry = entry.geometry;

        const auto baseLabelRadius = preview_label_radius(sheet, geometry);

        // 重新计算标签锚点（使用实际半径），并限制在板材边界内
        // 无外轮廓（Stroke 模式等）时回退到该零件自身包围盒左上角，避免锚点全为 {0,0} 叠在同一角落
        double inscribed = 0.0;
        auto labelAnchor = (geometry.outerLoops.empty() && has_bounds(geometry.bounds))
            ? contour::Point{geometry.bounds.minX, geometry.bounds.minY}
            : choose_label_anchor(geometry.outerLoops, geometry.holeLoops, baseLabelRadius, &inscribed);

        // 缩圆规则：正常件用基础半径（与其他件一致）；仅当外轮廓内切半径比基础半径还小的
        // 极窄件，才缩到内切半径 R，保证圆落在外轮廓内不压线。
        double labelRadius = baseLabelRadius;
        if (!geometry.outerLoops.empty() && inscribed > 0.0 && inscribed < baseLabelRadius) {
            labelRadius = inscribed;
        }
        const auto labelFontSize = preview_label_font_size(labelRadius);
        const auto labelStrokeWidth = clamp_double(labelRadius * 0.18, 1.0, 2.5);

        // 【层3】emit 末端保险：锚点/半径任一非有限 → 用包围盒中心 + 基础半径，确保画得出标签。
        if (!std::isfinite(labelAnchor.x) || !std::isfinite(labelAnchor.y) || !std::isfinite(labelRadius)) {
            if (has_bounds(geometry.bounds)) {
                labelAnchor.x = (geometry.bounds.minX + geometry.bounds.maxX) * 0.5;
                labelAnchor.y = (geometry.bounds.minY + geometry.bounds.maxY) * 0.5;
            } else {
                labelAnchor.x = boardLength * 0.5;
                labelAnchor.y = boardWidth * 0.5;
            }
            labelRadius = baseLabelRadius;
        }

        const double margin = labelRadius + 1.5;
        labelAnchor.x = clamp_double(labelAnchor.x, margin, std::max(margin, boardLength - margin));
        labelAnchor.y = clamp_double(labelAnchor.y, margin, std::max(margin, boardWidth - margin));

        out << "    <g data-part-seq=\"" << entry.part->processing_sequence << "\" data-processing-seq=\""
            << part->processing_sequence << "\" data-morder=\"" << part->morder_no << "\">\n";
        out << "      <circle cx=\"" << format_number(labelAnchor.x)
            << "\" cy=\"" << format_number(boardWidth - labelAnchor.y)
            << "\" r=\"" << format_number(labelRadius)
            << "\" fill=\"" << labelFill << "\" stroke=\"#ffffff\" stroke-width=\""
            << format_number(labelStrokeWidth) << "\"/>\n";
        out << "      <text x=\"" << format_number(labelAnchor.x)
            << "\" y=\"" << format_number(boardWidth - labelAnchor.y)
            << "\" fill=\"#ffffff\" font-family=\"Segoe UI, Microsoft YaHei, sans-serif\" font-size=\""
            << format_number(labelFontSize)
            << "\" font-weight=\"700\" text-anchor=\"middle\" dominant-baseline=\"middle\">"
            << entry.part->processing_sequence << "</text>\n";
        out << "    </g>\n";
    }
    out << "  </g>\n";

    out << "</svg>";
    return out.str();
}

}  // namespace

SheetPreviewSvg build_sheet_preview_svg_pair(const TaskContext &context, SheetResult &sheet) {
    SheetPreviewSvg preview;
    /*-- 正面计算序号并输出映射，反面复用同一映射保证正反面序号一致 --*/
    preview.front = build_side_svg(context, sheet, true);
    preview.back = build_side_svg(context, sheet, false);
    return preview;
}

}  // namespace projection