use serde::{Deserialize, Serialize};

// ---------------------------------------------------------------------------
// JSON Protocol (matches C++ JaguaRepairStrategyAdapter)
// ---------------------------------------------------------------------------

#[derive(Debug, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SolverRequest {
    #[allow(dead_code)]
    pub task_id: String,
    #[serde(default = "default_time_budget_ms")]
    pub time_budget_ms: u64,
    #[serde(default)]
    pub max_no_improve: Option<usize>,
    #[serde(default)]
    pub threads: Option<usize>,
    #[serde(default)]
    pub trimming: i32,
    #[serde(default)]
    pub trimming_gap: f64,
    #[serde(default)]
    pub trimming_min_width: f64,
    #[serde(default)]
    pub trimming_min_length: f64,
    #[serde(default = "default_max_tool_merge")]
    pub max_tool_merge: usize,
    #[serde(default)]
    pub spread_area_tolerance: Option<f64>,
    #[serde(default)]
    pub spread_phase_ratio: Option<f64>,
    pub sheets: Vec<SheetInput>,
    pub items: Vec<ItemInput>,
}

fn default_time_budget_ms() -> u64 {
    20000
}

fn default_max_tool_merge() -> usize {
    24
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SheetInput {
    pub spec_index: usize,
    #[allow(dead_code)]
    pub sheet_id: String,
    pub size_type: String,
    pub width: f64,
    pub height: f64,
    pub margin_left: f64,
    pub margin_right: f64,
    pub margin_bottom: f64,
    pub margin_top: f64,
    pub part_spacing: f64,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ItemInput {
    pub contour_id: String,
    pub instance_ids: Vec<String>,
    #[serde(default)]
    pub instance_morders: Vec<String>,
    pub outer_polygon: Vec<[f64; 2]>,
    #[serde(default = "default_rotations")]
    pub allowed_rotations: Vec<f64>,
    #[serde(default)]
    pub outer_area: f64,
    #[serde(default)]
    pub tools: Vec<String>,
}

fn default_rotations() -> Vec<f64> {
    vec![0.0, 90.0, 180.0, 270.0]
}

#[derive(Debug, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct SolverResponse {
    pub status: String,
    pub error: Option<String>,
    pub elapsed_ms: u64,
    pub sheets: Vec<SheetPlacementOutput>,
    pub unplaced_instance_ids: Vec<String>,
    pub stats: SolverStats,
}

#[derive(Debug, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct SheetPlacementOutput {
    pub spec_index: usize,
    pub placements: Vec<PlacementOutput>,
}

#[derive(Debug, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct PlacementOutput {
    pub instance_id: String,
    pub contour_id: String,
    pub x: f64,
    pub y: f64,
    pub rotation_deg: f64,
}

#[derive(Debug, Default, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct SolverStats {
    pub iterations: usize,
    pub improvements: usize,
    pub no_improve_limit: usize,
    pub no_improve_streak: usize,
    pub stopped_early: bool,
    pub last_improve_iter: usize,
    pub last_improve_ms: u64,
    pub threads_used: usize,
    pub winning_worker: usize,
    pub winning_strategy: String,
    pub estimated_trimmed_area: f64,
    pub sheet_count: usize,
    pub phase1_billed_area_mm2: i64,
    pub phase1_extra_spread: usize,
    pub final_extra_spread: usize,
    pub final_split_lb1_orders: usize,
    pub phase2_iterations: usize,
    pub phase2_improvements: usize,
}
