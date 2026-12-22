use anyhow::{Context, Result};
use jagua_solver::protocol::{SolverRequest, SolverResponse, SolverStats};
use jagua_solver::solve;
use std::env;
use std::fs;
use std::path::PathBuf;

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
