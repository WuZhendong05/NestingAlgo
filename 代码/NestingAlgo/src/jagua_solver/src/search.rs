use rand::rngs::StdRng;
use rand::seq::SliceRandom;
use rand::Rng;

use crate::constructive::{
    reorder_best_tail_sheet, try_downsize_sheets, try_open_new_sheet, try_place_on_existing_sheets,
    OrderingStrategy, SheetOpenPolicy,
};
use crate::model::{SheetState, SolverContext};
use crate::objective::{evaluate_solution, Solution};
use crate::placement::PlacementObjective;
use crate::protocol::SolverRequest;

#[derive(Clone, Copy)]
pub(crate) struct WorkerProfile {
    pub(crate) name: &'static str,
    pub(crate) ordering: OrderingStrategy,
    pub(crate) sheet_open_policy: SheetOpenPolicy,
    pub(crate) constructive_objectives: [PlacementObjective; 2],
    pub(crate) cross_sheet_prob: f64,
    pub(crate) spec_change_prob: f64,
    pub(crate) ruin_min_frac: f32,
    pub(crate) ruin_max_frac: f32,
}

pub(crate) const PORTFOLIO_PROFILES: [WorkerProfile; 4] = [
    WorkerProfile {
        name: "area-balanced",
        ordering: OrderingStrategy::AreaDesc,
        sheet_open_policy: SheetOpenPolicy::LargestFirst,
        constructive_objectives: [PlacementObjective::MinimizeTrimmedArea, PlacementObjective::CompactX],
        cross_sheet_prob: 0.50,
        spec_change_prob: 0.25,
        ruin_min_frac: 0.20,
        ruin_max_frac: 0.45,
    },
    WorkerProfile {
        name: "grouped-refine",
        ordering: OrderingStrategy::GroupedContourAreaDesc,
        sheet_open_policy: SheetOpenPolicy::BestFitByArea,
        constructive_objectives: [PlacementObjective::CompactX, PlacementObjective::MinimizeTrimmedArea],
        cross_sheet_prob: 0.40,
        spec_change_prob: 0.25,
        ruin_min_frac: 0.15,
        ruin_max_frac: 0.35,
    },
    WorkerProfile {
        name: "maxdim-tail-drain",
        ordering: OrderingStrategy::MaxDimDesc,
        sheet_open_policy: SheetOpenPolicy::SmallestFeasible,
        constructive_objectives: [PlacementObjective::CompactY, PlacementObjective::BottomLeft],
        cross_sheet_prob: 0.75,
        spec_change_prob: 0.28,
        ruin_min_frac: 0.25,
        ruin_max_frac: 0.50,
    },
    WorkerProfile {
        name: "complex-large-ruin",
        ordering: OrderingStrategy::ComplexityDesc,
        sheet_open_policy: SheetOpenPolicy::MixedAdaptive,
        constructive_objectives: [PlacementObjective::BottomLeft, PlacementObjective::MinimizeTrimmedArea],
        cross_sheet_prob: 0.60,
        spec_change_prob: 0.38,
        ruin_min_frac: 0.30,
        ruin_max_frac: 0.60,
    },
];

/// Ruin & Recreate with:
/// - Unbiased multi-spec LNS moves (Split-to-Smaller / Merge-to-Larger) when specs.len() > 1
/// - Targeted tail-sheet draining & cross-sheet repack
/// - Hard per-sheet tool-count bitmask filter on every re-insertion
pub(crate) fn ruin_and_recreate_step(
    base: &Solution,
    ctx: &SolverContext,
    req: &SolverRequest,
    profile: &WorkerProfile,
    rng: &mut StdRng,
) -> Option<Solution> {
    if base.sheets.is_empty() {
        return None;
    }

    let mut candidate = base.clone();
    let tail_idx = candidate.sheets.iter().rposition(|s| !s.entries.is_empty())?;
    let n_tail = candidate.sheets[tail_idx].entries.len();
    if n_tail == 0 {
        return None;
    }

    let mut removed_items: Vec<usize> = Vec::new();
    let objective = match rng.gen_range(0..5) {
        0 | 1 => profile.constructive_objectives[0],
        2 => PlacementObjective::MinimizeTrimmedArea,
        3 => PlacementObjective::CompactX,
        _ => PlacementObjective::BottomLeft,
    };

    let mut allow_open_new = !base.unplaced_items.is_empty();
    let mut open_policy = profile.sheet_open_policy;
    let mut restricted_open_specs: Option<Vec<usize>> = None;
    let mut did_spec_move = false;

    // Strategy 0 (multi-spec only): unbiased Split-to-Smaller / Merge-to-Larger spec-change move
    if ctx.specs.len() > 1 && rng.gen_bool(profile.spec_change_prob) {
        let min_spec_area = ctx.spec_full_areas[ctx.specs_by_area_asc[0]];
        let non_smallest: Vec<(usize, f64)> = candidate
            .sheets
            .iter()
            .enumerate()
            .filter(|(_, s)| !s.entries.is_empty() && ctx.spec_full_areas[s.spec_pos] > min_spec_area + 1e-3)
            .map(|(i, s)| {
                (i, s.part_area(&req.items) / ctx.spec_full_areas[s.spec_pos].max(1.0))
            })
            .collect();

        let can_split = !non_smallest.is_empty();
        let can_merge = candidate.sheets.len() >= 2;
        let do_split = can_split && (!can_merge || rng.gen_bool(0.55));

        if do_split {
            // Split-to-Smaller: tear down one non-smallest sheet and repack using strictly smaller specs
            let mut choices = non_smallest;
            if rng.gen_bool(0.65) {
                choices.sort_by(|a, b| a.1.partial_cmp(&b.1).unwrap_or(std::cmp::Ordering::Equal));
            } else {
                choices.shuffle(rng);
            }
            let target_idx = choices[0].0;
            let removed_sheet = candidate.sheets.remove(target_idx);
            let old_area = ctx.spec_full_areas[removed_sheet.spec_pos];
            for e in removed_sheet.entries {
                removed_items.push(e.item_idx);
            }
            let smaller: Vec<usize> = ctx
                .specs_by_area_asc
                .iter()
                .copied()
                .filter(|&sp| ctx.spec_full_areas[sp] < old_area - 1e-3)
                .collect();
            if !smaller.is_empty() {
                restricted_open_specs = Some(smaller);
            }
            open_policy = if rng.gen_bool(0.50) {
                SheetOpenPolicy::LargestFirst
            } else {
                SheetOpenPolicy::SmallestFeasible
            };
            allow_open_new = true;
            did_spec_move = true;
        } else if can_merge {
            // Merge-to-Larger / Multi-sheet spec rebalance: tear down 2 slack/smaller sheets and repack
            let max_spec_area = ctx.spec_full_areas[*ctx.specs_by_area_asc.last().unwrap()].max(1.0);
            let mut ranked: Vec<(usize, f64, f64)> = candidate
                .sheets
                .iter()
                .enumerate()
                .filter(|(_, s)| !s.entries.is_empty())
                .map(|(i, s)| {
                    let sp_area = ctx.spec_full_areas[s.spec_pos];
                    (i, s.part_area(&req.items) / sp_area.max(1.0), sp_area)
                })
                .collect();
            if rng.gen_bool(0.70) {
                // Bias toward low-utilization or smaller-spec sheets
                ranked.sort_by(|a, b| {
                    (a.1 * 0.7 + (a.2 / max_spec_area) * 0.3)
                        .partial_cmp(&(b.1 * 0.7 + (b.2 / max_spec_area) * 0.3))
                        .unwrap_or(std::cmp::Ordering::Equal)
                });
            } else {
                ranked.shuffle(rng);
            }
            let mut pick: Vec<usize> = ranked.into_iter().take(2).map(|(i, _, _)| i).collect();
            pick.sort_unstable_by(|a, b| b.cmp(a));
            for idx in pick {
                let removed_sheet = candidate.sheets.remove(idx);
                for e in removed_sheet.entries {
                    removed_items.push(e.item_idx);
                }
            }
            open_policy = if rng.gen_bool(0.50) {
                SheetOpenPolicy::LargestFirst
            } else {
                SheetOpenPolicy::BestFitByArea
            };
            allow_open_new = true;
            did_spec_move = true;
        }
    }

    if !did_spec_move {
        // Helper: pick earlier sheets ranked by slack (lowest occupied item area ratio first)
        let pick_slack_earlier_sheets =
            |sheets: &[SheetState], tail_i: usize, max_pick: usize, rng: &mut StdRng| -> Vec<usize> {
                let mut earlier: Vec<(usize, f64)> = (0..tail_i)
                    .filter(|&i| !sheets[i].entries.is_empty())
                    .map(|i| {
                        let sp_area = ctx.spec_full_areas[sheets[i].spec_pos].max(1.0);
                        (i, sheets[i].part_area(&req.items) / sp_area)
                    })
                    .collect();
                if earlier.is_empty() {
                    return vec![];
                }
                if rng.gen_bool(0.70) {
                    earlier.sort_by(|a, b| a.1.partial_cmp(&b.1).unwrap_or(std::cmp::Ordering::Equal));
                } else {
                    earlier.shuffle(rng);
                }
                earlier.into_iter().take(max_pick).map(|(i, _)| i).collect()
            };

        // Strategy A (multi-sheet): targeted tail-sheet draining & cross-sheet repack
        if candidate.sheets.len() > 1 && rng.gen_bool(profile.cross_sheet_prob) {
            let small_tail = n_tail <= 14;
            let num_donors = if small_tail && tail_idx >= 2 && rng.gen_bool(0.45) {
                2
            } else {
                1
            };
            let donors = pick_slack_earlier_sheets(&candidate.sheets, tail_idx, num_donors, rng);

            for donor_idx in donors {
                let n_earlier = candidate.sheets[donor_idx].entries.len();
                if n_earlier == 0 {
                    continue;
                }
                let frac = rng.gen_range(profile.ruin_min_frac..=profile.ruin_max_frac.min(0.45));
                let cap = if num_donors == 2 { 8 } else { 12 };
                let remove_cnt = ((n_earlier as f32 * frac).ceil() as usize).clamp(1, n_earlier.min(cap));
                for _ in 0..remove_cnt {
                    let idx = rng.gen_range(0..candidate.sheets[donor_idx].entries.len());
                    removed_items.push(
                        candidate.sheets[donor_idx]
                            .remove_entry_at(idx, &ctx.item_tool_masks)
                            .item_idx,
                    );
                }
            }

            // Pull all tail items if tail is small (aiming for sheet elimination), else pull a sizable batch
            let tail_pull = if small_tail {
                n_tail
            } else {
                (n_tail / 2).max(2).min(12)
            };
            for _ in 0..tail_pull {
                if candidate.sheets[tail_idx].entries.is_empty() {
                    break;
                }
                let idx = rng.gen_range(0..candidate.sheets[tail_idx].entries.len());
                removed_items.push(
                    candidate.sheets[tail_idx]
                        .remove_entry_at(idx, &ctx.item_tool_masks)
                        .item_idx,
                );
            }
        } else {
            // Strategy B: Ruin the boundary-defining items (rightmost/topmost) on the tail sheet + neighbors
            let sheet = &mut candidate.sheets[tail_idx];
            let mut indices: Vec<usize> = (0..sheet.entries.len()).collect();
            if rng.gen_bool(0.5) {
                indices.sort_by(|&a, &b| {
                    sheet.entries[b]
                        .bbox_max_x
                        .partial_cmp(&sheet.entries[a].bbox_max_x)
                        .unwrap_or(std::cmp::Ordering::Equal)
                });
            } else {
                indices.sort_by(|&a, &b| {
                    sheet.entries[b]
                        .bbox_max_y
                        .partial_cmp(&sheet.entries[a].bbox_max_y)
                        .unwrap_or(std::cmp::Ordering::Equal)
                });
            }
            let frac = rng.gen_range(profile.ruin_min_frac..=profile.ruin_max_frac);
            let k_remove = ((n_tail as f32 * frac).ceil() as usize).clamp(2, n_tail);
            let mut to_remove: Vec<usize> = indices.into_iter().take(k_remove).collect();
            to_remove.sort_unstable_by(|a, b| b.cmp(a));
            for idx in to_remove {
                if idx < sheet.entries.len() {
                    removed_items.push(sheet.remove_entry_at(idx, &ctx.item_tool_masks).item_idx);
                }
            }
        }
    }

    // Also include any currently unplaced items
    removed_items.append(&mut candidate.unplaced_items);

    // Order removed items: mostly area-descending with local swaps so big parts claim tight spots first
    if rng.gen_bool(0.70) {
        removed_items.sort_by(|&a, &b| {
            req.items[b]
                .outer_area
                .partial_cmp(&req.items[a].outer_area)
                .unwrap_or(std::cmp::Ordering::Equal)
        });
        let swaps = (removed_items.len() / 4).max(1);
        for _ in 0..swaps {
            if removed_items.len() >= 2 {
                let i = rng.gen_range(0..removed_items.len());
                let j = rng.gen_range(0..removed_items.len());
                removed_items.swap(i, j);
            }
        }
    } else {
        removed_items.shuffle(rng);
    }

    let mut remaining_area: f64 = removed_items.iter().map(|&idx| req.items[idx].outer_area).sum();

    // Re-insert into existing sheets first (strictly respecting item-spec fit + 24-tool hard limit)
    for item_idx in removed_items {
        let mut placed =
            try_place_on_existing_sheets(&mut candidate.sheets, ctx, item_idx, objective, rng, false);

        if !placed && allow_open_new {
            placed = try_open_new_sheet(
                &mut candidate.sheets,
                ctx,
                open_policy,
                item_idx,
                remaining_area,
                objective,
                rng,
                false,
                restricted_open_specs.as_deref(),
            );
        }

        if placed {
            remaining_area = (remaining_area - req.items[item_idx].outer_area).max(0.0);
        } else {
            // Hard short-circuit: when base solution is already complete and opening a new sheet is forbidden,
            // the very first unplaceable item immediately invalidates this candidate.
            if !allow_open_new && base.unplaced_items.is_empty() {
                return None;
            }
            candidate.unplaced_items.push(item_idx);
        }
    }

    candidate.sheets.retain(|s| !s.entries.is_empty());
    reorder_best_tail_sheet(&mut candidate.sheets, ctx, req);
    let (obj, trimmed_area) = evaluate_solution(&candidate.sheets, &ctx.specs, req);
    candidate.objective = obj;
    candidate.estimated_trimmed_area = trimmed_area;
    if did_spec_move && candidate.unplaced_items.is_empty() {
        try_downsize_sheets(&mut candidate, ctx, req, rng);
    }
    Some(candidate)
}
