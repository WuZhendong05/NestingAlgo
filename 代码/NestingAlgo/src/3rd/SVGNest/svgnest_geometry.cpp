#include "svgnest_geometry.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

namespace contour {

using Point = svgnest::Point;
using ContourDocument = svgnest::ContourDocument;

}  // namespace contour

namespace svgnest {

namespace {

constexpr double kPi = 3.14159265358979323846;

Loop closed_loop(const Loop &loop) {
    if (loop.empty()) {
        return {};
    }
    Loop closed = loop;
    if (closed.front().x == closed.back().x && closed.front().y == closed.back().y) {
        closed.pop_back();
    }
    return closed;
}

double cross(const contour::Point &origin, const contour::Point &lhs, const contour::Point &rhs) {
    return (lhs.x - origin.x) * (rhs.y - origin.y) - (lhs.y - origin.y) * (rhs.x - origin.x);
}

bool opposite_signs(double lhs, double rhs) {
    return (lhs < 0.0 && rhs > 0.0) || (lhs > 0.0 && rhs < 0.0);
}

bool strictly_inside_polygon(const contour::Point &point, const Loop &loop) {
    if (loop.size() < 3) {
        return false;
    }

    bool inside = false;
    for (std::size_t index = 0; index < loop.size(); ++index) {
        const auto &a = loop[index];
        const auto &b = loop[(index + 1) % loop.size()];
        if (point_on_segment(point, a, b)) {
            return false;
        }
        const bool intersects = ((a.y > point.y) != (b.y > point.y)) &&
                                (point.x < (b.x - a.x) * (point.y - a.y) / ((b.y - a.y) == 0.0 ? 1e-18 : (b.y - a.y)) + a.x);
        if (intersects) {
            inside = !inside;
        }
    }
    return inside;
}

}  // namespace

double Bounds::width() const {
    return maxX - minX;
}

double Bounds::height() const {
    return maxY - minY;
}

double almost_equal(double lhs, double rhs, double tolerance) {
    return std::abs(lhs - rhs) <= tolerance;
}

double normalize_rotation(double rotationDeg) {
    double normalized = std::fmod(rotationDeg, 360.0);
    if (normalized < 0.0) {
        normalized += 360.0;
    }
    return normalized;
}

contour::Point rotate_point(const contour::Point &point, double rotationDeg) {
    const auto radians = normalize_rotation(rotationDeg) * kPi / 180.0;
    const auto cosine = std::cos(radians);
    const auto sine = std::sin(radians);
    return {point.x * cosine - point.y * sine, point.x * sine + point.y * cosine};
}

Loop rotate_loop(const Loop &loop, double rotationDeg) {
    Loop rotated;
    rotated.reserve(loop.size());
    for (const auto &point : loop) {
        rotated.push_back(rotate_point(point, rotationDeg));
    }
    return rotated;
}

Loop translate_loop(const Loop &loop, double dx, double dy) {
    Loop translated;
    translated.reserve(loop.size());
    for (const auto &point : loop) {
        translated.push_back({point.x + dx, point.y + dy});
    }
    return translated;
}

double polygon_area(const Loop &loop) {
    if (loop.size() < 3) {
        return 0.0;
    }

    double twiceArea = 0.0;
    for (std::size_t index = 0; index < loop.size(); ++index) {
        const auto &current = loop[index];
        const auto &next = loop[(index + 1) % loop.size()];
        twiceArea += current.x * next.y - next.x * current.y;
    }
    return twiceArea * 0.5;
}

Bounds bounds_of_loop(const Loop &loop) {
    Bounds bounds;
    if (loop.empty()) {
        return bounds;
    }

    bounds.minX = bounds.maxX = loop.front().x;
    bounds.minY = bounds.maxY = loop.front().y;
    for (const auto &point : loop) {
        bounds.minX = std::min(bounds.minX, point.x);
        bounds.minY = std::min(bounds.minY, point.y);
        bounds.maxX = std::max(bounds.maxX, point.x);
        bounds.maxY = std::max(bounds.maxY, point.y);
    }
    return bounds;
}

Bounds bounds_of_shape(const Shape &shape) {
    Bounds bounds;
    bool initialized = false;
    for (const auto &loop : shape.outerContours) {
        const auto loopBounds = bounds_of_loop(loop);
        if (!initialized) {
            bounds = loopBounds;
            initialized = true;
            continue;
        }
        bounds.minX = std::min(bounds.minX, loopBounds.minX);
        bounds.minY = std::min(bounds.minY, loopBounds.minY);
        bounds.maxX = std::max(bounds.maxX, loopBounds.maxX);
        bounds.maxY = std::max(bounds.maxY, loopBounds.maxY);
    }
    for (const auto &hole : shape.holes) {
        const auto holeBounds = bounds_of_loop(hole);
        if (!initialized) {
            bounds = holeBounds;
            initialized = true;
            continue;
        }
        bounds.minX = std::min(bounds.minX, holeBounds.minX);
        bounds.minY = std::min(bounds.minY, holeBounds.minY);
        bounds.maxX = std::max(bounds.maxX, holeBounds.maxX);
        bounds.maxY = std::max(bounds.maxY, holeBounds.maxY);
    }
    return bounds;
}

bool point_on_segment(const contour::Point &point, const contour::Point &a, const contour::Point &b) {
    const auto crossValue = cross(a, b, point);
    if (std::abs(crossValue) > 1e-9) {
        return false;
    }

    const auto dot = (point.x - a.x) * (b.x - a.x) + (point.y - a.y) * (b.y - a.y);
    if (dot < 0.0) {
        return false;
    }

    const auto squaredLength = (b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y);
    return dot <= squaredLength + 1e-9;
}

bool point_in_polygon(const contour::Point &point, const Loop &loop) {
    return strictly_inside_polygon(point, loop);
}

bool segments_intersect(const contour::Point &a1, const contour::Point &a2, const contour::Point &b1, const contour::Point &b2) {
    const auto d1 = cross(a1, a2, b1);
    const auto d2 = cross(a1, a2, b2);
    const auto d3 = cross(b1, b2, a1);
    const auto d4 = cross(b1, b2, a2);

    if (almost_equal(d1, 0.0) && almost_equal(d2, 0.0) && almost_equal(d3, 0.0) && almost_equal(d4, 0.0)) {
        return false;
    }

    return opposite_signs(d1, d2) && opposite_signs(d3, d4);
}

bool polygon_intersects(const Loop &lhs, const Loop &rhs) {
    if (lhs.size() < 3 || rhs.size() < 3) {
        return false;
    }

    for (std::size_t i = 0; i < lhs.size(); ++i) {
        const auto &a1 = lhs[i];
        const auto &a2 = lhs[(i + 1) % lhs.size()];
        for (std::size_t j = 0; j < rhs.size(); ++j) {
            const auto &b1 = rhs[j];
            const auto &b2 = rhs[(j + 1) % rhs.size()];
            if (segments_intersect(a1, a2, b1, b2)) {
                return true;
            }
        }
    }

    for (const auto &point : lhs) {
        if (strictly_inside_polygon(point, rhs)) {
            return true;
        }
    }
    for (const auto &point : rhs) {
        if (strictly_inside_polygon(point, lhs)) {
            return true;
        }
    }
    return false;
}

bool polygon_contains_polygon(const Loop &outer, const Loop &inner) {
    if (outer.size() < 3 || inner.size() < 3) {
        return false;
    }

    // All inner points must be inside or on the boundary of outer
    for (const auto &point : inner) {
        bool onBoundary = false;
        for (std::size_t index = 0; index < outer.size(); ++index) {
            const auto &a = outer[index];
            const auto &b = outer[(index + 1) % outer.size()];
            if (point_on_segment(point, a, b)) {
                onBoundary = true;
                break;
            }
        }
        if (!onBoundary && !strictly_inside_polygon(point, outer)) {
            return false;
        }
    }

    // No edges should cross
    for (std::size_t i = 0; i < outer.size(); ++i) {
        const auto &a1 = outer[i];
        const auto &a2 = outer[(i + 1) % outer.size()];
        for (std::size_t j = 0; j < inner.size(); ++j) {
            const auto &b1 = inner[j];
            const auto &b2 = inner[(j + 1) % inner.size()];
            if (segments_intersect(a1, a2, b1, b2)) {
                return false;
            }
        }
    }
    return true;
}

Shape preprocess_shape(const contour::ContourDocument &document, const std::string &id) {
    Shape shape;
    shape.id = id;

    if (document.outer_contours.empty()) {
        return shape;
    }

    Bounds bounds;
    bounds.minX = bounds.minY = std::numeric_limits<double>::max();
    bounds.maxX = bounds.maxY = std::numeric_limits<double>::lowest();

    auto normalize = [&](const Loop &source) {
        Loop loop = closed_loop(source);
        if (loop.size() < 3) {
            return Loop{};
        }
        for (const auto &point : loop) {
            bounds.minX = std::min(bounds.minX, point.x);
            bounds.minY = std::min(bounds.minY, point.y);
            bounds.maxX = std::max(bounds.maxX, point.x);
            bounds.maxY = std::max(bounds.maxY, point.y);
        }
        return loop;
    };

    std::vector<Loop> outerLoops;
    for (const auto &outer : document.outer_contours) {
        auto normalized = normalize(outer.vertices);
        if (!normalized.empty()) {
            outerLoops.push_back(std::move(normalized));
        }
    }
    std::vector<Loop> holeLoops;
    for (const auto &hole : document.holes) {
        auto normalized = normalize(hole.vertices);
        if (!normalized.empty()) {
            holeLoops.push_back(std::move(normalized));
        }
    }

    if (outerLoops.empty()) {
        return shape;
    }

    shape.outerContours.reserve(outerLoops.size());
    for (auto &loop : outerLoops) {
        shape.outerContours.push_back(translate_loop(loop, -bounds.minX, -bounds.minY));
        shape.outerArea += std::abs(polygon_area(shape.outerContours.back()));
    }

    shape.holes.reserve(holeLoops.size());
    for (auto &loop : holeLoops) {
        shape.holes.push_back(translate_loop(loop, -bounds.minX, -bounds.minY));
    }

    shape.bounds.minX = 0.0;
    shape.bounds.minY = 0.0;
    shape.bounds.maxX = bounds.maxX - bounds.minX;
    shape.bounds.maxY = bounds.maxY - bounds.minY;

    double holeArea = 0.0;
    for (const auto &hole : shape.holes) {
        holeArea += std::abs(polygon_area(hole));
    }
    shape.netArea = std::max(0.0, shape.outerArea - holeArea);
    return shape;
}

Shape rotate_shape(const Shape &shape, double rotationDeg) {
    Shape rotated = shape;
    rotated.outerContours.clear();
    rotated.holes.clear();
    for (const auto &loop : shape.outerContours) {
        rotated.outerContours.push_back(rotate_loop(loop, rotationDeg));
    }
    for (const auto &loop : shape.holes) {
        rotated.holes.push_back(rotate_loop(loop, rotationDeg));
    }
    rotated.bounds = bounds_of_shape(rotated);
    return rotated;
}

Shape translate_shape(const Shape &shape, double dx, double dy) {
    Shape translated = shape;
    translated.outerContours.clear();
    translated.holes.clear();
    for (const auto &loop : shape.outerContours) {
        translated.outerContours.push_back(translate_loop(loop, dx, dy));
    }
    for (const auto &loop : shape.holes) {
        translated.holes.push_back(translate_loop(loop, dx, dy));
    }
    translated.bounds = bounds_of_shape(translated);
    return translated;
}

std::pair<double, double> rotated_dimensions(const Bounds &bounds, double rotationDeg) {
    const auto radians = normalize_rotation(rotationDeg) * kPi / 180.0;
    const auto cosine = std::abs(std::cos(radians));
    const auto sine = std::abs(std::sin(radians));
    return {
        bounds.width() * cosine + bounds.height() * sine,
        bounds.width() * sine + bounds.height() * cosine,
    };
}

std::vector<double> enumerate_rotations(const Config &config) {
    std::vector<double> rotations;
    const int count = config.rotations <= 0 ? 1 : config.rotations;
    if (count == 1) {
        rotations.push_back(0.0);
        return rotations;
    }

    const double step = 360.0 / static_cast<double>(count);
    for (int index = 0; index < count; ++index) {
        const auto rotation = normalize_rotation(step * static_cast<double>(index));
        if (std::find_if(rotations.begin(), rotations.end(), [&](double value) { return almost_equal(value, rotation); }) == rotations.end()) {
            rotations.push_back(rotation);
        }
    }
    if (rotations.empty()) {
        rotations.push_back(0.0);
    }
    return rotations;
}

// ─── NFP implementation (port of SVGnest geometryutil.js) ────────────────────

std::pair<double, double> normalize_vector(double vx, double vy) {
    const double len2 = vx * vx + vy * vy;
    if (almost_equal(len2, 1.0)) {
        return {vx, vy};
    }
    if (len2 < 1e-30) {
        return {0.0, 0.0};
    }
    const double inv = 1.0 / std::sqrt(len2);
    return {vx * inv, vy * inv};
}

// Returns true if p lies strictly on segment AB (not at endpoints). Port of JS _onSegment.
bool on_segment_exclusive(const contour::Point &A, const contour::Point &B, const contour::Point &p) {
    if (almost_equal(A.x, B.x) && almost_equal(p.x, A.x)) {
        if (!almost_equal(p.y, B.y) && !almost_equal(p.y, A.y) &&
            p.y < std::max(B.y, A.y) && p.y > std::min(B.y, A.y)) {
            return true;
        }
        return false;
    }
    if (almost_equal(A.y, B.y) && almost_equal(p.y, A.y)) {
        if (!almost_equal(p.x, B.x) && !almost_equal(p.x, A.x) &&
            p.x < std::max(B.x, A.x) && p.x > std::min(B.x, A.x)) {
            return true;
        }
        return false;
    }
    if ((p.x < A.x && p.x < B.x) || (p.x > A.x && p.x > B.x) ||
        (p.y < A.y && p.y < B.y) || (p.y > A.y && p.y > B.y)) {
        return false;
    }
    if ((almost_equal(p.x, A.x) && almost_equal(p.y, A.y)) ||
        (almost_equal(p.x, B.x) && almost_equal(p.y, B.y))) {
        return false;
    }
    const double cx = (p.y - A.y) * (B.x - A.x) - (p.x - A.x) * (B.y - A.y);
    if (std::abs(cx) > 1e-9) {
        return false;
    }
    const double dot = (p.x - A.x) * (B.x - A.x) + (p.y - A.y) * (B.y - A.y);
    if (dot <= 0.0 || almost_equal(dot, 0.0)) {
        return false;
    }
    const double len2 = (B.x - A.x) * (B.x - A.x) + (B.y - A.y) * (B.y - A.y);
    return dot < len2 || almost_equal(dot, len2) ? (dot < len2) : false;
}

// Returns 1=inside, -1=outside, 0=on boundary. Port of JS pointInPolygon.
int point_in_polygon_state(const contour::Point &point, const Loop &loop, double ox, double oy) {
    if (loop.size() < 3) {
        return 0;
    }
    bool inside = false;
    const std::size_t n = loop.size();
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
        const double xi = loop[i].x + ox;
        const double yi = loop[i].y + oy;
        const double xj = loop[j].x + ox;
        const double yj = loop[j].y + oy;
        if (almost_equal(xi, point.x) && almost_equal(yi, point.y)) {
            return 0;
        }
        if (on_segment_exclusive({xi, yi}, {xj, yj}, point)) {
            return 0;
        }
        if (almost_equal(xi, xj) && almost_equal(yi, yj)) {
            continue;
        }
        const bool intersect = ((yi > point.y) != (yj > point.y)) &&
                               (point.x < (xj - xi) * (point.y - yi) / (yj - yi) + xi);
        if (intersect) {
            inside = !inside;
        }
    }
    return inside ? 1 : -1;
}

// Port of JS _lineIntersect.
std::optional<contour::Point> line_intersect_point(
    const contour::Point &A, const contour::Point &B,
    const contour::Point &E, const contour::Point &F, bool infinite) {
    const double a1 = B.y - A.y;
    const double b1 = A.x - B.x;
    const double c1 = B.x * A.y - A.x * B.y;
    const double a2 = F.y - E.y;
    const double b2 = E.x - F.x;
    const double c2 = F.x * E.y - E.x * F.y;
    const double denom = a1 * b2 - a2 * b1;
    if (std::abs(denom) < 1e-15) {
        return std::nullopt;
    }
    const double x = (b1 * c2 - b2 * c1) / denom;
    const double y = (a2 * c1 - a1 * c2) / denom;
    if (!std::isfinite(x) || !std::isfinite(y)) {
        return std::nullopt;
    }
    if (!infinite) {
        if (std::abs(A.x - B.x) > 1e-9 && ((A.x < B.x) ? (x < A.x || x > B.x) : (x > A.x || x < B.x))) {
            return std::nullopt;
        }
        if (std::abs(A.y - B.y) > 1e-9 && ((A.y < B.y) ? (y < A.y || y > B.y) : (y > A.y || y < B.y))) {
            return std::nullopt;
        }
        if (std::abs(E.x - F.x) > 1e-9 && ((E.x < F.x) ? (x < E.x || x > F.x) : (x > E.x || x < F.x))) {
            return std::nullopt;
        }
        if (std::abs(E.y - F.y) > 1e-9 && ((E.y < F.y) ? (y < E.y || y > F.y) : (y > E.y || y < F.y))) {
            return std::nullopt;
        }
    }
    return contour::Point{x, y};
}

// Port of JS GeometryUtil.intersect with explicit offsets.
bool polygon_intersects_with_offsets(
    const Loop &A, const Loop &B, double aox, double aoy, double box, double boy) {
    const std::size_t Alen = A.size();
    const std::size_t Blen = B.size();
    for (std::size_t i = 0; i < Alen; ++i) {
        const std::size_t nexti = (i + 1) % Alen;
        const std::size_t previ = (i + Alen - 1) % Alen;
        const std::size_t nextnexti = (i + 2) % Alen;
        const contour::Point a1{A[i].x + aox, A[i].y + aoy};
        const contour::Point a2{A[nexti].x + aox, A[nexti].y + aoy};
        const contour::Point a0{A[previ].x + aox, A[previ].y + aoy};
        const contour::Point a3{A[nextnexti].x + aox, A[nextnexti].y + aoy};

        for (std::size_t j = 0; j < Blen; ++j) {
            const std::size_t nextj = (j + 1) % Blen;
            const std::size_t prevj = (j + Blen - 1) % Blen;
            const std::size_t nextnextj = (j + 2) % Blen;
            const contour::Point b1{B[j].x + box, B[j].y + boy};
            const contour::Point b2{B[nextj].x + box, B[nextj].y + boy};
            const contour::Point b0{B[prevj].x + box, B[prevj].y + boy};
            const contour::Point b3{B[nextnextj].x + box, B[nextnextj].y + boy};

            if (on_segment_exclusive(a1, a2, b1) ||
                (almost_equal(a1.x, b1.x) && almost_equal(a1.y, b1.y))) {
                const int b0in = point_in_polygon_state(b0, A, aox, aoy);
                const int b2in = point_in_polygon_state(b2, A, aox, aoy);
                if ((b0in == 1 && b2in == -1) || (b0in == -1 && b2in == 1)) {
                    return true;
                }
                continue;
            }
            if (on_segment_exclusive(a1, a2, b2) ||
                (almost_equal(a2.x, b2.x) && almost_equal(a2.y, b2.y))) {
                const int b1in = point_in_polygon_state(b1, A, aox, aoy);
                const int b3in = point_in_polygon_state(b3, A, aox, aoy);
                if ((b1in == 1 && b3in == -1) || (b1in == -1 && b3in == 1)) {
                    return true;
                }
                continue;
            }
            if (on_segment_exclusive(b1, b2, a1) ||
                (almost_equal(a1.x, b2.x) && almost_equal(a1.y, b2.y))) {
                const int a0in = point_in_polygon_state(a0, B, box, boy);
                const int a2in = point_in_polygon_state(a2, B, box, boy);
                if ((a0in == 1 && a2in == -1) || (a0in == -1 && a2in == 1)) {
                    return true;
                }
                continue;
            }
            if (on_segment_exclusive(b1, b2, a2) ||
                (almost_equal(a2.x, b1.x) && almost_equal(a2.y, b1.y))) {
                const int a1in = point_in_polygon_state(a1, B, box, boy);
                const int a3in = point_in_polygon_state(a3, B, box, boy);
                if ((a1in == 1 && a3in == -1) || (a1in == -1 && a3in == 1)) {
                    return true;
                }
                continue;
            }
            if (line_intersect_point(b1, b2, a1, a2).has_value()) {
                return true;
            }
        }
    }
    return false;
}

// Port of JS GeometryUtil.pointDistance.
std::optional<double> point_distance_on_segment(
    const contour::Point &p, const contour::Point &s1, const contour::Point &s2,
    double nx, double ny, bool infinite) {
    const auto [nnx, nny] = normalize_vector(nx, ny);
    const double dx = nny;
    const double dy = -nnx;

    const double pdot = p.x * dx + p.y * dy;
    const double s1dot = s1.x * dx + s1.y * dy;
    const double s2dot = s2.x * dx + s2.y * dy;
    const double pdotnorm = p.x * nnx + p.y * nny;
    const double s1dotnorm = s1.x * nnx + s1.y * nny;
    const double s2dotnorm = s2.x * nnx + s2.y * nny;

    if (!infinite) {
        const bool pAtOrBelowBoth = (pdot < s1dot || almost_equal(pdot, s1dot)) &&
                                    (pdot < s2dot || almost_equal(pdot, s2dot));
        const bool pAtOrAboveBoth = (pdot > s1dot || almost_equal(pdot, s1dot)) &&
                                    (pdot > s2dot || almost_equal(pdot, s2dot));
        if (pAtOrBelowBoth || pAtOrAboveBoth) {
            return std::nullopt;
        }
        if (almost_equal(pdot, s1dot) && almost_equal(pdot, s2dot)) {
            if (pdotnorm > s1dotnorm && pdotnorm > s2dotnorm) {
                return std::min(pdotnorm - s1dotnorm, pdotnorm - s2dotnorm);
            }
            if (pdotnorm < s1dotnorm && pdotnorm < s2dotnorm) {
                return -std::min(s1dotnorm - pdotnorm, s2dotnorm - pdotnorm);
            }
        }
    }
    const double denom = s1dot - s2dot;
    if (std::abs(denom) < 1e-15) {
        return std::nullopt;
    }
    return -(pdotnorm - s1dotnorm + (s1dotnorm - s2dotnorm) * (s1dot - pdot) / denom);
}

// Port of JS GeometryUtil.segmentDistance.
std::optional<double> segment_slide_distance(
    const contour::Point &A, const contour::Point &B,
    const contour::Point &E, const contour::Point &F,
    double dx, double dy) {
    const auto [ndx, ndy] = normalize_vector(dx, dy);
    if (almost_equal(ndx, 0.0) && almost_equal(ndy, 0.0)) {
        return std::nullopt;
    }
    const double nx = ndy;
    const double ny = -ndx;

    const double dotA = A.x * nx + A.y * ny;
    const double dotB = B.x * nx + B.y * ny;
    const double dotE = E.x * nx + E.y * ny;
    const double dotF = F.x * nx + F.y * ny;
    const double crossA = A.x * ndx + A.y * ndy;
    const double crossB = B.x * ndx + B.y * ndy;
    const double crossE = E.x * ndx + E.y * ndy;
    const double crossF = F.x * ndx + F.y * ndy;

    const double ABmin = std::min(dotA, dotB);
    const double ABmax = std::max(dotA, dotB);
    const double EFmin = std::min(dotE, dotF);
    const double EFmax = std::max(dotE, dotF);

    if (almost_equal(ABmax, EFmin) || almost_equal(ABmin, EFmax)) {
        return std::nullopt;
    }
    if (ABmax < EFmin || ABmin > EFmax) {
        return std::nullopt;
    }

    double overlap;
    if ((ABmax > EFmax && ABmin < EFmin) || (EFmax > ABmax && EFmin < ABmin)) {
        overlap = 1.0;
    } else {
        const double minMax = std::min(ABmax, EFmax);
        const double maxMin = std::max(ABmin, EFmin);
        const double maxMax = std::max(ABmax, EFmax);
        const double minMin = std::min(ABmin, EFmin);
        const double range = maxMax - minMin;
        overlap = (range > 1e-15) ? (minMax - maxMin) / range : 0.0;
    }

    const double crossABE = (E.y - A.y) * (B.x - A.x) - (E.x - A.x) * (B.y - A.y);
    const double crossABF = (F.y - A.y) * (B.x - A.x) - (F.x - A.x) * (B.y - A.y);

    if (almost_equal(crossABE, 0.0) && almost_equal(crossABF, 0.0)) {
        const double ABnx = B.y - A.y;
        const double ABny = A.x - B.x;
        const double ABnlen = std::sqrt(ABnx * ABnx + ABny * ABny);
        const double EFnx = F.y - E.y;
        const double EFny = E.x - F.x;
        const double EFnlen = std::sqrt(EFnx * EFnx + EFny * EFny);
        if (ABnlen < 1e-15 || EFnlen < 1e-15) {
            return std::nullopt;
        }
        const double unx = ABnx / ABnlen;
        const double uny = ABny / ABnlen;
        const double vex = EFnx / EFnlen;
        const double vey = EFny / EFnlen;
        if (std::abs(uny * vex - unx * vey) < 1e-4 && uny * vey + unx * vex < 0) {
            const double normdot = uny * ndy + unx * ndx;
            if (almost_equal(normdot, 0.0, 1e-9)) {
                return std::nullopt;
            }
            if (normdot < 0) {
                return 0.0;
            }
        }
        return std::nullopt;
    }

    std::vector<double> distances;

    if (almost_equal(dotA, dotE)) {
        distances.push_back(crossA - crossE);
    } else if (almost_equal(dotA, dotF)) {
        distances.push_back(crossA - crossF);
    } else if (dotA > EFmin && dotA < EFmax) {
        auto d = point_distance_on_segment(A, E, F, -ndx, -ndy, false);
        if (d.has_value() && almost_equal(*d, 0.0)) {
            const auto dB = point_distance_on_segment(B, E, F, -ndx, -ndy, true);
            if (!dB.has_value() || *dB < 0.0 || almost_equal(*dB * overlap, 0.0)) {
                d = std::nullopt;
            }
        }
        if (d.has_value()) {
            distances.push_back(*d);
        }
    }

    if (almost_equal(dotB, dotE)) {
        distances.push_back(crossB - crossE);
    } else if (almost_equal(dotB, dotF)) {
        distances.push_back(crossB - crossF);
    } else if (dotB > EFmin && dotB < EFmax) {
        auto d = point_distance_on_segment(B, E, F, -ndx, -ndy, false);
        if (d.has_value() && almost_equal(*d, 0.0)) {
            const auto dA = point_distance_on_segment(A, E, F, -ndx, -ndy, true);
            if (!dA.has_value() || *dA < 0.0 || almost_equal(*dA * overlap, 0.0)) {
                d = std::nullopt;
            }
        }
        if (d.has_value()) {
            distances.push_back(*d);
        }
    }

    if (dotE > ABmin && dotE < ABmax) {
        auto d = point_distance_on_segment(E, A, B, ndx, ndy, false);
        if (d.has_value() && almost_equal(*d, 0.0)) {
            const auto dF = point_distance_on_segment(F, A, B, ndx, ndy, true);
            if (!dF.has_value() || *dF < 0.0 || almost_equal(*dF * overlap, 0.0)) {
                d = std::nullopt;
            }
        }
        if (d.has_value()) {
            distances.push_back(*d);
        }
    }

    if (dotF > ABmin && dotF < ABmax) {
        auto d = point_distance_on_segment(F, A, B, ndx, ndy, false);
        if (d.has_value() && almost_equal(*d, 0.0)) {
            const auto dE = point_distance_on_segment(E, A, B, ndx, ndy, true);
            if (!dE.has_value() || *dE < 0.0 || almost_equal(*dE * overlap, 0.0)) {
                d = std::nullopt;
            }
        }
        if (d.has_value()) {
            distances.push_back(*d);
        }
    }

    if (distances.empty()) {
        return std::nullopt;
    }
    return *std::min_element(distances.begin(), distances.end());
}

// Port of JS GeometryUtil.polygonSlideDistance.
std::optional<double> polygon_slide_distance(
    const Loop &A, const Loop &B,
    double dx, double dy,
    double aox, double aoy, double box, double boy,
    bool ignore_negative) {
    const auto [ndx, ndy] = normalize_vector(dx, dy);
    if (almost_equal(ndx, 0.0) && almost_equal(ndy, 0.0)) {
        return std::nullopt;
    }

    const std::size_t Alen = A.size();
    const std::size_t Blen = B.size();
    std::optional<double> distance;

    for (std::size_t i = 0; i < Blen; ++i) {
        const std::size_t nexti = (i + 1) % Blen;
        const contour::Point B1{B[i].x + box, B[i].y + boy};
        const contour::Point B2{B[nexti].x + box, B[nexti].y + boy};
        if (almost_equal(B1.x, B2.x) && almost_equal(B1.y, B2.y)) {
            continue;
        }
        for (std::size_t j = 0; j < Alen; ++j) {
            const std::size_t nextj = (j + 1) % Alen;
            const contour::Point A1{A[j].x + aox, A[j].y + aoy};
            const contour::Point A2{A[nextj].x + aox, A[nextj].y + aoy};
            if (almost_equal(A1.x, A2.x) && almost_equal(A1.y, A2.y)) {
                continue;
            }
            const auto d = segment_slide_distance(A1, A2, B1, B2, ndx, ndy);
            if (d.has_value()) {
                if (!distance.has_value() || *d < *distance) {
                    if (!ignore_negative || *d > 0.0 || almost_equal(*d, 0.0)) {
                        distance = *d;
                    }
                }
            }
        }
    }
    return distance;
}

// Port of JS GeometryUtil.polygonProjectionDistance.
std::optional<double> polygon_projection_distance(
    const Loop &A, const Loop &B,
    double dx, double dy,
    double aox, double aoy, double box, double boy) {
    const std::size_t Alen = A.size();
    const std::size_t Blen = B.size();
    std::optional<double> distance;

    for (std::size_t i = 0; i < Blen; ++i) {
        const contour::Point p{B[i].x + box, B[i].y + boy};
        std::optional<double> minprojection;

        for (std::size_t j = 0; j < Alen; ++j) {
            const std::size_t nextj = (j + 1) % Alen;
            const contour::Point s1{A[j].x + aox, A[j].y + aoy};
            const contour::Point s2{A[nextj].x + aox, A[nextj].y + aoy};
            const double segcross = (s2.y - s1.y) * dx - (s2.x - s1.x) * dy;
            if (std::abs(segcross) < 1e-9) {
                continue;
            }
            const auto d = point_distance_on_segment(p, s1, s2, dx, dy, false);
            if (d.has_value() && (!minprojection.has_value() || *d < *minprojection)) {
                minprojection = *d;
            }
        }
        if (minprojection.has_value() && (!distance.has_value() || *minprojection > *distance)) {
            distance = *minprojection;
        }
    }
    return distance;
}

bool is_rectangle(const Loop &loop, double tolerance) {
    const Bounds bb = bounds_of_loop(loop);
    for (const auto &pt : loop) {
        if (!almost_equal(pt.x, bb.minX, tolerance) && !almost_equal(pt.x, bb.maxX, tolerance)) {
            return false;
        }
        if (!almost_equal(pt.y, bb.minY, tolerance) && !almost_equal(pt.y, bb.maxY, tolerance)) {
            return false;
        }
    }
    return true;
}

// Fast IFP for rectangular bin. Port of JS noFitPolygonRectangle.
Nfp no_fit_polygon_rectangle(const Loop &A, const Loop &B) {
    const Bounds ab = bounds_of_loop(A);
    const Bounds bb = bounds_of_loop(B);
    if (bb.width() > ab.width() || bb.height() > ab.height()) {
        return {};
    }
    // JS: {x: minAx - minBx + B[0].x, y: minAy - minBy + B[0].y}
    // The NFP point is B[0]'s world position when B is flush against the A boundary.
    return {{
        {ab.minX - bb.minX + B[0].x, ab.minY - bb.minY + B[0].y},
        {ab.maxX - bb.maxX + B[0].x, ab.minY - bb.minY + B[0].y},
        {ab.maxX - bb.maxX + B[0].x, ab.maxY - bb.maxY + B[0].y},
        {ab.minX - bb.minX + B[0].x, ab.maxY - bb.maxY + B[0].y},
    }};
}

namespace {

struct NfpStartPoint {
    double x = 0.0;
    double y = 0.0;
};

bool in_nfp(const NfpStartPoint &p, const Nfp *nfp) {
    if (!nfp || nfp->empty()) {
        return false;
    }
    for (const auto &loop : *nfp) {
        for (const auto &pt : loop) {
            if (almost_equal(p.x, pt.x) && almost_equal(p.y, pt.y)) {
                return true;
            }
        }
    }
    return false;
}

// Port of JS searchStartPoint.
std::optional<NfpStartPoint> search_start_point(
    const Loop &A, const Loop &B,
    bool inside,
    double aox, double aoy,
    std::vector<bool> &Amarked,
    const Nfp *nfp) {
    const std::size_t Alen = A.size();
    const std::size_t Blen = B.size();

    for (std::size_t i = 0; i < Alen; ++i) {
        if (Amarked[i]) {
            continue;
        }
        Amarked[i] = true;

        for (std::size_t j = 0; j < Blen; ++j) {
            double box = A[i].x - B[j].x;
            double boy = A[i].y - B[j].y;

            // Determine if B (offset) is inside or outside A
            int Binside = 0;
            bool foundState = false;
            for (std::size_t k = 0; k < Blen; ++k) {
                const int s = point_in_polygon_state({B[k].x + box, B[k].y + boy}, A, aox, aoy);
                if (s != 0) {
                    Binside = s;
                    foundState = true;
                    break;
                }
            }
            if (!foundState) {
                // All B vertices lie exactly on A's boundary (degenerate touching case).
                // For inside=true this is still a valid placement (B on the inner wall of A).
                NfpStartPoint sp{box, boy};
                if (inside && !polygon_intersects_with_offsets(A, B, aox, aoy, box, boy) && !in_nfp(sp, nfp)) {
                    return sp;
                }
                continue;  // otherwise skip — not a valid start for outside NFP
            }

            const bool insideMatch = (Binside == 1 && inside) || (Binside == -1 && !inside);
            NfpStartPoint sp{box, boy};

            if (insideMatch && !polygon_intersects_with_offsets(A, B, aox, aoy, box, boy) &&
                !in_nfp(sp, nfp)) {
                return sp;
            }

            // Slide B along the current A edge
            const std::size_t ni = (i + 1) % Alen;
            double vx = A[ni].x - A[i].x;
            double vy = A[ni].y - A[i].y;

            const auto d1 = polygon_projection_distance(A, B, vx, vy, aox, aoy, box, boy);
            const auto d2 = polygon_projection_distance(B, A, -vx, -vy, box, boy, aox, aoy);

            std::optional<double> d;
            if (d1.has_value() && d2.has_value()) {
                d = std::min(*d1, *d2);
            } else if (d1.has_value()) {
                d = d1;
            } else if (d2.has_value()) {
                d = d2;
            }

            if (!d.has_value() || almost_equal(*d, 0.0) || *d <= 0.0) {
                continue;
            }

            const double vd2 = vx * vx + vy * vy;
            if ((*d) * (*d) < vd2 && !almost_equal((*d) * (*d), vd2)) {
                const double vd = std::sqrt(vd2);
                vx *= (*d) / vd;
                vy *= (*d) / vd;
            }

            box += vx;
            boy += vy;

            foundState = false;
            for (std::size_t k = 0; k < Blen; ++k) {
                const int s = point_in_polygon_state({B[k].x + box, B[k].y + boy}, A, aox, aoy);
                if (s != 0) {
                    Binside = s;
                    foundState = true;
                    break;
                }
            }

            sp = {box, boy};
            const bool insideMatch2 = foundState
                ? ((Binside == 1 && inside) || (Binside == -1 && !inside))
                : (inside && !polygon_intersects_with_offsets(A, B, aox, aoy, box, boy));

            if (insideMatch2 && !in_nfp(sp, nfp)) {
                return sp;
            }
        }
    }
    return std::nullopt;
}

}  // namespace

// Port of JS GeometryUtil.noFitPolygon.
Nfp no_fit_polygon(const Loop &A, const Loop &B, bool inside, bool search_edges) {
    if (A.size() < 3 || B.size() < 3) {
        return {};
    }

    const std::size_t Alen = A.size();
    const std::size_t Blen = B.size();

    // Find initial offset
    NfpStartPoint startpoint;
    if (!inside) {
        std::size_t minAindex = 0;
        double minAy = A[0].y;
        for (std::size_t i = 1; i < Alen; ++i) {
            if (A[i].y < minAy) {
                minAy = A[i].y;
                minAindex = i;
            }
        }
        std::size_t maxBindex = 0;
        double maxBy = B[0].y;
        for (std::size_t i = 1; i < Blen; ++i) {
            if (B[i].y > maxBy) {
                maxBy = B[i].y;
                maxBindex = i;
            }
        }
        startpoint.x = A[minAindex].x - B[maxBindex].x;
        startpoint.y = A[minAindex].y - B[maxBindex].y;
    } else {
        std::vector<bool> Amarked(Alen, false);
        const auto sp = search_start_point(A, B, true, 0.0, 0.0, Amarked, nullptr);
        if (!sp.has_value()) {
            return {};
        }
        startpoint = *sp;
    }

    Nfp NFPlist;
    std::vector<bool> Amarked(Alen, false);
    std::optional<NfpStartPoint> curStart = startpoint;

    while (curStart.has_value()) {
        double box = curStart->x;
        double boy = curStart->y;

        std::optional<std::pair<double, double>> prevvector;
        Loop NFP;
        NFP.push_back({B[0].x + box, B[0].y + boy});

        const double startx = B[0].x + box;
        const double starty = B[0].y + boy;
        double referencex = startx;
        double referencey = starty;

        const int maxiter = 10 * (static_cast<int>(Alen) + static_cast<int>(Blen));
        bool failed = false;

        for (int counter = 0; counter < maxiter; ++counter) {
            // Find touching vertex/edge pairs
            struct Touching {
                int type;   // 0=v-v, 1=Bv on A-edge, 2=Av on B-edge
                std::size_t Ai;
                std::size_t Bj;
            };
            std::vector<Touching> touching;

            for (std::size_t i = 0; i < Alen; ++i) {
                const std::size_t nexti = (i + 1) % Alen;
                for (std::size_t j = 0; j < Blen; ++j) {
                    const std::size_t nextj = (j + 1) % Blen;
                    const double bx = B[j].x + box;
                    const double by = B[j].y + boy;
                    if (almost_equal(A[i].x, bx) && almost_equal(A[i].y, by)) {
                        touching.push_back({0, i, j});
                    } else if (on_segment_exclusive(A[i], A[nexti], {bx, by})) {
                        touching.push_back({1, nexti, j});
                    } else {
                        const double bnx = B[nextj].x + box;
                        const double bny = B[nextj].y + boy;
                        if (on_segment_exclusive({bx, by}, {bnx, bny}, A[i])) {
                            touching.push_back({2, i, nextj});
                        }
                    }
                }
            }

            // Build candidate translation vectors
            struct NfpVec {
                double x = 0.0;
                double y = 0.0;
                int startAidx = -1;  // index in A, -1 if B vertex
                int endAidx = -1;
            };
            std::vector<NfpVec> vectors;

            for (const auto &t : touching) {
                Amarked[t.Ai] = true;
                const std::size_t prevAi = (t.Ai + Alen - 1) % Alen;
                const std::size_t nextAi = (t.Ai + 1) % Alen;
                const std::size_t prevBj = (t.Bj + Blen - 1) % Blen;
                const std::size_t nextBj = (t.Bj + 1) % Blen;

                const auto &vA = A[t.Ai];
                const auto &prevA = A[prevAi];
                const auto &nextA = A[nextAi];
                const auto &vB = B[t.Bj];
                const auto &prevB = B[prevBj];
                const auto &nextB = B[nextBj];

                if (t.type == 0) {
                    vectors.push_back({prevA.x - vA.x, prevA.y - vA.y,
                                       static_cast<int>(t.Ai), static_cast<int>(prevAi)});
                    vectors.push_back({nextA.x - vA.x, nextA.y - vA.y,
                                       static_cast<int>(t.Ai), static_cast<int>(nextAi)});
                    // B vectors (inverted): start=prevB→vB, start=nextB→vB
                    vectors.push_back({vB.x - prevB.x, vB.y - prevB.y, -1, -1});
                    vectors.push_back({vB.x - nextB.x, vB.y - nextB.y, -1, -1});
                } else if (t.type == 1) {
                    // B vertex on A edge: Ai = nexti, so prevAi = original i
                    vectors.push_back({
                        vA.x - (vB.x + box), vA.y - (vB.y + boy),
                        static_cast<int>(prevAi), static_cast<int>(t.Ai)});
                    vectors.push_back({
                        prevA.x - (vB.x + box), prevA.y - (vB.y + boy),
                        static_cast<int>(t.Ai), static_cast<int>(prevAi)});
                } else {
                    // A vertex on B edge: Bj = nextj, prevBj is original j
                    vectors.push_back({
                        vA.x - (vB.x + box), vA.y - (vB.y + boy), -1, -1});
                    vectors.push_back({
                        vA.x - (prevB.x + box), vA.y - (prevB.y + boy), -1, -1});
                }
            }

            // Select the vector that maximises slide distance
            std::optional<NfpVec> translate;
            double maxd = 0.0;

            for (const auto &v : vectors) {
                if (almost_equal(v.x, 0.0) && almost_equal(v.y, 0.0)) {
                    continue;
                }
                // Skip if pointing backwards
                if (prevvector.has_value()) {
                    const double dot = v.x * prevvector->first + v.y * prevvector->second;
                    if (dot < 0.0) {
                        const double vlen = std::sqrt(v.x * v.x + v.y * v.y);
                        const double plen = std::sqrt(prevvector->first * prevvector->first +
                                                      prevvector->second * prevvector->second);
                        if (vlen > 1e-15 && plen > 1e-15) {
                            const double ux = v.x / vlen, uy = v.y / vlen;
                            const double px = prevvector->first / plen, py = prevvector->second / plen;
                            if (std::abs(ux * py - uy * px) < 1e-4) {
                                continue;
                            }
                        }
                    }
                }

                auto d = polygon_slide_distance(A, B, v.x, v.y, 0.0, 0.0, box, boy, true);
                const double vecd2 = v.x * v.x + v.y * v.y;
                double dval;
                if (!d.has_value() || (*d) * (*d) > vecd2) {
                    dval = std::sqrt(vecd2);
                } else {
                    dval = *d;
                }
                if (dval > maxd) {
                    maxd = dval;
                    translate = v;
                }
            }

            if (!translate.has_value() || almost_equal(maxd, 0.0)) {
                failed = true;
                break;
            }

            if (translate->startAidx >= 0) {
                Amarked[static_cast<std::size_t>(translate->startAidx)] = true;
            }
            if (translate->endAidx >= 0) {
                Amarked[static_cast<std::size_t>(translate->endAidx)] = true;
            }
            prevvector = {translate->x, translate->y};

            // Trim translation to maxd if needed
            const double vlen2 = translate->x * translate->x + translate->y * translate->y;
            if (maxd * maxd < vlen2 && !almost_equal(maxd * maxd, vlen2)) {
                const double scale = std::sqrt((maxd * maxd) / vlen2);
                translate->x *= scale;
                translate->y *= scale;
            }

            referencex += translate->x;
            referencey += translate->y;

            if (almost_equal(referencex, startx) && almost_equal(referencey, starty)) {
                break;  // full loop complete
            }

            // Check if we've revisited a previous NFP point
            bool looped = false;
            for (std::size_t k = 0; k + 1 < NFP.size(); ++k) {
                if (almost_equal(referencex, NFP[k].x) && almost_equal(referencey, NFP[k].y)) {
                    looped = true;
                    break;
                }
            }
            if (looped) {
                break;
            }

            NFP.push_back({referencex, referencey});
            box += translate->x;
            boy += translate->y;
        }

        // For inside IFPs, a "stuck" orbit (failed due to maxd==0) means the IFP is
        // degenerate (line or point fit), but the partial points are still valid.
        if (NFP.size() > 0 && (!failed || inside)) {
            NFPlist.push_back(std::move(NFP));
        }

        if (!search_edges) {
            break;
        }

        const auto nextStart = search_start_point(A, B, inside, 0.0, 0.0, Amarked, &NFPlist);
        curStart = nextStart.has_value()
                       ? std::optional<NfpStartPoint>(*nextStart)
                       : std::nullopt;
    }

    return NFPlist;
}

// Port of JS polygonOffset / Clipper ClipperOffset (jtMiter, miterLimit=2).
// Positive d expands a polygon outward; negative d shrinks it.
// Orientation is inferred from the signed area of the loop so the function
// works for both CW and CCW inputs.
Loop loop_offset(const Loop &loop, double d) {
    const std::size_t n = loop.size();
    if (n < 3 || std::abs(d) < 1e-12) {
        return loop;
    }
    const double area = polygon_area(loop);
    if (std::abs(area) < 1e-9) {
        return loop;
    }
    // Outward unit normal for an edge with direction (dx,dy):
    //   CW polygon (area<0): left normal (-dy, dx) points outward
    //   CCW polygon (area>0): right normal (dy, -dx) points outward
    // Unified: outward = os * (-dy, dx)  where  os = sign(area<0 ? +1 : -1)
    const double os = (area < 0.0) ? 1.0 : -1.0;

    Loop result(n);
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t prev = (i + n - 1) % n;
        const std::size_t next = (i + 1) % n;

        // Outward unit normal of the incoming edge (prev→i)
        double dx1 = loop[i].x - loop[prev].x;
        double dy1 = loop[i].y - loop[prev].y;
        const double len1 = std::sqrt(dx1 * dx1 + dy1 * dy1);
        if (len1 < 1e-12) { result[i] = loop[i]; continue; }
        dx1 /= len1; dy1 /= len1;
        const double nx1 = os * (-dy1);
        const double ny1 = os * ( dx1);

        // Outward unit normal of the outgoing edge (i→next)
        double dx2 = loop[next].x - loop[i].x;
        double dy2 = loop[next].y - loop[i].y;
        const double len2 = std::sqrt(dx2 * dx2 + dy2 * dy2);
        if (len2 < 1e-12) { result[i] = {loop[i].x + d * nx1, loop[i].y + d * ny1}; continue; }
        dx2 /= len2; dy2 /= len2;
        const double nx2 = os * (-dy2);
        const double ny2 = os * ( dx2);

        // Miter offset: p_new = p + d*(n1+n2)/(1+n1·n2)
        const double dot   = nx1 * nx2 + ny1 * ny2;
        const double denom = 1.0 + dot;
        if (std::abs(denom) < 1e-9) {
            // Anti-parallel normals (U-turn): just shift along incoming normal
            result[i] = {loop[i].x + d * nx1, loop[i].y + d * ny1};
            continue;
        }
        const double scale = d / denom;
        if (dot < -0.5) {
            // Miter length would exceed 2*|d| (miterLimit=2): clamp to that limit
            const double bx = nx1 + nx2;
            const double by = ny1 + ny2;
            const double blen = std::sqrt(bx * bx + by * by);
            if (blen > 1e-12) {
                const double sign_d = (scale >= 0.0) ? 1.0 : -1.0;
                result[i] = {loop[i].x + sign_d * 2.0 * std::abs(d) * bx / blen,
                             loop[i].y + sign_d * 2.0 * std::abs(d) * by / blen};
            } else {
                result[i] = {loop[i].x + d * nx1, loop[i].y + d * ny1};
            }
        } else {
            result[i] = {loop[i].x + scale * (nx1 + nx2),
                         loop[i].y + scale * (ny1 + ny2)};
        }
    }

    // Guard: if the polygon inverted (over-shrunk), return the original unchanged.
    if (polygon_area(loop) * polygon_area(result) < 0.0) {
        return loop;
    }
    return result;
}

// Apply spacing offset to a whole shape: outer contours expand by +d, holes
// shrink by -d (mirrors the JS offsetTree convention where childNodes receive
// the negated offset).  Recomputes bounds after offsetting.
Shape offset_shape(const Shape &shape, double d) {
    if (std::abs(d) < 1e-12) {
        return shape;
    }
    Shape result = shape;
    for (auto &loop : result.outerContours) {
        loop = loop_offset(loop, d);
    }
    for (auto &loop : result.holes) {
        loop = loop_offset(loop, -d);
    }

    Bounds newBounds;
    newBounds.minX = newBounds.minY =  std::numeric_limits<double>::max();
    newBounds.maxX = newBounds.maxY =  std::numeric_limits<double>::lowest();
    for (const auto &loop : result.outerContours) {
        const auto b = bounds_of_loop(loop);
        newBounds.minX = std::min(newBounds.minX, b.minX);
        newBounds.minY = std::min(newBounds.minY, b.minY);
        newBounds.maxX = std::max(newBounds.maxX, b.maxX);
        newBounds.maxY = std::max(newBounds.maxY, b.maxY);
    }
    if (newBounds.minX < newBounds.maxX && newBounds.minY < newBounds.maxY) {
        result.bounds = newBounds;
    }
    return result;
}

}  // namespace svgnest
