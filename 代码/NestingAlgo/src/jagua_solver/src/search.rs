use rand::rngs::StdRng;
use rand::seq::SliceRandom;
use rand::Rng;

use crate::constructive::{
    reorder_best_tail_sheet, try_downsize_sheets, try_open_new_sheet, try_place_on_existing_sheets,
    try_place_on_preferred_sheets, OrderingStrategy, SheetOpenPolicy, SheetScanOrder,
};
use crate::model::{SheetState, SolverContext};
use crate::objective::{evaluate_solution, Phase2Guard, Solution};
use crate::placement::{find_best_placement_on_sheet, PlacementObjective};
use crate::protocol::SolverRequest;

#[derive(Clone, Copy)]
pub(crate) struct WorkerProfile {
    pub(crate) name: &'static str,
    pub(crate) ordering: OrderingStrategy,
    pub(crate) sheet_open_policy: SheetOpenPolicy,
    pub(crate) scan_order: SheetScanOrder,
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
        scan_order: SheetScanOrder::Sequential,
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
        scan_order: SheetScanOrder::OrderAffinityFirst,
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
        scan_order: SheetScanOrder::Sequential,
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
        scan_order: SheetScanOrder::OrderAffinityFirst,
        constructive_objectives: [PlacementObjective::BottomLeft, PlacementObjective::MinimizeTrimmedArea],
        cross_sheet_prob: 0.60,
        spec_change_prob: 0.38,
        ruin_min_frac: 0.30,
        ruin_max_frac: 0.60,
    },
];

/// Ruin boundary-defining items (rightmost or topmost) on a single sheet and return their item indices.
fn ruin_tail_boundary_items(
    sheet: &mut SheetState,
    frac: f32,
    ctx: &SolverContext,
    rng: &mut StdRng,
) -> Vec<usize> {
    let n_entries = sheet.entries.len();
    if n_entries == 0 {
        return Vec::new();
    }
    let mut indices: Vec<usize> = (0..n_entries).collect();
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
    let k_remove = ((n_entries as f32 * frac).ceil() as usize).clamp(2.min(n_entries), n_entries);
    let mut to_remove: Vec<usize> = indices.into_iter().take(k_remove).collect();
    to_remove.sort_unstable_by(|a, b| b.cmp(a));
    let mut removed = Vec::with_capacity(to_remove.len());
    for idx in to_remove {
        if idx < sheet.entries.len() {
            removed.push(sheet.remove_entry_at(idx, &ctx.item_tool_masks).item_idx);
        }
    }
    removed
}

/// Ruin & Recreate with:
/// - Unbiased multi-spec LNS moves (Split-to-Smaller / Merge-to-Larger) when specs.len() > 1
/// - Targeted tail-sheet draining & cross-sheet repack
/// - Hard per-sheet tool-count bitmask filter on every re-insertion
pub(crate) fn ruin_and_recreate_step(
    base: &Solution,
    ctx: &SolverContext,
    req: &SolverRequest,
    profile: &WorkerProfile,
    scan_order: SheetScanOrder,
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
            let frac = rng.gen_range(profile.ruin_min_frac..=profile.ruin_max_frac);
            removed_items.extend(ruin_tail_boundary_items(
                &mut candidate.sheets[tail_idx],
                frac,
                ctx,
                rng,
            ));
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
        let mut placed = try_place_on_existing_sheets(
            &mut candidate.sheets,
            ctx,
            item_idx,
            objective,
            rng,
            false,
            scan_order,
        );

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
    let (obj, spread, trimmed_area) = evaluate_solution(&candidate.sheets, ctx, req);
    candidate.objective = obj;
    candidate.spread = spread;
    candidate.estimated_trimmed_area = trimmed_area;
    if did_spec_move && candidate.unplaced_items.is_empty() {
        try_downsize_sheets(&mut candidate, ctx, req, rng);
    }
    Some(candidate)
}

/// Try inserting `item_idx` strictly into one target sheet (no fallback to other sheets).
fn try_place_on_single_sheet(
    sheet: &mut SheetState,
    ctx: &SolverContext,
    item_idx: usize,
    objective: PlacementObjective,
    rng: &mut StdRng,
) -> bool {
    if !ctx.item_fits_spec[sheet.spec_pos][item_idx] || !sheet.can_accept_tools(item_idx, ctx) {
        return false;
    }
    let spec = &ctx.specs[sheet.spec_pos];
    if let Some((rot_idx, d_transf, _)) =
        find_best_placement_on_sheet(sheet, spec, item_idx, objective, rng, false)
    {
        let rm = &spec.rot_meta[item_idx][rot_idx];
        sheet.add_entry(
            &spec.items[item_idx],
            item_idx,
            rot_idx,
            d_transf,
            rm,
            &ctx.item_tool_masks[item_idx],
        );
        return true;
    }
    false
}

/// Remove all entries with `item_idx` from `sheet` and return how many were removed.
fn remove_all_of_item(sheet: &mut SheetState, item_idx: usize, ctx: &SolverContext) -> usize {
    let mut removed = 0usize;
    let mut i = 0usize;
    while i < sheet.entries.len() {
        if sheet.entries[i].item_idx == item_idx {
            sheet.remove_entry_at(i, &ctx.item_tool_masks);
            removed += 1;
        } else {
            i += 1;
        }
    }
    removed
}

type DispersedOrder = (usize, usize, Vec<(usize, usize)>);

fn collect_dispersed_single_orders(sheets: &[SheetState], ctx: &SolverContext) -> Vec<DispersedOrder> {
    let mut dispersed = Vec::new();
    for (item_idx, info) in ctx.item_order_info.iter().enumerate() {
        if !info.is_single_morder() || info.total_qty <= 1 {
            continue;
        }
        let mut sheet_list: Vec<(usize, usize)> = Vec::new();
        for (si, s) in sheets.iter().enumerate() {
            let c = s.item_count(item_idx);
            if c > 0 {
                sheet_list.push((si, c));
            }
        }
        let lb = info.single_morder_lb();
        if sheet_list.len() > lb {
            dispersed.push((item_idx, sheet_list.len() - lb, sheet_list));
        }
    }
    dispersed
}

fn finalize_phase2_candidate(
    mut candidate: Solution,
    ctx: &SolverContext,
    req: &SolverRequest,
    guard: &Phase2Guard,
) -> Option<Solution> {
    candidate.sheets.retain(|s| !s.entries.is_empty());
    reorder_best_tail_sheet(&mut candidate.sheets, ctx, req);
    let (obj, spread, trimmed_area) = evaluate_solution(&candidate.sheets, ctx, req);
    candidate.objective = obj;
    candidate.spread = spread;
    candidate.estimated_trimmed_area = trimmed_area;
    if guard.allows(&candidate) {
        Some(candidate)
    } else {
        None
    }
}

/// Fast deterministic opening sweep (< 5ms): try zero-displacement direct migration of small orphan tails
/// (1-2 pieces on a donor sheet) straight into their order's home sheet before random LNS starts.
pub(crate) fn deterministic_consolidate_sweep(
    base: &Solution,
    ctx: &SolverContext,
    req: &SolverRequest,
    guard: &Phase2Guard,
    rng: &mut StdRng,
) -> Solution {
    let mut best = base.clone();
    if best.sheets.len() <= 1 || !best.unplaced_items.is_empty() {
        return best;
    }

    for _pass in 0..2 {
        let mut improved_pass = false;
        let dispersed = collect_dispersed_single_orders(&best.sheets, ctx);
        for (target_item, _, mut sheet_list) in dispersed {
            if sheet_list.len() < 2 {
                continue;
            }
            // Sort ascending by count: try moving smallest orphan sheets into largest home sheet
            sheet_list.sort_by_key(|&(si, c)| (c, si));
            let home_sheet = sheet_list.last().unwrap().0;
            for &(donor_sheet, donor_cnt) in sheet_list.iter().take(sheet_list.len() - 1) {
                if donor_cnt > 2 {
                    continue;
                }
                let mut cand = best.clone();
                let pulled = remove_all_of_item(&mut cand.sheets[donor_sheet], target_item, ctx);
                let mut all_fit = pulled > 0;
                for _ in 0..pulled {
                    if !try_place_on_single_sheet(
                        &mut cand.sheets[home_sheet],
                        ctx,
                        target_item,
                        PlacementObjective::MinimizeTrimmedArea,
                        rng,
                    ) {
                        all_fit = false;
                        break;
                    }
                }
                if all_fit {
                    if let Some(eval_cand) = finalize_phase2_candidate(cand, ctx, req, guard) {
                        if eval_cand.is_better_phase2(&best, guard) {
                            best = eval_cand;
                            improved_pass = true;
                            break; // sheet indices may have shifted after tail reorder
                        }
                    }
                }
            }
            if improved_pass {
                break;
            }
        }
        if !improved_pass {
            break;
        }
    }
    best
}

/// Move 1: Targeted single-order consolidation with spatial-cluster displacement on `home_sheet`.
fn move_single_order_consolidate(
    base: &Solution,
    dispersed: &[DispersedOrder],
    ctx: &SolverContext,
    req: &SolverRequest,
    objective: PlacementObjective,
    guard: &Phase2Guard,
    rng: &mut StdRng,
) -> Option<Solution> {
    let total_w: usize = dispersed.iter().map(|d| d.1).sum();
    let mut pick_w = rng.gen_range(0..total_w.max(1));
    let mut chosen_idx = 0usize;
    for (i, d) in dispersed.iter().enumerate() {
        if pick_w < d.1 {
            chosen_idx = i;
            break;
        }
        pick_w -= d.1;
    }
    let (target_item, _, ref sheet_list) = dispersed[chosen_idx];
    if sheet_list.len() < 2 {
        return None;
    }

    let mut candidate = base.clone();

    // Choose home sheet: 80% highest count (tie-break: lowest utilization), 20% random participating sheet
    let home_sheet = if rng.gen_bool(0.80) {
        sheet_list
            .iter()
            .max_by(|&&(sa, ca), &&(sb, cb)| {
                let ua = candidate.sheets[sa].part_area(&req.items)
                    / ctx.spec_full_areas[candidate.sheets[sa].spec_pos].max(1.0);
                let ub = candidate.sheets[sb].part_area(&req.items)
                    / ctx.spec_full_areas[candidate.sheets[sb].spec_pos].max(1.0);
                ca.cmp(&cb)
                    .then_with(|| ub.partial_cmp(&ua).unwrap_or(std::cmp::Ordering::Equal))
            })
            .map(|&(s, _)| s)?
    } else {
        sheet_list[rng.gen_range(0..sheet_list.len())].0
    };

    let mut donors: Vec<(usize, usize)> = sheet_list
        .iter()
        .copied()
        .filter(|&(s, _)| s != home_sheet)
        .collect();
    if donors.is_empty() {
        return None;
    }

    let chosen_donors: Vec<usize> = if donors.len() >= 2 && rng.gen_bool(0.60) {
        if rng.gen_bool(0.75) {
            donors.sort_by_key(|&(_, c)| c);
            vec![donors[0].0]
        } else {
            vec![donors[rng.gen_range(0..donors.len())].0]
        }
    } else {
        donors.into_iter().map(|(s, _)| s).collect()
    };

    let mut pulled_count = 0usize;
    for &ds in &chosen_donors {
        pulled_count += remove_all_of_item(&mut candidate.sheets[ds], target_item, ctx);
    }
    if pulled_count == 0 {
        return None;
    }

    // Step A: try direct zero-displacement placement STRICTLY into home_sheet first
    let mut remaining_target = 0usize;
    for _ in 0..pulled_count {
        if !try_place_on_single_sheet(
            &mut candidate.sheets[home_sheet],
            ctx,
            target_item,
            objective,
            rng,
        ) {
            remaining_target += 1;
        }
    }

    // Step B: spatial-cluster displacement around a low-risk anchor item on home_sheet
    if remaining_target > 0 {
        let need_area = (remaining_target as f64) * req.items[target_item].outer_area.max(1.0);
        // (tier, score, entry_idx, cx, cy)
        let mut home_cands: Vec<(u8, f64, usize, f32, f32)> = Vec::new();
        for (ei, e) in candidate.sheets[home_sheet].entries.iter().enumerate() {
            if e.item_idx == target_item {
                continue;
            }
            let info = &ctx.item_order_info[e.item_idx];
            let on_donor = chosen_donors
                .iter()
                .any(|&ds| candidate.sheets[ds].item_count(e.item_idx) > 0);
            let tier = if info.is_singleton() {
                0u8
            } else if on_donor {
                1u8
            } else {
                2u8
            };
            let area = req.items[e.item_idx].outer_area.max(1.0);
            let jitter = rng.gen_range(0.70f64..=1.30f64);
            let score = (area - need_area).abs() * jitter;
            let cx = 0.5 * (e.bbox_min_x + e.bbox_max_x);
            let cy = 0.5 * (e.bbox_min_y + e.bbox_max_y);
            home_cands.push((tier, score, ei, cx, cy));
        }
        if home_cands.is_empty() {
            return None;
        }

        // Pick anchor entry (prefer Tier 0 singleton / Tier 1 on-donor with matching area)
        home_cands.sort_by(|a, b| {
            a.0.cmp(&b.0)
                .then_with(|| a.1.partial_cmp(&b.1).unwrap_or(std::cmp::Ordering::Equal))
        });
        let anchor_pick = rng.gen_range(0..home_cands.len().min(3));
        let (_, _, anchor_ei, anchor_cx, anchor_cy) = home_cands.remove(anchor_pick);

        // Sort remaining candidates by spatial proximity to anchor (carves out one contiguous pocket!)
        // with gentle tier bias so nearby singletons/on-donor items are preferred.
        home_cands.sort_by(|a, b| {
            let da = ((a.3 - anchor_cx).hypot(a.4 - anchor_cy) as f64) + (a.0 as f64) * 35.0;
            let db = ((b.3 - anchor_cx).hypot(b.4 - anchor_cy) as f64) + (b.0 as f64) * 35.0;
            da.partial_cmp(&db).unwrap_or(std::cmp::Ordering::Equal)
        });

        let area_factor = rng.gen_range(1.25f64..=2.25f64);
        let target_free_area = need_area * area_factor;
        let mut remove_indices: Vec<usize> = vec![anchor_ei];
        let mut freed_area = req.items[candidate.sheets[home_sheet].entries[anchor_ei].item_idx]
            .outer_area
            .max(1.0);
        for (_, _, ei, _, _) in home_cands {
            if (freed_area >= target_free_area && remove_indices.len() >= remaining_target)
                || remove_indices.len() >= 12
            {
                break;
            }
            let it_idx = candidate.sheets[home_sheet].entries[ei].item_idx;
            remove_indices.push(ei);
            freed_area += req.items[it_idx].outer_area.max(1.0);
        }

        remove_indices.sort_unstable_by(|a, b| b.cmp(a));
        let mut displaced_items: Vec<usize> = Vec::with_capacity(remove_indices.len());
        for ei in remove_indices {
            if ei < candidate.sheets[home_sheet].entries.len() {
                displaced_items.push(
                    candidate.sheets[home_sheet]
                        .remove_entry_at(ei, &ctx.item_tool_masks)
                        .item_idx,
                );
            }
        }

        // Re-insert remaining target_item STRICTLY into home_sheet
        for _ in 0..remaining_target {
            if !try_place_on_single_sheet(
                &mut candidate.sheets[home_sheet],
                ctx,
                target_item,
                objective,
                rng,
            ) {
                return None;
            }
        }

        // Re-insert displaced items (area descending; singletons try donors first, multi-qty use OrderAffinityFirst)
        displaced_items.sort_by(|&a, &b| {
            req.items[b]
                .outer_area
                .partial_cmp(&req.items[a].outer_area)
                .unwrap_or(std::cmp::Ordering::Equal)
        });
        for d_item in displaced_items {
            let ok = if ctx.item_order_info[d_item].is_singleton() {
                try_place_on_preferred_sheets(
                    &mut candidate.sheets,
                    ctx,
                    d_item,
                    objective,
                    rng,
                    false,
                    &chosen_donors,
                    SheetScanOrder::Sequential,
                )
            } else {
                try_place_on_existing_sheets(
                    &mut candidate.sheets,
                    ctx,
                    d_item,
                    objective,
                    rng,
                    false,
                    SheetScanOrder::OrderAffinityFirst,
                )
            };
            if !ok {
                return None;
            }
        }
    }

    finalize_phase2_candidate(candidate, ctx, req, guard)
}

/// Move 2: Two-sheet split-order repack (pulls split orders + singletons from a pair of sheets and re-inserts grouped).
fn move_two_sheet_repack(
    base: &Solution,
    dispersed: &[DispersedOrder],
    ctx: &SolverContext,
    req: &SolverRequest,
    objective: PlacementObjective,
    guard: &Phase2Guard,
    rng: &mut StdRng,
) -> Option<Solution> {
    let mut sheet_set: Vec<usize> = Vec::new();
    for (_, _, sl) in dispersed {
        for &(si, _) in sl {
            if !sheet_set.contains(&si) {
                sheet_set.push(si);
            }
        }
    }
    if sheet_set.len() < 2 {
        return None;
    }

    let (sa, sb) = if rng.gen_bool(0.75) {
        let pick = rng.gen_range(0..dispersed.len());
        let sl = &dispersed[pick].2;
        let i1 = rng.gen_range(0..sl.len());
        let mut i2 = rng.gen_range(0..sl.len() - 1);
        if i2 >= i1 {
            i2 += 1;
        }
        (sl[i1].0, sl[i2].0)
    } else {
        let i1 = rng.gen_range(0..sheet_set.len());
        let mut i2 = rng.gen_range(0..sheet_set.len() - 1);
        if i2 >= i1 {
            i2 += 1;
        }
        (sheet_set[i1], sheet_set[i2])
    };

    let mut candidate = base.clone();
    let mut removed_items: Vec<usize> = Vec::new();
    let mut involved_orders: Vec<usize> = dispersed
        .iter()
        .filter(|(_, _, sl)| sl.iter().any(|&(s, _)| s == sa || s == sb))
        .map(|(idx, _, _)| *idx)
        .collect();
    involved_orders.shuffle(rng);
    let take_orders = involved_orders.len().min(rng.gen_range(1..=3));
    for &o_item in involved_orders.iter().take(take_orders) {
        let c1 = remove_all_of_item(&mut candidate.sheets[sa], o_item, ctx);
        let c2 = remove_all_of_item(&mut candidate.sheets[sb], o_item, ctx);
        for _ in 0..(c1 + c2) {
            removed_items.push(o_item);
        }
    }

    for &si in &[sa, sb] {
        let cap = rng.gen_range(2..=5).min(candidate.sheets[si].entries.len());
        for _ in 0..cap {
            if candidate.sheets[si].entries.is_empty() {
                break;
            }
            let pick_ei = candidate.sheets[si]
                .entries
                .iter()
                .enumerate()
                .filter(|(_, e)| ctx.item_order_info[e.item_idx].is_singleton())
                .map(|(ei, _)| ei)
                .next()
                .unwrap_or_else(|| rng.gen_range(0..candidate.sheets[si].entries.len()));
            removed_items.push(
                candidate.sheets[si]
                    .remove_entry_at(pick_ei, &ctx.item_tool_masks)
                    .item_idx,
            );
        }
    }

    let mut counts: std::collections::HashMap<usize, usize> = std::collections::HashMap::new();
    for &it in &removed_items {
        *counts.entry(it).or_insert(0) += 1;
    }
    let mut groups_sorted: Vec<(usize, usize)> = counts.into_iter().collect();
    groups_sorted.sort_by(|&(ia, ca), &(ib, cb)| {
        let sa_flag = ctx.item_order_info[ia].is_singleton();
        let sb_flag = ctx.item_order_info[ib].is_singleton();
        sa_flag.cmp(&sb_flag).then_with(|| {
            let ga = (ca as f64) * req.items[ia].outer_area;
            let gb = (cb as f64) * req.items[ib].outer_area;
            gb.partial_cmp(&ga).unwrap_or(std::cmp::Ordering::Equal)
        })
    });

    let pair_pref = if rng.gen_bool(0.5) { [sa, sb] } else { [sb, sa] };
    for (it_idx, cnt) in groups_sorted {
        for _ in 0..cnt {
            let ok = if ctx.item_order_info[it_idx].is_singleton() {
                try_place_on_preferred_sheets(
                    &mut candidate.sheets,
                    ctx,
                    it_idx,
                    objective,
                    rng,
                    false,
                    &pair_pref,
                    SheetScanOrder::Sequential,
                )
            } else {
                try_place_on_existing_sheets(
                    &mut candidate.sheets,
                    ctx,
                    it_idx,
                    objective,
                    rng,
                    false,
                    SheetScanOrder::OrderAffinityFirst,
                )
            };
            if !ok {
                return None;
            }
        }
    }

    finalize_phase2_candidate(candidate, ctx, req, guard)
}

/// Move 3: Tail-sheet boundary ruin inside Phase 2 guard to reclaim billed area without re-scattering orders.
fn move_tail_reclaim(
    base: &Solution,
    ctx: &SolverContext,
    req: &SolverRequest,
    objective: PlacementObjective,
    guard: &Phase2Guard,
    rng: &mut StdRng,
) -> Option<Solution> {
    let mut candidate = base.clone();
    let tail_idx = candidate.sheets.iter().rposition(|s| !s.entries.is_empty())?;
    let frac = rng.gen_range(0.20f32..=0.50f32);
    let mut removed_items = ruin_tail_boundary_items(&mut candidate.sheets[tail_idx], frac, ctx, rng);
    if removed_items.is_empty() {
        return None;
    }
    removed_items.sort_by(|&a, &b| {
        req.items[b]
            .outer_area
            .partial_cmp(&req.items[a].outer_area)
            .unwrap_or(std::cmp::Ordering::Equal)
    });
    for item_idx in removed_items {
        if !try_place_on_existing_sheets(
            &mut candidate.sheets,
            ctx,
            item_idx,
            objective,
            rng,
            false,
            SheetScanOrder::OrderAffinityFirst,
        ) {
            return None;
        }
    }
    finalize_phase2_candidate(candidate, ctx, req, guard)
}

/// Phase 2 LNS step under hard epsilon-constraint guard (`sheet_count <= N*`, `billed_area <= A*(1+eps)`).
pub(crate) fn phase2_consolidation_step(
    base: &Solution,
    ctx: &SolverContext,
    req: &SolverRequest,
    guard: &Phase2Guard,
    rng: &mut StdRng,
) -> Option<Solution> {
    if base.sheets.len() <= 1 || !base.unplaced_items.is_empty() {
        return None;
    }
    let dispersed = collect_dispersed_single_orders(&base.sheets, ctx);
    let objective = match rng.gen_range(0..4) {
        0 => PlacementObjective::MinimizeTrimmedArea,
        1 => PlacementObjective::CompactX,
        2 => PlacementObjective::CompactY,
        _ => PlacementObjective::BottomLeft,
    };

    if dispersed.is_empty() || rng.gen_bool(0.20) {
        move_tail_reclaim(base, ctx, req, objective, guard, rng)
    } else if rng.gen_bool(0.65) {
        move_single_order_consolidate(base, &dispersed, ctx, req, objective, guard, rng)
    } else {
        move_two_sheet_repack(base, &dispersed, ctx, req, objective, guard, rng)
    }
}
