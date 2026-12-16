#include "sa_orchestrator.h"
#include "placement_engine.h"

#include "../../common/logging.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numeric>
#include <optional>
#include <utility>

namespace nesting {

namespace {

struct ProxyShelf {
    double y = 0.0;
    double height = 0.0;
    double nextX = 0.0;
};

struct ProxySheet {
    const SheetSpec *spec = nullptr;
    std::vector<ProxyShelf> shelves;
    double grossArea = 0.0;
};

struct ProxyScore {
    std::size_t unplacedCount = 0;
    std::size_t sheetCount = 0;
    double sheetArea = 0.0;
    double grossArea = 0.0;
    double energy = 0.0;
};

struct ShelfCandidate {
    std::size_t sheetIndex = 0;
    std::size_t shelfIndex = 0;
    bool newShelf = false;
    double width = 0.0;
    double height = 0.0;
    double x = 0.0;
    double y = 0.0;
};

double sheet_area(const SheetSpec &spec) {
    return std::max(0.0, spec.width * spec.height);
}

double usable_min_x(const SheetSpec &spec) {
    return spec.marginLeft;
}

double usable_min_y(const SheetSpec &spec) {
    return spec.marginBottom;
}

double usable_max_x(const SheetSpec &spec) {
    return spec.width - spec.marginRight;
}

double usable_max_y(const SheetSpec &spec) {
    return spec.height - spec.marginTop;
}

bool fits_sheet(const SheetSpec &spec, double width, double height) {
    return width <= std::max(0.0, usable_max_x(spec) - usable_min_x(spec)) &&
           height <= std::max(0.0, usable_max_y(spec) - usable_min_y(spec));
}

bool better_proxy_candidate(const ShelfCandidate &lhs, const ShelfCandidate &rhs) {
    if (std::abs(lhs.y - rhs.y) > 1e-9) {
        return lhs.y < rhs.y;
    }
    if (std::abs(lhs.x - rhs.x) > 1e-9) {
        return lhs.x < rhs.x;
    }
    if (std::abs(lhs.height - rhs.height) > 1e-9) {
        return lhs.height > rhs.height;
    }
    return lhs.width > rhs.width;
}

std::vector<std::pair<double, double>> proxy_orientations(const PartInstance &part) {
    std::vector<std::pair<double, double>> dims;
    dims.emplace_back(part.bboxWidth, part.bboxHeight);
    if (std::abs(part.bboxWidth - part.bboxHeight) > 1e-9) {
        dims.emplace_back(part.bboxHeight, part.bboxWidth);
    }
    return dims;
}

std::optional<ShelfCandidate> find_proxy_slot(
    const ProxySheet &sheet,
    const PartInstance &part,
    double gap) {
    if (sheet.spec == nullptr) {
        return std::nullopt;
    }
    const auto &spec = *sheet.spec;
    std::optional<ShelfCandidate> best;
    const auto maxX = usable_max_x(spec);
    const auto maxY = usable_max_y(spec);
    const auto minX = usable_min_x(spec);
    const auto minY = usable_min_y(spec);

    for (const auto &[width, height] : proxy_orientations(part)) {
        if (width <= 0.0 || height <= 0.0 || !fits_sheet(spec, width, height)) {
            continue;
        }
        for (std::size_t shelfIndex = 0; shelfIndex < sheet.shelves.size(); ++shelfIndex) {
            const auto &shelf = sheet.shelves[shelfIndex];
            if (height > shelf.height + 1e-9) {
                continue;
            }
            if (shelf.nextX + width <= maxX + 1e-9) {
                ShelfCandidate candidate;
                candidate.shelfIndex = shelfIndex;
                candidate.width = width;
                candidate.height = height;
                candidate.x = shelf.nextX;
                candidate.y = shelf.y;
                if (!best.has_value() || better_proxy_candidate(candidate, *best)) {
                    best = candidate;
                }
            }
        }

        double nextY = minY;
        for (const auto &shelf : sheet.shelves) {
            nextY = std::max(nextY, shelf.y + shelf.height + gap);
        }
        if (nextY + height <= maxY + 1e-9 && minX + width <= maxX + 1e-9) {
            ShelfCandidate candidate;
            candidate.newShelf = true;
            candidate.shelfIndex = sheet.shelves.size();
            candidate.width = width;
            candidate.height = height;
            candidate.x = minX;
            candidate.y = nextY;
            if (!best.has_value() || better_proxy_candidate(candidate, *best)) {
                best = candidate;
            }
        }
    }

    return best;
}

void apply_proxy_slot(ProxySheet &sheet, const ShelfCandidate &candidate, const PartInstance &part, double gap) {
    if (candidate.newShelf) {
        ProxyShelf shelf;
        shelf.y = candidate.y;
        shelf.height = candidate.height;
        shelf.nextX = candidate.x + candidate.width + gap;
        sheet.shelves.push_back(shelf);
    } else if (candidate.shelfIndex < sheet.shelves.size()) {
        auto &shelf = sheet.shelves[candidate.shelfIndex];
        shelf.nextX = candidate.x + candidate.width + gap;
    }
    sheet.grossArea += std::max(0.0, part.outerArea);
}

std::optional<ProxySheet> make_proxy_sheet_for_part(
    const TaskContext &context,
    const PartInstance &part) {
    const SheetSpec *bestSpec = nullptr;
    double bestArea = std::numeric_limits<double>::infinity();
    for (const auto &spec : context.sheetSpecs) {
        for (const auto &[width, height] : proxy_orientations(part)) {
            if (fits_sheet(spec, width, height)) {
                const auto area = sheet_area(spec);
                if (area < bestArea) {
                    bestArea = area;
                    bestSpec = &spec;
                }
            }
        }
    }
    if (bestSpec == nullptr) {
        return std::nullopt;
    }
    ProxySheet sheet;
    sheet.spec = bestSpec;
    return sheet;
}

ProxyScore evaluate_proxy_order(
    const TaskContext &context,
    const std::vector<PartInstance> &instances,
    const std::vector<std::size_t> &order) {
    constexpr double kUnplacedPenalty = 1e9;
    constexpr double kSheetPenalty = 1e6;

    std::vector<ProxySheet> sheets;
    ProxyScore score;
    auto gap_for_sheet = [&](const ProxySheet &sheet) -> double {
        if (sheet.spec != nullptr) {
            return effective_part_gap(*sheet.spec, context.partGap);
        }
        return std::max(0.0, context.partGap);
    };

    for (const auto index : order) {
        if (index >= instances.size()) {
            continue;
        }
        const auto &part = instances[index];
        std::optional<ShelfCandidate> best;
        std::size_t bestSheetIndex = 0;
        for (std::size_t sheetIndex = 0; sheetIndex < sheets.size(); ++sheetIndex) {
            auto candidate = find_proxy_slot(sheets[sheetIndex], part, gap_for_sheet(sheets[sheetIndex]));
            if (!candidate.has_value()) {
                continue;
            }
            candidate->sheetIndex = sheetIndex;
            if (!best.has_value() || better_proxy_candidate(*candidate, *best)) {
                best = *candidate;
                bestSheetIndex = sheetIndex;
            }
        }
        if (best.has_value()) {
            apply_proxy_slot(sheets[bestSheetIndex], *best, part, gap_for_sheet(sheets[bestSheetIndex]));
            continue;
        }

        auto newSheet = make_proxy_sheet_for_part(context, part);
        if (!newSheet.has_value()) {
            ++score.unplacedCount;
            continue;
        }
        const double newSheetGap = gap_for_sheet(*newSheet);
        auto firstSlot = find_proxy_slot(*newSheet, part, newSheetGap);
        if (!firstSlot.has_value()) {
            ++score.unplacedCount;
            continue;
        }
        apply_proxy_slot(*newSheet, *firstSlot, part, newSheetGap);
        sheets.push_back(std::move(*newSheet));
    }

    score.sheetCount = sheets.size();
    for (const auto &sheet : sheets) {
        if (sheet.spec != nullptr) {
            score.sheetArea += sheet_area(*sheet.spec);
        }
        score.grossArea += sheet.grossArea;
    }
    const double wasteArea = std::max(0.0, score.sheetArea - score.grossArea);
    score.energy = static_cast<double>(score.unplacedCount) * kUnplacedPenalty +
                   static_cast<double>(score.sheetCount) * kSheetPenalty +
                   wasteArea;
    return score;
}

bool same_order_variant(const std::vector<PartInstance> &lhs, const std::vector<PartInstance> &rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        if (lhs[index].instanceId != rhs[index].instanceId) {
            return false;
        }
    }
    return true;
}

std::vector<PartInstance> materialize_order(
    const std::vector<PartInstance> &instances,
    const std::vector<std::size_t> &order) {
    std::vector<PartInstance> result;
    result.reserve(instances.size());
    for (const auto index : order) {
        if (index < instances.size()) {
            result.push_back(instances[index]);
        }
    }
    return result;
}

std::vector<std::size_t> area_desc_order(const std::vector<PartInstance> &instances) {
    std::vector<std::size_t> order(instances.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](std::size_t lhs, std::size_t rhs) {
        if (instances[lhs].outerArea != instances[rhs].outerArea) {
            return instances[lhs].outerArea > instances[rhs].outerArea;
        }
        const auto lhsLongest = std::max(instances[lhs].bboxWidth, instances[lhs].bboxHeight);
        const auto rhsLongest = std::max(instances[rhs].bboxWidth, instances[rhs].bboxHeight);
        if (lhsLongest != rhsLongest) {
            return lhsLongest > rhsLongest;
        }
        return instances[lhs].instanceId < instances[rhs].instanceId;
    });
    return order;
}

std::vector<std::size_t> shuffled_order(std::size_t partCount, std::mt19937 &rng) {
    std::vector<std::size_t> order(partCount);
    std::iota(order.begin(), order.end(), 0);
    std::shuffle(order.begin(), order.end(), rng);
    return order;
}

std::vector<std::size_t> neighbour_order(std::vector<std::size_t> order, std::mt19937 &rng) {
    if (order.size() < 2) {
        return order;
    }
    std::uniform_int_distribution<std::size_t> pick(0, order.size() - 1);
    const auto i = pick(rng);
    auto j = pick(rng);
    if (i == j) {
        j = (j + 1) % order.size();
    }
    if (std::max(i, j) - std::min(i, j) <= 3) {
        std::swap(order[i], order[j]);
    } else {
        const auto first = std::min(i, j);
        const auto last = std::max(i, j);
        std::reverse(order.begin() + static_cast<std::ptrdiff_t>(first),
                     order.begin() + static_cast<std::ptrdiff_t>(last + 1));
    }
    return order;
}

}  // namespace

SaOrchestrator::SaOrchestrator(SaConfig cfg)
    : cfg_(std::move(cfg)), rng_(cfg_.randomSeed) {}

SaOrchestrator::State SaOrchestrator::random_initial_state(std::size_t partCount) {
    State s;
    s.order.resize(partCount);
    for (std::size_t i = 0; i < partCount; ++i) s.order[i] = i;
    std::shuffle(s.order.begin(), s.order.end(), rng_);
    return s;
}

SaOrchestrator::State SaOrchestrator::neighbour(const State &current) {
    State s = current;
    auto n = static_cast<int>(s.order.size());
    if (n < 2) return s;

    std::uniform_int_distribution<int> pick(0, n - 1);
    int i = pick(rng_), j = pick(rng_);
    if (i != j) std::swap(s.order[static_cast<std::size_t>(i)],
                          s.order[static_cast<std::size_t>(j)]);
    return s;
}

double SaOrchestrator::energy_of_plan(const PlacementPlan &plan,
                                       const TaskContext &context) const {
    if (plan.sheets.empty()) return 1e9;

    double totalSheetArea = 0.0;
    double totalPartArea = 0.0;
    for (const auto &s : plan.sheets) {
        totalSheetArea += s.spec.width * s.spec.height;
        totalPartArea  += s.grossAreaUsed;
    }
    double util = (totalSheetArea > 0.0) ? (totalPartArea / totalSheetArea) : 0.0;

    return static_cast<double>(plan.unplacedInstances.size()) * 1e6 +
           static_cast<double>(plan.sheets.size()) * 1000.0 +
           (1.0 - util) * 100.0;
}

std::vector<PartInstance> SaOrchestrator::reorder_instances(
    const std::vector<PartInstance> &source, const State &state) const {
    return materialize_order(source, state.order);
}

PlacementPlan SaOrchestrator::run(
    TaskContext &context,
    const std::vector<PartInstance> &instances,
    NfpCacheManager &cache) {
    const auto startedAt = std::chrono::steady_clock::now();
    if (instances.empty()) return {};

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("sa_orchestrator_starting")},
        {"taskId", common::json_string(context.taskId)},
        {"partCount", common::json_value(instances.size())},
        {"maxExactEvaluations", common::json_value(cfg_.maxExactEvaluations)},
        {"proxyIterations", common::json_value(cfg_.proxyIterations)});

    std::vector<std::vector<PartInstance>> variants;
    variants.push_back(instances);
    auto saVariants = build_sa_order_variants(context, instances, cfg_);
    for (auto &variant : saVariants) {
        const auto duplicate = std::any_of(variants.begin(), variants.end(), [&](const auto &existing) {
            return same_order_variant(existing, variant);
        });
        if (!duplicate) {
            variants.push_back(std::move(variant));
        }
        if (variants.size() >= std::max<std::size_t>(1, cfg_.maxExactEvaluations)) {
            break;
        }
    }

    PlacementPlan bestPlan;
    double bestEnergy = std::numeric_limits<double>::infinity();
    std::size_t evaluated = 0;
    for (const auto &variant : variants) {
        auto candidatePlan = place_parts(context, variant, cache);
        const auto candidateEnergy = energy_of_plan(candidatePlan, context);
        ++evaluated;
        if (candidateEnergy < bestEnergy) {
            bestEnergy = candidateEnergy;
            bestPlan = std::move(candidatePlan);
        }
    }

    const auto totalDuration = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - startedAt).count();

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("sa_orchestrator_completed")},
        {"taskId", common::json_string(context.taskId)},
        {"durationSeconds", common::json_value(totalDuration)},
        {"exactEvaluations", common::json_value(evaluated)},
        {"sheetCount", common::json_value(bestPlan.sheets.size())},
        {"unplacedCount", common::json_value(bestPlan.unplacedInstances.size())});

    return bestPlan;
}

std::vector<std::vector<PartInstance>> build_sa_order_variants(
    const TaskContext &context,
    const std::vector<PartInstance> &instances,
    SaConfig cfg) {
    std::vector<std::vector<PartInstance>> variants;
    if (instances.size() < cfg.minProxyPartCount || cfg.maxSaVariants == 0 || context.sheetSpecs.empty()) {
        return variants;
    }

    std::mt19937 rng(cfg.randomSeed);
    std::uniform_real_distribution<double> acceptance(0.0, 1.0);
    std::vector<std::vector<std::size_t>> seeds;
    seeds.push_back(area_desc_order(instances));
    for (std::size_t restart = 1; restart < std::max<std::size_t>(1, cfg.maxRestarts); ++restart) {
        seeds.push_back(shuffled_order(instances.size(), rng));
    }

    struct RankedOrder {
        std::vector<std::size_t> order;
        ProxyScore score;
    };
    std::vector<RankedOrder> ranked;
    std::size_t proxyEvaluations = 0;

    for (auto currentOrder : seeds) {
        auto currentScore = evaluate_proxy_order(context, instances, currentOrder);
        ++proxyEvaluations;
        auto bestOrder = currentOrder;
        auto bestScore = currentScore;

        double temperature = cfg.initialTemperature;
        std::size_t evaluationsThisRestart = 0;
        while (temperature > cfg.minTemperature && evaluationsThisRestart < cfg.proxyIterations) {
            for (std::size_t iter = 0; iter < cfg.iterationsPerTemp && evaluationsThisRestart < cfg.proxyIterations; ++iter) {
                auto candidateOrder = neighbour_order(currentOrder, rng);
                auto candidateScore = evaluate_proxy_order(context, instances, candidateOrder);
                ++proxyEvaluations;
                ++evaluationsThisRestart;
                const auto delta = candidateScore.energy - currentScore.energy;
                if (delta < 0.0 || acceptance(rng) < std::exp(-delta / std::max(temperature, 1e-9))) {
                    currentOrder = std::move(candidateOrder);
                    currentScore = candidateScore;
                    if (currentScore.energy < bestScore.energy) {
                        bestOrder = currentOrder;
                        bestScore = currentScore;
                    }
                }
            }
            temperature *= cfg.coolingRate;
        }
        ranked.push_back({std::move(bestOrder), bestScore});
    }

    std::stable_sort(ranked.begin(), ranked.end(), [](const RankedOrder &lhs, const RankedOrder &rhs) {
        if (lhs.score.unplacedCount != rhs.score.unplacedCount) {
            return lhs.score.unplacedCount < rhs.score.unplacedCount;
        }
        if (lhs.score.sheetCount != rhs.score.sheetCount) {
            return lhs.score.sheetCount < rhs.score.sheetCount;
        }
        return lhs.score.energy < rhs.score.energy;
    });

    for (const auto &entry : ranked) {
        auto variant = materialize_order(instances, entry.order);
        const auto duplicate = std::any_of(variants.begin(), variants.end(), [&](const auto &existing) {
            return same_order_variant(existing, variant);
        });
        if (!duplicate) {
            variants.push_back(std::move(variant));
        }
        if (variants.size() >= cfg.maxSaVariants) {
            break;
        }
    }

    common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
        {"msg", common::json_string("sa_proxy_order_variants_completed")},
        {"taskId", common::json_string(context.taskId)},
        {"partCount", common::json_value(instances.size())},
        {"proxyEvaluations", common::json_value(proxyEvaluations)},
        {"variantCount", common::json_value(variants.size())});

    return variants;
}

}  // namespace nesting