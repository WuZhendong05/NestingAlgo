use crate::model::{PreparedSpec, SheetState};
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

#[derive(Clone)]
pub(crate) struct Solution {
    pub(crate) sheets: Vec<SheetState>,
    pub(crate) unplaced_items: Vec<usize>,
    pub(crate) objective: SolutionObjective,
    pub(crate) estimated_trimmed_area: f64,
}

impl Solution {
    pub(crate) fn is_better_than(&self, other: &Self) -> bool {
        if self.unplaced_items.len() != other.unplaced_items.len() {
            return self.unplaced_items.len() < other.unplaced_items.len();
        }
        self.objective < other.objective
    }

    pub(crate) fn is_equal_rank(&self, other: &Self) -> bool {
        self.unplaced_items.len() == other.unplaced_items.len() && self.objective == other.objective
    }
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

pub(crate) fn evaluate_solution(
    sheets: &[SheetState],
    specs: &[PreparedSpec],
    req: &SolverRequest,
) -> (SolutionObjective, f64) {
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
    (obj, trimmed_total)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn make_sol(unplaced: usize, obj: SolutionObjective) -> Solution {
        Solution {
            sheets: Vec::new(),
            unplaced_items: (0..unplaced).collect(),
            objective: obj,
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
    }
}
