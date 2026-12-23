use anyhow::{Context, Result};
use rand::rngs::StdRng;
use rand::SeedableRng;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;
use std::time::{Duration, Instant};

use crate::constructive::{build_constructive_solution, build_initial_order, try_downsize_sheets, SheetScanOrder};
use crate::geometry::{export_placement_coords, prepare_spec};
use crate::model::SolverContext;
use crate::objective::{
    assign_shared_contour_morders, compute_no_improve_limit, compute_phase2_no_improve_limit,
    is_significant_improvement, is_significant_phase2_improvement, Phase2Guard, Solution,
};
use crate::protocol::{PlacementOutput, SheetPlacementOutput, SolverRequest, SolverResponse, SolverStats};
use crate::search::{
    deterministic_consolidate_sweep, phase2_consolidation_step, ruin_and_recreate_step, PORTFOLIO_PROFILES,
};

#[inline]
fn is_global_optimal_hit(sol: &Solution, min_trim_area_lb: f64) -> bool {
    sol.unplaced_items.is_empty()
        && sol.sheets.len() == 1
        && min_trim_area_lb > 0.0
        && sol.estimated_trimmed_area <= min_trim_area_lb + 1.0
}

// ---------------------------------------------------------------------------
// Solve entry point
// ---------------------------------------------------------------------------

pub fn solve(req: &SolverRequest) -> Result<SolverResponse> {
    let started = Instant::now();
    let budget = Duration::from_millis(req.time_budget_ms.max(200));

    if req.sheets.is_empty() || req.items.is_empty() {
        return Ok(SolverResponse {
            status: "ok".to_string(),
            error: None,
            elapsed_ms: started.elapsed().as_millis() as u64,
            sheets: vec![],
            unplaced_instance_ids: vec![],
            stats: SolverStats::default(),
        });
    }

    let mut specs = Vec::with_capacity(req.sheets.len());
    for sheet in &req.sheets {
        specs.push(prepare_spec(sheet, &req.items)?);
    }
    let ctx = SolverContext::build(specs, req);

    let total_parts: usize = req.items.iter().map(|it| it.instance_ids.len()).sum();
    let hw_threads = thread::available_parallelism().map(|n| n.get()).unwrap_or(4);
    let default_threads = (hw_threads / 2).clamp(2, 4);
    let num_threads = req
        .threads
        .filter(|&t| t > 0)
        .unwrap_or(default_threads)
        .clamp(1, 8);

    let spread_eps = req.spread_area_tolerance.unwrap_or(0.03);
    let phase2_enabled = spread_eps >= 0.0;
    let phase2_ratio = req.spread_phase_ratio.unwrap_or(0.25).clamp(0.05, 0.50);
    let phase1_budget = if phase2_enabled {
        Duration::from_millis(((budget.as_millis() as f64) * (1.0 - phase2_ratio)).round() as u64)
    } else {
        budget
    };
    let phase2_reserved_ms = budget.as_millis().saturating_sub(phase1_budget.as_millis()) as u64;

    // Physical lower bound for single-sheet minimum-trimmed early exit broadcast
    let min_trim_area_lb = if req.trimming == 1 {
        req.trimming_min_length * req.trimming_min_width
    } else {
        0.0
    };
    let global_optimal_hit = AtomicBool::new(false);

    struct WorkerOutcome {
        worker_id: usize,
        strategy_name: &'static str,
        best: Option<Solution>,
        iterations: usize,
        improvements: usize,
        no_improve_limit: usize,
        no_improve_streak: usize,
        stopped_early: bool,
        last_improve_iter: usize,
        last_improve_ms: u64,
    }

    let outcomes: Vec<WorkerOutcome> = thread::scope(|s| {
        let mut handles = Vec::with_capacity(num_threads);
        for worker_id in 0..num_threads {
            let ctx_ref = &ctx;
            let req_ref = req;
            let opt_flag = &global_optimal_hit;
            let profile = PORTFOLIO_PROFILES[worker_id % PORTFOLIO_PROFILES.len()];

            handles.push(s.spawn(move || {
                let order = build_initial_order(req_ref, profile.ordering);
                let seed = 0x5A17_2026_u64
                    ^ (total_parts as u64)
                    ^ ((worker_id as u64 + 1).wrapping_mul(0x9E37_79B9_7F4A_7C15));
                let mut rng = StdRng::seed_from_u64(seed);

                let mut best: Option<Solution> = None;
                let mut iterations = 0usize;
                let mut improvements = 0usize;
                let mut last_improve_iter = 0usize;
                let mut last_improve_ms = 0u64;

                // Strict baseline equivalence when Phase 2 is disabled
                let effective_scan_order = if phase2_enabled {
                    profile.scan_order
                } else {
                    SheetScanOrder::Sequential
                };

                // Phase 1a: Profile-specific constructive starts (with orthogonal SheetOpenPolicy)
                for (obj_idx, &obj) in profile.constructive_objectives.iter().enumerate() {
                    if obj_idx > 0 && (started.elapsed() >= phase1_budget || opt_flag.load(Ordering::Relaxed)) {
                        break;
                    }
                    let sol = build_constructive_solution(
                        &order,
                        ctx_ref,
                        obj,
                        profile.sheet_open_policy,
                        effective_scan_order,
                        req_ref,
                        &mut rng,
                        obj_idx == 0,
                    );
                    iterations += 1;
                    if best.as_ref().map_or(true, |b| sol.is_better_than(b)) {
                        if is_global_optimal_hit(&sol, min_trim_area_lb) {
                            opt_flag.store(true, Ordering::Relaxed);
                        }
                        best = Some(sol);
                        improvements += 1;
                        last_improve_iter = iterations;
                        last_improve_ms = started.elapsed().as_millis() as u64;
                    }
                }

                // Single-sheet tasks never enter Phase 2, so they retain 100% of total budget in Phase 1
                let worker_p1_budget = if !phase2_enabled || best.as_ref().map_or(false, |b| b.sheets.len() <= 1) {
                    budget
                } else {
                    phase1_budget
                };

                // Phase 1b: Anytime Ruin & Recreate (keep full stagnation patience so anchor quality never degrades)
                let mut no_improve_streak: usize = 0;
                let mut no_improve_limit = compute_no_improve_limit(
                    total_parts,
                    best.as_ref().map_or(1, |b| b.sheets.len()),
                    req_ref.time_budget_ms,
                    req_ref.max_no_improve,
                );

                while started.elapsed() < worker_p1_budget
                    && no_improve_streak < no_improve_limit
                    && !opt_flag.load(Ordering::Relaxed)
                {
                    let Some(ref cur_best) = best else { break };
                    iterations += 1;
                    let mut significant_improved = false;
                    if let Some(mut cand) = ruin_and_recreate_step(
                        cur_best,
                        ctx_ref,
                        req_ref,
                        &profile,
                        effective_scan_order,
                        &mut rng,
                    ) {
                        if cand.is_better_than(cur_best) {
                            // Try downsizing any sheet after an accepted improvement on multi-spec requests
                            if ctx_ref.specs.len() > 1 && cand.unplaced_items.is_empty() {
                                try_downsize_sheets(&mut cand, ctx_ref, req_ref, &mut rng);
                            }
                            let sig = is_significant_improvement(cur_best, &cand);
                            let new_sheet_count = cand.sheets.len();
                            if is_global_optimal_hit(&cand, min_trim_area_lb) {
                                opt_flag.store(true, Ordering::Relaxed);
                            }
                            best = Some(cand);
                            improvements += 1;
                            last_improve_iter = iterations;
                            last_improve_ms = started.elapsed().as_millis() as u64;
                            if sig {
                                no_improve_streak = 0;
                                no_improve_limit = compute_no_improve_limit(
                                    total_parts,
                                    new_sheet_count,
                                    req_ref.time_budget_ms,
                                    req_ref.max_no_improve,
                                );
                                significant_improved = true;
                            }
                        }
                    }
                    if !significant_improved {
                        no_improve_streak += 1;
                    }
                }

                let stopped_early = (no_improve_streak >= no_improve_limit || opt_flag.load(Ordering::Relaxed))
                    && started.elapsed() < worker_p1_budget;

                WorkerOutcome {
                    worker_id,
                    strategy_name: profile.name,
                    best,
                    iterations,
                    improvements,
                    no_improve_limit,
                    no_improve_streak,
                    stopped_early,
                    last_improve_iter,
                    last_improve_ms,
                }
            }));
        }

        handles
            .into_iter()
            .filter_map(|h| h.join().ok())
            .collect()
    });

    let mut total_iterations = 0usize;
    let mut total_improvements = 0usize;
    let mut best_idx: Option<usize> = None;

    for (idx, out) in outcomes.iter().enumerate() {
        total_iterations += out.iterations;
        total_improvements += out.improvements;
        let is_better = match (best_idx, &out.best) {
            (_, None) => false,
            (None, Some(_)) => true,
            (Some(bi), Some(cand)) => match &outcomes[bi].best {
                None => true,
                Some(cur_sol) => {
                    cand.is_better_than(cur_sol)
                        || (cand.is_equal_rank(cur_sol) && out.worker_id < outcomes[bi].worker_id)
                }
            },
        };
        if is_better {
            best_idx = Some(idx);
        }
    }

    let winner_idx = best_idx.context("no solution generated")?;
    let anchor_sol = outcomes[winner_idx]
        .best
        .clone()
        .context("no solution generated")?;
    let phase1_billed_area_mm2 = anchor_sol.objective.billed_area_mm2;
    let phase1_extra_spread = anchor_sol.spread.total_extra_spread;

    let mut final_sol = anchor_sol.clone();
    let mut phase2_iterations = 0usize;
    let mut phase2_improvements = 0usize;

    // Phase 2: Epsilon-constraint order-spread consolidation (strictly locks sheet_count <= N* and billed_area <= A*(1+eps))
    if phase2_enabled
        && anchor_sol.unplaced_items.is_empty()
        && anchor_sol.sheets.len() > 1
        && anchor_sol.spread.total_extra_spread > 0
        && started.elapsed() < budget
    {
        let guard = Phase2Guard::from_anchor(&anchor_sol, spread_eps);

        // Seed Phase 2 workers: Worker 0 starts from anchor_sol; other workers start from
        // the lowest-spread guard-feasible Phase 1 solutions (sorted by phase2_rank_key).
        let mut alt_seeds: Vec<Solution> = outcomes
            .iter()
            .enumerate()
            .filter(|&(idx, _)| idx != winner_idx)
            .filter_map(|(_, out)| out.best.as_ref())
            .filter(|sol| guard.allows(sol))
            .cloned()
            .collect();
        alt_seeds.sort_by_key(|sol| sol.phase2_rank_key());

        let mut seeds: Vec<Solution> = Vec::with_capacity(num_threads);
        seeds.push(anchor_sol.clone());
        for sol in alt_seeds {
            if seeds.len() >= num_threads {
                break;
            }
            seeds.push(sol);
        }
        while seeds.len() < num_threads {
            seeds.push(anchor_sol.clone());
        }

        let zero_spread_reclaimed = AtomicBool::new(false);
        let p2_no_improve_limit =
            compute_phase2_no_improve_limit(total_parts, phase2_reserved_ms, req.max_no_improve);

        struct Phase2Outcome {
            worker_id: usize,
            best: Solution,
            iterations: usize,
            improvements: usize,
        }

        let p2_outcomes: Vec<Phase2Outcome> = thread::scope(|s| {
            let mut handles = Vec::with_capacity(num_threads);
            for worker_id in 0..num_threads {
                let ctx_ref = &ctx;
                let req_ref = req;
                let seed_sol = seeds[worker_id].clone();
                let zero_flag = &zero_spread_reclaimed;

                handles.push(s.spawn(move || {
                    let seed = 0xC050_2026_u64
                        ^ (total_parts as u64)
                        ^ ((worker_id as u64 + 1).wrapping_mul(0xD1B5_4A32_D192_ED03));
                    let mut rng = StdRng::seed_from_u64(seed);
                    // Fast deterministic opening sweep for zero-displacement orphan tails
                    let swept = deterministic_consolidate_sweep(&seed_sol, ctx_ref, req_ref, &guard, &mut rng);
                    let mut best = swept;
                    let mut iters = 0usize;
                    let mut imps = if best.is_better_phase2(&seed_sol, &guard) { 1 } else { 0 };
                    let mut streak = 0usize;

                    while started.elapsed() < budget
                        && streak < p2_no_improve_limit
                        && !zero_flag.load(Ordering::Relaxed)
                    {
                        iters += 1;
                        let mut sig = false;
                        if let Some(cand) = phase2_consolidation_step(&best, ctx_ref, req_ref, &guard, &mut rng) {
                            if cand.is_better_phase2(&best, &guard) {
                                sig = is_significant_phase2_improvement(&best, &cand, &guard);
                                if cand.spread.total_extra_spread == 0
                                    && cand.objective.billed_area_mm2 <= phase1_billed_area_mm2
                                {
                                    zero_flag.store(true, Ordering::Relaxed);
                                }
                                best = cand;
                                imps += 1;
                                if sig {
                                    streak = 0;
                                }
                            }
                        }
                        if !sig {
                            streak += 1;
                        }
                    }

                    Phase2Outcome {
                        worker_id,
                        best,
                        iterations: iters,
                        improvements: imps,
                    }
                }));
            }
            handles.into_iter().filter_map(|h| h.join().ok()).collect()
        });

        let mut best_p2_worker = usize::MAX;
        for p2 in p2_outcomes {
            phase2_iterations += p2.iterations;
            phase2_improvements += p2.improvements;
            if p2.best.is_better_phase2(&final_sol, &guard)
                || (p2.best.is_equal_phase2_rank(&final_sol) && p2.worker_id < best_p2_worker)
            {
                final_sol = p2.best;
                best_p2_worker = p2.worker_id;
            }
        }
    }

    let winner = &outcomes[winner_idx];
    let stats = SolverStats {
        iterations: total_iterations,
        improvements: total_improvements,
        no_improve_limit: if winner.no_improve_limit == usize::MAX {
            0
        } else {
            winner.no_improve_limit
        },
        no_improve_streak: winner.no_improve_streak,
        stopped_early: winner.stopped_early && phase2_iterations == 0,
        last_improve_iter: winner.last_improve_iter,
        last_improve_ms: winner.last_improve_ms,
        threads_used: num_threads,
        winning_worker: winner.worker_id,
        winning_strategy: winner.strategy_name.to_string(),
        estimated_trimmed_area: final_sol.estimated_trimmed_area,
        sheet_count: final_sol.sheets.len(),
        phase1_billed_area_mm2,
        phase1_extra_spread,
        final_extra_spread: final_sol.spread.total_extra_spread,
        final_split_lb1_orders: final_sol.spread.split_lb1_orders,
        phase2_iterations,
        phase2_improvements,
    };

    // Build optimal per-(sheet_idx, item_idx) concrete instance_id queues (aligns shared-contour multi-morders)
    let num_sheets = final_sol.sheets.len();
    let num_items = req.items.len();
    let mut sheet_item_queues: Vec<Vec<Vec<String>>> =
        vec![vec![Vec::new(); num_items]; num_sheets];
    let mut assigned_mask: Vec<Vec<bool>> = req
        .items
        .iter()
        .map(|it| vec![false; it.instance_ids.len()])
        .collect();

    for item_idx in 0..num_items {
        let item_in = &req.items[item_idx];
        let info = &ctx.item_order_info[item_idx];
        let mut sheet_counts: Vec<(usize, usize)> = Vec::new();
        for (si, s) in final_sol.sheets.iter().enumerate() {
            let c = s.item_count(item_idx);
            if c > 0 {
                sheet_counts.push((si, c));
            }
        }
        if sheet_counts.is_empty() {
            continue;
        }

        if info.is_single_morder() {
            let mut cursor = 0usize;
            for (si, c) in sheet_counts {
                for _ in 0..c {
                    let inst_id = item_in
                        .instance_ids
                        .get(cursor)
                        .cloned()
                        .unwrap_or_else(|| format!("{}-{}", item_in.contour_id, cursor + 1));
                    if cursor < assigned_mask[item_idx].len() {
                        assigned_mask[item_idx][cursor] = true;
                    }
                    sheet_item_queues[si][item_idx].push(inst_id);
                    cursor += 1;
                }
            }
        } else {
            let assigns = assign_shared_contour_morders(&sheet_counts, &info.groups);
            for (g_idx, g_assigns) in assigns.into_iter().enumerate() {
                let grp = &info.groups[g_idx];
                let mut g_cursor = 0usize;
                for (si, take) in g_assigns {
                    for _ in 0..take {
                        if let Some(&inst_pos) = grp.instance_indices.get(g_cursor) {
                            assigned_mask[item_idx][inst_pos] = true;
                            sheet_item_queues[si][item_idx].push(item_in.instance_ids[inst_pos].clone());
                        }
                        g_cursor += 1;
                    }
                }
            }
        }
    }

    let mut out_sheets = Vec::with_capacity(num_sheets);
    for (si, s) in final_sol.sheets.iter().enumerate() {
        let spec = &ctx.specs[s.spec_pos];
        let mut placements = Vec::with_capacity(s.entries.len());
        let mut queue_pos = vec![0usize; num_items];
        for entry in &s.entries {
            let item_in = &req.items[entry.item_idx];
            let q = &sheet_item_queues[si][entry.item_idx];
            let pos = queue_pos[entry.item_idx];
            let inst_id = q
                .get(pos)
                .cloned()
                .unwrap_or_else(|| format!("{}-{}", item_in.contour_id, pos + 1));
            queue_pos[entry.item_idx] = pos + 1;

            let rm = &spec.rot_meta[entry.item_idx][entry.rot_idx];
            let (wx, wy, rot_deg) =
                export_placement_coords(item_in, &spec.items[entry.item_idx], entry, rm);

            placements.push(PlacementOutput {
                instance_id: inst_id,
                contour_id: item_in.contour_id.clone(),
                x: (wx * 1000.0).round() / 1000.0,
                y: (wy * 1000.0).round() / 1000.0,
                rotation_deg: rot_deg,
            });
        }
        out_sheets.push(SheetPlacementOutput {
            spec_index: spec.input.spec_index,
            placements,
        });
    }

    let mut unplaced_ids = Vec::new();
    for (item_idx, item_in) in req.items.iter().enumerate() {
        for (inst_pos, id) in item_in.instance_ids.iter().enumerate() {
            if !assigned_mask[item_idx][inst_pos] {
                unplaced_ids.push(id.clone());
            }
        }
    }

    Ok(SolverResponse {
        status: "ok".to_string(),
        error: None,
        elapsed_ms: started.elapsed().as_millis() as u64,
        sheets: out_sheets,
        unplaced_instance_ids: unplaced_ids,
        stats,
    })
}
