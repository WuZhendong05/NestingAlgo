use rand::rngs::StdRng;
use rand::seq::SliceRandom;
use rand::Rng;

use crate::model::{SheetState, SolverContext};
use crate::objective::{estimate_tail_trimmed_area, evaluate_solution, sheet_origin_envelope, Solution};
use crate::placement::{find_best_placement_on_sheet, PlacementObjective};
use crate::protocol::{ItemInput, SolverRequest};

#[derive(Clone, Copy)]
pub(crate) enum SheetOpenPolicy {
    LargestFirst,
    BestFitByArea,
    SmallestFeasible,
    MixedAdaptive,
}

#[derive(Clone, Copy)]
pub(crate) enum OrderingStrategy {
    AreaDesc,
    GroupedContourAreaDesc,
    MaxDimDesc,
    ComplexityDesc,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum SheetScanOrder {
    Sequential,
    OrderAffinityFirst,
}

/// Move the best candidate tail sheet to the last position so tail trimming and
/// tail-sheet emptying target the most advantageous sheet.
pub(crate) fn reorder_best_tail_sheet(sheets: &mut Vec<SheetState>, ctx: &SolverContext, req: &SolverRequest) {
    if sheets.len() <= 1 {
        return;
    }
    let mut best_tail_idx = sheets.len() - 1;
    let mut best_key: Option<(i64, i64, i64, i64)> = None;
    for (idx, s) in sheets.iter().enumerate() {
        let spec = &ctx.specs[s.spec_pos];
        let full_area = ctx.spec_full_areas[s.spec_pos];
        let trim_saving = if req.trimming == 1 {
            (full_area - estimate_tail_trimmed_area(s, spec, req)).max(0.0)
        } else {
            0.0
        };
        let tail_env = sheet_origin_envelope(s, spec);
        let part_area = s.part_area(&req.items);
        let key = if req.trimming == 1 {
            // Maximize trim_saving, then minimize tail_env, part_area, and full_area
            (
                -(trim_saving.round() as i64),
                tail_env.round() as i64,
                part_area.round() as i64,
                full_area.round() as i64,
            )
        } else {
            // Trimming disabled: prioritize emptying the smallest-part-area sheet
            (
                0i64,
                part_area.round() as i64,
                tail_env.round() as i64,
                full_area.round() as i64,
            )
        };
        if best_key.map_or(true, |bk| key < bk) {
            best_key = Some(key);
            best_tail_idx = idx;
        }
    }
    if best_tail_idx != sheets.len() - 1 {
        let tail = sheets.remove(best_tail_idx);
        sheets.push(tail);
    }
}

/// Choose candidate spec order for opening a new sheet (zero-overhead fast path when 1 spec).
pub(crate) fn choose_open_spec_order(
    ctx: &SolverContext,
    policy: SheetOpenPolicy,
    item_idx: usize,
    remaining_area: f64,
    rng: &mut StdRng,
    restricted_specs: Option<&[usize]>,
) -> Vec<usize> {
    let mut feasible: Vec<usize> = match restricted_specs {
        Some(allowed) => allowed
            .iter()
            .copied()
            .filter(|&sp| ctx.item_fits_spec[sp][item_idx])
            .collect(),
        None => ctx
            .specs_by_area_asc
            .iter()
            .copied()
            .filter(|&sp| ctx.item_fits_spec[sp][item_idx])
            .collect(),
    };

    if feasible.is_empty() && restricted_specs.is_some() {
        // Fallback to any geometrically compatible spec if item is too large for restricted set
        feasible = ctx
            .specs_by_area_asc
            .iter()
            .copied()
            .filter(|&sp| ctx.item_fits_spec[sp][item_idx])
            .collect();
    }

    if feasible.len() <= 1 {
        return feasible;
    }

    // Ensure ascending order before applying policy
    feasible.sort_by(|&a, &b| {
        ctx.spec_full_areas[a]
            .partial_cmp(&ctx.spec_full_areas[b])
            .unwrap_or(std::cmp::Ordering::Equal)
    });

    let effective_policy = match policy {
        SheetOpenPolicy::MixedAdaptive => {
            let r: f64 = rng.gen();
            if r < 0.40 {
                SheetOpenPolicy::BestFitByArea
            } else if r < 0.75 {
                SheetOpenPolicy::SmallestFeasible
            } else {
                SheetOpenPolicy::MixedAdaptive
            }
        }
        other => other,
    };

    match effective_policy {
        SheetOpenPolicy::LargestFirst => {
            feasible.reverse();
            feasible
        }
        SheetOpenPolicy::SmallestFeasible => feasible,
        SheetOpenPolicy::BestFitByArea => {
            let target_area = (remaining_area / 0.52).max(1.0);
            if let Some(pos) = feasible.iter().position(|&sp| ctx.spec_full_areas[sp] >= target_area) {
                let chosen = feasible.remove(pos);
                let mut ordered = Vec::with_capacity(feasible.len() + 1);
                ordered.push(chosen);
                // Fallback: try larger specs next, then smaller
                for &sp in feasible.iter().skip(pos) {
                    ordered.push(sp);
                }
                for &sp in feasible.iter().take(pos).rev() {
                    ordered.push(sp);
                }
                ordered
            } else {
                feasible.reverse();
                feasible
            }
        }
        SheetOpenPolicy::MixedAdaptive => {
            feasible.shuffle(rng);
            feasible
        }
    }
}

/// Try inserting `item_idx` into existing sheets in an explicit priority sheet order first,
/// followed by remaining sheets according to `scan_order`.
#[allow(clippy::too_many_arguments)]
pub(crate) fn try_place_on_preferred_sheets(
    sheets: &mut [SheetState],
    ctx: &SolverContext,
    item_idx: usize,
    objective: PlacementObjective,
    rng: &mut StdRng,
    thorough: bool,
    preferred_sheets: &[usize],
    scan_order: SheetScanOrder,
) -> bool {
    let n = sheets.len();
    if n == 0 {
        return false;
    }

    let mut order: Vec<usize> = Vec::with_capacity(n);
    let mut visited = vec![false; n];
    for &si in preferred_sheets {
        if si < n && !visited[si] {
            visited[si] = true;
            order.push(si);
        }
    }

    match scan_order {
        SheetScanOrder::Sequential => {
            for (si, &seen) in visited.iter().enumerate() {
                if !seen {
                    order.push(si);
                }
            }
        }
        SheetScanOrder::OrderAffinityFirst => {
            let mut same_order: Vec<(usize, usize)> = Vec::new();
            let mut others: Vec<usize> = Vec::new();
            for (si, &seen) in visited.iter().enumerate() {
                if seen {
                    continue;
                }
                let cnt = sheets[si].item_count(item_idx);
                if cnt > 0 {
                    same_order.push((si, cnt));
                } else {
                    others.push(si);
                }
            }
            same_order.sort_by(|a, b| b.1.cmp(&a.1).then_with(|| a.0.cmp(&b.0)));
            for (si, _) in same_order {
                order.push(si);
            }
            order.extend(others);
        }
    }

    for si in order {
        let sheet = &mut sheets[si];
        if !ctx.item_fits_spec[sheet.spec_pos][item_idx] || !sheet.can_accept_tools(item_idx, ctx) {
            continue;
        }
        let spec = &ctx.specs[sheet.spec_pos];
        if let Some((rot_idx, d_transf, _)) =
            find_best_placement_on_sheet(sheet, spec, item_idx, objective, rng, thorough)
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
    }
    false
}

/// Try inserting `item_idx` into existing sheets (strictly respecting geometry fit + 24-tool limit).
pub(crate) fn try_place_on_existing_sheets(
    sheets: &mut [SheetState],
    ctx: &SolverContext,
    item_idx: usize,
    objective: PlacementObjective,
    rng: &mut StdRng,
    thorough: bool,
    scan_order: SheetScanOrder,
) -> bool {
    try_place_on_preferred_sheets(sheets, ctx, item_idx, objective, rng, thorough, &[], scan_order)
}

/// Try opening a new sheet for `item_idx` according to `open_policy` and optional restricted specs.
#[allow(clippy::too_many_arguments)]
pub(crate) fn try_open_new_sheet(
    sheets: &mut Vec<SheetState>,
    ctx: &SolverContext,
    open_policy: SheetOpenPolicy,
    item_idx: usize,
    remaining_area: f64,
    objective: PlacementObjective,
    rng: &mut StdRng,
    thorough: bool,
    restricted_specs: Option<&[usize]>,
) -> bool {
    let try_specs = choose_open_spec_order(ctx, open_policy, item_idx, remaining_area, rng, restricted_specs);
    for sp in try_specs {
        let spec = &ctx.specs[sp];
        let mut new_sheet = SheetState::new(sp, spec.container.clone(), ctx.item_order_info.len());
        if !new_sheet.can_accept_tools(item_idx, ctx) {
            continue;
        }
        if let Some((rot_idx, d_transf, _)) =
            find_best_placement_on_sheet(&new_sheet, spec, item_idx, objective, rng, thorough)
        {
            let rm = &spec.rot_meta[item_idx][rot_idx];
            new_sheet.add_entry(
                &spec.items[item_idx],
                item_idx,
                rot_idx,
                d_transf,
                rm,
                &ctx.item_tool_masks[item_idx],
            );
            sheets.push(new_sheet);
            return true;
        }
    }
    false
}

/// Try downsizing every sheet to the smallest strictly-smaller spec that fits all its items
/// and yields a strictly lower objective cost (skipped in O(1) when only 1 spec exists).
pub(crate) fn try_downsize_sheets(sol: &mut Solution, ctx: &SolverContext, req: &SolverRequest, rng: &mut StdRng) -> bool {
    if ctx.specs.len() <= 1 || !sol.unplaced_items.is_empty() || sol.sheets.is_empty() {
        return false;
    }

    let mut any_changed = false;
    for si in 0..sol.sheets.len() {
        let cur_sp = sol.sheets[si].spec_pos;
        let cur_full_area = ctx.spec_full_areas[cur_sp];
        if sol.sheets[si].entries.is_empty() {
            continue;
        }

        let mut sheet_items: Vec<usize> = sol.sheets[si].entries.iter().map(|e| e.item_idx).collect();
        let sheet_part_area = sol.sheets[si].part_area(&req.items);
        sheet_items.sort_by(|&a, &b| {
            req.items[b]
                .outer_area
                .partial_cmp(&req.items[a].outer_area)
                .unwrap_or(std::cmp::Ordering::Equal)
        });

        for &cand_sp in &ctx.specs_by_area_asc {
            if ctx.spec_full_areas[cand_sp] >= cur_full_area - 1e-3 {
                break;
            }
            if sheet_part_area > ctx.spec_usable_areas[cand_sp] * 0.99 {
                continue;
            }
            if !sheet_items.iter().all(|&idx| ctx.item_fits_spec[cand_sp][idx]) {
                continue;
            }

            let cand_spec = &ctx.specs[cand_sp];
            let mut packed_sheet: Option<SheetState> = None;
            for &obj in &[PlacementObjective::MinimizeTrimmedArea, PlacementObjective::BottomLeft] {
                let mut test_sheet = SheetState::new(cand_sp, cand_spec.container.clone(), ctx.item_order_info.len());
                let mut all_fit = true;
                for &item_idx in &sheet_items {
                    if let Some((rot_idx, d_transf, _)) =
                        find_best_placement_on_sheet(&test_sheet, cand_spec, item_idx, obj, rng, false)
                    {
                        let rm = &cand_spec.rot_meta[item_idx][rot_idx];
                        test_sheet.add_entry(
                            &cand_spec.items[item_idx],
                            item_idx,
                            rot_idx,
                            d_transf,
                            rm,
                            &ctx.item_tool_masks[item_idx],
                        );
                    } else {
                        all_fit = false;
                        break;
                    }
                }
                if all_fit {
                    packed_sheet = Some(test_sheet);
                    break;
                }
            }

            if let Some(new_sheet) = packed_sheet {
                let old_sheet = std::mem::replace(&mut sol.sheets[si], new_sheet);
                let mut eval_sheets = sol.sheets.clone();
                reorder_best_tail_sheet(&mut eval_sheets, ctx, req);
                let (new_obj, new_spread, new_trimmed) =
                    evaluate_solution(&eval_sheets, ctx, req);
                if new_obj < sol.objective || (new_obj == sol.objective && new_spread.rank_key() < sol.spread.rank_key()) {
                    sol.sheets = eval_sheets;
                    sol.objective = new_obj;
                    sol.spread = new_spread;
                    sol.estimated_trimmed_area = new_trimmed;
                    any_changed = true;
                    break;
                } else {
                    sol.sheets[si] = old_sheet;
                }
            }
        }
    }
    any_changed
}

pub(crate) fn build_constructive_solution(
    order: &[usize],
    ctx: &SolverContext,
    objective: PlacementObjective,
    open_policy: SheetOpenPolicy,
    scan_order: SheetScanOrder,
    req: &SolverRequest,
    rng: &mut StdRng,
    thorough: bool,
) -> Solution {
    let mut sheets: Vec<SheetState> = Vec::new();
    let mut unplaced: Vec<usize> = Vec::new();

    // Track remaining item area for BestFitByArea sheet selection
    let mut remaining_area: f64 = order.iter().map(|&idx| req.items[idx].outer_area).sum();

    for &item_idx in order {
        let placed = try_place_on_existing_sheets(&mut sheets, ctx, item_idx, objective, rng, thorough, scan_order);
        if placed {
            remaining_area = (remaining_area - req.items[item_idx].outer_area).max(0.0);
            continue;
        }

        // Open a new sheet according to worker's orthogonal SheetOpenPolicy
        let opened = try_open_new_sheet(
            &mut sheets,
            ctx,
            open_policy,
            item_idx,
            remaining_area,
            objective,
            rng,
            thorough,
            None,
        );
        if opened {
            remaining_area = (remaining_area - req.items[item_idx].outer_area).max(0.0);
        } else {
            unplaced.push(item_idx);
        }
    }

    reorder_best_tail_sheet(&mut sheets, ctx, req);
    let (objective, spread, trimmed_area) = evaluate_solution(&sheets, ctx, req);
    let mut sol = Solution {
        sheets,
        unplaced_items: unplaced,
        objective,
        spread,
        estimated_trimmed_area: trimmed_area,
    };
    try_downsize_sheets(&mut sol, ctx, req, rng);
    sol
}

fn item_bbox_dims_and_perim(item: &ItemInput) -> (f64, f64, f64) {
    let mut min_x = f64::INFINITY;
    let mut min_y = f64::INFINITY;
    let mut max_x = f64::NEG_INFINITY;
    let mut max_y = f64::NEG_INFINITY;
    let mut perim = 0.0f64;
    let n = item.outer_polygon.len();
    for i in 0..n {
        let [x, y] = item.outer_polygon[i];
        if x < min_x { min_x = x; }
        if y < min_y { min_y = y; }
        if x > max_x { max_x = x; }
        if y > max_y { max_y = y; }
        let [nx, ny] = item.outer_polygon[(i + 1) % n];
        perim += (nx - x).hypot(ny - y);
    }
    let w = (max_x - min_x).max(0.0);
    let h = (max_y - min_y).max(0.0);
    (w, h, perim)
}

pub(crate) fn build_initial_order(req: &SolverRequest, strategy: OrderingStrategy) -> Vec<usize> {
    let mut metrics: Vec<(usize, f64, f64, f64, usize)> = Vec::with_capacity(req.items.len());
    for (idx, it) in req.items.iter().enumerate() {
        let (w, h, perim) = item_bbox_dims_and_perim(it);
        let bbox_area = (w * h).max(1.0);
        let max_dim = w.max(h);
        // Concavity / irregularity proxy: larger bbox waste + larger perimeter
        let complexity = (bbox_area - it.outer_area).max(0.0) + perim * 12.0 + it.outer_area * 0.25;
        metrics.push((idx, it.outer_area, max_dim, complexity, it.instance_ids.len()));
    }

    match strategy {
        OrderingStrategy::AreaDesc => {
            metrics.sort_by(|a, b| b.1.partial_cmp(&a.1).unwrap_or(std::cmp::Ordering::Equal));
        }
        OrderingStrategy::GroupedContourAreaDesc => {
            // Prioritize larger batch-area groups (encourages natural same-shape interlocking)
            metrics.sort_by(|a, b| {
                let ga = a.1 * (a.4 as f64).powf(0.45);
                let gb = b.1 * (b.4 as f64).powf(0.45);
                gb.partial_cmp(&ga).unwrap_or(std::cmp::Ordering::Equal)
            });
        }
        OrderingStrategy::MaxDimDesc => {
            metrics.sort_by(|a, b| {
                b.2.partial_cmp(&a.2)
                    .unwrap_or(std::cmp::Ordering::Equal)
                    .then_with(|| b.1.partial_cmp(&a.1).unwrap_or(std::cmp::Ordering::Equal))
            });
        }
        OrderingStrategy::ComplexityDesc => {
            metrics.sort_by(|a, b| b.3.partial_cmp(&a.3).unwrap_or(std::cmp::Ordering::Equal));
        }
    }

    let mut order = Vec::new();
    for (item_idx, _, _, _, qty) in metrics {
        for _ in 0..qty {
            order.push(item_idx);
        }
    }
    order
}
