use anyhow::{Context, Result};
use rand::rngs::StdRng;
use rand::SeedableRng;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;
use std::time::{Duration, Instant};

use crate::constructive::{build_constructive_solution, build_initial_order, try_downsize_sheets};
use crate::geometry::{export_placement_coords, prepare_spec};
use crate::model::SolverContext;
use crate::objective::{compute_no_improve_limit, is_significant_improvement, Solution};
use crate::protocol::{PlacementOutput, SheetPlacementOutput, SolverRequest, SolverResponse, SolverStats};
use crate::search::{ruin_and_recreate_step, PORTFOLIO_PROFILES};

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

                // Phase 1: Profile-specific constructive starts (with orthogonal SheetOpenPolicy)
                for (obj_idx, &obj) in profile.constructive_objectives.iter().enumerate() {
                    if obj_idx > 0 && (started.elapsed() >= budget || opt_flag.load(Ordering::Relaxed)) {
                        break;
                    }
                    let sol = build_constructive_solution(
                        &order,
                        ctx_ref,
                        obj,
                        profile.sheet_open_policy,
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

                // Phase 2: Anytime Ruin & Recreate with stagnation early-stop + time budget cap
                let mut no_improve_streak: usize = 0;
                let mut no_improve_limit = compute_no_improve_limit(
                    total_parts,
                    best.as_ref().map_or(1, |b| b.sheets.len()),
                    req_ref.time_budget_ms,
                    req_ref.max_no_improve,
                );

                while started.elapsed() < budget
                    && no_improve_streak < no_improve_limit
                    && !opt_flag.load(Ordering::Relaxed)
                {
                    let Some(ref cur_best) = best else { break };
                    iterations += 1;
                    let mut significant_improved = false;
                    if let Some(mut cand) = ruin_and_recreate_step(cur_best, ctx_ref, req_ref, &profile, &mut rng) {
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
                    && started.elapsed() < budget;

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
    let mut best_outcome: Option<WorkerOutcome> = None;

    for out in outcomes {
        total_iterations += out.iterations;
        total_improvements += out.improvements;
        let is_better = match (&best_outcome, &out.best) {
            (_, None) => false,
            (None, Some(_)) => true,
            (Some(cur), Some(cand)) => match &cur.best {
                None => true,
                Some(cur_sol) => {
                    cand.is_better_than(cur_sol)
                        || (cand.is_equal_rank(cur_sol) && out.worker_id < cur.worker_id)
                }
            },
        };
        if is_better {
            best_outcome = Some(out);
        }
    }

    let winner = best_outcome.context("no solution generated")?;
    let final_sol = winner.best.context("no solution generated")?;
    let stats = SolverStats {
        iterations: total_iterations,
        improvements: total_improvements,
        no_improve_limit: if winner.no_improve_limit == usize::MAX {
            0
        } else {
            winner.no_improve_limit
        },
        no_improve_streak: winner.no_improve_streak,
        stopped_early: winner.stopped_early,
        last_improve_iter: winner.last_improve_iter,
        last_improve_ms: winner.last_improve_ms,
        threads_used: num_threads,
        winning_worker: winner.worker_id,
        winning_strategy: winner.strategy_name.to_string(),
        estimated_trimmed_area: final_sol.estimated_trimmed_area,
        sheet_count: final_sol.sheets.len(),
    };

    // Map each placed item_idx back to concrete instanceIds
    let mut next_inst_cursor = vec![0usize; req.items.len()];
    let mut out_sheets = Vec::with_capacity(final_sol.sheets.len());

    for s in &final_sol.sheets {
        let spec = &ctx.specs[s.spec_pos];
        let mut placements = Vec::with_capacity(s.entries.len());
        for entry in &s.entries {
            let item_in = &req.items[entry.item_idx];
            let cursor = next_inst_cursor[entry.item_idx];
            let inst_id = item_in
                .instance_ids
                .get(cursor)
                .cloned()
                .unwrap_or_else(|| format!("{}-{}", item_in.contour_id, cursor + 1));
            next_inst_cursor[entry.item_idx] = cursor + 1;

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
        let cursor = next_inst_cursor[item_idx];
        for id in item_in.instance_ids.iter().skip(cursor) {
            unplaced_ids.push(id.clone());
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
