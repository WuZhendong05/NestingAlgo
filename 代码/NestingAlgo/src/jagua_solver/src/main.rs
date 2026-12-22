use anyhow::{Context, Result};
use jagua_rs::collision_detection::hazards::filter::NoFilter;
use jagua_rs::collision_detection::CDEConfig;
use jagua_rs::entities::{Container, Item, Layout, PItemKey};
use jagua_rs::geometry::fail_fast::SPSurrogateConfig;
use jagua_rs::geometry::geo_traits::Transformable;
use jagua_rs::geometry::{DTransformation, Transformation};
use jagua_rs::io::export::int_to_ext_transformation;
use jagua_rs::io::ext_repr::{ExtContainer, ExtItem, ExtOrientation, ExtRotation, ExtSPolygon, ExtShape};
use jagua_rs::io::import::Importer;
use rand::rngs::StdRng;
use rand::seq::SliceRandom;
use rand::{Rng, SeedableRng};
use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::env;
use std::f32::consts::PI;
use std::fs;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

// ---------------------------------------------------------------------------
// JSON Protocol (matches C++ JaguaRepairStrategyAdapter)
// ---------------------------------------------------------------------------

#[derive(Debug, Deserialize)]
#[serde(rename_all = "camelCase")]
struct SolverRequest {
    #[allow(dead_code)]
    task_id: String,
    #[serde(default = "default_time_budget_ms")]
    time_budget_ms: u64,
    #[serde(default)]
    max_no_improve: Option<usize>,
    #[serde(default)]
    threads: Option<usize>,
    #[serde(default)]
    trimming: i32,
    #[serde(default)]
    trimming_gap: f64,
    #[serde(default)]
    trimming_min_width: f64,
    #[serde(default)]
    trimming_min_length: f64,
    #[serde(default = "default_max_tool_merge")]
    max_tool_merge: usize,
    sheets: Vec<SheetInput>,
    items: Vec<ItemInput>,
}

fn default_time_budget_ms() -> u64 {
    2500
}

fn default_max_tool_merge() -> usize {
    24
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
struct SheetInput {
    spec_index: usize,
    #[allow(dead_code)]
    sheet_id: String,
    size_type: String,
    width: f64,
    height: f64,
    margin_left: f64,
    margin_right: f64,
    margin_bottom: f64,
    margin_top: f64,
    part_spacing: f64,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
struct ItemInput {
    contour_id: String,
    instance_ids: Vec<String>,
    outer_polygon: Vec<[f64; 2]>,
    #[serde(default = "default_rotations")]
    allowed_rotations: Vec<f64>,
    #[serde(default)]
    outer_area: f64,
    #[serde(default)]
    tools: Vec<String>,
}

fn default_rotations() -> Vec<f64> {
    vec![0.0, 90.0, 180.0, 270.0]
}

#[derive(Debug, Serialize)]
#[serde(rename_all = "camelCase")]
struct SolverResponse {
    status: String,
    error: Option<String>,
    elapsed_ms: u64,
    sheets: Vec<SheetPlacementOutput>,
    unplaced_instance_ids: Vec<String>,
    stats: SolverStats,
}

#[derive(Debug, Serialize)]
#[serde(rename_all = "camelCase")]
struct SheetPlacementOutput {
    spec_index: usize,
    placements: Vec<PlacementOutput>,
}

#[derive(Debug, Serialize)]
#[serde(rename_all = "camelCase")]
struct PlacementOutput {
    instance_id: String,
    contour_id: String,
    x: f64,
    y: f64,
    rotation_deg: f64,
}

#[derive(Debug, Default, Serialize)]
#[serde(rename_all = "camelCase")]
struct SolverStats {
    iterations: usize,
    improvements: usize,
    no_improve_limit: usize,
    no_improve_streak: usize,
    stopped_early: bool,
    last_improve_iter: usize,
    last_improve_ms: u64,
    threads_used: usize,
    winning_worker: usize,
    winning_strategy: String,
    estimated_trimmed_area: f64,
    sheet_count: usize,
}

/// Adaptive stagnation early-stop threshold N based on part count and sheet count.
/// Key empirical finding:
/// - Small orders (<=15 parts) run each R&R iteration in ~2-5ms, so they need a larger N (~100..120)
///   to explore rotation/permutation combinations without premature convergence (still finishes in ~0.5-0.8s).
/// - Medium/large orders (35..100+ parts) take ~20-50ms per iteration, so N=55 (+15 if multi-sheet => 70)
///   balances thorough compaction with fast early-stop.
fn compute_no_improve_limit(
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

// ---------------------------------------------------------------------------
// Internal geometry & helper structs
// ---------------------------------------------------------------------------

#[derive(Clone)]
struct PreparedSpec {
    input: SheetInput,
    usable_min_x: f32,
    usable_min_y: f32,
    usable_max_x: f32,
    usable_max_y: f32,
    #[allow(dead_code)]
    usable_w: f32,
    #[allow(dead_code)]
    usable_h: f32,
    sep_eff: f32,
    container: Container,
    items: Vec<Arc<Item>>,
    // Per item_idx -> per rot_idx: (rot_deg, rot_rad, inflated half-extents / bbox after pre_transform+rot)
    rot_meta: Vec<Vec<RotMeta>>,
}

#[derive(Clone, Copy)]
struct RotMeta {
    deg: f32,
    rad: f32,
    // Internal shape_cd bbox when placed with translation (0, 0) at this rotation
    min_x: f32,
    min_y: f32,
    max_x: f32,
    max_y: f32,
    // Original polygon bbox after rotating around (0,0) by rad, used for exact C++ coordinate export
    orig_rot_min_x: f64,
    orig_rot_min_y: f64,
    orig_rot_w: f64,
    orig_rot_h: f64,
}

#[derive(Clone, Copy)]
enum PlacementObjective {
    MinimizeTrimmedArea,
    CompactX,
    CompactY,
    BottomLeft,
}

// ---------------------------------------------------------------------------
// Fast Tool Bitmask (hard constraint: per-sheet unique tool count <= max_tool_merge)
// ---------------------------------------------------------------------------

#[derive(Clone, Default)]
struct ToolMask {
    lo: [u64; 4], // Inline fast path for up to 256 distinct tools (zero heap alloc)
    extra: Vec<u64>,
}

impl ToolMask {
    fn from_ids(ids: &[usize]) -> Self {
        let mut mask = Self::default();
        for &id in ids {
            let word = id / 64;
            let bit = 1u64 << (id % 64);
            if word < 4 {
                mask.lo[word] |= bit;
            } else {
                let extra_idx = word - 4;
                if mask.extra.len() <= extra_idx {
                    mask.extra.resize(extra_idx + 1, 0);
                }
                mask.extra[extra_idx] |= bit;
            }
        }
        mask
    }

    #[inline]
    fn clear(&mut self) {
        self.lo = [0; 4];
        self.extra.clear();
    }

    #[inline]
    fn or_assign(&mut self, other: &Self) {
        for i in 0..4 {
            self.lo[i] |= other.lo[i];
        }
        if !other.extra.is_empty() {
            if self.extra.len() < other.extra.len() {
                self.extra.resize(other.extra.len(), 0);
            }
            for (a, &b) in self.extra.iter_mut().zip(other.extra.iter()) {
                *a |= b;
            }
        }
    }

    #[inline]
    fn union_count(&self, other: &Self) -> usize {
        let mut total = 0u32;
        for i in 0..4 {
            total += (self.lo[i] | other.lo[i]).count_ones();
        }
        if !self.extra.is_empty() || !other.extra.is_empty() {
            let max_len = self.extra.len().max(other.extra.len());
            for i in 0..max_len {
                let a = self.extra.get(i).copied().unwrap_or(0);
                let b = other.extra.get(i).copied().unwrap_or(0);
                total += (a | b).count_ones();
            }
        }
        total as usize
    }
}

struct SolverContext {
    specs: Vec<PreparedSpec>,
    specs_by_area_asc: Vec<usize>,
    spec_full_areas: Vec<f64>,
    spec_usable_areas: Vec<f64>,
    // item_fits_spec[spec_pos][item_idx] == true iff item fits on empty sheet of spec_pos
    item_fits_spec: Vec<Vec<bool>>,
    item_tool_masks: Vec<ToolMask>,
    max_tool_merge: usize,
    has_tools: bool,
}

impl SolverContext {
    fn build(specs: Vec<PreparedSpec>, req: &SolverRequest) -> Self {
        let mut specs_by_area_asc: Vec<usize> = (0..specs.len()).collect();
        let spec_full_areas: Vec<f64> = specs
            .iter()
            .map(|s| s.input.width * s.input.height)
            .collect();
        let spec_usable_areas: Vec<f64> = specs
            .iter()
            .map(|s| (s.usable_w as f64) * (s.usable_h as f64))
            .collect();
        specs_by_area_asc.sort_by(|&a, &b| {
            spec_full_areas[a]
                .partial_cmp(&spec_full_areas[b])
                .unwrap_or(std::cmp::Ordering::Equal)
        });

        // Precompute geometric item-to-spec compatibility table
        let mut item_fits_spec = Vec::with_capacity(specs.len());
        for spec in &specs {
            let empty_layout = Layout::new(spec.container.clone());
            let half_sep = spec.sep_eff * 0.5;
            let mut fits_vec = Vec::with_capacity(req.items.len());
            for item_idx in 0..req.items.len() {
                let item = &spec.items[item_idx];
                let mut fits = false;
                for rm in &spec.rot_meta[item_idx] {
                    let min_tx = spec.usable_min_x - half_sep - rm.min_x;
                    let max_tx = spec.usable_max_x + half_sep - rm.max_x;
                    let min_ty = spec.usable_min_y - half_sep - rm.min_y;
                    let max_ty = spec.usable_max_y + half_sep - rm.max_y;
                    if min_tx <= max_tx + 1e-4 && min_ty <= max_ty + 1e-4 {
                        let cx = 0.5 * (min_tx + max_tx);
                        let cy = 0.5 * (min_ty + max_ty);
                        if is_collision_free_at(&empty_layout, item, rm.rad, cx, cy, rm, spec) {
                            fits = true;
                            break;
                        }
                    }
                }
                fits_vec.push(fits);
            }
            item_fits_spec.push(fits_vec);
        }

        // Map unique tool names to dense bit IDs
        let mut tool_id_map: HashMap<&str, usize> = HashMap::new();
        let mut item_tool_masks = Vec::with_capacity(req.items.len());
        let mut has_tools = false;
        for it in &req.items {
            let mut ids = Vec::with_capacity(it.tools.len());
            for t in &it.tools {
                let next_id = tool_id_map.len();
                let id = *tool_id_map.entry(t.as_str()).or_insert(next_id);
                ids.push(id);
            }
            if !ids.is_empty() {
                has_tools = true;
            }
            item_tool_masks.push(ToolMask::from_ids(&ids));
        }

        Self {
            specs,
            specs_by_area_asc,
            spec_full_areas,
            spec_usable_areas,
            item_fits_spec,
            item_tool_masks,
            max_tool_merge: req.max_tool_merge,
            has_tools,
        }
    }
}

#[derive(Clone)]
struct SheetState {
    spec_pos: usize, // index into prepared_specs
    layout: Layout,
    // Keep track of each placed item's (item_idx, pkey, rot_idx, world_bbox)
    entries: Vec<PlacedEntry>,
    tool_mask: ToolMask,
}

#[derive(Clone, Copy)]
struct PlacedEntry {
    item_idx: usize,
    pkey: PItemKey,
    rot_idx: usize,
    d_transf: DTransformation,
    bbox_min_x: f32,
    bbox_min_y: f32,
    bbox_max_x: f32,
    bbox_max_y: f32,
}

impl SheetState {
    fn new(spec_pos: usize, container: Container) -> Self {
        Self {
            spec_pos,
            layout: Layout::new(container),
            entries: Vec::new(),
            tool_mask: ToolMask::default(),
        }
    }

    #[inline]
    fn can_accept_tools(&self, item_idx: usize, ctx: &SolverContext) -> bool {
        if !ctx.has_tools || ctx.max_tool_merge == 0 {
            return true;
        }
        self.tool_mask.union_count(&ctx.item_tool_masks[item_idx]) <= ctx.max_tool_merge
    }

    fn bounds(&self) -> (f32, f32) {
        let mut max_x = 0.0f32;
        let mut max_y = 0.0f32;
        for e in &self.entries {
            if e.bbox_max_x > max_x {
                max_x = e.bbox_max_x;
            }
            if e.bbox_max_y > max_y {
                max_y = e.bbox_max_y;
            }
        }
        (max_x, max_y)
    }

    fn add_entry(
        &mut self,
        item: &Arc<Item>,
        item_idx: usize,
        rot_idx: usize,
        d_transf: DTransformation,
        rm: &RotMeta,
        item_tool_mask: &ToolMask,
    ) {
        let pk = self.layout.place_item(item, d_transf);
        let (tx, ty) = d_transf.translation();
        self.entries.push(PlacedEntry {
            item_idx,
            pkey: pk,
            rot_idx,
            d_transf,
            bbox_min_x: rm.min_x + tx,
            bbox_min_y: rm.min_y + ty,
            bbox_max_x: rm.max_x + tx,
            bbox_max_y: rm.max_y + ty,
        });
        self.tool_mask.or_assign(item_tool_mask);
    }

    fn remove_entry_at(&mut self, idx: usize, item_tool_masks: &[ToolMask]) -> PlacedEntry {
        let entry = self.entries.swap_remove(idx);
        self.layout.remove_item(entry.pkey);
        self.tool_mask.clear();
        for e in &self.entries {
            self.tool_mask.or_assign(&item_tool_masks[e.item_idx]);
        }
        entry
    }
}

#[derive(Clone, Copy, Debug)]
struct SolutionObjective {
    billed_area_mm2: i64,    // 1. Total billed sheet area (smaller is better)
    sheet_count: usize,      // 2. Total non-empty sheet count (smaller is better)
    tail_envelope_mm2: i64,  // 3/4. Tail sheet origin-anchored envelope area (smaller is better)
    tail_part_area_mm2: i64, // 3/4. Multi-sheet only (0 for single-sheet): sum of tail sheet part areas
    trimming_enabled: bool,  // When true, prioritize tail_envelope; when false, prioritize tail_part_area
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
struct Solution {
    sheets: Vec<SheetState>,
    unplaced_items: Vec<usize>,
    objective: SolutionObjective,
    estimated_trimmed_area: f64,
}

impl Solution {
    fn is_better_than(&self, other: &Self) -> bool {
        if self.unplaced_items.len() != other.unplaced_items.len() {
            return self.unplaced_items.len() < other.unplaced_items.len();
        }
        self.objective < other.objective
    }

    fn is_equal_rank(&self, other: &Self) -> bool {
        self.unplaced_items.len() == other.unplaced_items.len() && self.objective == other.objective
    }
}

fn is_significant_improvement(prev: &Solution, next: &Solution) -> bool {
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
// Polygon cleaning & preparation
// ---------------------------------------------------------------------------

fn clean_polygon(raw: &[[f64; 2]]) -> Vec<(f32, f32)> {
    let mut pts: Vec<(f32, f32)> = Vec::with_capacity(raw.len());
    for &[x, y] in raw {
        let p = (x as f32, y as f32);
        if let Some(&last) = pts.last() {
            if (p.0 - last.0).hypot(p.1 - last.1) < 1e-4 {
                continue;
            }
        }
        pts.push(p);
    }
    while pts.len() >= 2 {
        let first = pts[0];
        let last = *pts.last().unwrap();
        if (first.0 - last.0).hypot(first.1 - last.1) < 1e-4 {
            pts.pop();
        } else {
            break;
        }
    }
    // Ensure counter-clockwise winding (positive signed area)
    let mut area2 = 0.0f64;
    for i in 0..pts.len() {
        let a = pts[i];
        let b = pts[(i + 1) % pts.len()];
        area2 += (a.0 as f64) * (b.1 as f64) - (b.0 as f64) * (a.1 as f64);
    }
    if area2 < 0.0 {
        pts.reverse();
    }
    pts
}

fn prepare_spec(sheet: &SheetInput, items_input: &[ItemInput]) -> Result<PreparedSpec> {
    // Extra safety margin (0.04 mm) to guarantee 100% pass under C++ 1e-3 mm geometry validator
    let safety_gap = if sheet.part_spacing > 0.0 { 0.04 } else { 0.01 };
    let sep_eff = (sheet.part_spacing.max(0.0) + safety_gap) as f32;
    let edge_pad = 0.02f32;

    let usable_min_x = sheet.margin_left as f32 + edge_pad;
    let usable_min_y = sheet.margin_bottom as f32 + edge_pad;
    let usable_max_x = (sheet.width - sheet.margin_right) as f32 - edge_pad;
    let usable_max_y = (sheet.height - sheet.margin_top) as f32 - edge_pad;
    let usable_w = (usable_max_x - usable_min_x).max(0.0);
    let usable_h = (usable_max_y - usable_min_y).max(0.0);

    let cde_config = CDEConfig {
        item_surrogate_config: SPSurrogateConfig {
            n_pole_limits: [(64, 0.0), (16, 0.75), (8, 0.90)],
            ff_pole_area_ratio: 0.75,
        },
    };

    // jagua-rs inflates items by sep_eff/2 AND deflates container by sep_eff/2.
    // To keep original items flushable to [usable_min, usable_max] while maintaining
    // >= sep_eff distance between any two items, expand container outer box by sep_eff on all sides.
    let importer = Importer::new(cde_config, Some(0.002), None)
        .with_min_item_separation(sep_eff)?;

    let ext_cont = ExtContainer {
        id: sheet.spec_index as u64,
        shape: ExtShape::Rectangle {
            x_min: usable_min_x - sep_eff,
            y_min: usable_min_y - sep_eff,
            width: usable_w + 2.0 * sep_eff,
            height: usable_h + 2.0 * sep_eff,
        },
        zones: vec![],
    };
    let container = importer
        .import_container(&ext_cont)
        .with_context(|| format!("failed to import container spec {}", sheet.size_type))?;

    let mut items = Vec::with_capacity(items_input.len());
    let mut rot_meta = Vec::with_capacity(items_input.len());

    for (idx, item_in) in items_input.iter().enumerate() {
        let poly = clean_polygon(&item_in.outer_polygon);
        let rots: Vec<f32> = if item_in.allowed_rotations.is_empty() {
            vec![0.0, 90.0, 180.0, 270.0]
        } else {
            item_in.allowed_rotations.iter().map(|&r| r as f32).collect()
        };

        let ext_item = ExtItem {
            id: idx as u64,
            orientation: ExtOrientation {
                rotation: ExtRotation::Discrete { angles: rots.clone() },
                reflection_axes: vec![],
            },
            shape: ExtShape::SimplePolygon(ExtSPolygon(poly.clone())),
            min_quality: None,
        };
        let item = importer
            .import_item(&ext_item, idx)
            .with_context(|| format!("failed to import item contour {}", item_in.contour_id))?;

        let mut metas = Vec::with_capacity(rots.len());
        for &deg in &rots {
            let rad = (deg.rem_euclid(360.0)) * PI / 180.0;
            let tf: Transformation = DTransformation::new(rad, (0.0, 0.0)).into();
            let cd_rot = item.shape_cd().transform_clone(&tf);
            let bb = cd_rot.bbox();

            // Compute exact original polygon rotated bounds for C++ export
            let rad64 = (deg as f64).rem_euclid(360.0) * std::f64::consts::PI / 180.0;
            let cos_r = rad64.cos();
            let sin_r = rad64.sin();
            let mut omin_x = f64::INFINITY;
            let mut omin_y = f64::INFINITY;
            let mut omax_x = f64::NEG_INFINITY;
            let mut omax_y = f64::NEG_INFINITY;
            for &[ox, oy] in &item_in.outer_polygon {
                let rx = ox * cos_r - oy * sin_r;
                let ry = ox * sin_r + oy * cos_r;
                if rx < omin_x { omin_x = rx; }
                if ry < omin_y { omin_y = ry; }
                if rx > omax_x { omax_x = rx; }
                if ry > omax_y { omax_y = ry; }
            }

            metas.push(RotMeta {
                deg: deg.rem_euclid(360.0),
                rad,
                min_x: bb.x_min,
                min_y: bb.y_min,
                max_x: bb.x_max,
                max_y: bb.y_max,
                orig_rot_min_x: omin_x,
                orig_rot_min_y: omin_y,
                orig_rot_w: (omax_x - omin_x).max(0.0),
                orig_rot_h: (omax_y - omin_y).max(0.0),
            });
        }

        items.push(item);
        rot_meta.push(metas);
    }

    // Read the actual deflated CDE container bbox directly from jagua-rs and shrink
    // by a tiny 0.02 mm epsilon so every pose satisfies jagua-rs's strict `<` inside check.
    let c_bb = container.outer_cd().bbox();
    let strict_pad = 0.02f32;
    let half_sep = sep_eff * 0.5;
    let inner_min_x = c_bb.x_min + strict_pad;
    let inner_min_y = c_bb.y_min + strict_pad;
    let inner_max_x = c_bb.x_max - strict_pad;
    let inner_max_y = c_bb.y_max - strict_pad;
    let _ = half_sep;

    Ok(PreparedSpec {
        input: sheet.clone(),
        usable_min_x: inner_min_x + sep_eff * 0.5,
        usable_min_y: inner_min_y + sep_eff * 0.5,
        usable_max_x: inner_max_x - sep_eff * 0.5,
        usable_max_y: inner_max_y - sep_eff * 0.5,
        usable_w,
        usable_h,
        sep_eff,
        container,
        items,
        rot_meta,
    })
}

// ---------------------------------------------------------------------------
// Fast CDE collision check & binary-search slide-down-left compaction
// ---------------------------------------------------------------------------

#[inline]
fn is_collision_free_at(
    layout: &Layout,
    item: &Item,
    rad: f32,
    tx: f32,
    ty: f32,
    rm: &RotMeta,
    spec: &PreparedSpec,
) -> bool {
    // Quick bbox containment check in internal inflated coordinates
    // Deflated container bounds are [usable_min - sep/2, usable_max + sep/2]
    // Use tiny 1e-3 epsilon so f32 rounding on exact min_tx/min_ty doesn't falsely reject;
    // jagua-rs exact CDE check below still enforces strict container containment.
    let half_sep = spec.sep_eff * 0.5;
    const BBOX_EPS: f32 = 1e-3;
    if rm.min_x + tx < spec.usable_min_x - half_sep - BBOX_EPS
        || rm.max_x + tx > spec.usable_max_x + half_sep + BBOX_EPS
        || rm.min_y + ty < spec.usable_min_y - half_sep - BBOX_EPS
        || rm.max_y + ty > spec.usable_max_y + half_sep + BBOX_EPS
    {
        return false;
    }

    let cde = layout.cde();
    let tf: Transformation = DTransformation::new(rad, (tx, ty)).into();
    let shape_cd = item.shape_cd();
    if cde.detect_surrogate_collision(shape_cd.surrogate(), &tf, &NoFilter) {
        return false;
    }
    let transformed = shape_cd.transform_clone(&tf);
    !cde.detect_poly_collision(&transformed, &NoFilter)
}

/// Binary-search slide along (-dx, -dy) directions until flush against hazards or margins.
fn slide_compact(
    layout: &Layout,
    item: &Item,
    rm: &RotMeta,
    spec: &PreparedSpec,
    mut tx: f32,
    mut ty: f32,
    prefer_x_first: bool,
) -> (f32, f32) {
    let half_sep = spec.sep_eff * 0.5;
    let min_tx = spec.usable_min_x - half_sep - rm.min_x;
    let min_ty = spec.usable_min_y - half_sep - rm.min_y;

    let slide_axis = |cur_tx: &mut f32, cur_ty: &mut f32, dx_dir: f32, dy_dir: f32| {
        let max_step = if dx_dir < 0.0 && dy_dir < 0.0 {
            ((*cur_tx - min_tx).max(0.0)).min((*cur_ty - min_ty).max(0.0))
        } else if dx_dir < 0.0 {
            (*cur_tx - min_tx).max(0.0)
        } else {
            (*cur_ty - min_ty).max(0.0)
        };
        if max_step <= 0.15 {
            return;
        }
        // First try full jump (very often succeeds on empty/open space!)
        let full_tx = *cur_tx + dx_dir * max_step;
        let full_ty = *cur_ty + dy_dir * max_step;
        if is_collision_free_at(layout, item, rm.rad, full_tx, full_ty, rm, spec) {
            *cur_tx = full_tx;
            *cur_ty = full_ty;
            return;
        }
        // Exponential probe + binary search
        let mut lo = 0.0f32;
        let mut hi = max_step;
        // Shrink hi quickly if immediate neighborhood collides
        let mut probe = 2.0f32.min(max_step * 0.5);
        if !is_collision_free_at(layout, item, rm.rad, *cur_tx + dx_dir * 0.25, *cur_ty + dy_dir * 0.25, rm, spec) {
            return;
        }
        while probe < hi {
            if is_collision_free_at(layout, item, rm.rad, *cur_tx + dx_dir * probe, *cur_ty + dy_dir * probe, rm, spec) {
                lo = probe;
                probe *= 2.0;
            } else {
                hi = probe;
                break;
            }
        }
        for _ in 0..9 {
            if hi - lo < 0.12 {
                break;
            }
            let mid = 0.5 * (lo + hi);
            if is_collision_free_at(layout, item, rm.rad, *cur_tx + dx_dir * mid, *cur_ty + dy_dir * mid, rm, spec) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        *cur_tx += dx_dir * lo;
        *cur_ty += dy_dir * lo;
    };

    for _ in 0..2 {
        let prev_x = tx;
        let prev_y = ty;
        if prefer_x_first {
            slide_axis(&mut tx, &mut ty, -1.0, 0.0);
            slide_axis(&mut tx, &mut ty, 0.0, -1.0);
            slide_axis(&mut tx, &mut ty, -1.0, -1.0);
        } else {
            slide_axis(&mut tx, &mut ty, 0.0, -1.0);
            slide_axis(&mut tx, &mut ty, -1.0, 0.0);
            slide_axis(&mut tx, &mut ty, -1.0, -1.0);
        }
        if (prev_x - tx).abs() < 0.15 && (prev_y - ty).abs() < 0.15 {
            break;
        }
    }
    (tx, ty)
}

/// Evaluate placement quality for a single candidate pose on a sheet.
#[inline]
fn score_candidate(
    cand_min_x: f32,
    cand_min_y: f32,
    cand_max_x: f32,
    cand_max_y: f32,
    cur_max_x: f32,
    cur_max_y: f32,
    spec: &PreparedSpec,
    objective: PlacementObjective,
) -> f64 {
    let half_sep = spec.sep_eff * 0.5;
    let new_max_x = (cur_max_x.max(cand_max_x) - half_sep).max(spec.usable_min_x) as f64;
    let new_max_y = (cur_max_y.max(cand_max_y) - half_sep).max(spec.usable_min_y) as f64;
    let cx = cand_min_x as f64;
    let cy = cand_min_y as f64;

    match objective {
        PlacementObjective::MinimizeTrimmedArea => {
            let eff_l = (new_max_x + spec.input.margin_right).min(spec.input.width);
            let eff_w = (new_max_y + spec.input.margin_top).min(spec.input.height);
            eff_l * eff_w + 0.02 * (cx + cy)
        }
        PlacementObjective::CompactX => {
            new_max_x * 1000.0 + cx * 2.0 + cy * 0.4 + new_max_y * 0.2
        }
        PlacementObjective::CompactY => {
            new_max_y * 1000.0 + cy * 2.0 + cx * 0.4 + new_max_x * 0.2
        }
        PlacementObjective::BottomLeft => {
            cy * 1000.0 + cx * 10.0 + new_max_x * 0.5
        }
    }
}

/// Search best collision-free placement for `item_idx` on `sheet` using jagua-rs CDE.
fn find_best_placement_on_sheet(
    sheet: &SheetState,
    spec: &PreparedSpec,
    item_idx: usize,
    objective: PlacementObjective,
    rng: &mut StdRng,
    thorough: bool,
) -> Option<(usize, DTransformation, f64)> {
    let item = &spec.items[item_idx];
    let metas = &spec.rot_meta[item_idx];
    let (cur_max_x, cur_max_y) = sheet.bounds();
    let half_sep = spec.sep_eff * 0.5;
    let prefer_x_first = matches!(objective, PlacementObjective::CompactX | PlacementObjective::MinimizeTrimmedArea);

    // Collect informative anchor coordinates from existing placed items
    let mut anchor_xs: Vec<f32> = Vec::with_capacity(sheet.entries.len() * 2 + 4);
    let mut anchor_ys: Vec<f32> = Vec::with_capacity(sheet.entries.len() * 2 + 4);
    anchor_xs.push(spec.usable_min_x - half_sep);
    anchor_ys.push(spec.usable_min_y - half_sep);
    for e in &sheet.entries {
        anchor_xs.push(e.bbox_min_x);
        anchor_xs.push(e.bbox_max_x + 0.05);
        anchor_ys.push(e.bbox_min_y);
        anchor_ys.push(e.bbox_max_y + 0.05);
    }
    anchor_xs.sort_by(f32::total_cmp);
    anchor_xs.dedup_by(|a, b| (*a - *b).abs() < 2.0);
    anchor_ys.sort_by(f32::total_cmp);
    anchor_ys.dedup_by(|a, b| (*a - *b).abs() < 2.0);

    let mut best: Option<(usize, DTransformation, f64)> = None;

    for (rot_idx, rm) in metas.iter().enumerate() {
        let min_tx = spec.usable_min_x - half_sep - rm.min_x;
        let max_tx = spec.usable_max_x + half_sep - rm.max_x;
        let min_ty = spec.usable_min_y - half_sep - rm.min_y;
        let max_ty = spec.usable_max_y + half_sep - rm.max_y;
        if min_tx > max_tx + 1e-4 || min_ty > max_ty + 1e-4 {
            continue;
        }

        // Fast empty-sheet shortcut (nudge slightly inward by 0.01mm to stay strictly inside CDE container)
        if sheet.entries.is_empty() {
            let etx = (min_tx + 0.01).min(max_tx);
            let ety = (min_ty + 0.01).min(max_ty);
            let chosen = if is_collision_free_at(&sheet.layout, item, rm.rad, etx, ety, rm, spec) {
                Some((etx, ety))
            } else {
                let cx = 0.5 * (min_tx + max_tx);
                let cy = 0.5 * (min_ty + max_ty);
                if is_collision_free_at(&sheet.layout, item, rm.rad, cx, cy, rm, spec) {
                    Some(slide_compact(&sheet.layout, item, rm, spec, cx, cy, prefer_x_first))
                } else {
                    None
                }
            };
            if let Some((ptx, pty)) = chosen {
                let s = score_candidate(
                    rm.min_x + ptx,
                    rm.min_y + pty,
                    rm.max_x + ptx,
                    rm.max_y + pty,
                    cur_max_x,
                    cur_max_y,
                    spec,
                    objective,
                );
                if best.as_ref().map_or(true, |b| s < b.2) {
                    best = Some((rot_idx, DTransformation::new(rm.rad, (ptx, pty)), s));
                }
            }
            continue;
        }

        let try_seed = |seed_tx: f32, seed_ty: f32, best_ref: &mut Option<(usize, DTransformation, f64)>| {
            let tx = seed_tx.clamp(min_tx, max_tx);
            let ty = seed_ty.clamp(min_ty, max_ty);
            if !is_collision_free_at(&sheet.layout, item, rm.rad, tx, ty, rm, spec) {
                return;
            }
            let (stx, sty) = slide_compact(&sheet.layout, item, rm, spec, tx, ty, prefer_x_first);
            let sc = score_candidate(
                rm.min_x + stx,
                rm.min_y + sty,
                rm.max_x + stx,
                rm.max_y + sty,
                cur_max_x,
                cur_max_y,
                spec,
                objective,
            );
            if best_ref.as_ref().map_or(true, |b| sc < b.2) {
                *best_ref = Some((rot_idx, DTransformation::new(rm.rad, (stx, sty)), sc));
            }
        };

        // 1. Anchor cartesian seeds (high precision for tight fits)
        let mut anchor_hits = 0usize;
        for &ax in &anchor_xs {
            let tx = ax - rm.min_x;
            if tx < min_tx - 1.0 || tx > max_tx + 1.0 {
                continue;
            }
            for &ay in &anchor_ys {
                let ty = ay - rm.min_y;
                if ty < min_ty - 1.0 || ty > max_ty + 1.0 {
                    continue;
                }
                let before_score = best.as_ref().map(|b| b.2);
                try_seed(tx, ty, &mut best);
                if best.as_ref().map(|b| b.2) != before_score {
                    anchor_hits += 1;
                }
            }
        }

        // 2. Coarse uniform grid + jittered samples to discover concave pockets & open gaps
        let grid_nx: usize = if thorough { 16 } else { 10 };
        let grid_ny: usize = if thorough { 12 } else { 8 };
        let span_x = (max_tx - min_tx).max(0.0);
        let span_y = (max_ty - min_ty).max(0.0);
        let mut grid_found = 0usize;
        for ix in 0..=grid_nx {
            let fx = ix as f32 / grid_nx as f32;
            let gx = min_tx + fx * span_x;
            for iy in 0..=grid_ny {
                let fy = iy as f32 / grid_ny as f32;
                let gy = min_ty + fy * span_y;
                if is_collision_free_at(&sheet.layout, item, rm.rad, gx, gy, rm, spec) {
                    try_seed(gx, gy, &mut best);
                    grid_found += 1;
                    if !thorough && grid_found >= 6 && anchor_hits > 0 {
                        break;
                    }
                }
            }
        }

        // 3. Random pocket probing when tight
        let random_probes = if best.is_none() {
            if thorough { 160 } else { 80 }
        } else if thorough {
            24
        } else {
            8
        };
        for _ in 0..random_probes {
            let rx = if span_x > 0.0 { min_tx + rng.gen::<f32>() * span_x } else { min_tx };
            let ry = if span_y > 0.0 { min_ty + rng.gen::<f32>() * span_y } else { min_ty };
            if is_collision_free_at(&sheet.layout, item, rm.rad, rx, ry, rm, spec) {
                try_seed(rx, ry, &mut best);
            }
        }
    }

    best
}

// ---------------------------------------------------------------------------
// Sheet cost & tail-trimming aware objective
// ---------------------------------------------------------------------------

fn estimate_tail_trimmed_area(sheet: &SheetState, spec: &PreparedSpec, req: &SolverRequest) -> f64 {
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
    if final_l > spec.input.width + 1e-6 || final_w > spec.input.height + 1e-6 {
        return orig_area;
    }
    final_l * final_w
}

#[inline]
fn sheet_origin_envelope(sheet: &SheetState, spec: &PreparedSpec) -> f64 {
    if sheet.entries.is_empty() {
        return 0.0;
    }
    let half_sep = spec.sep_eff * 0.5;
    let (mx, my) = sheet.bounds();
    let ex = ((mx - half_sep) as f64 + spec.input.margin_right).min(spec.input.width);
    let ey = ((my - half_sep) as f64 + spec.input.margin_top).min(spec.input.height);
    ex * ey
}

fn evaluate_solution(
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
            for e in &s.entries {
                tail_part_area += req.items[e.item_idx].outer_area;
            }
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

#[derive(Clone, Copy)]
enum SheetOpenPolicy {
    LargestFirst,
    BestFitByArea,
    SmallestFeasible,
    MixedAdaptive,
}

/// Move the best candidate tail sheet to the last position so tail trimming and
/// tail-sheet emptying target the most advantageous sheet.
fn reorder_best_tail_sheet(sheets: &mut Vec<SheetState>, ctx: &SolverContext, req: &SolverRequest) {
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
        let part_area: f64 = s.entries.iter().map(|e| req.items[e.item_idx].outer_area).sum();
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
fn choose_open_spec_order(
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

/// Try downsizing every sheet to the smallest strictly-smaller spec that fits all its items
/// and yields a strictly lower objective cost (skipped in O(1) when only 1 spec exists).
fn try_downsize_sheets(sol: &mut Solution, ctx: &SolverContext, req: &SolverRequest, rng: &mut StdRng) -> bool {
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
        let sheet_part_area: f64 = sheet_items.iter().map(|&idx| req.items[idx].outer_area).sum();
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
                let mut test_sheet = SheetState::new(cand_sp, cand_spec.container.clone());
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
                let (new_obj, new_trimmed) =
                    evaluate_solution(&eval_sheets, &ctx.specs, req);
                if new_obj < sol.objective {
                    sol.sheets = eval_sheets;
                    sol.objective = new_obj;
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

fn build_constructive_solution(
    order: &[usize],
    ctx: &SolverContext,
    objective: PlacementObjective,
    open_policy: SheetOpenPolicy,
    req: &SolverRequest,
    rng: &mut StdRng,
    thorough: bool,
) -> Solution {
    let mut sheets: Vec<SheetState> = Vec::new();
    let mut unplaced: Vec<usize> = Vec::new();

    // Track remaining item area for BestFitByArea sheet selection
    let mut remaining_area: f64 = order.iter().map(|&idx| req.items[idx].outer_area).sum();

    for &item_idx in order {
        let mut placed = false;

        // Try existing sheets first (hard filter: geometry compatibility + 24-tool bitmask limit)
        for sheet in &mut sheets {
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
                placed = true;
                break;
            }
        }

        if placed {
            remaining_area = (remaining_area - req.items[item_idx].outer_area).max(0.0);
            continue;
        }

        // Open a new sheet according to worker's orthogonal SheetOpenPolicy
        let try_specs = choose_open_spec_order(ctx, open_policy, item_idx, remaining_area, rng, None);
        let mut opened = false;
        for sp in try_specs {
            let spec = &ctx.specs[sp];
            let mut new_sheet = SheetState::new(sp, spec.container.clone());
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
                opened = true;
                break;
            }
        }

        if opened {
            remaining_area = (remaining_area - req.items[item_idx].outer_area).max(0.0);
        } else {
            unplaced.push(item_idx);
        }
    }

    reorder_best_tail_sheet(&mut sheets, ctx, req);
    let (objective, trimmed_area) = evaluate_solution(&sheets, &ctx.specs, req);
    let mut sol = Solution {
        sheets,
        unplaced_items: unplaced,
        objective,
        estimated_trimmed_area: trimmed_area,
    };
    try_downsize_sheets(&mut sol, ctx, req, rng);
    sol
}

#[derive(Clone, Copy)]
enum OrderingStrategy {
    AreaDesc,
    GroupedContourAreaDesc,
    MaxDimDesc,
    ComplexityDesc,
}

#[derive(Clone, Copy)]
struct WorkerProfile {
    name: &'static str,
    ordering: OrderingStrategy,
    sheet_open_policy: SheetOpenPolicy,
    constructive_objectives: [PlacementObjective; 2],
    cross_sheet_prob: f64,
    spec_change_prob: f64,
    ruin_min_frac: f32,
    ruin_max_frac: f32,
}

const PORTFOLIO_PROFILES: [WorkerProfile; 4] = [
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

fn build_initial_order(req: &SolverRequest, strategy: OrderingStrategy) -> Vec<usize> {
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

/// Ruin & Recreate with:
/// - Unbiased multi-spec LNS moves (Split-to-Smaller / Merge-to-Larger) when specs.len() > 1
/// - Targeted tail-sheet draining & cross-sheet repack
/// - Hard per-sheet tool-count bitmask filter on every re-insertion
fn ruin_and_recreate_step(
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
                let area_sum: f64 = s.entries.iter().map(|e| req.items[e.item_idx].outer_area).sum();
                (i, area_sum / ctx.spec_full_areas[s.spec_pos].max(1.0))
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
            let mut ranked: Vec<(usize, f64, f64)> = candidate
                .sheets
                .iter()
                .enumerate()
                .filter(|(_, s)| !s.entries.is_empty())
                .map(|(i, s)| {
                    let sp_area = ctx.spec_full_areas[s.spec_pos];
                    let area_sum: f64 = s.entries.iter().map(|e| req.items[e.item_idx].outer_area).sum();
                    (i, area_sum / sp_area.max(1.0), sp_area)
                })
                .collect();
            if rng.gen_bool(0.70) {
                // Bias toward low-utilization or smaller-spec sheets
                ranked.sort_by(|a, b| {
                    (a.1 * 0.7 + (a.2 / ctx.spec_full_areas[*ctx.specs_by_area_asc.last().unwrap()].max(1.0)) * 0.3)
                        .partial_cmp(&(
                            b.1 * 0.7
                                + (b.2 / ctx.spec_full_areas[*ctx.specs_by_area_asc.last().unwrap()].max(1.0)) * 0.3
                        ))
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
                        let area_sum: f64 = sheets[i].entries.iter().map(|e| req.items[e.item_idx].outer_area).sum();
                        let sp_area = ctx.spec_full_areas[sheets[i].spec_pos].max(1.0);
                        (i, area_sum / sp_area)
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
        let mut placed = false;
        for sheet in &mut candidate.sheets {
            if !ctx.item_fits_spec[sheet.spec_pos][item_idx] || !sheet.can_accept_tools(item_idx, ctx) {
                continue;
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
                placed = true;
                break;
            }
        }

        if !placed && allow_open_new {
            let try_specs = choose_open_spec_order(
                ctx,
                open_policy,
                item_idx,
                remaining_area,
                rng,
                restricted_open_specs.as_deref(),
            );
            for sp in try_specs {
                let spec = &ctx.specs[sp];
                let mut new_sheet = SheetState::new(sp, spec.container.clone());
                if !new_sheet.can_accept_tools(item_idx, ctx) {
                    continue;
                }
                if let Some((rot_idx, d_transf, _)) =
                    find_best_placement_on_sheet(&new_sheet, spec, item_idx, objective, rng, false)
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
                    candidate.sheets.push(new_sheet);
                    placed = true;
                    break;
                }
            }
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

// ---------------------------------------------------------------------------
// Exact coordinate export matching C++ transformed_shape_for()
// ---------------------------------------------------------------------------

fn export_placement_coords(
    item_input: &ItemInput,
    item: &Item,
    entry: &PlacedEntry,
    rm: &RotMeta,
) -> (f64, f64, f64) {
    let abs_tf: Transformation =
        int_to_ext_transformation(&entry.d_transf, &item.shape_orig().pre_transform).into();

    // Transform every original polygon vertex to exact world position and take min_x, min_y.
    // Because C++ rotates original polygon by rotationDeg, pins its outer bbox min to (0,0),
    // and translates by (x, y), setting (x, y) = (world_min_x, world_min_y) guarantees exact match!
    let mut wmin_x = f64::INFINITY;
    let mut wmin_y = f64::INFINITY;
    for &[ox, oy] in &item_input.outer_polygon {
        let p = jagua_rs::geometry::primitives::Point(ox as f32, oy as f32).transform_clone(&abs_tf);
        let px = p.0 as f64;
        let py = p.1 as f64;
        if px < wmin_x { wmin_x = px; }
        if py < wmin_y { wmin_y = py; }
    }
    let _ = (rm.orig_rot_min_x, rm.orig_rot_min_y, rm.orig_rot_w, rm.orig_rot_h);
    (wmin_x, wmin_y, rm.deg as f64)
}

// ---------------------------------------------------------------------------
// Solve entry point
// ---------------------------------------------------------------------------

fn solve(req: &SolverRequest) -> Result<SolverResponse> {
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
                        if sol.unplaced_items.is_empty()
                            && sol.sheets.len() == 1
                            && min_trim_area_lb > 0.0
                            && sol.estimated_trimmed_area <= min_trim_area_lb + 1.0
                        {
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
                            if cand.unplaced_items.is_empty()
                                && new_sheet_count == 1
                                && min_trim_area_lb > 0.0
                                && cand.estimated_trimmed_area <= min_trim_area_lb + 1.0
                            {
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
    let mut stats = SolverStats {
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
    let _ = &mut stats;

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

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 3 {
        eprintln!("Usage: jagua_solver <input.json> <output.json>");
        std::process::exit(2);
    }
    let input_path = PathBuf::from(&args[1]);
    let output_path = PathBuf::from(&args[2]);

    let result = (|| -> Result<SolverResponse> {
        let raw = fs::read_to_string(&input_path)
            .with_context(|| format!("failed to read {}", input_path.display()))?;
        let req: SolverRequest = serde_json::from_str(&raw)
            .with_context(|| format!("failed to parse request JSON for {}", input_path.display()))?;
        solve(&req)
    })();

    let response = match result {
        Ok(resp) => resp,
        Err(err) => SolverResponse {
            status: "error".to_string(),
            error: Some(format!("{err:#}")),
            elapsed_ms: 0,
            sheets: vec![],
            unplaced_instance_ids: vec![],
            stats: SolverStats::default(),
        },
    };

    let json_text = serde_json::to_string(&response).unwrap_or_else(|e| {
        format!(r#"{{"status":"error","error":"serialize failed: {}"}}"#, e)
    });
    if let Err(err) = fs::write(&output_path, json_text) {
        eprintln!("failed to write {}: {err}", output_path.display());
        std::process::exit(1);
    }
    if response.status != "ok" {
        eprintln!("jagua_solver error: {:?}", response.error);
        std::process::exit(1);
    }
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
