use anyhow::{Context, Result};
use jagua_rs::collision_detection::CDEConfig;
use jagua_rs::entities::Item;
use jagua_rs::geometry::fail_fast::SPSurrogateConfig;
use jagua_rs::geometry::geo_traits::Transformable;
use jagua_rs::geometry::{DTransformation, Transformation};
use jagua_rs::io::export::int_to_ext_transformation;
use jagua_rs::io::ext_repr::{ExtContainer, ExtItem, ExtOrientation, ExtRotation, ExtSPolygon, ExtShape};
use jagua_rs::io::import::Importer;
use std::f32::consts::PI;

use crate::model::{PlacedEntry, PreparedSpec, RotMeta};
use crate::protocol::{ItemInput, SheetInput};

// ---------------------------------------------------------------------------
// Polygon cleaning & preparation
// ---------------------------------------------------------------------------

pub(crate) fn clean_polygon(raw: &[[f64; 2]]) -> Vec<(f32, f32)> {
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

pub(crate) fn prepare_spec(sheet: &SheetInput, items_input: &[ItemInput]) -> Result<PreparedSpec> {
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

            metas.push(RotMeta {
                deg: deg.rem_euclid(360.0),
                rad,
                min_x: bb.x_min,
                min_y: bb.y_min,
                max_x: bb.x_max,
                max_y: bb.y_max,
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

    Ok(PreparedSpec {
        input: sheet.clone(),
        usable_min_x: inner_min_x + half_sep,
        usable_min_y: inner_min_y + half_sep,
        usable_max_x: inner_max_x - half_sep,
        usable_max_y: inner_max_y - half_sep,
        usable_w,
        usable_h,
        sep_eff,
        container,
        items,
        rot_meta,
    })
}

// ---------------------------------------------------------------------------
// Exact coordinate export matching C++ transformed_shape_for()
// ---------------------------------------------------------------------------

pub(crate) fn export_placement_coords(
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
    (wmin_x, wmin_y, rm.deg as f64)
}
