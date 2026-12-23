use jagua_rs::entities::{Container, Item, Layout, PItemKey};
use jagua_rs::geometry::DTransformation;
use std::collections::HashMap;
use std::sync::Arc;

use crate::placement::is_collision_free_at;
use crate::protocol::{ItemInput, SheetInput, SolverRequest};

// ---------------------------------------------------------------------------
// Internal geometry & state structs
// ---------------------------------------------------------------------------

#[derive(Clone)]
pub(crate) struct PreparedSpec {
    pub(crate) input: SheetInput,
    pub(crate) usable_min_x: f32,
    pub(crate) usable_min_y: f32,
    pub(crate) usable_max_x: f32,
    pub(crate) usable_max_y: f32,
    pub(crate) usable_w: f32,
    pub(crate) usable_h: f32,
    pub(crate) sep_eff: f32,
    pub(crate) container: Container,
    pub(crate) items: Vec<Arc<Item>>,
    // Per item_idx -> per rot_idx: (rot_deg, rot_rad, inflated bbox after pre_transform+rot)
    pub(crate) rot_meta: Vec<Vec<RotMeta>>,
}

impl PreparedSpec {
    #[inline]
    pub(crate) fn translation_bounds(&self, rm: &RotMeta) -> (f32, f32, f32, f32) {
        let half_sep = self.sep_eff * 0.5;
        let min_tx = self.usable_min_x - half_sep - rm.min_x;
        let max_tx = self.usable_max_x + half_sep - rm.max_x;
        let min_ty = self.usable_min_y - half_sep - rm.min_y;
        let max_ty = self.usable_max_y + half_sep - rm.max_y;
        (min_tx, max_tx, min_ty, max_ty)
    }
}

#[derive(Clone, Copy)]
pub(crate) struct RotMeta {
    pub(crate) deg: f32,
    pub(crate) rad: f32,
    // Internal shape_cd bbox when placed with translation (0, 0) at this rotation
    pub(crate) min_x: f32,
    pub(crate) min_y: f32,
    pub(crate) max_x: f32,
    pub(crate) max_y: f32,
}

// ---------------------------------------------------------------------------
// Fast Tool Bitmask (hard constraint: per-sheet unique tool count <= max_tool_merge)
// ---------------------------------------------------------------------------

#[derive(Clone, Default)]
pub(crate) struct ToolMask {
    lo: [u64; 4], // Inline fast path for up to 256 distinct tools (zero heap alloc)
    extra: Vec<u64>,
}

impl ToolMask {
    pub(crate) fn from_ids(ids: &[usize]) -> Self {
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
    pub(crate) fn clear(&mut self) {
        self.lo = [0; 4];
        self.extra.clear();
    }

    #[inline]
    pub(crate) fn or_assign(&mut self, other: &Self) {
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
    pub(crate) fn union_count(&self, other: &Self) -> usize {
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

#[derive(Clone, Debug)]
pub(crate) struct MorderGroup {
    pub(crate) instance_indices: Vec<usize>,
    pub(crate) qty: usize,
    pub(crate) min_sheets_lb: usize,
}

#[derive(Clone, Debug)]
pub(crate) struct ItemOrderInfo {
    pub(crate) total_qty: usize,
    pub(crate) groups: Vec<MorderGroup>,
}

impl ItemOrderInfo {
    #[inline]
    pub(crate) fn is_singleton(&self) -> bool {
        self.groups.len() == 1 && self.total_qty <= 1
    }

    #[inline]
    pub(crate) fn is_single_morder(&self) -> bool {
        self.groups.len() == 1
    }

    #[inline]
    pub(crate) fn single_morder_lb(&self) -> usize {
        self.groups.first().map_or(1, |g| g.min_sheets_lb)
    }
}

pub(crate) struct SolverContext {
    pub(crate) specs: Vec<PreparedSpec>,
    pub(crate) specs_by_area_asc: Vec<usize>,
    pub(crate) spec_full_areas: Vec<f64>,
    pub(crate) spec_usable_areas: Vec<f64>,
    // item_fits_spec[spec_pos][item_idx] == true iff item fits on empty sheet of spec_pos
    pub(crate) item_fits_spec: Vec<Vec<bool>>,
    pub(crate) item_tool_masks: Vec<ToolMask>,
    pub(crate) item_order_info: Vec<ItemOrderInfo>,
    pub(crate) max_tool_merge: usize,
    pub(crate) has_tools: bool,
}

impl SolverContext {
    pub(crate) fn build(specs: Vec<PreparedSpec>, req: &SolverRequest) -> Self {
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
            let mut fits_vec = Vec::with_capacity(req.items.len());
            for item_idx in 0..req.items.len() {
                let item = &spec.items[item_idx];
                let mut fits = false;
                for rm in &spec.rot_meta[item_idx] {
                    let (min_tx, max_tx, min_ty, max_ty) = spec.translation_bounds(rm);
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

        // Build per-item morder grouping & strict theoretical lower bound min_sheets_lb
        let max_sheet_area = spec_full_areas
            .iter()
            .copied()
            .fold(0.0f64, f64::max)
            .max(1.0);
        let mut item_order_info = Vec::with_capacity(req.items.len());
        for it in &req.items {
            let total_qty = it.instance_ids.len();
            let mut groups: Vec<MorderGroup> = Vec::new();
            if it.instance_morders.len() == total_qty && total_qty > 0 {
                let mut morder_pos: HashMap<&str, usize> = HashMap::new();
                for (inst_pos, morder) in it.instance_morders.iter().enumerate() {
                    if let Some(&gidx) = morder_pos.get(morder.as_str()) {
                        groups[gidx].instance_indices.push(inst_pos);
                        groups[gidx].qty += 1;
                    } else {
                        let gidx = groups.len();
                        morder_pos.insert(morder.as_str(), gidx);
                        groups.push(MorderGroup {
                            instance_indices: vec![inst_pos],
                            qty: 1,
                            min_sheets_lb: 1,
                        });
                    }
                }
            } else {
                groups.push(MorderGroup {
                    instance_indices: (0..total_qty).collect(),
                    qty: total_qty,
                    min_sheets_lb: 1,
                });
            }
            for g in &mut groups {
                let total_area = (g.qty as f64) * it.outer_area.max(0.0);
                g.min_sheets_lb = if total_area > 0.0 {
                    (total_area / max_sheet_area).ceil().max(1.0) as usize
                } else {
                    1
                };
            }
            item_order_info.push(ItemOrderInfo { total_qty, groups });
        }

        Self {
            specs,
            specs_by_area_asc,
            spec_full_areas,
            spec_usable_areas,
            item_fits_spec,
            item_tool_masks,
            item_order_info,
            max_tool_merge: req.max_tool_merge,
            has_tools,
        }
    }
}

#[derive(Clone)]
pub(crate) struct SheetState {
    pub(crate) spec_pos: usize, // index into prepared_specs
    pub(crate) layout: Layout,
    // Keep track of each placed item's (item_idx, pkey, rot_idx, world_bbox)
    pub(crate) entries: Vec<PlacedEntry>,
    pub(crate) tool_mask: ToolMask,
    // Per-item_idx instance count currently placed on this sheet (O(1) order affinity & spread)
    pub(crate) item_counts: Vec<u16>,
}

#[derive(Clone, Copy)]
pub(crate) struct PlacedEntry {
    pub(crate) item_idx: usize,
    pub(crate) pkey: PItemKey,
    pub(crate) rot_idx: usize,
    pub(crate) d_transf: DTransformation,
    pub(crate) bbox_min_x: f32,
    pub(crate) bbox_min_y: f32,
    pub(crate) bbox_max_x: f32,
    pub(crate) bbox_max_y: f32,
}

impl SheetState {
    pub(crate) fn new(spec_pos: usize, container: Container, num_items: usize) -> Self {
        Self {
            spec_pos,
            layout: Layout::new(container),
            entries: Vec::new(),
            tool_mask: ToolMask::default(),
            item_counts: vec![0; num_items],
        }
    }

    #[inline]
    pub(crate) fn item_count(&self, item_idx: usize) -> usize {
        self.item_counts.get(item_idx).copied().unwrap_or(0) as usize
    }

    #[inline]
    pub(crate) fn can_accept_tools(&self, item_idx: usize, ctx: &SolverContext) -> bool {
        if !ctx.has_tools || ctx.max_tool_merge == 0 {
            return true;
        }
        self.tool_mask.union_count(&ctx.item_tool_masks[item_idx]) <= ctx.max_tool_merge
    }

    #[inline]
    pub(crate) fn part_area(&self, items: &[ItemInput]) -> f64 {
        self.entries
            .iter()
            .map(|e| items[e.item_idx].outer_area)
            .sum()
    }

    pub(crate) fn bounds(&self) -> (f32, f32) {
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

    pub(crate) fn add_entry(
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
        if item_idx >= self.item_counts.len() {
            self.item_counts.resize(item_idx + 1, 0);
        }
        self.item_counts[item_idx] = self.item_counts[item_idx].saturating_add(1);
    }

    pub(crate) fn remove_entry_at(&mut self, idx: usize, item_tool_masks: &[ToolMask]) -> PlacedEntry {
        let entry = self.entries.swap_remove(idx);
        self.layout.remove_item(entry.pkey);
        if entry.item_idx < self.item_counts.len() {
            self.item_counts[entry.item_idx] = self.item_counts[entry.item_idx].saturating_sub(1);
        }
        self.tool_mask.clear();
        for e in &self.entries {
            self.tool_mask.or_assign(&item_tool_masks[e.item_idx]);
        }
        entry
    }
}
