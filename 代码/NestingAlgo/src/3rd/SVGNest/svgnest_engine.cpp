#include "svgnest_engine.h"

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <chrono>
#include <iomanip>
#include <limits>
#include <numeric>
#include <random>
#include <sstream>

namespace svgnest {

namespace {

std::string make_sheet_id() {
    const auto now = std::chrono::system_clock::now();
    const auto nowTime = std::chrono::system_clock::to_time_t(now);
    std::tm localTime{};
#ifdef _WIN32
    localtime_s(&localTime, &nowTime);
#else
    localtime_r(&nowTime, &localTime);
#endif

    auto timestamp = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    static std::atomic<std::int64_t> lastTimestamp{0};
    std::int64_t previous = lastTimestamp.load(std::memory_order_relaxed);
    while (true) {
        if (timestamp <= previous) {
            timestamp = previous + 1;
        }
        if (lastTimestamp.compare_exchange_weak(previous, timestamp, std::memory_order_relaxed, std::memory_order_relaxed)) {
            break;
        }
    }

    std::ostringstream sheetId;
    sheetId << "PB" << std::put_time(&localTime, "%y%m%d") << timestamp;
    return sheetId.str();
}

Shape make_sheet_shape(const Shape &bin) {
    return bin;
}

bool shape_valid(const Shape &shape) {
    return !shape.outerContours.empty() && shape.bounds.width() > 0.0 && shape.bounds.height() > 0.0;
}

void sort_by_area(std::vector<Shape> &parts) {
    std::sort(parts.begin(), parts.end(), [](const Shape &lhs, const Shape &rhs) {
        if (lhs.outerArea != rhs.outerArea) {
            return lhs.outerArea > rhs.outerArea;
        }
        if (lhs.bounds.width() * lhs.bounds.height() != rhs.bounds.width() * rhs.bounds.height()) {
            return lhs.bounds.width() * lhs.bounds.height() > rhs.bounds.width() * rhs.bounds.height();
        }
        return lhs.id < rhs.id;
    });
}

double occupied_width(const Sheet &sheet) {
    double maxX = 0.0;
    for (const auto &placement : sheet.placements) {
        maxX = std::max(maxX, placement.x + placement.rotatedWidth);
    }
    return maxX;
}

std::uint64_t stable_hash_text(const std::string &value) {
    std::uint64_t hash = 1469598103934665603ull;
    for (unsigned char ch : value) {
        hash ^= static_cast<std::uint64_t>(ch);
        hash *= 1099511628211ull;
    }
    return hash;
}

std::uint64_t combine_hash(std::uint64_t seed, std::uint64_t value) {
    return seed ^ (value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2));
}

// Hash IEEE-754 bit pattern so MSVC/libstdc++ std::to_string differences cannot
// fork the SVGNest RNG seed across platforms.
std::uint64_t stable_hash_double(double value) {
    std::uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    // Collapse -0.0 onto +0.0 so sign-bit-only zeros stay stable.
    if (bits == 0x8000000000000000ull) {
        bits = 0;
    }
    return bits;
}

std::uint64_t seed_for_problem(const Shape &bin, const std::vector<Shape> &parts) {
    std::uint64_t seed = stable_hash_text(bin.id);
    seed = combine_hash(seed, stable_hash_double(bin.bounds.width()));
    seed = combine_hash(seed, stable_hash_double(bin.bounds.height()));
    for (const auto &part : parts) {
        seed = combine_hash(seed, stable_hash_text(part.id));
        seed = combine_hash(seed, stable_hash_double(part.bounds.width()));
        seed = combine_hash(seed, stable_hash_double(part.bounds.height()));
    }
    return seed;
}

std::string nfp_cache_key(const Shape &a, const Shape &b, bool inside, double aRotationDeg, double bRotationDeg, bool searchEdges) {
    std::ostringstream key;
    key << a.id << '|'
        << a.bounds.width() << 'x' << a.bounds.height() << '|'
        << b.id << '|'
        << b.bounds.width() << 'x' << b.bounds.height() << '|'
        << (inside ? 'I' : 'O') << '|'
        << normalize_rotation(aRotationDeg) << '|'
        << normalize_rotation(bRotationDeg) << '|'
        << (searchEdges ? 'S' : 'N');
    return key.str();
}

bool point_in_or_on_loop(const Loop &loop, const Point &point) {
    if (point_in_polygon(point, loop)) {
        return true;
    }
    for (std::size_t index = 0; index < loop.size(); ++index) {
        if (point_on_segment(point, loop[index], loop[(index + 1) % loop.size()])) {
            return true;
        }
    }
    return false;
}

bool point_in_any_loop(const Nfp &loops, const Point &point) {
    for (const auto &loop : loops) {
        if (loop.size() >= 3 && point_in_or_on_loop(loop, point)) {
            return true;
        }
    }
    return false;
}

std::vector<int> build_loop_parents(const Nfp &loops) {
    std::vector<int> parents(loops.size(), -1);
    std::vector<double> areas(loops.size(), 0.0);
    for (std::size_t index = 0; index < loops.size(); ++index) {
        areas[index] = std::abs(polygon_area(loops[index]));
    }

    for (std::size_t child = 0; child < loops.size(); ++child) {
        int bestParent = -1;
        double bestArea = std::numeric_limits<double>::max();
        if (loops[child].size() < 3) {
            continue;
        }
        for (std::size_t candidate = 0; candidate < loops.size(); ++candidate) {
            if (candidate == child || loops[candidate].size() < 3 || areas[candidate] <= areas[child]) {
                continue;
            }
            if (!point_in_or_on_loop(loops[candidate], loops[child].front())) {
                continue;
            }
            if (areas[candidate] < bestArea) {
                bestArea = areas[candidate];
                bestParent = static_cast<int>(candidate);
            }
        }
        parents[child] = bestParent;
    }

    return parents;
}

std::vector<int> build_loop_depths(const std::vector<int> &parents) {
    std::vector<int> depths(parents.size(), 0);
    for (std::size_t index = 0; index < parents.size(); ++index) {
        int depth = 0;
        int current = parents[index];
        while (current >= 0) {
            ++depth;
            current = parents[static_cast<std::size_t>(current)];
        }
        depths[index] = depth;
    }
    return depths;
}

enum class RegionState {
    Outside,
    Boundary,
    Filled,
};

RegionState point_in_region(const Nfp &loops, const Point &point) {
    if (loops.empty()) {
        return RegionState::Outside;
    }

    for (const auto &loop : loops) {
        if (!loop.empty() && point_in_or_on_loop(loop, point) && !point_in_polygon(point, loop)) {
            return RegionState::Boundary;
        }
    }

    const auto parents = build_loop_parents(loops);
    const auto depths = build_loop_depths(parents);

    int owner = -1;
    double smallestArea = std::numeric_limits<double>::max();
    for (std::size_t index = 0; index < loops.size(); ++index) {
        if (loops[index].size() < 3 || !point_in_polygon(point, loops[index])) {
            continue;
        }
        const auto area = std::abs(polygon_area(loops[index]));
        if (area < smallestArea) {
            smallestArea = area;
            owner = static_cast<int>(index);
        }
    }

    if (owner < 0) {
        return RegionState::Outside;
    }
    return (depths[static_cast<std::size_t>(owner)] % 2) == 0 ? RegionState::Filled : RegionState::Outside;
}

bool add_unique_point(std::vector<Point> &points, const Point &candidate) {
    for (const auto &existing : points) {
        if (almost_equal(existing.x, candidate.x, 1e-6) && almost_equal(existing.y, candidate.y, 1e-6)) {
            return false;
        }
    }
    points.push_back(candidate);
    return true;
}

std::vector<Point> allowed_region_candidate_points(const Nfp &binNfp, const std::vector<Nfp> &forbiddenRegions, const Loop &partLoop) {
    std::vector<Point> points;
    if (partLoop.empty()) {
        return points;
    }

    const double refx = partLoop.front().x;
    const double refy = partLoop.front().y;

    auto forbidden_state = [&](const Point &point) {
        RegionState strongest = RegionState::Outside;
        for (const auto &region : forbiddenRegions) {
            const auto state = point_in_region(region, point);
            if (state == RegionState::Filled) {
                return RegionState::Filled;
            }
            if (state == RegionState::Boundary) {
                strongest = RegionState::Boundary;
            }
        }
        return strongest;
    };

    for (const auto &loop : binNfp) {
        for (const auto &point : loop) {
            if (forbidden_state(point) != RegionState::Filled) {
                add_unique_point(points, {point.x - refx, point.y - refy});
            }
        }
    }

    for (const auto &region : forbiddenRegions) {
        for (const auto &loop : region) {
            for (const auto &point : loop) {
                if (point_in_region(binNfp, point) != RegionState::Outside) {
                    add_unique_point(points, {point.x - refx, point.y - refy});
                }
            }
        }
    }

    for (const auto &binLoop : binNfp) {
        if (binLoop.size() < 2) {
            continue;
        }
        for (const auto &region : forbiddenRegions) {
            for (const auto &forbiddenLoop : region) {
                if (forbiddenLoop.size() < 2) {
                    continue;
                }
                for (std::size_t bi = 0; bi < binLoop.size(); ++bi) {
                    const auto &a = binLoop[bi];
                    const auto &b = binLoop[(bi + 1) % binLoop.size()];
                    for (std::size_t fi = 0; fi < forbiddenLoop.size(); ++fi) {
                        const auto &c = forbiddenLoop[fi];
                        const auto &d = forbiddenLoop[(fi + 1) % forbiddenLoop.size()];
                        const auto intersection = line_intersect_point(a, b, c, d, false);
                        if (!intersection.has_value()) {
                            continue;
                        }
                        if (point_in_region(binNfp, *intersection) == RegionState::Outside) {
                            continue;
                        }
                        add_unique_point(points, {intersection->x - refx, intersection->y - refy});
                    }
                }
            }
        }
    }

    return points;
}

double placement_score(const Sheet &sheet, double cx, double cy, double cw, double ch) {
    double minX = cx;
    double maxX = cx + cw;
    double minY = cy;
    double maxY = cy + ch;
    for (const auto &p : sheet.placements) {
        minX = std::min(minX, p.x);
        maxX = std::max(maxX, p.x + p.rotatedWidth);
        minY = std::min(minY, p.y);
        maxY = std::max(maxY, p.y + p.rotatedHeight);
    }
    const double w = maxX - minX;
    const double h = maxY - minY;
    return w * 2.0 + h;
}

double score_candidate(const Sheet &sheet, const Candidate &candidate) {
    return placement_score(sheet, candidate.x, candidate.y, candidate.rotatedWidth, candidate.rotatedHeight);
}

double random_unit(std::mt19937_64 &rng) {
    // Portable (0,1) value from raw mt19937_64 bits. Avoid std::generate_canonical /
    // uniform_*_distribution — both are implementation-defined and diverge across
    // MSVC vs libstdc++, which forks SVGNest rotations between Windows and Linux.
    constexpr std::uint64_t mantissaMask = (1ull << 53) - 1ull;
    const auto bits = rng() >> 11;
    return std::ldexp(static_cast<double>(bits & mantissaMask), -53);
}

template <typename T>
void portable_shuffle(std::vector<T> &values, std::mt19937_64 &rng) {
    for (std::size_t index = values.size(); index > 1; --index) {
        const auto pick = static_cast<std::size_t>(rng() % index);
        std::swap(values[index - 1], values[pick]);
    }
}

double random_angle(const Config &config, const Shape &part, const Shape &bin, std::mt19937_64 &rng) {
    auto angles = enumerate_rotations(config);
    // populationSize==1 (production fast path): keep enumerate order so Win/Linux
    // pick the same first-fitting angle. Only explore shuffled orders for GA runs.
    if (config.populationSize > 1) {
        portable_shuffle(angles, rng);
    }

    for (double angle : angles) {
        const auto rotated = rotate_shape(part, angle);
        if (rotated.bounds.width() <= bin.bounds.width() + 1e-9 &&
            rotated.bounds.height() <= bin.bounds.height() + 1e-9) {
            return angle;
        }
    }

    return angles.empty() ? 0.0 : angles.front();
}

Individual mutate_individual(
    const Individual &individual,
    const std::vector<Shape> &parts,
    const Shape &bin,
    const Config &config,
    std::mt19937_64 &rng) {
    Individual clone = individual;
    clone.evaluated = false;
    clone.result = {};

    for (std::size_t index = 0; index < clone.order.size(); ++index) {
        if (random_unit(rng) < 0.01 * static_cast<double>(config.mutationRate)) {
            const auto next = index + 1;
            if (next < clone.order.size()) {
                std::swap(clone.order[index], clone.order[next]);
                std::swap(clone.rotations[index], clone.rotations[next]);
            }
        }

        if (random_unit(rng) < 0.01 * static_cast<double>(config.mutationRate)) {
            clone.rotations[index] = random_angle(config, parts[clone.order[index]], bin, rng);
        }
    }

    return clone;
}

std::pair<Individual, Individual> mate_individuals(
    const Individual &male,
    const Individual &female,
    const std::vector<Shape> &parts,
    const Shape &bin,
    const Config &config,
    std::mt19937_64 &rng) {
    Individual first;
    Individual second;
    const auto size = male.order.size();
    if (size <= 1) {
        return {male, female};
    }

    const auto cutpoint = static_cast<std::size_t>(
        std::llround(std::min(std::max(random_unit(rng), 0.1), 0.9) * static_cast<double>(size - 1)));

    first.order.assign(male.order.begin(), male.order.begin() + cutpoint);
    first.rotations.assign(male.rotations.begin(), male.rotations.begin() + cutpoint);
    second.order.assign(female.order.begin(), female.order.begin() + cutpoint);
    second.rotations.assign(female.rotations.begin(), female.rotations.begin() + cutpoint);

    auto contains = [](const std::vector<std::size_t> &order, std::size_t value) {
        return std::find(order.begin(), order.end(), value) != order.end();
    };

    for (std::size_t index = 0; index < size; ++index) {
        if (!contains(first.order, female.order[index])) {
            first.order.push_back(female.order[index]);
            first.rotations.push_back(female.rotations[index]);
        }
        if (!contains(second.order, male.order[index])) {
            second.order.push_back(male.order[index]);
            second.rotations.push_back(male.rotations[index]);
        }
    }

    if (first.rotations.size() != first.order.size()) {
        first.rotations.resize(first.order.size(), 0.0);
        for (std::size_t index = 0; index < first.order.size(); ++index) {
            first.rotations[index] = random_angle(config, parts[first.order[index]], bin, rng);
        }
    }
    if (second.rotations.size() != second.order.size()) {
        second.rotations.resize(second.order.size(), 0.0);
        for (std::size_t index = 0; index < second.order.size(); ++index) {
            second.rotations[index] = random_angle(config, parts[second.order[index]], bin, rng);
        }
    }

    first.evaluated = false;
    second.evaluated = false;
    return {first, second};
}

const Individual &weighted_pick(
    const std::vector<Individual> &population,
    std::mt19937_64 &rng,
    const Individual *exclude = nullptr) {
    std::vector<std::size_t> indices;
    indices.reserve(population.size());
    for (std::size_t index = 0; index < population.size(); ++index) {
        if (exclude != nullptr && &population[index] == exclude) {
            continue;
        }
        indices.push_back(index);
    }

    if (indices.empty()) {
        return population.front();
    }

    const double rand = random_unit(rng);
    double lower = 0.0;
    const double weight = 1.0 / static_cast<double>(indices.size());
    double upper = weight;

    for (std::size_t offset = 0; offset < indices.size(); ++offset) {
        if (rand > lower && rand < upper) {
            return population[indices[offset]];
        }
        lower = upper;
        upper += 2.0 * weight * (static_cast<double>(indices.size() - offset) / static_cast<double>(indices.size()));
    }

    return population[indices.front()];
}

}  // namespace

Engine::Engine(Config config) : config_(config) {}

const Config &Engine::config() const {
    return config_;
}

void Engine::set_config(const Config &config) {
    config_ = config;
    nfpCache_.clear();
}

const Nfp &Engine::cached_nfp(const Shape &a, const Shape &b, bool inside, double aRotationDeg, double bRotationDeg) const {
    const auto key = nfp_cache_key(a, b, inside, aRotationDeg, bRotationDeg, config_.exploreConcave);
    const auto cached = nfpCache_.find(key);
    if (cached != nfpCache_.end()) {
        return cached->second;
    }

    const auto rotatedA = rotate_shape(a, aRotationDeg);
    const auto rotatedB = rotate_shape(b, bRotationDeg);

    Nfp generated;
    if (rotatedA.outerContours.empty() || rotatedB.outerContours.empty()) {
        const auto [it, _] = nfpCache_.emplace(key, std::move(generated));
        return it->second;
    }

    const auto &loopA = rotatedA.outerContours.front();
    const auto &loopB = rotatedB.outerContours.front();
    if (inside && is_rectangle(loopA)) {
        generated = no_fit_polygon_rectangle(loopA, loopB);
    } else {
        generated = no_fit_polygon(loopA, loopB, inside, config_.exploreConcave);
    }

    const auto [it, _] = nfpCache_.emplace(key, std::move(generated));
    return it->second;
}

std::vector<Point> Engine::nfp_candidate_points(const Shape &bin, const Shape &part, double rotationDeg) const {
    std::vector<Point> points;
    if (bin.outerContours.empty() || part.outerContours.empty()) {
        return points;
    }

    const auto rotatedPart = rotate_shape(part, rotationDeg);
    const auto &partLoop = rotatedPart.outerContours.front();
    const auto &ifp = cached_nfp(bin, part, true, 0.0, rotationDeg);
    if (ifp.empty()) {
        return points;
    }

    // IFP points are positions of B[0]; candidate offset = IFP_point - partLoop[0]
    const double refx = partLoop.empty() ? 0.0 : partLoop[0].x;
    const double refy = partLoop.empty() ? 0.0 : partLoop[0].y;
    for (const auto &loop : ifp) {
        for (const auto &pt : loop) {
            points.push_back({pt.x - refx, pt.y - refy});
        }
    }
    return points;
}

std::vector<Point> Engine::candidate_points(const Sheet &sheet, const Shape &) const {
    std::vector<Point> points = {{0.0, 0.0}};
    for (const auto &placement : sheet.placements) {
        if (placement.insideHole) {
            continue;
        }
        const double gap = config_.spacing;
        points.push_back({placement.x + placement.rotatedWidth + gap, placement.y});
        points.push_back({placement.x, placement.y + placement.rotatedHeight + gap});
        points.push_back({placement.x + placement.rotatedWidth + gap, placement.y + placement.rotatedHeight + gap});
    }
    return points;
}

std::vector<Candidate> Engine::hole_candidate_points(const Sheet &sheet, const Placement &placement, const Shape &part, double rotationDeg) const {
    std::vector<Candidate> candidates;
    if (placement.shape.holes.empty()) {
        return candidates;
    }

    const auto rotatedPart = rotate_shape(part, rotationDeg);
    if (rotatedPart.outerContours.empty()) {
        return candidates;
    }
    const auto &partLoop = rotatedPart.outerContours.front();
    const auto rotatedWidth = rotatedPart.bounds.width();
    const auto rotatedHeight = rotatedPart.bounds.height();

    for (std::size_t holeIndex = 0; holeIndex < placement.shape.holes.size(); ++holeIndex) {
        const auto rotatedHole = rotate_loop(placement.shape.holes[holeIndex], placement.rotationDeg);
        const auto translatedHole = translate_loop(rotatedHole, placement.x, placement.y);
        const auto ifp = no_fit_polygon(translatedHole, partLoop, true, config_.exploreConcave);
        if (ifp.empty()) {
            continue;
        }

        const double refx = partLoop.front().x;
        const double refy = partLoop.front().y;
        for (const auto &loop : ifp) {
            for (const auto &pt : loop) {
                Candidate candidate;
                candidate.sheetIndex = 0;
                candidate.x = pt.x - refx;
                candidate.y = pt.y - refy;
                candidate.rotationDeg = rotationDeg;
                candidate.rotatedWidth = rotatedWidth;
                candidate.rotatedHeight = rotatedHeight;
                candidate.insideHole = true;
                candidate.parentPlacementId = placement.placementId;
                candidate.holeIndex = holeIndex;
                candidates.push_back(candidate);
            }
        }
    }
    return candidates;
}

bool Engine::collides_with_placement(const Shape &part, const Placement &placement, const Candidate &candidate) const {
    const auto transformed = translate_shape(rotate_shape(part, candidate.rotationDeg), candidate.x, candidate.y);

    if (candidate.insideHole && placement.placementId == candidate.parentPlacementId) {
        if (candidate.holeIndex < placement.shape.holes.size()) {
            const auto hole = translate_loop(rotate_loop(placement.shape.holes[candidate.holeIndex], placement.rotationDeg), placement.x, placement.y);
            for (const auto &loop : transformed.outerContours) {
                if (!polygon_contains_polygon(hole, loop)) {
                    return true;
                }
            }
            return false;
        }
    }

    for (const auto &candidateLoop : transformed.outerContours) {
        for (const auto &placementLoop : translate_shape(placement.shape, placement.x, placement.y).outerContours) {
            if (polygon_intersects(candidateLoop, placementLoop)) {
                return true;
            }
        }
    }
    return false;
}

bool Engine::can_place(const Shape &bin, const Sheet &sheet, const Shape &part, const Candidate &candidate) const {
    const auto transformed = translate_shape(rotate_shape(part, candidate.rotationDeg), candidate.x, candidate.y);
    const auto binShape = translate_shape(rotate_shape(bin, 0.0), 0.0, 0.0);

    for (const auto &partLoop : transformed.outerContours) {
        bool insideAnyOuter = false;
        for (const auto &binLoop : binShape.outerContours) {
            if (polygon_contains_polygon(binLoop, partLoop)) {
                insideAnyOuter = true;
                break;
            }
        }
        if (!insideAnyOuter) {
            return false;
        }
        for (const auto &hole : binShape.holes) {
            if (polygon_intersects(partLoop, hole) || polygon_contains_polygon(hole, partLoop)) {
                return false;
            }
        }
    }

    for (const auto &placement : sheet.placements) {
        if (candidate.insideHole && placement.placementId == candidate.parentPlacementId) {
            continue;
        }
        if (!candidate.insideHole && !placement.shape.holes.empty()) {
            bool placedInHole = false;
            const auto placedShape = translate_shape(placement.shape, placement.x, placement.y);
            for (std::size_t holeIndex = 0; holeIndex < placedShape.holes.size(); ++holeIndex) {
                if (candidate.parentPlacementId == placement.placementId && candidate.holeIndex == holeIndex) {
                    placedInHole = true;
                    break;
                }
            }
            if (placedInHole) {
                continue;
            }
        }
        if (collides_with_placement(part, placement, candidate)) {
            return false;
        }
    }

    return true;
}

Placement Engine::commit_placement(const Shape &part, const Candidate &candidate, const Sheet &sheet) const {
    Placement placement;
    placement.placementId = sheet.sheetId + "-" + part.id + "-" + std::to_string(sheet.placements.size() + 1);
    placement.shapeId = part.id;
    placement.sheetId = sheet.sheetId;
    placement.x = candidate.x;
    placement.y = candidate.y;
    placement.rotationDeg = candidate.rotationDeg;
    placement.rotatedWidth = candidate.rotatedWidth;
    placement.rotatedHeight = candidate.rotatedHeight;
    placement.insideHole = candidate.insideHole;
    placement.parentPlacementId = candidate.parentPlacementId;
    placement.holeIndex = candidate.holeIndex;
    placement.shape = part;
    return placement;
}

Result Engine::solve_with_order(const Shape &bin, const std::vector<Shape> &parts) const {
    std::vector<std::size_t> order(parts.size());
    std::iota(order.begin(), order.end(), 0);
    auto rotations = enumerate_rotations(config_);
    const double defaultRotation = rotations.empty() ? 0.0 : rotations.front();
    std::vector<double> chosenRotations(parts.size(), defaultRotation);
    return solve_with_individual(bin, parts, order, chosenRotations);
}

Result Engine::solve_with_individual(
    const Shape &bin,
    const std::vector<Shape> &parts,
    const std::vector<std::size_t> &order,
    const std::vector<double> &rotations) const {
    Result result;
    if (!shape_valid(bin)) {
        return result;
    }

    result.sheets.push_back(Sheet{.sheetId = make_sheet_id(), .bin = make_sheet_shape(bin)});

    for (std::size_t orderedIndex = 0; orderedIndex < order.size(); ++orderedIndex) {
        const auto partIndex = order[orderedIndex];
        if (partIndex >= parts.size()) {
            continue;
        }
        const auto &part = parts[partIndex];
        if (!shape_valid(part)) {
            result.unplaced.push_back(part);
            continue;
        }

        const double rotationDeg = orderedIndex < rotations.size() ? rotations[orderedIndex] : 0.0;
        const auto rotated = rotate_shape(part, rotationDeg);
        const auto rotatedWidth = rotated.bounds.width();
        const auto rotatedHeight = rotated.bounds.height();

        std::optional<std::size_t> bestSheetIndex;
        std::optional<Candidate> bestCandidate;

        for (std::size_t sheetIndex = 0; sheetIndex < result.sheets.size(); ++sheetIndex) {
            auto &sheet = result.sheets[sheetIndex];

            std::vector<Candidate> candidates;
            auto binPoints = nfp_candidate_points(sheet.bin, part, rotationDeg);
            candidates.reserve(binPoints.size() + sheet.placements.size() * 8 + 4);
            for (const auto &point : binPoints) {
                Candidate candidate;
                candidate.sheetIndex = sheetIndex;
                candidate.x = point.x;
                candidate.y = point.y;
                candidate.rotationDeg = rotationDeg;
                candidate.rotatedWidth = rotatedWidth;
                candidate.rotatedHeight = rotatedHeight;
                candidates.push_back(candidate);
            }

            if (!sheet.placements.empty() && !rotated.outerContours.empty()) {
                const auto &partLoop = rotated.outerContours.front();
                std::vector<Nfp> forbiddenRegions;
                forbiddenRegions.reserve(sheet.placements.size());
                for (const auto &placed : sheet.placements) {
                    const auto &outerNfp = cached_nfp(placed.shape, part, false, placed.rotationDeg, rotationDeg);
                    Nfp translated;
                    translated.reserve(outerNfp.size());
                    for (const auto &loop : outerNfp) {
                        translated.push_back(translate_loop(loop, placed.x, placed.y));
                    }
                    forbiddenRegions.push_back(std::move(translated));
                    if (config_.useHoles) {
                        auto holeCandidates = hole_candidate_points(sheet, placed, part, rotationDeg);
                        for (auto &candidate : holeCandidates) {
                            candidate.sheetIndex = sheetIndex;
                            candidates.push_back(candidate);
                        }
                    }
                }

                auto allowedPoints = allowed_region_candidate_points(
                    cached_nfp(sheet.bin, part, true, 0.0, rotationDeg),
                    forbiddenRegions,
                    partLoop);
                for (const auto &point : allowedPoints) {
                    Candidate candidate;
                    candidate.sheetIndex = sheetIndex;
                    candidate.x = point.x;
                    candidate.y = point.y;
                    candidate.rotationDeg = rotationDeg;
                    candidate.rotatedWidth = rotatedWidth;
                    candidate.rotatedHeight = rotatedHeight;
                    candidates.push_back(candidate);
                }
            }

            if (candidates.empty()) {
                const auto fallbackPoints = candidate_points(sheet, rotated);
                for (const auto &point : fallbackPoints) {
                    Candidate candidate;
                    candidate.sheetIndex = sheetIndex;
                    candidate.x = point.x;
                    candidate.y = point.y;
                    candidate.rotationDeg = rotationDeg;
                    candidate.rotatedWidth = rotatedWidth;
                    candidate.rotatedHeight = rotatedHeight;
                    candidates.push_back(candidate);
                }
            }

            for (const auto &candidate : candidates) {
                if (!can_place(sheet.bin, sheet, part, candidate)) {
                    continue;
                }
                const double score = score_candidate(sheet, candidate);
                if (!bestCandidate.has_value() || score < score_candidate(result.sheets[*bestSheetIndex], *bestCandidate)) {
                    bestCandidate = candidate;
                    bestSheetIndex = sheetIndex;
                }
            }
        }

        if (!bestCandidate.has_value()) {
            Sheet newSheet;
            newSheet.sheetId = make_sheet_id();
            newSheet.bin = make_sheet_shape(bin);
            result.sheets.push_back(newSheet);
            auto &sheet = result.sheets.back();
            auto pts = nfp_candidate_points(sheet.bin, part, rotationDeg);
            if (pts.empty()) {
                pts = {{0.0, 0.0}};
            }
            for (const auto &point : pts) {
                Candidate candidate;
                candidate.sheetIndex = result.sheets.size() - 1;
                candidate.x = point.x;
                candidate.y = point.y;
                candidate.rotationDeg = rotationDeg;
                candidate.rotatedWidth = rotatedWidth;
                candidate.rotatedHeight = rotatedHeight;
                candidate.createNewSheet = true;
                if (can_place(sheet.bin, sheet, part, candidate)) {
                    if (!bestCandidate.has_value() ||
                        candidate.y < bestCandidate->y ||
                        (almost_equal(candidate.y, bestCandidate->y) && candidate.x < bestCandidate->x)) {
                        bestCandidate = candidate;
                        bestSheetIndex = candidate.sheetIndex;
                    }
                }
            }
        }

        if (!bestCandidate.has_value() || !bestSheetIndex.has_value()) {
            result.unplaced.push_back(part);
            continue;
        }

        auto &targetSheet = result.sheets[*bestSheetIndex];
        auto placement = commit_placement(part, *bestCandidate, targetSheet);
        targetSheet.usedArea += part.outerArea;
        targetSheet.placements.push_back(std::move(placement));
    }

    result.fitness = fitness(result);
    return result;
}

double Engine::fitness(const Result &result) const {
    const double binArea = std::max(1.0, result.sheets.empty() ? 1.0 : result.sheets[0].bin.bounds.width() * result.sheets[0].bin.bounds.height());
    double totalFitness = 0.0;
    for (const auto &sheet : result.sheets) {
        const double w = occupied_width(sheet);
        totalFitness += w / binArea;
    }
    // penalise unplaced parts heavily
    totalFitness += static_cast<double>(result.unplaced.size()) * 10.0;
    return totalFitness;
}

Result Engine::nest(const Shape &bin, const std::vector<Shape> &parts) {
    if (parts.empty()) {
        Result result;
        result.sheets.push_back(Sheet{.sheetId = make_sheet_id(), .bin = bin});
        result.fitness = fitness(result);
        return result;
    }

    nfpCache_.clear();
    const auto populationSize = std::max(1, config_.populationSize);
    const auto generationCount = std::max(1, config_.populationSize);
    Result bestResult;
    double bestFitness = std::numeric_limits<double>::max();

    std::vector<Shape> seedParts = parts;
    sort_by_area(seedParts);

    // Spacing is an inter-part clearance only. The bin is already the usable
    // sheet region (margins deducted by the caller), so shrinking it here would
    // incorrectly push the first part away from the sheet edge by ~spacing.
    // Parts are still expanded by half-spacing so mutual NFP keeps full gap.
    Shape effectiveBin = bin;
    if (config_.spacing > 0.0) {
        const double half = 0.5 * config_.spacing;
        for (auto &part : seedParts) {
            part = offset_shape(part, half);
        }
    }

    const auto problemSeed = seed_for_problem(effectiveBin, seedParts);
    std::mt19937_64 rng(problemSeed);

    std::vector<Individual> population;
    population.reserve(static_cast<std::size_t>(populationSize));

    Individual adam;
    adam.order.resize(seedParts.size());
    std::iota(adam.order.begin(), adam.order.end(), 0);
    adam.rotations.reserve(seedParts.size());
    for (const auto &part : seedParts) {
        adam.rotations.push_back(random_angle(config_, part, effectiveBin, rng));
    }
    population.push_back(adam);
    while (population.size() < static_cast<std::size_t>(populationSize)) {
        population.push_back(mutate_individual(population.front(), seedParts, effectiveBin, config_, rng));
    }

    for (int generation = 0; generation < generationCount; ++generation) {
        for (auto &individual : population) {
            if (!individual.evaluated) {
                individual.result = solve_with_individual(effectiveBin, seedParts, individual.order, individual.rotations);
                individual.fitness = individual.result.fitness;
                individual.evaluated = true;
            }
            if (individual.fitness < bestFitness) {
                bestFitness = individual.fitness;
                bestResult = individual.result;
            }
        }

        if (generation + 1 >= generationCount || population.size() <= 1) {
            continue;
        }

        std::sort(population.begin(), population.end(), [](const Individual &lhs, const Individual &rhs) {
            return lhs.fitness < rhs.fitness;
        });

        std::vector<Individual> nextPopulation;
        nextPopulation.reserve(population.size());
        nextPopulation.push_back(population.front());

        while (nextPopulation.size() < population.size()) {
            const auto &male = weighted_pick(population, rng);
            const auto &female = weighted_pick(population, rng, &male);
            auto [childA, childB] = mate_individuals(male, female, seedParts, effectiveBin, config_, rng);
            nextPopulation.push_back(mutate_individual(childA, seedParts, effectiveBin, config_, rng));
            if (nextPopulation.size() < population.size()) {
                nextPopulation.push_back(mutate_individual(childB, seedParts, effectiveBin, config_, rng));
            }
        }

        population = std::move(nextPopulation);
    }

    return bestResult;
}

}  // namespace svgnest
