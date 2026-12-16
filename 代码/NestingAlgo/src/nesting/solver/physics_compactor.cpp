#include "physics_compactor.h"
#include "pixel_rasterizer.h"

#include "../../common/logging.h"

#include <algorithm>
#include <vector>

namespace nesting {

namespace {

/// Attempt to slide a single placement toward (-dx, -dy) until collision
/// or max distance reached. Returns how far it was able to move.
double try_slide(PlacementRuntime &p,
                 const OccupancyGrid &grid,
                 double dx, double dy,
                 double maxDist,
                 double step) {
    double moved = 0.0;
    while (moved < maxDist) {
        const double trialDist = std::min(step, maxDist - moved);
        const double tx = p.x - dx * trialDist;
        const double ty = p.y - dy * trialDist;

        // Check bounds
        if (tx < grid.originX || ty < grid.originY) break;

        // Temporarily unmark this part's old position, check new position,
        // then re-mark.  (We use the grid's own AABB check; to avoid
        // self-collision we subtract the part's own AABB first.)
        if (!grid.collides_aabb(tx, ty, p.rotatedWidth, p.rotatedHeight, 0.0)) {
            p.x = tx;
            p.y = ty;
            moved += trialDist;
        } else {
            break; // blocked
        }
    }
    return moved;
}

}  // namespace

void compact(PlacementPlan &plan, const TaskContext &context,
             const CompactionConfig &cfg) {
    for (auto &sheet : plan.sheets) {
        if (sheet.placements.size() < 2) continue;

        // Build occupancy grid once per sheet
        auto grid = build_occupancy_grid(sheet, context, cfg.cellSize);

        // Gravity direction: (-1, -1) normalized → (-0.707, -0.707)
        const double gx = 0.70710678;
        const double gy = 0.70710678;

        for (std::size_t pass = 0; pass < cfg.maxPasses; ++pass) {
            // Sort parts by (x+y) descending — farthest from origin first
            std::vector<PlacementRuntime *> order;
            order.reserve(sheet.placements.size());
            for (auto &p : sheet.placements) order.push_back(&p);
            std::sort(order.begin(), order.end(), [](const auto *a, const auto *b) {
                return (a->x + a->y) > (b->x + b->y);
            });

            double totalMoved = 0.0;
            for (auto *p : order) {
                // Rebuild grid without this single part
                auto gridWithout = build_occupancy_grid(sheet, context, cfg.cellSize);
                {
                    int c0 = std::max(0, static_cast<int>((p->x - gridWithout.originX) / gridWithout.cellSize));
                    int r0 = std::max(0, static_cast<int>((p->y - gridWithout.originY) / gridWithout.cellSize));
                    int c1 = std::min(static_cast<int>(gridWithout.cols),
                        static_cast<int>((p->x + p->rotatedWidth - gridWithout.originX) / gridWithout.cellSize) + 1);
                    int r1 = std::min(static_cast<int>(gridWithout.rows),
                        static_cast<int>((p->y + p->rotatedHeight - gridWithout.originY) / gridWithout.cellSize) + 1);
                    for (int r = r0; r < r1; ++r)
                        for (int c = c0; c < c1; ++c)
                            gridWithout.cells[static_cast<std::size_t>(r) * gridWithout.cols + static_cast<std::size_t>(c)] = 0;
                }

                double moved = try_slide(*p, gridWithout, gx, gy,
                                         cfg.maxSlideDistance, cfg.slideStep);
                totalMoved += moved;

                // Re-mark at new position
                grid.mark_occupied(p->x, p->y, p->rotatedWidth, p->rotatedHeight);
            }

            if (totalMoved < 0.01) break; // converged
        }
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::debug,
        {"msg", common::json_string("physics_compaction_completed")},
        {"sheetCount", common::json_value(plan.sheets.size())});
}

}  // namespace nesting
