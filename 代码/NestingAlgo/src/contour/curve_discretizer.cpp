#include "curve_discretizer.h"

#include "../common/logging.h"

#include <algorithm>
#include <cmath>

namespace contour {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDefaultCurveStep = 0.5;

double normalize_radians(double angle) {
    double normalized = std::fmod(angle, 2.0 * kPi);
    if (normalized < 0.0) {
        normalized += 2.0 * kPi;
    }
    return normalized;
}

double normalize_angle(double angleDeg) {
    double normalized = std::fmod(angleDeg, 360.0);
    if (normalized < 0.0) {
        normalized += 360.0;
    }
    return normalized;
}

Point point_on_circle(const Point &center, double radius, double angleDeg) {
    const double radians = angleDeg * kPi / 180.0;
    return {center.x + radius * std::cos(radians), center.y + radius * std::sin(radians)};
}

Point point_on_ellipse(const Point &center, const Point &majorAxis, double minorToMajorRatio, double parameter) {
    const Point minorAxis{-majorAxis.y * minorToMajorRatio, majorAxis.x * minorToMajorRatio};
    return {
        center.x + majorAxis.x * std::cos(parameter) + minorAxis.x * std::sin(parameter),
        center.y + majorAxis.y * std::cos(parameter) + minorAxis.y * std::sin(parameter),
    };
}

std::vector<Point> discretize_angular_span(const Point &center, double radius, double startAngleDeg, double sweepDeg, double step) {
    std::vector<Point> points;
    if (radius <= 0.0 || step <= 0.0 || sweepDeg <= 0.0) {
        return points;
    }

    const double arcLength = std::abs(sweepDeg) * kPi * radius / 180.0;
    const std::size_t segments = std::max<std::size_t>(1, static_cast<std::size_t>(std::ceil(arcLength / step)));
    points.reserve(segments + 1);
    for (std::size_t index = 0; index <= segments; ++index) {
        const double t = static_cast<double>(index) / static_cast<double>(segments);
        points.push_back(point_on_circle(center, radius, startAngleDeg + sweepDeg * t));
    }
    return points;
}

double resolve_parametric_sweep(double startParam, double endParam, bool ccw) {
    double delta = endParam - startParam;
    if (std::abs(delta) <= 1e-9) {
        return ccw ? 2.0 * kPi : -2.0 * kPi;
    }
    if (ccw) {
        while (delta <= 0.0) {
            delta += 2.0 * kPi;
        }
    } else {
        while (delta >= 0.0) {
            delta -= 2.0 * kPi;
        }
    }
    return delta;
}

}  // namespace

std::vector<Point> discretize_curve(const std::vector<Point> &polyline, double step) {
    if (polyline.size() < 2 || step <= 0.0) {
        return polyline;
    }

    std::vector<Point> result;
    result.push_back(polyline.front());
    for (std::size_t i = 1; i < polyline.size(); ++i) {
        const auto &start = polyline[i - 1];
        const auto &end = polyline[i];
        const double dx = end.x - start.x;
        const double dy = end.y - start.y;
        const double length = std::hypot(dx, dy);
        const std::size_t segments = std::max<std::size_t>(1, static_cast<std::size_t>(std::ceil(length / step)));
        for (std::size_t segment = 1; segment <= segments; ++segment) {
            const double t = static_cast<double>(segment) / static_cast<double>(segments);
            result.push_back({start.x + dx * t, start.y + dy * t});
        }
    }
    common::log_json(common::logger_or_default("contour"), spdlog::level::debug,
        {"msg", common::json_string("curve_discretized")},
        {"inputCount", common::json_value(polyline.size())},
        {"outputCount", common::json_value(result.size())},
        {"step", common::json_value(step)});
    return result;
}

std::vector<Point> discretize_arc(const Point &center, double radius, double startAngleDeg, double endAngleDeg, double step) {
    return discretize_arc(center, radius, startAngleDeg, endAngleDeg, true, step);
}

std::vector<Point> discretize_arc(const Point &center, double radius, double startAngleDeg, double endAngleDeg, bool ccw, double step) {
    const double normalizedStart = normalize_angle(startAngleDeg);
    const double normalizedEnd = normalize_angle(endAngleDeg);
    const double sweep = resolve_parametric_sweep(normalizedStart * kPi / 180.0, normalizedEnd * kPi / 180.0, ccw) * 180.0 / kPi;
    auto points = discretize_angular_span(center, radius, normalizedStart, sweep, step <= 0.0 ? kDefaultCurveStep : step);
    common::log_json(common::logger_or_default("contour"), spdlog::level::debug,
        {"msg", common::json_string("arc_discretized")},
        {"radius", common::json_value(radius)},
        {"startAngleDeg", common::json_value(startAngleDeg)},
        {"endAngleDeg", common::json_value(endAngleDeg)},
        {"ccw", common::json_value(ccw)},
        {"pointCount", common::json_value(points.size())});
    return points;
}

std::vector<Point> discretize_circle(const Point &center, double radius, double step) {
    auto points = discretize_angular_span(center, radius, 0.0, 360.0, step <= 0.0 ? kDefaultCurveStep : step);
    common::log_json(common::logger_or_default("contour"), spdlog::level::debug,
        {"msg", common::json_string("circle_discretized")},
        {"radius", common::json_value(radius)},
        {"pointCount", common::json_value(points.size())});
    return points;
}

std::vector<Point> discretize_ellipse(
    const Point &center,
    const Point &majorAxis,
    double minorToMajorRatio,
    double startParam,
    double endParam,
    bool ccw,
    double step) {
    const double majorRadius = std::hypot(majorAxis.x, majorAxis.y);
    const double minorRadius = majorRadius * std::abs(minorToMajorRatio);
    if (majorRadius <= 0.0 || minorRadius <= 0.0) {
        return {};
    }

    const double normalizedStart = normalize_radians(startParam);
    const double normalizedEnd = normalize_radians(endParam);
    const double sweep = resolve_parametric_sweep(normalizedStart, normalizedEnd, ccw);
    const double arcLength = std::abs(sweep) * (majorRadius + minorRadius) * 0.5;
    const std::size_t segments = std::max<std::size_t>(8, static_cast<std::size_t>(std::ceil(arcLength / (step <= 0.0 ? kDefaultCurveStep : step))));

    std::vector<Point> points;
    points.reserve(segments + 1);
    for (std::size_t index = 0; index <= segments; ++index) {
        const double t = static_cast<double>(index) / static_cast<double>(segments);
        points.push_back(point_on_ellipse(center, majorAxis, minorToMajorRatio, normalizedStart + sweep * t));
    }

    common::log_json(common::logger_or_default("contour"), spdlog::level::debug,
        {"msg", common::json_string("ellipse_discretized")},
        {"majorRadius", common::json_value(majorRadius)},
        {"minorRadius", common::json_value(minorRadius)},
        {"startParam", common::json_value(startParam)},
        {"endParam", common::json_value(endParam)},
        {"ccw", common::json_value(ccw)},
        {"pointCount", common::json_value(points.size())});
    return points;
}

}  // namespace contour
