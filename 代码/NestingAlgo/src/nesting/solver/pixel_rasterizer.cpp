#include "pixel_rasterizer.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace nesting {

namespace {

struct LoopBounds {
    double minX = 0.0;
    double minY = 0.0;
    double maxX = 0.0;
    double maxY = 0.0;
    bool valid = false;
};

LoopBounds bounds_of_loops(const std::vector<svgnest::Loop> &loops, double tx, double ty) {
    LoopBounds bounds;
    bounds.minX = std::numeric_limits<double>::infinity();
    bounds.minY = std::numeric_limits<double>::infinity();
    bounds.maxX = -std::numeric_limits<double>::infinity();
    bounds.maxY = -std::numeric_limits<double>::infinity();
    for (const auto &loop : loops) {
        for (const auto &p : loop) {
            const double x = p.x + tx;
            const double y = p.y + ty;
            bounds.minX = std::min(bounds.minX, x);
            bounds.minY = std::min(bounds.minY, y);
            bounds.maxX = std::max(bounds.maxX, x);
            bounds.maxY = std::max(bounds.maxY, y);
            bounds.valid = true;
        }
    }
    return bounds;
}

bool point_in_any_loop(double wx, double wy, const std::vector<svgnest::Loop> &localLoops, double tx, double ty) {
    const svgnest::Point local{wx - tx, wy - ty};
    for (const auto &loop : localLoops) {
        if (loop.size() >= 3 && svgnest::point_in_polygon(local, loop)) {
            return true;
        }
    }
    return false;
}

template <typename CellFn>
void for_each_loop_cell(
    const OccupancyGrid &grid,
    const std::vector<svgnest::Loop> &localLoops,
    double tx,
    double ty,
    CellFn &&fn) {
    if (grid.cells.empty() || localLoops.empty() || grid.cellSize <= 0.0) {
        return;
    }
    const auto bounds = bounds_of_loops(localLoops, tx, ty);
    if (!bounds.valid) {
        return;
    }

    const int c0 = std::max(0, static_cast<int>(std::floor((bounds.minX - grid.originX) / grid.cellSize)));
    const int r0 = std::max(0, static_cast<int>(std::floor((bounds.minY - grid.originY) / grid.cellSize)));
    const int c1 = std::min(static_cast<int>(grid.cols),
                            static_cast<int>(std::floor((bounds.maxX - grid.originX) / grid.cellSize)) + 1);
    const int r1 = std::min(static_cast<int>(grid.rows),
                            static_cast<int>(std::floor((bounds.maxY - grid.originY) / grid.cellSize)) + 1);

    for (int r = r0; r < r1; ++r) {
        const std::size_t base = static_cast<std::size_t>(r) * grid.cols;
        const double cy = grid.originY + (static_cast<double>(r) + 0.5) * grid.cellSize;
        for (int c = c0; c < c1; ++c) {
            const double cx = grid.originX + (static_cast<double>(c) + 0.5) * grid.cellSize;
            if (!point_in_any_loop(cx, cy, localLoops, tx, ty)) {
                continue;
            }
            if (!fn(base + static_cast<std::size_t>(c))) {
                return;
            }
        }
    }
}

std::vector<svgnest::Loop> to_svgnest_loops(const std::vector<std::vector<common::Point>> &loops) {
    std::vector<svgnest::Loop> converted;
    converted.reserve(loops.size());
    for (const auto &loop : loops) {
        svgnest::Loop out;
        out.reserve(loop.size());
        for (const auto &p : loop) {
            out.push_back({p.x, p.y});
        }
        if (out.size() >= 3) {
            converted.push_back(std::move(out));
        }
    }
    return converted;
}

// PlacementRuntime (x,y) is the rotated AABB lower-left. Rotate the stored
// contour, then shift so its AABB origin sits at (tx, ty).
std::vector<svgnest::Loop> placement_local_loops(
    const TaskContext &context,
    const PlacementRuntime &placement) {
    const auto contourIt = context.contourRecords.find(placement.contour_id);
    if (contourIt == context.contourRecords.end() || contourIt->second.outerContours.empty()) {
        return {};
    }

    auto loops = to_svgnest_loops(contourIt->second.outerContours);
    if (loops.empty()) {
        return {};
    }

    for (auto &loop : loops) {
        loop = svgnest::rotate_loop(loop, placement.rotationDeg);
    }

    svgnest::Shape boundsShape;
    boundsShape.outerContours = loops;
    const auto bounds = svgnest::bounds_of_shape(boundsShape);
    for (auto &loop : loops) {
        loop = svgnest::translate_loop(loop, -bounds.minX, -bounds.minY);
    }
    return loops;
}

}  // namespace

bool OccupancyGrid::collides_aabb(double x, double y, double width, double height,
                                   double margin) const {
    if (cells.empty()) return false;

    const double x0 = x - margin;
    const double y0 = y - margin;
    const double x1 = x + width + margin;
    const double y1 = y + height + margin;

    const int c0 = std::max(0, static_cast<int>((x0 - originX) / cellSize));
    const int r0 = std::max(0, static_cast<int>((y0 - originY) / cellSize));
    const int c1 = std::min(static_cast<int>(cols),
                            static_cast<int>((x1 - originX) / cellSize) + 1);
    const int r1 = std::min(static_cast<int>(rows),
                            static_cast<int>((y1 - originY) / cellSize) + 1);

    for (int r = r0; r < r1; ++r) {
        const std::size_t base = static_cast<std::size_t>(r) * cols;
        for (int c = c0; c < c1; ++c) {
            if (cells[base + static_cast<std::size_t>(c)] != 0) {
                return true;
            }
        }
    }
    return false;
}

void OccupancyGrid::mark_occupied(double x, double y, double width, double height) {
    if (cells.empty()) return;

    const int c0 = std::max(0, static_cast<int>((x - originX) / cellSize));
    const int r0 = std::max(0, static_cast<int>((y - originY) / cellSize));
    const int c1 = std::min(static_cast<int>(cols),
                            static_cast<int>((x + width - originX) / cellSize) + 1);
    const int r1 = std::min(static_cast<int>(rows),
                            static_cast<int>((y + height - originY) / cellSize) + 1);

    for (int r = r0; r < r1; ++r) {
        const std::size_t base = static_cast<std::size_t>(r) * cols;
        for (int c = c0; c < c1; ++c) {
            cells[base + static_cast<std::size_t>(c)] = 1;
        }
    }
}

void OccupancyGrid::mark_loops(const std::vector<svgnest::Loop> &localLoops, double tx, double ty) {
    for_each_loop_cell(*this, localLoops, tx, ty, [this](std::size_t index) {
        cells[index] = 1;
        return true;
    });
}

bool OccupancyGrid::collides_loops(const std::vector<svgnest::Loop> &localLoops, double tx, double ty) const {
    bool hit = false;
    for_each_loop_cell(*this, localLoops, tx, ty, [this, &hit](std::size_t index) {
        if (cells[index] != 0) {
            hit = true;
            return false;
        }
        return true;
    });
    return hit;
}

void OccupancyGrid::dilate(int radiusCells) {
    if (radiusCells <= 0 || cells.empty() || cols == 0 || rows == 0) {
        return;
    }
    std::vector<uint8_t> next = cells;
    const int rowCount = static_cast<int>(rows);
    const int colCount = static_cast<int>(cols);
    for (int r = 0; r < rowCount; ++r) {
        const std::size_t base = static_cast<std::size_t>(r) * cols;
        for (int c = 0; c < colCount; ++c) {
            if (cells[base + static_cast<std::size_t>(c)] == 0) {
                continue;
            }
            const int r0 = std::max(0, r - radiusCells);
            const int r1 = std::min(rowCount - 1, r + radiusCells);
            const int c0 = std::max(0, c - radiusCells);
            const int c1 = std::min(colCount - 1, c + radiusCells);
            for (int rr = r0; rr <= r1; ++rr) {
                const std::size_t nbase = static_cast<std::size_t>(rr) * cols;
                for (int cc = c0; cc <= c1; ++cc) {
                    next[nbase + static_cast<std::size_t>(cc)] = 1;
                }
            }
        }
    }
    cells.swap(next);
}

void OccupancyGrid::clear() {
    std::fill(cells.begin(), cells.end(), 0);
}

OccupancyGrid build_occupancy_grid(const SheetRuntime &sheet,
                                   const TaskContext &context,
                                   double cellSize,
                                   double dilateMm) {
    OccupancyGrid grid;
    grid.cellSize = cellSize;
    grid.originX = sheet.spec.marginLeft;
    grid.originY = sheet.spec.marginBottom;

    const double usableW = sheet.spec.width - sheet.spec.marginRight - sheet.spec.marginLeft;
    const double usableH = sheet.spec.height - sheet.spec.marginTop - sheet.spec.marginBottom;

    grid.cols = std::max(std::size_t{1},
        static_cast<std::size_t>(std::ceil(usableW / cellSize)));
    grid.rows = std::max(std::size_t{1},
        static_cast<std::size_t>(std::ceil(usableH / cellSize)));
    grid.cells.assign(grid.cols * grid.rows, 0);

    for (const auto &p : sheet.placements) {
        const auto loops = placement_local_loops(context, p);
        if (!loops.empty()) {
            grid.mark_loops(loops, p.x, p.y);
        } else {
            grid.mark_occupied(p.x, p.y, p.rotatedWidth, p.rotatedHeight);
        }
    }

    if (dilateMm > 0.0 && grid.cellSize > 0.0) {
        grid.dilate(static_cast<int>(std::floor(dilateMm / grid.cellSize)));
    }

    return grid;
}

}  // namespace nesting
