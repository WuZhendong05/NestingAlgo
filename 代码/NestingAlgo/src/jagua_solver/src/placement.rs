use jagua_rs::collision_detection::hazards::filter::NoFilter;
use jagua_rs::entities::{Item, Layout};
use jagua_rs::geometry::geo_traits::Transformable;
use jagua_rs::geometry::{DTransformation, Transformation};
use rand::rngs::StdRng;
use rand::Rng;

use crate::model::{PreparedSpec, RotMeta, SheetState};

#[derive(Clone, Copy)]
pub(crate) enum PlacementObjective {
    MinimizeTrimmedArea,
    CompactX,
    CompactY,
    BottomLeft,
}

// ---------------------------------------------------------------------------
// Fast CDE collision check & binary-search slide-down-left compaction
// ---------------------------------------------------------------------------

#[inline]
pub(crate) fn is_collision_free_at(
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
pub(crate) fn slide_compact(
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
pub(crate) fn score_candidate(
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
pub(crate) fn find_best_placement_on_sheet(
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
        let (min_tx, max_tx, min_ty, max_ty) = spec.translation_bounds(rm);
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

        let compact_and_score = |tx: f32, ty: f32, best_ref: &mut Option<(usize, DTransformation, f64)>| {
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

        let try_anchor_seed = |seed_tx: f32, seed_ty: f32, best_ref: &mut Option<(usize, DTransformation, f64)>| {
            let tx = seed_tx.clamp(min_tx, max_tx);
            let ty = seed_ty.clamp(min_ty, max_ty);
            if !is_collision_free_at(&sheet.layout, item, rm.rad, tx, ty, rm, spec) {
                return;
            }
            compact_and_score(tx, ty, best_ref);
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
                try_anchor_seed(tx, ty, &mut best);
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
            let gx = (min_tx + fx * span_x).clamp(min_tx, max_tx);
            for iy in 0..=grid_ny {
                let fy = iy as f32 / grid_ny as f32;
                let gy = (min_ty + fy * span_y).clamp(min_ty, max_ty);
                if is_collision_free_at(&sheet.layout, item, rm.rad, gx, gy, rm, spec) {
                    compact_and_score(gx, gy, &mut best);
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
            let rx = if span_x > 0.0 {
                (min_tx + rng.gen::<f32>() * span_x).clamp(min_tx, max_tx)
            } else {
                min_tx
            };
            let ry = if span_y > 0.0 {
                (min_ty + rng.gen::<f32>() * span_y).clamp(min_ty, max_ty)
            } else {
                min_ty
            };
            if is_collision_free_at(&sheet.layout, item, rm.rad, rx, ry, rm, spec) {
                compact_and_score(rx, ry, &mut best);
            }
        }
    }

    best
}
