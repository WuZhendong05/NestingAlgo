use crate::model::{MorderGroup, PreparedSpec, SheetState, SolverContext};
use crate::protocol::SolverRequest;

// ---------------------------------------------------------------------------
// Adaptive early-stop threshold & lexicographic solution objective
// ---------------------------------------------------------------------------

/// Adaptive stagnation early-stop threshold N based on part count and sheet count.
/// Key empirical finding:
/// - Small orders (<=15 parts) run each R&R iteration in ~2-5ms, so they need a larger N (~100..120)
///   to explore rotation/permutation combinations without premature convergence (still finishes in ~0.5-0.8s).
/// - Medium/large orders (35..100+ parts) take ~20-50ms per iteration, so N=55 (+15 if multi-sheet => 70)
///   balances thorough compaction with fast early-stop.
pub(crate) fn compute_no_improve_limit(
    total_parts: usize,
    sheet_count: usize,
    time_budget_ms: u64,
    override_n: Option<usize>,
) -> usize {
    if let Some(n) = override_n {
        return if n == 0 { usize::MAX } else { n };
    }
    let base = 125usize.saturating_sub(total_parts * 2).clamp(55, 120);
    let multi_sheet_bonus = if sheet_count > 1 { 15 } else { 0 };
    let default_limit = base + multi_sheet_bonus;
    if time_budget_ms > 3000 {
        let scale = (time_budget_ms as f64 / 2500.0).max(1.0);
        ((default_limit as f64) * scale).round() as usize
    } else {
        default_limit
    }
}

/// Adaptive stagnation early-stop threshold for Phase 2 consolidation, gently scaled with Phase 2 budget (capped at 3x).
pub(crate) fn compute_phase2_no_improve_limit(
    total_parts: usize,
    phase2_budget_ms: u64,
    override_n: Option<usize>,
) -> usize {
    if let Some(n) = override_n {
        return if n == 0 { usize::MAX } else { n };
    }
    let base = 140usize.saturating_sub(total_parts).clamp(70, 140);
    let scale = (phase2_budget_ms as f64 / 2500.0).clamp(1.0, 3.0);
    ((base as f64) * scale).round() as usize
}

#[derive(Clone, Copy, Debug)]
pub(crate) struct SolutionObjective {
    pub(crate) billed_area_mm2: i64,    // 1. Total billed sheet area (smaller is better)
    pub(crate) sheet_count: usize,      // 2. Total non-empty sheet count (smaller is better)
    pub(crate) tail_envelope_mm2: i64,  // 3/4. Tail sheet origin-anchored envelope area (smaller is better)
    pub(crate) tail_part_area_mm2: i64, // 3/4. Multi-sheet only (0 for single-sheet): sum of tail sheet part areas
    pub(crate) trimming_enabled: bool,  // When true, prioritize tail_envelope; when false, prioritize tail_part_area
}

impl SolutionObjective {
    #[inline]
    fn rank_key(&self) -> (i64, usize, i64, i64) {
        if self.trimming_enabled {
            (
                self.billed_area_mm2,
                self.sheet_count,
                self.tail_envelope_mm2,
                self.tail_part_area_mm2,
            )
        } else {
            (
                self.billed_area_mm2,
                self.sheet_count,
                self.tail_part_area_mm2,
                self.tail_envelope_mm2,
            )
        }
    }
}

impl PartialEq for SolutionObjective {
    fn eq(&self, other: &Self) -> bool {
        self.rank_key() == other.rank_key()
    }
}

impl Eq for SolutionObjective {}

impl PartialOrd for SolutionObjective {
    fn partial_cmp(&self, other: &Self) -> Option<std::cmp::Ordering> {
        Some(self.cmp(other))
    }
}

impl Ord for SolutionObjective {
    fn cmp(&self, other: &Self) -> std::cmp::Ordering {
        self.rank_key().cmp(&other.rank_key())
    }
}

const SIG_BILLED_AREA_MM2: i64 = 1;
const SIG_TAIL_ENVELOPE_MM2: i64 = 200;
const SIG_TAIL_PART_AREA_MM2: i64 = 1;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct SpreadMetrics {
    pub(crate) total_extra_spread: usize,
    pub(crate) split_lb1_orders: usize,
    pub(crate) extra_spread_sq: usize,
}

impl SpreadMetrics {
    #[inline]
    pub(crate) fn rank_key(&self) -> (usize, usize, usize) {
        (self.total_extra_spread, self.split_lb1_orders, self.extra_spread_sq)
    }
}

#[derive(Clone, Copy, Debug)]
pub(crate) struct Phase2Guard {
    pub(crate) max_sheets: usize,
    pub(crate) max_billed_area_mm2: i64,
}

impl Phase2Guard {
    pub(crate) fn from_anchor(anchor: &Solution, tolerance_eps: f64) -> Self {
        let eps = tolerance_eps.max(0.0);
        let max_billed_area_mm2 = ((anchor.objective.billed_area_mm2 as f64) * (1.0 + eps)).floor() as i64;
        Self {
            max_sheets: anchor.objective.sheet_count,
            max_billed_area_mm2: max_billed_area_mm2.max(anchor.objective.billed_area_mm2),
        }
    }

    #[inline]
    pub(crate) fn allows(&self, sol: &Solution) -> bool {
        sol.unplaced_items.is_empty()
            && sol.objective.sheet_count <= self.max_sheets
            && sol.objective.billed_area_mm2 <= self.max_billed_area_mm2
    }
}

#[derive(Clone)]
pub(crate) struct Solution {
    pub(crate) sheets: Vec<SheetState>,
    pub(crate) unplaced_items: Vec<usize>,
    pub(crate) objective: SolutionObjective,
    pub(crate) spread: SpreadMetrics,
    pub(crate) estimated_trimmed_area: f64,
}

impl Solution {
    pub(crate) fn is_better_than(&self, other: &Self) -> bool {
        if self.unplaced_items.len() != other.unplaced_items.len() {
            return self.unplaced_items.len() < other.unplaced_items.len();
        }
        if self.objective != other.objective {
            return self.objective < other.objective;
        }
        self.spread.rank_key() < other.spread.rank_key()
    }

    pub(crate) fn is_equal_rank(&self, other: &Self) -> bool {
        self.unplaced_items.len() == other.unplaced_items.len()
            && self.objective == other.objective
            && self.spread == other.spread
    }

    #[inline]
    pub(crate) fn phase2_rank_key(&self) -> ((usize, usize, usize), (i64, usize, i64, i64)) {
        (self.spread.rank_key(), self.objective.rank_key())
    }

    pub(crate) fn is_better_phase2(&self, other: &Self, guard: &Phase2Guard) -> bool {
        if !guard.allows(self) {
            return false;
        }
        if !guard.allows(other) {
            return true;
        }
        self.phase2_rank_key() < other.phase2_rank_key()
    }

    pub(crate) fn is_equal_phase2_rank(&self, other: &Self) -> bool {
        self.phase2_rank_key() == other.phase2_rank_key()
    }
}

pub(crate) fn is_significant_phase2_improvement(prev: &Solution, next: &Solution, guard: &Phase2Guard) -> bool {
    if !next.is_better_phase2(prev, guard) {
        return false;
    }
    if next.spread.rank_key() < prev.spread.rank_key() {
        return true;
    }
    if next.spread == prev.spread && prev.objective.billed_area_mm2 - next.objective.billed_area_mm2 >= SIG_BILLED_AREA_MM2 {
        return true;
    }
    if next.spread == prev.spread
        && next.objective.billed_area_mm2 == prev.objective.billed_area_mm2
        && prev.objective.tail_envelope_mm2 - next.objective.tail_envelope_mm2 >= SIG_TAIL_ENVELOPE_MM2
    {
        return true;
    }
    false
}

pub(crate) fn is_significant_improvement(prev: &Solution, next: &Solution) -> bool {
    if next.unplaced_items.len() < prev.unplaced_items.len() {
        return true;
    }
    if next.unplaced_items.len() > prev.unplaced_items.len() {
        return false;
    }
    let p = prev.objective;
    let n = next.objective;
    if p.billed_area_mm2 - n.billed_area_mm2 >= SIG_BILLED_AREA_MM2 {
        return true;
    }
    if n.billed_area_mm2 == p.billed_area_mm2 && n.sheet_count < p.sheet_count {
        return true;
    }
    if n.billed_area_mm2 == p.billed_area_mm2 && n.sheet_count == p.sheet_count {
        if n.trimming_enabled {
            if p.tail_envelope_mm2 - n.tail_envelope_mm2 >= SIG_TAIL_ENVELOPE_MM2 {
                return true;
            }
            if n.tail_envelope_mm2 <= p.tail_envelope_mm2
                && p.tail_part_area_mm2 - n.tail_part_area_mm2 >= SIG_TAIL_PART_AREA_MM2
            {
                return true;
            }
        } else {
            if p.tail_part_area_mm2 - n.tail_part_area_mm2 >= SIG_TAIL_PART_AREA_MM2 {
                return true;
            }
            if n.tail_part_area_mm2 <= p.tail_part_area_mm2
                && p.tail_envelope_mm2 - n.tail_envelope_mm2 >= SIG_TAIL_ENVELOPE_MM2
            {
                return true;
            }
        }
    }
    false
}

// ---------------------------------------------------------------------------
// Sheet cost & tail-trimming aware objective evaluation
// ---------------------------------------------------------------------------

pub(crate) fn estimate_tail_trimmed_area(sheet: &SheetState, spec: &PreparedSpec, req: &SolverRequest) -> f64 {
    let orig_area = spec.input.width * spec.input.height;
    if req.trimming != 1 || sheet.entries.is_empty() {
        return orig_area;
    }
    let half_sep = spec.sep_eff * 0.5;
    let (raw_max_x, raw_max_y) = sheet.bounds();
    // Convert inflated bbox max back to original part cluster max
    let xmax = (raw_max_x - half_sep) as f64;
    let ymax = (raw_max_y - half_sep) as f64;

    let gap_x = spec.input.width - xmax;
    let gap_y = spec.input.height - ymax;
    if gap_x <= req.trimming_gap + 1e-6 && gap_y <= req.trimming_gap + 1e-6 {
        return orig_area;
    }
    let tight_l = (xmax + spec.input.margin_right - 1e-6).ceil();
    let tight_w = (ymax + spec.input.margin_top - 1e-6).ceil();
    let final_l = tight_l.max(req.trimming_min_length).min(spec.input.width);
    let final_w = tight_w.max(req.trimming_min_width).min(spec.input.height);
    final_l * final_w
}

#[inline]
pub(crate) fn sheet_origin_envelope(sheet: &SheetState, spec: &PreparedSpec) -> f64 {
    if sheet.entries.is_empty() {
        return 0.0;
    }
    let half_sep = spec.sep_eff * 0.5;
    let (mx, my) = sheet.bounds();
    let ex = ((mx - half_sep) as f64 + spec.input.margin_right).min(spec.input.width);
    let ey = ((my - half_sep) as f64 + spec.input.margin_top).min(spec.input.height);
    ex * ey
}

fn score_shared_assignments(
    assigns: &[Vec<(usize, usize)>],
    groups: &[MorderGroup],
) -> (usize, usize, usize) {
    let mut total_extra = 0usize;
    let mut split_lb1 = 0usize;
    let mut extra_sq = 0usize;
    for (g, ga) in groups.iter().zip(assigns.iter()) {
        let sp = ga.len();
        if sp <= 1 {
            continue;
        }
        let ex = sp.saturating_sub(g.min_sheets_lb);
        total_extra += ex;
        extra_sq += ex * ex;
        if g.qty >= 2 && g.min_sheets_lb == 1 && sp >= 2 {
            split_lb1 += 1;
        }
    }
    (total_extra, split_lb1, extra_sq)
}

fn rolling_fill_remaining(
    rem_cap: &mut [(usize, usize)],
    rem_qty: &mut [usize],
    group_order: &[usize],
    assignments: &mut [Vec<(usize, usize)>],
) {
    // Sort remaining sheets by descending capacity (then sheet index) and fill sequentially so each order
    // touches at most 2 partial boundary sheets instead of sweeping up many 1-piece scraps.
    let mut sheet_order: Vec<usize> = (0..rem_cap.len()).filter(|&i| rem_cap[i].1 > 0).collect();
    sheet_order.sort_by(|&a, &b| rem_cap[b].1.cmp(&rem_cap[a].1).then_with(|| rem_cap[a].0.cmp(&rem_cap[b].0)));

    let mut s_cursor = 0usize;
    for &g in group_order {
        while rem_qty[g] > 0 {
            while s_cursor < sheet_order.len() && rem_cap[sheet_order[s_cursor]].1 == 0 {
                s_cursor += 1;
            }
            if s_cursor >= sheet_order.len() {
                break;
            }
            let pos = sheet_order[s_cursor];
            let take = rem_qty[g].min(rem_cap[pos].1);
            assignments[g].push((rem_cap[pos].0, take));
            rem_cap[pos].1 -= take;
            rem_qty[g] -= take;
        }
    }
}

/// Deterministically assign shared-contour morder groups to sheet slot capacities to minimize order spread.
/// Compares structured exact/multiple/rolling matching against pure sequential rolling fill and returns
/// whichever achieves strictly lower `(total_extra_spread, split_lb1_orders, extra_spread_sq)`.
pub(crate) fn assign_shared_contour_morders(
    sheet_counts: &[(usize, usize)],
    groups: &[MorderGroup],
) -> Vec<Vec<(usize, usize)>> {
    let base_cap: Vec<(usize, usize)> = sheet_counts
        .iter()
        .copied()
        .filter(|&(_, c)| c > 0)
        .collect();
    let group_order_desc: Vec<usize> = {
        let mut v: Vec<usize> = (0..groups.len()).collect();
        v.sort_by(|&a, &b| groups[b].qty.cmp(&groups[a].qty).then_with(|| a.cmp(&b)));
        v
    };

    // Candidate A: exact single-sheet match -> exact multi-sheet full-cap multiples -> single-sheet best-fit -> rolling fill
    let mut cap_a = base_cap.clone();
    let mut qty_a: Vec<usize> = groups.iter().map(|g| g.qty).collect();
    let mut assigns_a: Vec<Vec<(usize, usize)>> = vec![Vec::new(); groups.len()];

    // Pass 1: exact single-sheet match (spread = 1, 0 residue)
    for &g in &group_order_desc {
        let q = qty_a[g];
        if q == 0 {
            continue;
        }
        if let Some(pos) = cap_a.iter().position(|&(_, c)| c == q) {
            assigns_a[g].push((cap_a[pos].0, q));
            cap_a[pos].1 = 0;
            qty_a[g] = 0;
        }
    }

    // Pass 2: single-sheet best-fit containment (spread = 1)
    for &g in &group_order_desc {
        let q = qty_a[g];
        if q == 0 {
            continue;
        }
        let best_pos = cap_a
            .iter()
            .enumerate()
            .filter(|(_, &(_, c))| c >= q)
            .min_by_key(|(_, &(sidx, c))| (c, sidx))
            .map(|(p, _)| p);
        if let Some(pos) = best_pos {
            assigns_a[g].push((cap_a[pos].0, q));
            cap_a[pos].1 -= q;
            qty_a[g] = 0;
        }
    }

    // Pass 3: exact multi-sheet multiples of a uniform full capacity (e.g., qty=28 on four cap=7 sheets -> 0 residue)
    for &g in &group_order_desc {
        let q = qty_a[g];
        if q == 0 {
            continue;
        }
        let mut chosen_cap = 0usize;
        let mut best_k = usize::MAX;
        for &(_, c) in &cap_a {
            if c > 0 && q % c == 0 {
                let k = q / c;
                let avail = cap_a.iter().filter(|&&(_, cc)| cc == c).count();
                if avail >= k && k < best_k {
                    best_k = k;
                    chosen_cap = c;
                }
            }
        }
        if chosen_cap > 0 {
            let mut need = best_k;
            for slot in &mut cap_a {
                if need == 0 {
                    break;
                }
                if slot.1 == chosen_cap {
                    assigns_a[g].push((slot.0, chosen_cap));
                    slot.1 = 0;
                    need -= 1;
                }
            }
            qty_a[g] = 0;
        }
    }

    // Pass 4: sequential rolling fill for all remaining groups (prevents 1-piece scrap fragmentation!)
    rolling_fill_remaining(&mut cap_a, &mut qty_a, &group_order_desc, &mut assigns_a);

    // Candidate B: pure sequential rolling fill in original order (guaranteed upper bound)
    let mut cap_b = base_cap;
    let mut qty_b: Vec<usize> = groups.iter().map(|g| g.qty).collect();
    let mut assigns_b: Vec<Vec<(usize, usize)>> = vec![Vec::new(); groups.len()];
    let orig_order: Vec<usize> = (0..groups.len()).collect();
    rolling_fill_remaining(&mut cap_b, &mut qty_b, &orig_order, &mut assigns_b);

    if score_shared_assignments(&assigns_a, groups) <= score_shared_assignments(&assigns_b, groups) {
        assigns_a
    } else {
        assigns_b
    }
}

pub(crate) fn evaluate_spread_metrics(sheets: &[SheetState], ctx: &SolverContext) -> SpreadMetrics {
    let mut metrics = SpreadMetrics::default();
    if sheets.len() <= 1 {
        return metrics;
    }

    let mut sheet_counts_buf: Vec<(usize, usize)> = Vec::new();
    for (item_idx, info) in ctx.item_order_info.iter().enumerate() {
        if info.total_qty <= 1 {
            continue;
        }
        if info.is_single_morder() {
            let mut spread = 0usize;
            for s in sheets {
                if s.item_count(item_idx) > 0 {
                    spread += 1;
                }
            }
            if spread <= 1 {
                continue;
            }
            let lb = info.single_morder_lb();
            let extra = spread.saturating_sub(lb);
            metrics.total_extra_spread += extra;
            metrics.extra_spread_sq += extra * extra;
            if lb == 1 && spread >= 2 {
                metrics.split_lb1_orders += 1;
            }
        } else {
            sheet_counts_buf.clear();
            for (s_idx, s) in sheets.iter().enumerate() {
                let c = s.item_count(item_idx);
                if c > 0 {
                    sheet_counts_buf.push((s_idx, c));
                }
            }
            if sheet_counts_buf.len() <= 1 {
                continue;
            }
            let assigns = assign_shared_contour_morders(&sheet_counts_buf, &info.groups);
            for (g, g_assigns) in info.groups.iter().zip(assigns.iter()) {
                let spread = g_assigns.len();
                if spread <= 1 {
                    continue;
                }
                let lb = g.min_sheets_lb;
                let extra = spread.saturating_sub(lb);
                metrics.total_extra_spread += extra;
                metrics.extra_spread_sq += extra * extra;
                if g.qty >= 2 && lb == 1 && spread >= 2 {
                    metrics.split_lb1_orders += 1;
                }
            }
        }
    }

    metrics
}

pub(crate) fn evaluate_solution(
    sheets: &[SheetState],
    ctx: &SolverContext,
    req: &SolverRequest,
) -> (SolutionObjective, SpreadMetrics, f64) {
    let specs = &ctx.specs;
    let mut trimmed_total = 0.0f64;
    let mut tail_envelope = 0.0f64;
    let mut tail_part_area = 0.0f64;
    let last_non_empty = sheets.iter().rposition(|s| !s.entries.is_empty());

    for (idx, s) in sheets.iter().enumerate() {
        if s.entries.is_empty() {
            continue;
        }
        let spec = &specs[s.spec_pos];
        if Some(idx) == last_non_empty {
            trimmed_total += estimate_tail_trimmed_area(s, spec, req);
            tail_envelope = sheet_origin_envelope(s, spec);
            tail_part_area = s.part_area(&req.items);
        } else {
            trimmed_total += spec.input.width * spec.input.height;
        }
    }

    let non_empty_count = sheets.iter().filter(|s| !s.entries.is_empty()).count();
    let obj = SolutionObjective {
        billed_area_mm2: trimmed_total.round() as i64,
        sheet_count: non_empty_count,
        tail_envelope_mm2: tail_envelope.round() as i64,
        tail_part_area_mm2: if non_empty_count > 1 {
            tail_part_area.round() as i64
        } else {
            0
        },
        trimming_enabled: req.trimming == 1,
    };
    let spread = evaluate_spread_metrics(sheets, ctx);
    (obj, spread, trimmed_total)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn make_sol(unplaced: usize, obj: SolutionObjective) -> Solution {
        Solution {
            sheets: Vec::new(),
            unplaced_items: (0..unplaced).collect(),
            objective: obj,
            spread: SpreadMetrics::default(),
            estimated_trimmed_area: obj.billed_area_mm2 as f64,
        }
    }

    #[test]
    fn objective_lexicographic_ordering() {
        let a = SolutionObjective {
            billed_area_mm2: 100_000,
            sheet_count: 3,
            tail_envelope_mm2: 99_999,
            tail_part_area_mm2: 50_000,
            trimming_enabled: true,
        };
        let b = SolutionObjective {
            billed_area_mm2: 100_001,
            sheet_count: 1,
            tail_envelope_mm2: 1,
            tail_part_area_mm2: 0,
            trimming_enabled: true,
        };
        assert!(a < b, "billed_area_mm2 must strictly dominate all lower tiers");

        let c = SolutionObjective {
            billed_area_mm2: 100_000,
            sheet_count: 2,
            tail_envelope_mm2: 99_999,
            tail_part_area_mm2: 50_000,
            trimming_enabled: true,
        };
        assert!(c < a, "equal billed_area_mm2 must prefer fewer sheets");

        let d = SolutionObjective {
            billed_area_mm2: 100_000,
            sheet_count: 2,
            tail_envelope_mm2: 99_998,
            tail_part_area_mm2: 60_000,
            trimming_enabled: true,
        };
        assert!(d < c, "trimming=1 must prefer smaller tail envelope");

        let e = SolutionObjective {
            billed_area_mm2: 100_000,
            sheet_count: 2,
            tail_envelope_mm2: 99_998,
            tail_part_area_mm2: 59_999,
            trimming_enabled: true,
        };
        assert!(e < d, "trimming=1 equal top 3 must prefer smaller tail part area");
    }

    #[test]
    fn objective_trim0_prioritizes_tail_part_area() {
        let base = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 630_000,
                sheet_count: 3,
                tail_envelope_mm2: 150_000,
                tail_part_area_mm2: 50_000,
                trimming_enabled: false,
            },
        );
        // Fewer tail parts even if envelope grew slightly must WIN when trimming == 0
        let drained_bigger_env = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 630_000,
                sheet_count: 3,
                tail_envelope_mm2: 165_000,
                tail_part_area_mm2: 40_000,
                trimming_enabled: false,
            },
        );
        assert!(drained_bigger_env.is_better_than(&base));
        assert!(is_significant_improvement(&base, &drained_bigger_env));

        // Same tail part area -> fall back to tail envelope
        let same_part_smaller_env_199 = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 630_000,
                sheet_count: 3,
                tail_envelope_mm2: 149_801,
                tail_part_area_mm2: 50_000,
                trimming_enabled: false,
            },
        );
        assert!(same_part_smaller_env_199.is_better_than(&base));
        assert!(!is_significant_improvement(&base, &same_part_smaller_env_199));

        let same_part_smaller_env_200 = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 630_000,
                sheet_count: 3,
                tail_envelope_mm2: 149_800,
                tail_part_area_mm2: 50_000,
                trimming_enabled: false,
            },
        );
        assert!(is_significant_improvement(&base, &same_part_smaller_env_200));
    }

    #[test]
    fn unplaced_gates_outside_objective() {
        let complete = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 500_000,
                sheet_count: 2,
                tail_envelope_mm2: 200_000,
                tail_part_area_mm2: 50_000,
                trimming_enabled: true,
            },
        );
        let incomplete = make_sol(
            1,
            SolutionObjective {
                billed_area_mm2: 100_000,
                sheet_count: 1,
                tail_envelope_mm2: 10_000,
                tail_part_area_mm2: 0,
                trimming_enabled: true,
            },
        );
        assert!(complete.is_better_than(&incomplete));
        assert!(!incomplete.is_better_than(&complete));
        assert!(!complete.is_equal_rank(&incomplete));
    }

    #[test]
    fn significant_improvement_tiered_thresholds() {
        let base = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 315_000,
                sheet_count: 2,
                tail_envelope_mm2: 200_000,
                tail_part_area_mm2: 40_000,
                trimming_enabled: true,
            },
        );
        let billed_down_1 = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 314_999,
                sheet_count: 2,
                tail_envelope_mm2: 200_000,
                tail_part_area_mm2: 40_000,
                trimming_enabled: true,
            },
        );
        assert!(is_significant_improvement(&base, &billed_down_1));

        let env_down_199 = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 315_000,
                sheet_count: 2,
                tail_envelope_mm2: 199_801,
                tail_part_area_mm2: 40_000,
                trimming_enabled: true,
            },
        );
        assert!(!is_significant_improvement(&base, &env_down_199));

        let env_down_200 = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 315_000,
                sheet_count: 2,
                tail_envelope_mm2: 199_800,
                tail_part_area_mm2: 40_000,
                trimming_enabled: true,
            },
        );
        assert!(is_significant_improvement(&base, &env_down_200));

        let env_down_50_and_part_down = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 315_000,
                sheet_count: 2,
                tail_envelope_mm2: 199_950,
                tail_part_area_mm2: 39_990,
                trimming_enabled: true,
            },
        );
        assert!(is_significant_improvement(&base, &env_down_50_and_part_down));

        let part_down_1 = make_sol(
            0,
            SolutionObjective {
                billed_area_mm2: 315_000,
                sheet_count: 2,
                tail_envelope_mm2: 200_000,
                tail_part_area_mm2: 39_999,
                trimming_enabled: true,
            },
        );
        assert!(is_significant_improvement(&base, &part_down_1));
    }

    #[test]
    fn no_improve_limit_scaling_and_disable() {
        assert_eq!(compute_no_improve_limit(30, 2, 10_000, Some(0)), usize::MAX);
        assert_eq!(compute_no_improve_limit(30, 2, 10_000, Some(500)), 500);

        let short_single = compute_no_improve_limit(30, 1, 2_500, None);
        assert_eq!(short_single, 65);
        let short_multi = compute_no_improve_limit(30, 2, 2_500, None);
        assert_eq!(short_multi, 80);

        let long_multi = compute_no_improve_limit(30, 2, 15_000, None);
        assert_eq!(long_multi, 480);

        let small_short = compute_no_improve_limit(1, 1, 2_500, None);
        assert_eq!(small_short, 120);
        let large_short = compute_no_improve_limit(100, 1, 2_500, None);
        assert_eq!(large_short, 55);

        // Phase 2 scaling: base in [70, 140], budget scale clamped to [1.0, 3.0]
        assert_eq!(compute_phase2_no_improve_limit(50, 2_500, None), 90);
        assert_eq!(compute_phase2_no_improve_limit(50, 5_000, None), 180);
        assert_eq!(compute_phase2_no_improve_limit(50, 20_000, None), 270);
        assert_eq!(compute_phase2_no_improve_limit(100, 5_000, None), 140);
        assert_eq!(compute_phase2_no_improve_limit(50, 5_000, Some(0)), usize::MAX);
    }

    fn make_sol_with_spread(unplaced: usize, obj: SolutionObjective, spread: SpreadMetrics) -> Solution {
        Solution {
            sheets: Vec::new(),
            unplaced_items: (0..unplaced).collect(),
            objective: obj,
            spread,
            estimated_trimmed_area: obj.billed_area_mm2 as f64,
        }
    }

    #[test]
    fn phase2_guard_enforces_hard_caps_and_lexicographic_spread_order() {
        let anchor = make_sol_with_spread(
            0,
            SolutionObjective {
                billed_area_mm2: 1_000_000,
                sheet_count: 4,
                tail_envelope_mm2: 200_000,
                tail_part_area_mm2: 80_000,
                trimming_enabled: true,
            },
            SpreadMetrics {
                total_extra_spread: 8,
                split_lb1_orders: 5,
                extra_spread_sq: 16,
            },
        );
        let guard = Phase2Guard::from_anchor(&anchor, 0.01);
        assert_eq!(guard.max_sheets, 4);
        assert_eq!(guard.max_billed_area_mm2, 1_010_000);

        // Within 1% area cap and strictly fewer extra spread -> accepted
        let consolidated = make_sol_with_spread(
            0,
            SolutionObjective {
                billed_area_mm2: 1_009_500,
                sheet_count: 4,
                tail_envelope_mm2: 210_000,
                tail_part_area_mm2: 85_000,
                trimming_enabled: true,
            },
            SpreadMetrics {
                total_extra_spread: 3,
                split_lb1_orders: 2,
                extra_spread_sq: 5,
            },
        );
        assert!(consolidated.is_better_phase2(&anchor, &guard));
        assert!(is_significant_phase2_improvement(&anchor, &consolidated, &guard));

        // Exceeding 1% area cap -> strictly rejected even with 0 spread
        let over_area = make_sol_with_spread(
            0,
            SolutionObjective {
                billed_area_mm2: 1_010_001,
                sheet_count: 4,
                tail_envelope_mm2: 210_000,
                tail_part_area_mm2: 85_000,
                trimming_enabled: true,
            },
            SpreadMetrics::default(),
        );
        assert!(!guard.allows(&over_area));
        assert!(!over_area.is_better_phase2(&anchor, &guard));

        // Opening an extra sheet -> strictly rejected even within area cap
        let extra_sheet = make_sol_with_spread(
            0,
            SolutionObjective {
                billed_area_mm2: 1_000_000,
                sheet_count: 5,
                tail_envelope_mm2: 100_000,
                tail_part_area_mm2: 20_000,
                trimming_enabled: true,
            },
            SpreadMetrics::default(),
        );
        assert!(!guard.allows(&extra_sheet));
        assert!(!extra_sheet.is_better_phase2(&anchor, &guard));

        // Equal spread -> reclaims billed_area_mm2
        let reclaimed = make_sol_with_spread(
            0,
            SolutionObjective {
                billed_area_mm2: 1_002_000,
                sheet_count: 4,
                tail_envelope_mm2: 202_000,
                tail_part_area_mm2: 82_000,
                trimming_enabled: true,
            },
            consolidated.spread,
        );
        assert!(reclaimed.is_better_phase2(&consolidated, &guard));
        assert!(is_significant_phase2_improvement(&consolidated, &reclaimed, &guard));
    }

    #[test]
    fn shared_contour_assignment_minimizes_spread() {
        let groups = vec![
            MorderGroup {
                instance_indices: (0..28).collect(),
                qty: 28,
                min_sheets_lb: 4,
            },
            MorderGroup {
                instance_indices: (28..48).collect(),
                qty: 20,
                min_sheets_lb: 3,
            },
            MorderGroup {
                instance_indices: (48..55).collect(),
                qty: 7,
                min_sheets_lb: 1,
            },
        ];
        // 8 sheets of capacity 7 (total 56 >= 55)
        let sheet_counts: Vec<(usize, usize)> = (0..8).map(|i| (i, 7)).collect();
        let assigns = assign_shared_contour_morders(&sheet_counts, &groups);
        // qty=7 matches 1 full sheet exactly
        assert_eq!(assigns[2].len(), 1);
        assert_eq!(assigns[2][0].1, 7);
        // qty=28 takes 4 full sheets -> spread 4 (not 5!)
        assert_eq!(assigns[0].len(), 4);
        assert_eq!(assigns[0].iter().map(|&(_, c)| c).sum::<usize>(), 28);
        // qty=20 takes 3 sheets [7, 7, 6] -> spread 3 (not 4!)
        assert_eq!(assigns[1].len(), 3);
        assert_eq!(assigns[1].iter().map(|&(_, c)| c).sum::<usize>(), 20);
    }

    #[test]
    fn shared_contour_assignment_avoids_scrap_fragmentation() {
        // Regression for 0121881827-like workload: 1x28 + 12x20 + 1x16 = 284 on 41 sheets of cap 7 (287 slots)
        let mut groups = Vec::new();
        let mut cursor = 0usize;
        for &q in &[28usize, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 16] {
            groups.push(MorderGroup {
                instance_indices: (cursor..cursor + q).collect(),
                qty: q,
                min_sheets_lb: 2,
            });
            cursor += q;
        }
        let sheet_counts: Vec<(usize, usize)> = (0..41).map(|i| (i, 7)).collect();
        let assigns = assign_shared_contour_morders(&sheet_counts, &groups);
        let max_spread = assigns.iter().map(|a| a.len()).max().unwrap_or(0);
        // Must NEVER fragment the last order into 14 1-piece scraps!
        assert!(max_spread <= 4, "expected max_spread <= 4, got {max_spread}");
        // qty=28 gets exact 4 full sheets of 7
        assert_eq!(assigns[0].len(), 4);
    }
}
