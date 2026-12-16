#pragma once

#include "svgnest_geometry.h"

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace svgnest {

struct Candidate {
    std::size_t sheetIndex = 0;
    double x = 0.0;
    double y = 0.0;
    double rotationDeg = 0.0;
    double rotatedWidth = 0.0;
    double rotatedHeight = 0.0;
    bool createNewSheet = false;
    bool insideHole = false;
    std::string parentPlacementId;
    std::size_t holeIndex = 0;
};

struct Individual {
    std::vector<std::size_t> order;
    std::vector<double> rotations;
    double fitness = 0.0;
    bool evaluated = false;
    Result result;
};

class Engine {
public:
    explicit Engine(Config config = {});

    const Config &config() const;
    void set_config(const Config &config);

    Result nest(const Shape &bin, const std::vector<Shape> &parts);

private:
    Config config_;
    mutable std::unordered_map<std::string, Nfp> nfpCache_;

    Result solve_with_order(const Shape &bin, const std::vector<Shape> &parts) const;
    Result solve_with_individual(
        const Shape &bin,
        const std::vector<Shape> &parts,
        const std::vector<std::size_t> &order,
        const std::vector<double> &rotations) const;
    bool can_place(const Shape &bin, const Sheet &sheet, const Shape &part, const Candidate &candidate) const;
    bool collides_with_placement(const Shape &part, const Placement &placement, const Candidate &candidate) const;
    std::vector<Point> candidate_points(const Sheet &sheet, const Shape &part) const;
    std::vector<Point> nfp_candidate_points(const Shape &bin, const Shape &part, double rotationDeg) const;
    std::vector<Candidate> hole_candidate_points(const Sheet &sheet, const Placement &placement, const Shape &part, double rotationDeg) const;
    Placement commit_placement(const Shape &part, const Candidate &candidate, const Sheet &sheet) const;
    const Nfp &cached_nfp(const Shape &a, const Shape &b, bool inside, double aRotationDeg, double bRotationDeg) const;
    double fitness(const Result &result) const;
};

}  // namespace svgnest
