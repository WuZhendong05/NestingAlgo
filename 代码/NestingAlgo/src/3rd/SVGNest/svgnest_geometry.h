#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace svgnest {

struct Point {
    double x = 0.0;
    double y = 0.0;
};

struct Polyline {
    std::vector<Point> vertices;
};

struct ContourDocument {
    std::vector<Polyline> outer_contours;
    std::vector<Polyline> holes;
};

struct Bounds {
    double minX = 0.0;
    double minY = 0.0;
    double maxX = 0.0;
    double maxY = 0.0;

    double width() const;
    double height() const;
};

using Loop = std::vector<Point>;
using Nfp = std::vector<Loop>;

struct Shape {
    std::string id;
    std::vector<Loop> outerContours;
    std::vector<Loop> holes;
    Bounds bounds;
    double outerArea = 0.0;
    double netArea = 0.0;
};

struct Placement {
    std::string placementId;
    std::string shapeId;
    std::string sheetId;
    double x = 0.0;
    double y = 0.0;
    double rotationDeg = 0.0;
    double rotatedWidth = 0.0;
    double rotatedHeight = 0.0;
    bool insideHole = false;
    std::string parentPlacementId;
    std::size_t holeIndex = 0;
    Shape shape;
};

struct Sheet {
    std::string sheetId;
    Shape bin;
    std::vector<Placement> placements;
    double usedArea = 0.0;
};

struct Config {
    double spacing = 0.0;
    double curveTolerance = 0.3;
    int rotations = 4;
    int populationSize = 10;
    int mutationRate = 10;
    bool useHoles = false;
    bool exploreConcave = false;
};

struct Result {
    std::vector<Sheet> sheets;
    std::vector<Shape> unplaced;
    double fitness = 0.0;
};

double almost_equal(double lhs, double rhs, double tolerance = 1e-9);
double normalize_rotation(double rotationDeg);
Point rotate_point(const Point &point, double rotationDeg);
Loop rotate_loop(const Loop &loop, double rotationDeg);
Loop translate_loop(const Loop &loop, double dx, double dy);
double polygon_area(const Loop &loop);
Bounds bounds_of_loop(const Loop &loop);
Bounds bounds_of_shape(const Shape &shape);
bool point_in_polygon(const Point &point, const Loop &loop);
bool point_on_segment(const Point &point, const Point &a, const Point &b);
bool segments_intersect(const Point &a1, const Point &a2, const Point &b1, const Point &b2);
bool polygon_intersects(const Loop &lhs, const Loop &rhs);
bool polygon_contains_polygon(const Loop &outer, const Loop &inner);
Shape preprocess_shape(const ContourDocument &document, const std::string &id);
Shape rotate_shape(const Shape &shape, double rotationDeg);
Shape translate_shape(const Shape &shape, double dx, double dy);
std::pair<double, double> rotated_dimensions(const Bounds &bounds, double rotationDeg);
std::vector<double> enumerate_rotations(const Config &config);

// NFP helper functions (direct port of SVGnest geometryutil.js)
std::pair<double, double> normalize_vector(double vx, double vy);
bool on_segment_exclusive(const Point &a, const Point &b, const Point &p);
int point_in_polygon_state(const Point &point, const Loop &loop, double ox = 0.0, double oy = 0.0);
std::optional<Point> line_intersect_point(
    const Point &A, const Point &B,
    const Point &E, const Point &F, bool infinite = false);
bool polygon_intersects_with_offsets(
    const Loop &A, const Loop &B, double aox, double aoy, double box, double boy);
std::optional<double> point_distance_on_segment(
    const Point &p, const Point &s1, const Point &s2,
    double nx, double ny, bool infinite = false);
std::optional<double> segment_slide_distance(
    const Point &A, const Point &B,
    const Point &E, const Point &F,
    double dx, double dy);
std::optional<double> polygon_slide_distance(
    const Loop &A, const Loop &B,
    double dx, double dy,
    double aox, double aoy, double box, double boy,
    bool ignore_negative = false);
std::optional<double> polygon_projection_distance(
    const Loop &A, const Loop &B,
    double dx, double dy,
    double aox, double aoy, double box, double boy);
bool is_rectangle(const Loop &loop, double tolerance = 1e-9);
Nfp no_fit_polygon_rectangle(const Loop &A, const Loop &B);
Nfp no_fit_polygon(const Loop &A, const Loop &B, bool inside, bool search_edges = false);

// Polygon offset: expand (d>0) or shrink (d<0) a closed loop using miter joins.
// Matches the behaviour of JS polygonOffset / Clipper ClipperOffset with miterLimit=2.
Loop loop_offset(const Loop &loop, double d);
// Offset a whole shape: outer contours by +d, holes by -d (mirrors JS offsetTree convention).
Shape offset_shape(const Shape &shape, double d);

}  // namespace svgnest
