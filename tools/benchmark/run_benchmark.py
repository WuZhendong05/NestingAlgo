#!/usr/bin/env python3
"""NestingAlgo Official Benchmark & Visual Report Tool.

Runs all nesting tasks under a benchmark dataset directory against the local
NestingAlgo HTTP service (reusing a running instance or auto-launching an
isolated instance), collects quantitative performance metrics, downloads front
and back SVG layout previews, exports JSON/CSV/HTML reports, and optionally
computes per-case & aggregate deltas against a historical baseline summary.json.

Zero third-party dependencies (Python 3.9+ standard library only).
"""

from __future__ import annotations

import argparse
import csv
import html
import json
import math
import os
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime
from pathlib import Path
from typing import Any, Optional


REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_DATA_DIR = REPO_ROOT / "benchmark_data"
DEFAULT_REPORTS_DIR = REPO_ROOT / "benchmark_reports"
DEFAULT_BIN_DIR = REPO_ROOT / "代码" / "NestingAlgo" / "build" / "src" / "bin" / "RelWithDebInfo"
DEFAULT_FILE_SERVER_SCRIPT = REPO_ROOT / "代码" / "NestingAlgo" / "script" / "file_server.py"


# ---------------------------------------------------------------------------
# Utilities
# ---------------------------------------------------------------------------

def git_info(repo_root: Path) -> dict[str, str]:
    def _run(args: list[str]) -> str:
        try:
            cp = subprocess.run(
                ["git", *args],
                cwd=str(repo_root),
                capture_output=True,
                text=True,
                timeout=5,
            )
            return cp.stdout.strip() if cp.returncode == 0 else ""
        except Exception:
            return ""

    branch = _run(["rev-parse", "--abbrev-ref", "HEAD"]) or "unknown"
    commit = _run(["rev-parse", "--short", "HEAD"]) or "unknown"
    tag = _run(["describe", "--tags", "--exact-match"]) or ""
    status = _run(["status", "--porcelain", "--untracked-files=no"])
    dirty = bool(status)
    return {
        "branch": branch,
        "commit": commit + ("-dirty" if dirty else ""),
        "tag": tag,
        "dirty": "yes" if dirty else "no",
    }


def is_port_open(host: str, port: int, timeout: float = 0.5) -> bool:
    try:
        with socket.create_connection((host, port), timeout=timeout):
            return True
    except OSError:
        return False


def find_free_port(start: int = 18000, end: int = 19000) -> int:
    for port in range(start, end):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                continue
    raise RuntimeError(f"No free port available in range {start}-{end}")


def http_request(
    method: str,
    url: str,
    payload: Optional[dict[str, Any]] = None,
    timeout: float = 30.0,
) -> tuple[int, bytes, dict[str, str]]:
    data = None
    headers = {"Accept": "*/*"}
    if payload is not None:
        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json; charset=utf-8"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, resp.read(), dict(resp.headers.items())
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read(), dict(exc.headers.items())


def http_json(
    method: str,
    url: str,
    payload: Optional[dict[str, Any]] = None,
    timeout: float = 30.0,
) -> tuple[int, dict[str, Any]]:
    status, raw, _ = http_request(method, url, payload=payload, timeout=timeout)
    text = raw.decode("utf-8", errors="replace")
    try:
        parsed = json.loads(text)
        if not isinstance(parsed, dict):
            parsed = {"data": parsed}
        return status, parsed
    except Exception:
        return status, {"raw": text}


def percentile(values: list[float], p: float) -> Optional[float]:
    if not values:
        return None
    ordered = sorted(values)
    if len(ordered) == 1:
        return ordered[0]
    k = (len(ordered) - 1) * (p / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return ordered[int(k)]
    return ordered[f] * (c - k) + ordered[c] * (k - f)


def detect_file_preview_url(bin_dir: Path, fallback_port: int = 8001) -> str:
    cfg_path = bin_dir / "config.json"
    if cfg_path.exists():
        try:
            cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
            url = (cfg.get("contour") or {}).get("apsFilePreviewUrl")
            if url:
                return url
            upload_url = (cfg.get("fileUpload") or {}).get("url")
            if upload_url and "fileUpload" in upload_url:
                return upload_url.replace("fileUpload", "filePreview")
        except Exception:
            pass
    return f"http://127.0.0.1:{fallback_port}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/filePreview"


# ---------------------------------------------------------------------------
# Managed local server lifecycle (when not reusing an already running server)
# ---------------------------------------------------------------------------

class ManagedServices:
    """Starts temporary file_server + http_server if needed, cleans up on exit."""

    def __init__(
        self,
        bin_dir: Path,
        server_url: str,
        preview_url: Optional[str],
        auto_start: bool,
    ) -> None:
        self.bin_dir = bin_dir
        self.server_url = server_url.rstrip("/")
        self.preview_url = preview_url
        self.auto_start = auto_start
        self._procs: list[subprocess.Popen[Any]] = []
        self._temp_dir: Optional[Path] = None
        self._config_backup: Optional[bytes] = None
        self._config_path = self.bin_dir / "config.json"

    def __enter__(self) -> "ManagedServices":
        parsed = urllib.parse.urlparse(self.server_url)
        host = parsed.hostname or "127.0.0.1"
        port = parsed.port or 8080

        if is_port_open(host, port):
            if not self.preview_url:
                self.preview_url = detect_file_preview_url(self.bin_dir)
            print(f"[Server] Reusing running http_server at {self.server_url}")
            print(f"[Server] Preview endpoint: {self.preview_url}")
            return self

        if not self.auto_start:
            raise RuntimeError(
                f"http_server is not reachable at {self.server_url} and --no-auto-start was specified."
            )

        exe_name = "http_server.exe" if os.name == "nt" else "http_server"
        http_exe = self.bin_dir / exe_name
        if not http_exe.exists():
            raise FileNotFoundError(f"http_server binary not found: {http_exe}")

        file_port = find_free_port(18001, 18500)
        self._temp_dir = Path(tempfile.mkdtemp(prefix="nesting_bench_srv_"))
        storage_dir = self._temp_dir / "files"
        log_dir = self._temp_dir / "logs"
        storage_dir.mkdir(parents=True, exist_ok=True)
        log_dir.mkdir(parents=True, exist_ok=True)

        file_cfg = {
            "host": "127.0.0.1",
            "port": file_port,
            "directory": str(storage_dir),
            "uploadDirectory": str(storage_dir),
            "logDirectory": str(log_dir),
            "logLevel": "WARNING",
            "logMaxBytes": 5242880,
            "logBackupCount": 1,
            "maxWorkers": 8,
        }
        file_cfg_path = self._temp_dir / "file_ser.json"
        file_cfg_path.write_text(json.dumps(file_cfg, indent=2), encoding="utf-8")

        print(f"[Server] Auto-starting temporary file_server on 127.0.0.1:{file_port} ...")
        fs_proc = subprocess.Popen(
            [sys.executable, str(DEFAULT_FILE_SERVER_SCRIPT), "--config", str(file_cfg_path)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        self._procs.append(fs_proc)

        for _ in range(40):
            if is_port_open("127.0.0.1", file_port, 0.25):
                break
            time.sleep(0.2)
        else:
            raise RuntimeError(f"Failed to start temporary file_server on port {file_port}")

        upload_url = f"http://127.0.0.1:{file_port}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload"
        self.preview_url = f"http://127.0.0.1:{file_port}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/filePreview"

        if self._config_path.exists():
            self._config_backup = self._config_path.read_bytes()
            cfg = json.loads(self._config_backup.decode("utf-8"))
        else:
            cfg = {}
        cfg["debugMode"] = False
        cfg.setdefault("fileUpload", {})["url"] = upload_url
        cfg.setdefault("contour", {})["apsFilePreviewUrl"] = self.preview_url
        self._config_path.write_text(json.dumps(cfg, ensure_ascii=False, indent=2), encoding="utf-8")

        print(f"[Server] Auto-starting http_server from {http_exe} ...")
        http_proc = subprocess.Popen(
            [str(http_exe)],
            cwd=str(self.bin_dir),
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        self._procs.append(http_proc)

        for _ in range(60):
            if is_port_open("127.0.0.1", 8080, 0.25):
                break
            time.sleep(0.25)
        else:
            raise RuntimeError("Failed to start http_server on port 8080")
        self.server_url = "http://127.0.0.1:8080"
        time.sleep(0.8)  # allow worker pool warm-up
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        for proc in reversed(self._procs):
            try:
                proc.terminate()
                proc.wait(timeout=5)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
        if self._config_backup is not None:
            try:
                self._config_path.write_bytes(self._config_backup)
            except Exception:
                pass
        if self._temp_dir and self._temp_dir.exists():
            shutil.rmtree(self._temp_dir, ignore_errors=True)


# ---------------------------------------------------------------------------
# Dataset discovery & execution
# ---------------------------------------------------------------------------

def discover_cases(data_dir: Path, only_filters: list[str]) -> list[tuple[Path, Path]]:
    """Returns sorted list of (case_dir, request_json_path)."""
    preferred_names = ["_request_local.json", "request_local.json", "request.json", "_request_prod.json"]
    found: list[tuple[Path, Path]] = []

    if not data_dir.exists():
        return found

    for entry in sorted(data_dir.iterdir()):
        if not entry.is_dir():
            continue
        req_file = None
        for name in preferred_names:
            candidate = entry / name
            if candidate.exists():
                req_file = candidate
                break
        if req_file is None:
            continue
        if only_filters and not any(flt.lower() in entry.name.lower() for flt in only_filters):
            continue
        found.append((entry, req_file))
    return found


def resolve_dxf_paths(case_dir: Path, request_obj: dict[str, Any]) -> tuple[dict[str, Any], list[str]]:
    missing: list[str] = []
    dxf_by_name = {p.name.lower(): p for p in case_dir.glob("*.dxf")}
    dxf_by_stem = {p.stem.lower(): p for p in case_dir.glob("*.dxf")}

    for order in request_obj.get("productionOrders", []):
        raw_key = str(order.get("planarGraphKey", "")).strip()
        base = os.path.basename(raw_key.replace("\\", "/"))
        resolved: Optional[Path] = None

        if base and (case_dir / base).exists():
            resolved = case_dir / base
        elif base.lower() in dxf_by_name:
            resolved = dxf_by_name[base.lower()]
        elif base.lower() in dxf_by_stem:
            resolved = dxf_by_stem[base.lower()]
        elif raw_key and Path(raw_key).exists():
            resolved = Path(raw_key)

        if resolved is None:
            missing.append(f"{order.get('morderNo', '?')}: {raw_key}")
        else:
            order["planarGraphKey"] = str(resolved.resolve())
    return request_obj, missing


def download_svg(preview_url: str, file_key: str, dest: Path) -> bool:
    if not preview_url or not file_key:
        return False
    sep = "&" if "?" in preview_url else "?"
    url = f"{preview_url}{sep}fileKey={urllib.parse.quote(file_key)}"
    try:
        status, raw, _ = http_request("GET", url, timeout=15.0)
        if status != 200 or not raw:
            return False
        head = raw[:1024].lstrip().lower()
        if b"<svg" in head or head.startswith(b"<?xml"):
            dest.write_bytes(raw)
            return True
        # FB-MES filePreview GET returns {"data": "http://.../filename.svg"}
        meta = json.loads(raw.decode("utf-8", errors="replace"))
        file_url = meta.get("data") if isinstance(meta, dict) else None
        if isinstance(file_url, str) and file_url.startswith(("http://", "https://")):
            fstatus, fraw, _ = http_request("GET", file_url, timeout=15.0)
            if fstatus == 200 and fraw and (b"<svg" in fraw[:1024].lower() or b"<?xml" in fraw[:256].lower()):
                dest.write_bytes(fraw)
                return True
    except Exception:
        pass
    return False


def run_single_case(
    case_dir: Path,
    req_path: Path,
    server_url: str,
    preview_url: str,
    run_id: str,
    results_dir: Path,
    svgs_dir: Path,
    poll_timeout: int,
) -> dict[str, Any]:
    req_orig = json.loads(req_path.read_text(encoding="utf-8"))
    case_id = str(req_orig.get("taskId") or case_dir.name)
    submitted_task_id = f"{case_id}__b{run_id}"

    req = json.loads(json.dumps(req_orig))
    req["taskId"] = submitted_task_id
    req, missing_dxfs = resolve_dxf_paths(case_dir, req)

    orders = req.get("productionOrders") or []
    input_sheets = req.get("sheets") or []
    order_count = len(orders)
    total_qty = sum(int(o.get("quantity", 0)) for o in orders)

    sheet_specs_desc = [
        f"{s.get('length')}x{s.get('width')}x{s.get('height')} (gap={s.get('partSpacing')}, minUtil={s.get('utilization')})"
        for s in input_sheets
    ]
    input_sheet_area_by_id = {
        str(s.get("sheetId", "")): float(s.get("length", 0)) * float(s.get("width", 0))
        for s in input_sheets
    }
    default_orig_area = (
        float(input_sheets[0].get("length", 0)) * float(input_sheets[0].get("width", 0))
        if input_sheets
        else 0.0
    )

    print(
        f"\n[Case] {case_id} | orders={order_count}, parts={total_qty}, "
        f"trimming={req.get('trimming')} | specs={'; '.join(sheet_specs_desc)}",
        flush=True,
    )

    base_record: dict[str, Any] = {
        "caseId": case_id,
        "submittedTaskId": submitted_task_id,
        "caseDir": str(case_dir),
        "requestFile": req_path.name,
        "orderCount": order_count,
        "totalPartsInput": total_qty,
        "trimmingRequested": int(req.get("trimming", 0) or 0),
        "sheetSpecs": sheet_specs_desc,
        "partSpacings": [s.get("partSpacing") for s in input_sheets],
    }

    if missing_dxfs:
        print(f"  -> MISSING DXF: {missing_dxfs}", flush=True)
        return {
            **base_record,
            "status": "MISSING_DXF",
            "errorCode": "MISSING_DXF",
            "errorMessage": "; ".join(missing_dxfs),
            "e2eDurationSec": 0.0,
            "nestingDurationSec": None,
            "placedPartCount": 0,
            "unplacedPartCount": total_qty,
            "sheetCount": 0,
            "totalSheetAreaMm2": 0.0,
            "totalOrigSheetAreaMm2": 0.0,
            "weightedUtilization": None,
            "weightedPackageUtilization": None,
            "trimmingApplied": 0,
            "sheets": [],
        }

    t0 = time.perf_counter()
    post_status, post_body = http_json("POST", f"{server_url}/nest", req, timeout=30.0)
    if post_status not in (200, 202):
        e2e = time.perf_counter() - t0
        err_path = results_dir / f"{case_id}_submit_error.json"
        err_path.write_text(json.dumps(post_body, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"  -> SUBMIT FAILED HTTP {post_status}: {post_body}", flush=True)
        return {
            **base_record,
            "status": f"HTTP_{post_status}",
            "errorCode": str(post_body.get("code") or f"HTTP_{post_status}"),
            "errorMessage": str(post_body.get("message") or post_body.get("raw") or ""),
            "e2eDurationSec": round(e2e, 3),
            "nestingDurationSec": None,
            "placedPartCount": 0,
            "unplacedPartCount": total_qty,
            "sheetCount": 0,
            "totalSheetAreaMm2": 0.0,
            "totalOrigSheetAreaMm2": 0.0,
            "weightedUtilization": None,
            "weightedPackageUtilization": None,
            "trimmingApplied": 0,
            "sheets": [],
            "resultFile": str(err_path),
        }

    terminal_states = {"SUCCESS", "FAILED", "CANCELLED", "TIMEOUT"}
    poll_resp: dict[str, Any] = {}
    final_status = "POLL_TIMEOUT"
    while True:
        time.sleep(0.5)
        _, poll_resp = http_json("GET", f"{server_url}/tasks/{urllib.parse.quote(submitted_task_id)}", timeout=30.0)
        st = str(poll_resp.get("taskStatus") or poll_resp.get("status") or "UNKNOWN")
        elapsed = time.perf_counter() - t0
        if st in terminal_states:
            final_status = st
            break
        if elapsed > poll_timeout:
            final_status = "POLL_TIMEOUT"
            break

    e2e = time.perf_counter() - t0
    res_file = results_dir / f"{case_id}_result.json"
    res_file.write_text(json.dumps(poll_resp, ensure_ascii=False, indent=2), encoding="utf-8")

    result_obj = poll_resp.get("result") or {}
    sheets_raw = result_obj.get("sheets") or []
    nesting_dur = result_obj.get("nestingDuration")
    placed = result_obj.get("placedPartCount")
    unplaced = result_obj.get("unplacedPartCount")
    trimming_applied = int(result_obj.get("trimmingApplied") or 0)
    failed_morders = result_obj.get("failedMorders") or []
    failure_summary = poll_resp.get("failureSummary")
    failure_detail = result_obj.get("taskFailureDetail") or {}

    err_code = (
        failure_detail.get("code")
        or failure_detail.get("errorId")
        or (failure_summary.get("code") if isinstance(failure_summary, dict) else None)
    )
    err_msg = (
        failure_detail.get("message")
        or (failure_summary.get("message") if isinstance(failure_summary, dict) else failure_summary)
    )

    sheets_metrics: list[dict[str, Any]] = []
    total_area_mm2 = 0.0
    total_orig_area_mm2 = 0.0
    weighted_util_num = 0.0
    weighted_pkg_num = 0.0
    svg_downloaded = 0

    for idx, s in enumerate(sheets_raw, start=1):
        length = float(s.get("length") or 0.0)
        width = float(s.get("width") or 0.0)
        thickness = float(s.get("thickness") or s.get("height") or 0.0)
        area = length * width
        orig_area = input_sheet_area_by_id.get(str(s.get("sheetId", "")), default_orig_area) or area
        util = float(s.get("utilization") or 0.0)
        pkg_util = float(s.get("packageUtilizationRate") or 0.0)
        part_cnt = int(s.get("partCount") or len(s.get("parts") or []))

        total_area_mm2 += area
        total_orig_area_mm2 += orig_area
        weighted_util_num += area * util
        weighted_pkg_num += area * pkg_util

        front_key = str(s.get("panelFrontSvgFileKey") or "")
        back_key = str(s.get("panelBackSvgFileKey") or "")
        front_rel = ""
        back_rel = ""

        if front_key:
            front_name = f"{case_id}_sheet{idx:02d}_front.svg"
            if download_svg(preview_url, front_key, svgs_dir / front_name):
                front_rel = f"svgs/{front_name}"
                svg_downloaded += 1
        if back_key:
            back_name = f"{case_id}_sheet{idx:02d}_back.svg"
            if download_svg(preview_url, back_key, svgs_dir / back_name):
                back_rel = f"svgs/{back_name}"

        sheets_metrics.append({
            "sheetIndex": idx,
            "sheetNo": s.get("sheetNo", idx),
            "sheetId": s.get("sheetId", ""),
            "sizeType": s.get("sizeType", ""),
            "length": length,
            "width": width,
            "thickness": thickness,
            "areaMm2": round(area, 2),
            "origAreaMm2": round(orig_area, 2),
            "trimmed": bool(orig_area > 0 and area < orig_area - 1.0),
            "partCount": part_cnt,
            "utilization": round(util, 6),
            "packageUtilization": round(pkg_util, 6),
            "frontSvg": front_rel,
            "backSvg": back_rel,
            "frontSvgKey": front_key,
            "backSvgKey": back_key,
            "frontDxfKey": str(s.get("panelFrontDxfFileKey") or ""),
            "backDxfKey": str(s.get("panelBackDxfFileKey") or ""),
        })

    weighted_util = (weighted_util_num / total_area_mm2) if total_area_mm2 > 0 else None
    weighted_pkg = (weighted_pkg_num / total_area_mm2) if total_area_mm2 > 0 else None

    util_str = f"{weighted_util * 100:.2f}%" if weighted_util is not None else "N/A"
    pkg_str = f"{weighted_pkg * 100:.2f}%" if weighted_pkg is not None else "N/A"
    nest_str = f"{float(nesting_dur):.3f}s" if nesting_dur is not None else "N/A"
    print(
        f"  -> {final_status} | e2e={e2e:.2f}s, nesting={nest_str} | "
        f"sheets={len(sheets_metrics)}, placed={placed}/{total_qty} | "
        f"util={util_str} (pkg={pkg_str}) | trim={trimming_applied} | svgs={svg_downloaded}",
        flush=True,
    )

    return {
        **base_record,
        "status": final_status,
        "errorCode": err_code,
        "errorMessage": err_msg,
        "failedMorders": failed_morders,
        "e2eDurationSec": round(e2e, 3),
        "nestingDurationSec": round(float(nesting_dur), 4) if nesting_dur is not None else None,
        "placedPartCount": placed if placed is not None else 0,
        "unplacedPartCount": unplaced if unplaced is not None else 0,
        "sheetCount": len(sheets_metrics),
        "totalSheetAreaMm2": round(total_area_mm2, 2),
        "totalOrigSheetAreaMm2": round(total_orig_area_mm2, 2),
        "weightedUtilization": round(weighted_util, 6) if weighted_util is not None else None,
        "weightedPackageUtilization": round(weighted_pkg, 6) if weighted_pkg is not None else None,
        "trimmingApplied": trimming_applied,
        "partGapReported": result_obj.get("partGap"),
        "sheets": sheets_metrics,
        "resultFile": str(res_file),
    }


# ---------------------------------------------------------------------------
# Aggregation & baseline diff
# ---------------------------------------------------------------------------

def compute_aggregate(cases: list[dict[str, Any]]) -> dict[str, Any]:
    total_cases = len(cases)
    success_cases = [c for c in cases if c.get("status") == "SUCCESS"]
    total_parts = sum(int(c.get("totalPartsInput") or 0) for c in cases)
    placed_parts = sum(int(c.get("placedPartCount") or 0) for c in cases)
    total_sheets = sum(int(c.get("sheetCount") or 0) for c in success_cases)
    total_area_mm2 = sum(float(c.get("totalSheetAreaMm2") or 0.0) for c in success_cases)
    total_orig_area_mm2 = sum(float(c.get("totalOrigSheetAreaMm2") or 0.0) for c in success_cases)

    nest_durs = [float(c["nestingDurationSec"]) for c in cases if c.get("nestingDurationSec") is not None]
    e2e_durs = [float(c["e2eDurationSec"]) for c in cases if c.get("e2eDurationSec") is not None]

    util_num = sum(
        float(c["totalSheetAreaMm2"]) * float(c["weightedUtilization"])
        for c in success_cases
        if c.get("weightedUtilization") is not None and float(c.get("totalSheetAreaMm2") or 0) > 0
    )
    pkg_num = sum(
        float(c["totalSheetAreaMm2"]) * float(c["weightedPackageUtilization"])
        for c in success_cases
        if c.get("weightedPackageUtilization") is not None and float(c.get("totalSheetAreaMm2") or 0) > 0
    )

    return {
        "totalCases": total_cases,
        "successCases": len(success_cases),
        "failedCases": total_cases - len(success_cases),
        "successRate": round(len(success_cases) / total_cases, 4) if total_cases else 0.0,
        "totalPartsInput": total_parts,
        "placedPartCount": placed_parts,
        "placementRate": round(placed_parts / total_parts, 4) if total_parts else 0.0,
        "totalSheets": total_sheets,
        "totalSheetAreaM2": round(total_area_mm2 / 1_000_000.0, 4),
        "totalOrigSheetAreaM2": round(total_orig_area_mm2 / 1_000_000.0, 4),
        "areaWeightedUtilization": round(util_num / total_area_mm2, 6) if total_area_mm2 > 0 else None,
        "areaWeightedPackageUtilization": round(pkg_num / total_area_mm2, 6) if total_area_mm2 > 0 else None,
        "nestingDurationSumSec": round(sum(nest_durs), 3) if nest_durs else 0.0,
        "nestingDurationAvgSec": round(statistics.mean(nest_durs), 3) if nest_durs else None,
        "nestingDurationP50Sec": round(percentile(nest_durs, 50) or 0.0, 3) if nest_durs else None,
        "nestingDurationP95Sec": round(percentile(nest_durs, 95) or 0.0, 3) if nest_durs else None,
        "nestingDurationMaxSec": round(max(nest_durs), 3) if nest_durs else None,
        "e2eDurationSumSec": round(sum(e2e_durs), 3) if e2e_durs else 0.0,
    }


def compute_comparison(
    current_summary: dict[str, Any],
    baseline_summary: dict[str, Any],
) -> dict[str, Any]:
    base_by_id = {c["caseId"]: c for c in baseline_summary.get("cases", [])}
    per_case: dict[str, dict[str, Any]] = {}

    for cur in current_summary.get("cases", []):
        cid = cur["caseId"]
        base = base_by_id.get(cid)
        if not base:
            continue
        diff: dict[str, Any] = {
            "baselineStatus": base.get("status"),
            "statusRegression": base.get("status") == "SUCCESS" and cur.get("status") != "SUCCESS",
            "statusFixed": base.get("status") != "SUCCESS" and cur.get("status") == "SUCCESS",
        }
        if cur.get("nestingDurationSec") is not None and base.get("nestingDurationSec") is not None:
            b_val = float(base["nestingDurationSec"])
            c_val = float(cur["nestingDurationSec"])
            diff["nestingDurationDeltaSec"] = round(c_val - b_val, 4)
            diff["nestingDurationDeltaPct"] = round(((c_val - b_val) / b_val) * 100.0, 2) if b_val > 0 else None
        if cur.get("sheetCount") is not None and base.get("sheetCount") is not None:
            diff["sheetCountDelta"] = int(cur["sheetCount"]) - int(base["sheetCount"])
        if cur.get("totalSheetAreaMm2") and base.get("totalSheetAreaMm2"):
            b_area = float(base["totalSheetAreaMm2"])
            c_area = float(cur["totalSheetAreaMm2"])
            diff["areaDeltaPct"] = round(((c_area - b_area) / b_area) * 100.0, 2) if b_area > 0 else None
        if cur.get("weightedUtilization") is not None and base.get("weightedUtilization") is not None:
            diff["utilizationDeltaPp"] = round(
                (float(cur["weightedUtilization"]) - float(base["weightedUtilization"])) * 100.0, 2
            )
        if cur.get("weightedPackageUtilization") is not None and base.get("weightedPackageUtilization") is not None:
            diff["packageUtilDeltaPp"] = round(
                (float(cur["weightedPackageUtilization"]) - float(base["weightedPackageUtilization"])) * 100.0, 2
            )
        per_case[cid] = diff

    cur_agg = current_summary["aggregate"]
    base_agg = baseline_summary["aggregate"]
    agg_diff: dict[str, Any] = {
        "baselineLabel": baseline_summary.get("meta", {}).get("label", "baseline"),
        "baselineCommit": baseline_summary.get("meta", {}).get("git", {}).get("commit", ""),
        "successCasesDelta": cur_agg["successCases"] - base_agg["successCases"],
        "totalSheetsDelta": cur_agg["totalSheets"] - base_agg["totalSheets"],
        "totalAreaDeltaPct": (
            round(((cur_agg["totalSheetAreaM2"] - base_agg["totalSheetAreaM2"]) / base_agg["totalSheetAreaM2"]) * 100.0, 2)
            if base_agg.get("totalSheetAreaM2")
            else None
        ),
        "nestingSumDeltaPct": (
            round(((cur_agg["nestingDurationSumSec"] - base_agg["nestingDurationSumSec"]) / base_agg["nestingDurationSumSec"]) * 100.0, 2)
            if base_agg.get("nestingDurationSumSec")
            else None
        ),
        "utilizationDeltaPp": (
            round((cur_agg["areaWeightedUtilization"] - base_agg["areaWeightedUtilization"]) * 100.0, 2)
            if cur_agg.get("areaWeightedUtilization") is not None and base_agg.get("areaWeightedUtilization") is not None
            else None
        ),
    }
    return {"aggregate": agg_diff, "perCase": per_case}


# ---------------------------------------------------------------------------
# Export CSV & rich standalone HTML report
# ---------------------------------------------------------------------------

def write_csv(summary: dict[str, Any], csv_path: Path) -> None:
    fields = [
        "caseId",
        "status",
        "orderCount",
        "totalPartsInput",
        "placedPartCount",
        "unplacedPartCount",
        "e2eDurationSec",
        "nestingDurationSec",
        "sheetCount",
        "totalSheetAreaMm2",
        "totalOrigSheetAreaMm2",
        "weightedUtilizationPct",
        "weightedPackageUtilizationPct",
        "trimmingApplied",
        "partSpacings",
        "errorCode",
        "errorMessage",
    ]
    with csv_path.open("w", encoding="utf-8-sig", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=fields)
        writer.writeheader()
        for c in summary["cases"]:
            writer.writerow({
                "caseId": c["caseId"],
                "status": c["status"],
                "orderCount": c["orderCount"],
                "totalPartsInput": c["totalPartsInput"],
                "placedPartCount": c["placedPartCount"],
                "unplacedPartCount": c["unplacedPartCount"],
                "e2eDurationSec": c["e2eDurationSec"],
                "nestingDurationSec": c["nestingDurationSec"],
                "sheetCount": c["sheetCount"],
                "totalSheetAreaMm2": c["totalSheetAreaMm2"],
                "totalOrigSheetAreaMm2": c["totalOrigSheetAreaMm2"],
                "weightedUtilizationPct": round(c["weightedUtilization"] * 100, 2) if c["weightedUtilization"] is not None else "",
                "weightedPackageUtilizationPct": round(c["weightedPackageUtilization"] * 100, 2) if c["weightedPackageUtilization"] is not None else "",
                "trimmingApplied": c["trimmingApplied"],
                "partSpacings": ";".join(str(x) for x in c.get("partSpacings", [])),
                "errorCode": c.get("errorCode") or "",
                "errorMessage": c.get("errorMessage") or "",
            })


def fmt_pct(val: Optional[float], digits: int = 2) -> str:
    return f"{val * 100:.{digits}f}%" if val is not None else "-"


def fmt_sec(val: Optional[float], digits: int = 3) -> str:
    return f"{val:.{digits}s}" if isinstance(val, str) else (f"{val:.{digits}f}s" if val is not None else "-")


def fmt_delta_badge(val: Optional[float], unit: str, lower_is_better: bool = False) -> str:
    if val is None:
        return ""
    if abs(val) < 1e-6:
        return f'<span class="delta neutral">±0{unit}</span>'
    good = (val < 0) if lower_is_better else (val > 0)
    cls = "good" if good else "bad"
    sign = "+" if val > 0 else ""
    return f'<span class="delta {cls}">{sign}{val}{unit}</span>'


def copy_baseline_svgs(
    baseline_summary: dict[str, Any],
    baseline_dir: Path,
    report_dir: Path,
) -> dict[str, str]:
    """Copy baseline SVG files into report_dir/baseline_svgs so the A/B HTML report is self-contained."""
    dest_dir = report_dir / "baseline_svgs"
    mapping: dict[str, str] = {}
    for c in baseline_summary.get("cases", []):
        for s in c.get("sheets", []):
            for key in ("frontSvg", "backSvg"):
                rel = s.get(key) or ""
                if not rel:
                    continue
                src = baseline_dir / rel
                if src.exists():
                    dest_dir.mkdir(parents=True, exist_ok=True)
                    dst = dest_dir / src.name
                    if not dst.exists():
                        shutil.copy2(src, dst)
                    mapping[rel] = f"baseline_svgs/{src.name}"
    return mapping


def render_html_report(
    summary: dict[str, Any],
    report_dir: Path,
    comparison: Optional[dict[str, Any]] = None,
    embed_svg: bool = False,
    baseline_summary: Optional[dict[str, Any]] = None,
    baseline_svg_map: Optional[dict[str, str]] = None,
) -> str:
    meta = summary["meta"]
    agg = summary["aggregate"]
    cases = summary["cases"]
    comp_agg = comparison["aggregate"] if comparison else None
    comp_cases = comparison["perCase"] if comparison else {}
    base_agg = baseline_summary["aggregate"] if baseline_summary else None
    base_by_id = {c["caseId"]: c for c in baseline_summary.get("cases", [])} if baseline_summary else {}
    base_label = (baseline_summary.get("meta") or {}).get("label", "baseline") if baseline_summary else ""
    cur_label = meta["label"]
    svg_map = baseline_svg_map or {}

    def _svg_src(rel_path: str) -> str:
        if not rel_path:
            return ""
        if not embed_svg:
            return rel_path
        svg_file = report_dir / rel_path
        if not svg_file.exists():
            return rel_path
        import base64
        b64 = base64.b64encode(svg_file.read_bytes()).decode("ascii")
        return f"data:image/svg+xml;base64,{b64}"

    def _render_sheet_cards(
        case_obj: dict[str, Any],
        side_tag: str,
        is_baseline: bool = False,
    ) -> str:
        cid = case_obj["caseId"]
        sheets = case_obj.get("sheets") or []
        if not sheets:
            if case_obj.get("status") != "SUCCESS":
                return (
                    f'<div class="err-banner">错误码: <strong>{html.escape(str(case_obj.get("errorCode") or case_obj.get("status")))}</strong>'
                    f' — {html.escape(str(case_obj.get("errorMessage") or "无详细信息"))}</div>'
                )
            return '<div class="empty-note">该工单未产出板材结果</div>'
        cards: list[str] = []
        for s in sheets:
            raw_front = s.get("frontSvg", "")
            raw_back = s.get("backSvg", "")
            front_rel = svg_map.get(raw_front, raw_front) if is_baseline else raw_front
            back_rel = svg_map.get(raw_back, raw_back) if is_baseline else raw_back
            front_src = _svg_src(front_rel)
            back_src = _svg_src(back_rel)
            trim_badge = '<span class="pill trim">尾板裁切</span>' if s.get("trimmed") else ""
            toggle_btn = ""
            if front_src and back_src:
                toggle_btn = (
                    f'<button class="mini-btn" onclick="toggleSide(this)" '
                    f'data-front="{html.escape(front_src)}" data-back="{html.escape(back_src)}" data-side="front">'
                    f'切换反面 (Back)</button>'
                )
            lb_title = f"[{side_tag}] {cid} · Sheet #{s['sheetIndex']} ({int(s['length'])}×{int(s['width'])}mm, 利用率 {fmt_pct(s['utilization'])})"
            preview_body = (
                f'<img class="svg-thumb" src="{html.escape(front_src)}" alt="Sheet #{s["sheetIndex"]} SVG" '
                f'onclick="openLightbox(this.src, \'{html.escape(lb_title)}\')" />'
                if front_src
                else '<div class="svg-missing">无 SVG 预览图</div>'
            )
            cards.append(f"""
            <div class="sheet-card">
              <div class="sheet-head">
                <div>
                  <strong>Sheet #{s['sheetIndex']}</strong>
                  <span class="mono">{s['length']:.0f} × {s['width']:.0f} × {s['thickness']:.0f} mm</span>
                  {trim_badge}
                </div>
                <div class="sheet-actions">{toggle_btn}</div>
              </div>
              <div class="sheet-meta">
                <span>零件: <strong>{s['partCount']}</strong></span>
                <span>实际利用率: <strong>{fmt_pct(s['utilization'])}</strong></span>
                <span>包络利用率: <strong>{fmt_pct(s['packageUtilization'])}</strong></span>
              </div>
              <div class="svg-frame">{preview_body}</div>
            </div>
            """)
        return "".join(cards)

    # KPI cards
    if base_agg and comp_agg:
        kpi_html = f"""
        <div class="kpi-grid">
          <div class="kpi-card">
            <div class="kpi-label">任务通过率 (基线 → 新核)</div>
            <div class="kpi-value">{base_agg['successCases']}/{base_agg['totalCases']} → {agg['successCases']}/{agg['totalCases']}</div>
            <div class="kpi-sub">成功率 {agg['successRate']*100:.1f}% {fmt_delta_badge(comp_agg['successCasesDelta'], ' 单', False)}</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">零件排全率 (基线 → 新核)</div>
            <div class="kpi-value">{agg['placedPartCount']} / {agg['totalPartsInput']}</div>
            <div class="kpi-sub">基线 {base_agg['placedPartCount']}/{base_agg['totalPartsInput']} · 排入率 {agg['placementRate']*100:.1f}%</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">总用板数 / 实耗面积</div>
            <div class="kpi-value">{base_agg['totalSheetAreaM2']:.4f} → {agg['totalSheetAreaM2']:.4f} m²</div>
            <div class="kpi-sub">板数 {base_agg['totalSheets']}→{agg['totalSheets']} 张 {fmt_delta_badge(comp_agg['totalSheetsDelta'], ' 张', True)} {fmt_delta_badge(comp_agg['totalAreaDeltaPct'], '%', True)}</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">面积加权实际利用率</div>
            <div class="kpi-value">{fmt_pct(base_agg['areaWeightedUtilization'])} → {fmt_pct(agg['areaWeightedUtilization'])}</div>
            <div class="kpi-sub">包络 {fmt_pct(base_agg['areaWeightedPackageUtilization'])}→{fmt_pct(agg['areaWeightedPackageUtilization'])} {fmt_delta_badge(comp_agg['utilizationDeltaPp'], ' pp', False)}</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">纯排样总耗时</div>
            <div class="kpi-value">{base_agg['nestingDurationSumSec']:.2f}s → {agg['nestingDurationSumSec']:.2f}s</div>
            <div class="kpi-sub">最慢单 {fmt_sec(base_agg['nestingDurationMaxSec'], 2)}→{fmt_sec(agg['nestingDurationMaxSec'], 2)} {fmt_delta_badge(comp_agg['nestingSumDeltaPct'], '%', True)}</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">触发尾板裁切工单</div>
            <div class="kpi-value">{sum(1 for c in baseline_summary.get('cases', []) if c.get('trimmingApplied'))} → {sum(1 for c in cases if c.get('trimmingApplied'))} 单</div>
            <div class="kpi-sub">P50 {fmt_sec(base_agg['nestingDurationP50Sec'], 2)}→{fmt_sec(agg['nestingDurationP50Sec'], 2)}</div>
          </div>
        </div>
        """
    else:
        kpi_html = f"""
        <div class="kpi-grid">
          <div class="kpi-card">
            <div class="kpi-label">任务通过率</div>
            <div class="kpi-value">{agg['successCases']} / {agg['totalCases']}</div>
            <div class="kpi-sub">成功率 {agg['successRate']*100:.1f}%</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">零件排全率</div>
            <div class="kpi-value">{agg['placedPartCount']} / {agg['totalPartsInput']}</div>
            <div class="kpi-sub">排入率 {agg['placementRate']*100:.1f}%</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">总用板数 / 面积</div>
            <div class="kpi-value">{agg['totalSheets']} 张</div>
            <div class="kpi-sub">实耗 {agg['totalSheetAreaM2']:.4f} m²</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">面积加权实际利用率</div>
            <div class="kpi-value">{fmt_pct(agg['areaWeightedUtilization'])}</div>
            <div class="kpi-sub">包络利用率 {fmt_pct(agg['areaWeightedPackageUtilization'])}</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">纯排样总耗时</div>
            <div class="kpi-value">{agg['nestingDurationSumSec']:.2f}s</div>
            <div class="kpi-sub">端到端总计 {agg['e2eDurationSumSec']:.2f}s</div>
          </div>
          <div class="kpi-card">
            <div class="kpi-label">纯排样耗时分布</div>
            <div class="kpi-value">P50 {fmt_sec(agg['nestingDurationP50Sec'], 2)}</div>
            <div class="kpi-sub">P95 {fmt_sec(agg['nestingDurationP95Sec'], 2)} · Max {fmt_sec(agg['nestingDurationMaxSec'], 2)}</div>
          </div>
        </div>
        """

    # Summary table rows & case comparison sections
    rows_html: list[str] = []
    cards_html: list[str] = []
    for c in cases:
        cid = c["caseId"]
        cc = comp_cases.get(cid)
        bc = base_by_id.get(cid)
        st = c["status"]
        st_cls = "ok" if st == "SUCCESS" else "err"
        trim_tag = '<span class="pill trim">已裁尾板</span>' if c.get("trimmingApplied") else '<span class="pill muted">未裁切</span>'
        reg_tag = ""
        if cc and cc.get("statusRegression"):
            reg_tag = '<span class="delta bad">回归失败!</span>'
        elif cc and cc.get("statusFixed"):
            reg_tag = '<span class="delta good">已修复</span>'

        sheet_dim_summary = ", ".join(
            f"#{s['sheetIndex']}:{int(s['length'])}×{int(s['width'])}({s['partCount']}件)"
            for s in c.get("sheets", [])
        ) or "-"
        base_dim_summary = (
            ", ".join(
                f"#{s['sheetIndex']}:{int(s['length'])}×{int(s['width'])}({s['partCount']}件)"
                for s in bc.get("sheets", [])
            )
            if bc
            else ""
        )

        if bc and cc:
            nest_cell = f'<span class="base-val">{fmt_sec(bc.get("nestingDurationSec"), 2)}</span> → <strong>{fmt_sec(c["nestingDurationSec"], 2)}</strong> {fmt_delta_badge(cc.get("nestingDurationDeltaPct"), "%", True)}'
            sheet_cell = (
                f'<span class="base-val">{bc["sheetCount"]}张</span> → <strong>{c["sheetCount"]}张</strong> {fmt_delta_badge(cc.get("sheetCountDelta"), " 张", True)}'
                f'<div class="sub-text">旧: {html.escape(base_dim_summary or "-")}<br/>新: {html.escape(sheet_dim_summary)}</div>'
            )
            area_cell = f'<span class="base-val">{bc["totalSheetAreaMm2"]/1_000_000.0:.4f}</span> → <strong>{c["totalSheetAreaMm2"]/1_000_000.0:.4f}</strong> m² {fmt_delta_badge(cc.get("areaDeltaPct"), "%", True)}'
            util_cell = f'<span class="base-val">{fmt_pct(bc.get("weightedUtilization"))}</span> → <strong>{fmt_pct(c["weightedUtilization"])}</strong> {fmt_delta_badge(cc.get("utilizationDeltaPp"), " pp", False)}'
            pkg_cell = f'<span class="base-val">{fmt_pct(bc.get("weightedPackageUtilization"))}</span> → <strong>{fmt_pct(c["weightedPackageUtilization"])}</strong> {fmt_delta_badge(cc.get("packageUtilDeltaPp"), " pp", False)}'
            trim_cell = f'{"裁" if bc.get("trimmingApplied") else "未"} → {trim_tag}'
        else:
            nest_cell = f'<strong>{fmt_sec(c["nestingDurationSec"], 3)}</strong>'
            sheet_cell = f'<strong>{c["sheetCount"]} 张</strong><div class="sub-text">{html.escape(sheet_dim_summary)}</div>'
            area_cell = f'{c["totalSheetAreaMm2"]/1_000_000.0:.4f} m²'
            util_cell = f'<strong>{fmt_pct(c["weightedUtilization"])}</strong>'
            pkg_cell = f'{fmt_pct(c["weightedPackageUtilization"])}'
            trim_cell = trim_tag

        rows_html.append(f"""
        <tr data-case="{html.escape(cid.lower())}" data-status="{html.escape(st)}">
          <td><a href="#case-{html.escape(cid)}" class="case-link">{html.escape(cid)}</a> {reg_tag}</td>
          <td><span class="status-badge {st_cls}">{html.escape(st)}</span></td>
          <td data-val="{c['orderCount']}">{c['orderCount']} / {c['totalPartsInput']}</td>
          <td data-val="{c['placedPartCount']}">{c['placedPartCount']} / {c['totalPartsInput']}</td>
          <td data-val="{c['nestingDurationSec'] if c['nestingDurationSec'] is not None else -1}">{nest_cell}</td>
          <td data-val="{c['e2eDurationSec']}">{fmt_sec(c['e2eDurationSec'], 2)}</td>
          <td data-val="{c['sheetCount']}">{sheet_cell}</td>
          <td data-val="{c['totalSheetAreaMm2']}">{area_cell}</td>
          <td data-val="{c['weightedUtilization'] if c['weightedUtilization'] is not None else -1}">{util_cell}</td>
          <td data-val="{c['weightedPackageUtilization'] if c['weightedPackageUtilization'] is not None else -1}">{pkg_cell}</td>
          <td>{trim_cell}</td>
        </tr>
        """)

        if bc:
            bc_st = bc["status"]
            bc_cls = "ok" if bc_st == "SUCCESS" else "err"
            bc_trim = '<span class="pill trim">已裁尾板</span>' if bc.get("trimmingApplied") else '<span class="pill muted">未裁切</span>'
            delta_pills = ""
            if cc:
                delta_pills = (
                    f'耗时 {fmt_delta_badge(cc.get("nestingDurationDeltaPct"), "%", True)} · '
                    f'实耗面积 {fmt_delta_badge(cc.get("areaDeltaPct"), "%", True)} · '
                    f'实际利用率 {fmt_delta_badge(cc.get("utilizationDeltaPp"), " pp", False)} · '
                    f'包络利用率 {fmt_delta_badge(cc.get("packageUtilDeltaPp"), " pp", False)}'
                )
            cards_html.append(f"""
            <section class="case-section" id="case-{html.escape(cid)}" data-case="{html.escape(cid.lower())}" data-status="{html.escape(st)}">
              <div class="case-header">
                <div>
                  <h3>{html.escape(cid)} <span class="status-badge {st_cls}">{html.escape(st)}</span> {reg_tag}</h3>
                  <div class="case-sub">
                    <strong>同请求参数：</strong>订单 {c['orderCount']} 个 · 总件数 {c['totalPartsInput']} 件 ·
                    板材规格: {html.escape('; '.join(c.get('sheetSpecs', [])))} · trimming={c.get('trimmingRequested', 0)}
                  </div>
                  <div class="case-delta-bar">{delta_pills}</div>
                </div>
              </div>
              <div class="ab-grid">
                <div class="ab-col ab-base">
                  <div class="ab-col-head">
                    <div>
                      <span class="role-tag base">基线 · {html.escape(base_label)}</span>
                      <span class="status-badge {bc_cls}">{html.escape(bc_st)}</span>
                      {bc_trim}
                    </div>
                  </div>
                  <div class="ab-metrics">
                    <div><span>纯排样耗时</span><strong>{fmt_sec(bc.get('nestingDurationSec'), 3)}</strong></div>
                    <div><span>用板数</span><strong>{bc['sheetCount']} 张</strong></div>
                    <div><span>实耗面积</span><strong>{bc['totalSheetAreaMm2']/1_000_000.0:.4f} m²</strong></div>
                    <div><span>实际利用率</span><strong>{fmt_pct(bc.get('weightedUtilization'))}</strong></div>
                    <div><span>包络利用率</span><strong>{fmt_pct(bc.get('weightedPackageUtilization'))}</strong></div>
                    <div><span>排入件数</span><strong>{bc['placedPartCount']}/{bc['totalPartsInput']}</strong></div>
                  </div>
                  <div class="ab-sheets">
                    {_render_sheet_cards(bc, f"基线 {base_label}", is_baseline=True)}
                  </div>
                </div>
                <div class="ab-col ab-new">
                  <div class="ab-col-head">
                    <div>
                      <span class="role-tag new">新核 · {html.escape(cur_label)}</span>
                      <span class="status-badge {st_cls}">{html.escape(st)}</span>
                      {trim_tag}
                    </div>
                  </div>
                  <div class="ab-metrics">
                    <div><span>纯排样耗时</span><strong>{fmt_sec(c.get('nestingDurationSec'), 3)}</strong></div>
                    <div><span>用板数</span><strong>{c['sheetCount']} 张</strong></div>
                    <div><span>实耗面积</span><strong>{c['totalSheetAreaMm2']/1_000_000.0:.4f} m²</strong></div>
                    <div><span>实际利用率</span><strong>{fmt_pct(c.get('weightedUtilization'))}</strong></div>
                    <div><span>包络利用率</span><strong>{fmt_pct(c.get('weightedPackageUtilization'))}</strong></div>
                    <div><span>排入件数</span><strong>{c['placedPartCount']}/{c['totalPartsInput']}</strong></div>
                  </div>
                  <div class="ab-sheets">
                    {_render_sheet_cards(c, f"新核 {cur_label}", is_baseline=False)}
                  </div>
                </div>
              </div>
            </section>
            """)
        else:
            err_box = ""
            if st != "SUCCESS":
                err_box = (
                    f'<div class="err-banner">错误码: <strong>{html.escape(str(c.get("errorCode") or st))}</strong>'
                    f' — {html.escape(str(c.get("errorMessage") or "无详细信息"))}</div>'
                )
            cards_html.append(f"""
            <section class="case-section" id="case-{html.escape(cid)}" data-case="{html.escape(cid.lower())}" data-status="{html.escape(st)}">
              <div class="case-header">
                <div>
                  <h3>{html.escape(cid)} <span class="status-badge {st_cls}">{html.escape(st)}</span> {reg_tag}</h3>
                  <div class="case-sub">
                    订单 {c['orderCount']} 个 · 零件 {c['placedPartCount']}/{c['totalPartsInput']} 件 ·
                    板材规格: {html.escape('; '.join(c.get('sheetSpecs', [])))} ·
                    纯排样 <strong>{fmt_sec(c['nestingDurationSec'], 3)}</strong> (端到端 {fmt_sec(c['e2eDurationSec'], 2)}) ·
                    实际利用率 <strong>{fmt_pct(c['weightedUtilization'])}</strong> / 包络 {fmt_pct(c['weightedPackageUtilization'])}
                  </div>
                </div>
                <div class="case-right">{trim_tag}</div>
              </div>
              {err_box}
              <div class="sheet-grid">
                {_render_sheet_cards(c, cur_label, is_baseline=False)}
              </div>
            </section>
            """)

    compare_banner = ""
    if comp_agg:
        compare_banner = (
            f'<div class="compare-banner">对比基线: <strong>{html.escape(str(comp_agg["baselineLabel"]))}</strong> '
            f'(<span class="mono">{html.escape(str(comp_agg["baselineCommit"]))}</span>) · '
            f'总纯排样耗时 {fmt_delta_badge(comp_agg["nestingSumDeltaPct"], "%", True)} · '
            f'总耗板面积 {fmt_delta_badge(comp_agg["totalAreaDeltaPct"], "%", True)} · '
            f'加权利用率 {fmt_delta_badge(comp_agg["utilizationDeltaPp"], " pp", False)}</div>'
        )

    return f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width, initial-scale=1" />
<title>NestingAlgo Benchmark Report — {html.escape(meta['label'])}</title>
<style>
  :root {{
    --bg: #f6f8fb;
    --card: #ffffff;
    --border: #e2e8f0;
    --text: #0f172a;
    --muted: #64748b;
    --accent: #2563eb;
    --ok-bg: #dcfce7;
    --ok-fg: #166534;
    --err-bg: #fee2e2;
    --err-fg: #991b1b;
    --trim-bg: #fef3c7;
    --trim-fg: #92400e;
  }}
  * {{ box-sizing: border-box; }}
  body {{
    margin: 0;
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", "PingFang SC", "Microsoft YaHei", sans-serif;
    background: var(--bg);
    color: var(--text);
    line-height: 1.5;
  }}
  .container {{ max-width: 1440px; margin: 0 auto; padding: 24px; }}
  header {{
    background: linear-gradient(135deg, #0f172a, #1e293b);
    color: #fff;
    padding: 24px 28px;
    border-radius: 14px;
    margin-bottom: 20px;
  }}
  header h1 {{ margin: 0 0 8px 0; font-size: 22px; font-weight: 700; }}
  .meta-line {{ font-size: 13px; color: #cbd5e1; display: flex; flex-wrap: wrap; gap: 16px; }}
  .mono {{ font-family: ui-monospace, SFMono-Regular, Consolas, monospace; }}
  .compare-banner {{
    margin-top: 12px;
    padding: 10px 14px;
    background: rgba(255,255,255,0.09);
    border-radius: 8px;
    font-size: 13px;
  }}
  .kpi-grid {{
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(200px, 1fr));
    gap: 14px;
    margin-bottom: 22px;
  }}
  .kpi-card {{
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 16px 18px;
    box-shadow: 0 1px 2px rgba(15,23,42,0.04);
  }}
  .kpi-label {{ font-size: 12px; color: var(--muted); font-weight: 600; }}
  .kpi-value {{ font-size: 24px; font-weight: 700; margin: 4px 0; }}
  .kpi-sub {{ font-size: 12px; color: var(--muted); }}
  .panel {{
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 18px 20px;
    margin-bottom: 22px;
  }}
  .toolbar {{
    display: flex;
    justify-content: space-between;
    align-items: center;
    gap: 12px;
    margin-bottom: 14px;
    flex-wrap: wrap;
  }}
  .toolbar h2 {{ margin: 0; font-size: 16px; }}
  .search-input {{
    padding: 7px 12px;
    border: 1px solid var(--border);
    border-radius: 8px;
    font-size: 13px;
    min-width: 240px;
  }}
  .table-wrap {{ overflow-x: auto; }}
  table {{ width: 100%; border-collapse: collapse; font-size: 13px; }}
  th, td {{ padding: 10px 10px; border-bottom: 1px solid var(--border); text-align: left; vertical-align: middle; }}
  th {{ background: #f8fafc; color: #334155; font-weight: 600; cursor: pointer; user-select: none; white-space: nowrap; }}
  th:hover {{ background: #eef2f7; }}
  tr:hover td {{ background: #fafcff; }}
  .sub-text {{ font-size: 11px; color: var(--muted); margin-top: 2px; }}
  .case-link {{ color: var(--accent); text-decoration: none; font-weight: 600; font-family: ui-monospace, Consolas, monospace; }}
  .case-link:hover {{ text-decoration: underline; }}
  .status-badge {{
    display: inline-block; padding: 2px 8px; border-radius: 999px; font-size: 11px; font-weight: 700;
  }}
  .status-badge.ok {{ background: var(--ok-bg); color: var(--ok-fg); }}
  .status-badge.err {{ background: var(--err-bg); color: var(--err-fg); }}
  .pill {{ display: inline-block; padding: 2px 8px; border-radius: 6px; font-size: 11px; font-weight: 600; }}
  .pill.trim {{ background: var(--trim-bg); color: var(--trim-fg); }}
  .pill.muted {{ background: #f1f5f9; color: #64748b; }}
  .delta {{
    display: inline-block; padding: 1px 6px; border-radius: 4px; font-size: 11px; font-weight: 700; margin-left: 4px;
  }}
  .delta.good {{ background: #dcfce7; color: #15803d; }}
  .delta.bad {{ background: #fee2e2; color: #b91c1c; }}
  .delta.neutral {{ background: #f1f5f9; color: #64748b; }}
  .case-section {{
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 18px 20px;
    margin-bottom: 18px;
  }}
  .case-header {{
    display: flex; justify-content: space-between; align-items: flex-start; gap: 12px;
    border-bottom: 1px solid var(--border); padding-bottom: 12px; margin-bottom: 14px;
  }}
  .case-header h3 {{ margin: 0 0 4px 0; font-size: 16px; font-family: ui-monospace, Consolas, monospace; }}
  .case-sub {{ font-size: 12.5px; color: var(--muted); }}
  .err-banner {{
    background: var(--err-bg); color: var(--err-fg); padding: 10px 14px; border-radius: 8px;
    margin-bottom: 12px; font-size: 13px;
  }}
  .sheet-grid {{
    display: grid;
    grid-template-columns: repeat(auto-fit, minmax(460px, 1fr));
    gap: 16px;
  }}
  .sheet-card {{
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 12px 14px;
    background: #fcfdff;
  }}
  .sheet-head {{ display: flex; justify-content: space-between; align-items: center; margin-bottom: 6px; gap: 8px; }}
  .sheet-meta {{
    display: flex; flex-wrap: wrap; gap: 12px; font-size: 12px; color: var(--muted); margin-bottom: 10px;
  }}
  .mini-btn {{
    padding: 3px 9px; font-size: 11.5px; border: 1px solid #cbd5e1; background: #fff;
    border-radius: 6px; cursor: pointer; color: #334155;
  }}
  .mini-btn:hover {{ background: #f1f5f9; }}
  .svg-frame {{
    background: #ffffff;
    border: 1px solid #e2e8f0;
    border-radius: 8px;
    padding: 8px;
    text-align: center;
    min-height: 220px;
    display: flex; align-items: center; justify-content: center;
  }}
  .svg-thumb {{
    max-width: 100%; max-height: 360px; width: auto; height: auto; cursor: zoom-in; display: block;
  }}
  .svg-missing, .empty-note {{ color: var(--muted); font-size: 13px; padding: 24px; }}
  .base-val {{ color: #64748b; font-size: 12px; }}
  .case-delta-bar {{ margin-top: 8px; font-size: 12.5px; color: #334155; display: flex; flex-wrap: wrap; gap: 10px; align-items: center; }}
  .ab-grid {{
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 16px;
    align-items: start;
  }}
  @media (max-width: 1080px) {{
    .ab-grid {{ grid-template-columns: 1fr; }}
  }}
  .ab-col {{
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 12px 14px;
    background: #f8fafc;
  }}
  .ab-col.ab-base {{ border-top: 3px solid #64748b; }}
  .ab-col.ab-new {{ border-top: 3px solid #2563eb; background: #f8fbff; }}
  .ab-col-head {{ display: flex; justify-content: space-between; align-items: center; margin-bottom: 10px; }}
  .role-tag {{
    display: inline-block; padding: 3px 9px; border-radius: 6px; font-size: 12px; font-weight: 700; margin-right: 6px;
  }}
  .role-tag.base {{ background: #e2e8f0; color: #334155; }}
  .role-tag.new {{ background: #dbeafe; color: #1d4ed8; }}
  .ab-metrics {{
    display: grid;
    grid-template-columns: repeat(3, minmax(0, 1fr));
    gap: 8px;
    margin-bottom: 12px;
  }}
  .ab-metrics > div {{
    background: #fff; border: 1px solid var(--border); border-radius: 8px; padding: 7px 9px;
  }}
  .ab-metrics span {{ display: block; font-size: 11px; color: var(--muted); }}
  .ab-metrics strong {{ font-size: 13.5px; color: var(--text); }}
  .ab-sheets {{ display: flex; flex-direction: column; gap: 12px; }}
  .lightbox {{
    display: none; position: fixed; inset: 0; background: rgba(15,23,42,0.86);
    z-index: 9999; align-items: center; justify-content: center; flex-direction: column; padding: 24px;
  }}
  .lightbox.open {{ display: flex; }}
  .lightbox-title {{ color: #fff; font-size: 14px; margin-bottom: 10px; font-family: ui-monospace, Consolas, monospace; }}
  .lightbox img {{
    max-width: 94vw; max-height: 86vh; background: #fff; border-radius: 8px; padding: 10px;
  }}
</style>
</head>
<body>
<div class="container">
  <header>
    <h1>NestingAlgo Benchmark 评测报告 · {html.escape(meta['label'])}</h1>
    <div class="meta-line">
      <span>运行时间: <strong>{html.escape(meta['timestamp'])}</strong></span>
      <span>Git 分支: <strong class="mono">{html.escape(meta['git']['branch'])}</strong></span>
      <span>Commit: <strong class="mono">{html.escape(meta['git']['commit'])}</strong></span>
      <span>数据集: <span class="mono">{html.escape(meta['dataDir'])}</span></span>
    </div>
    {compare_banner}
  </header>

  {kpi_html}

  <div class="panel">
    <div class="toolbar">
      <h2>工单量化对比总表（点击列头可排序）</h2>
      <div>
        <input id="filterInput" class="search-input" type="text" placeholder="按工单号 / 状态筛选..." oninput="applyFilter()" />
      </div>
    </div>
    <div class="table-wrap">
      <table id="benchTable">
        <thead>
          <tr>
            <th onclick="sortTable(0)">工单号</th>
            <th onclick="sortTable(1)">状态</th>
            <th onclick="sortTable(2, true)">订单/件数</th>
            <th onclick="sortTable(3, true)">已排/总件</th>
            <th onclick="sortTable(4, true)">纯排样耗时</th>
            <th onclick="sortTable(5, true)">端到端耗时</th>
            <th onclick="sortTable(6, true)">用板情况</th>
            <th onclick="sortTable(7, true)">实耗板面积</th>
            <th onclick="sortTable(8, true)">实际利用率</th>
            <th onclick="sortTable(9, true)">包络利用率</th>
            <th onclick="sortTable(10)">尾板裁切</th>
          </tr>
        </thead>
        <tbody>
          {''.join(rows_html)}
        </tbody>
      </table>
    </div>
  </div>

  <h2 style="margin: 8px 0 14px 2px; font-size: 17px;">逐工单板材排样可视化预览（点击图片可全屏放大）</h2>
  {''.join(cards_html)}
</div>

<div id="lightbox" class="lightbox" onclick="closeLightbox()">
  <div id="lightboxTitle" class="lightbox-title"></div>
  <img id="lightboxImg" src="" alt="Preview" onclick="event.stopPropagation()" />
</div>

<script>
function applyFilter() {{
  const q = (document.getElementById('filterInput').value || '').trim().toLowerCase();
  document.querySelectorAll('#benchTable tbody tr').forEach(tr => {{
    const match = !q || tr.dataset.case.includes(q) || tr.dataset.status.toLowerCase().includes(q);
    tr.style.display = match ? '' : 'none';
  }});
  document.querySelectorAll('.case-section').forEach(sec => {{
    const match = !q || sec.dataset.case.includes(q) || sec.dataset.status.toLowerCase().includes(q);
    sec.style.display = match ? '' : 'none';
  }});
}}

let sortDir = {{}};
function sortTable(colIdx, numeric) {{
  const tbody = document.querySelector('#benchTable tbody');
  const rows = Array.from(tbody.querySelectorAll('tr'));
  const asc = !sortDir[colIdx];
  sortDir[colIdx] = asc;
  rows.sort((a, b) => {{
    const ca = a.children[colIdx];
    const cb = b.children[colIdx];
    if (numeric) {{
      const va = parseFloat(ca.dataset.val ?? ca.textContent) || 0;
      const vb = parseFloat(cb.dataset.val ?? cb.textContent) || 0;
      return asc ? va - vb : vb - va;
    }}
    return asc
      ? ca.textContent.trim().localeCompare(cb.textContent.trim())
      : cb.textContent.trim().localeCompare(ca.textContent.trim());
  }});
  rows.forEach(r => tbody.appendChild(r));
}}

function toggleSide(btn) {{
  const card = btn.closest('.sheet-card');
  const img = card.querySelector('.svg-thumb');
  if (!img) return;
  if (btn.dataset.side === 'front') {{
    img.src = btn.dataset.back;
    btn.dataset.side = 'back';
    btn.textContent = '切换正面 (Front)';
  }} else {{
    img.src = btn.dataset.front;
    btn.dataset.side = 'front';
    btn.textContent = '切换反面 (Back)';
  }}
}}

function openLightbox(src, title) {{
  document.getElementById('lightboxImg').src = src;
  document.getElementById('lightboxTitle').textContent = title + '（点击空白处或按 ESC 关闭）';
  document.getElementById('lightbox').classList.add('open');
}}
function closeLightbox() {{
  document.getElementById('lightbox').classList.remove('open');
}}
document.addEventListener('keydown', e => {{
  if (e.key === 'Escape') closeLightbox();
}});
</script>
</body>
</html>
"""


# ---------------------------------------------------------------------------
# Main CLI
# ---------------------------------------------------------------------------

def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="NestingAlgo Benchmark Runner & Visual HTML Report Generator"
    )
    parser.add_argument(
        "--label",
        default="run",
        help="Short label for this benchmark run (e.g., vendor-baseline-v1.0, fix-partspacing).",
    )
    parser.add_argument(
        "--data-dir",
        type=Path,
        default=DEFAULT_DATA_DIR,
        help=f"Directory containing benchmark task subfolders (default: {DEFAULT_DATA_DIR})",
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=DEFAULT_REPORTS_DIR,
        help=f"Parent directory for benchmark reports (default: {DEFAULT_REPORTS_DIR})",
    )
    parser.add_argument(
        "--bin-dir",
        type=Path,
        default=DEFAULT_BIN_DIR,
        help=f"Build output directory containing http_server & config.json (default: {DEFAULT_BIN_DIR})",
    )
    parser.add_argument(
        "--server-url",
        default="http://127.0.0.1:8080",
        help="Running NestingAlgo HTTP server base URL (default: http://127.0.0.1:8080)",
    )
    parser.add_argument(
        "--preview-url",
        default=None,
        help="Override FB-MES filePreview URL for downloading SVG previews (auto-detected from config.json by default).",
    )
    parser.add_argument(
        "--no-auto-start",
        action="store_true",
        help="Fail instead of auto-starting local file_server + http_server when port 8080 is closed.",
    )
    parser.add_argument(
        "--only",
        action="append",
        default=[],
        help="Only run benchmark folders whose name contains this substring (repeatable).",
    )
    parser.add_argument(
        "--compare",
        type=Path,
        default=None,
        help="Path to a baseline summary.json to compute per-case & aggregate deltas.",
    )
    parser.add_argument(
        "--poll-timeout",
        type=int,
        default=600,
        help="Max seconds to wait per task (default: 600).",
    )
    parser.add_argument(
        "--embed-svg",
        action="store_true",
        help="Base64-embed SVG previews inside report.html for single-file sharing.",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    cases = discover_cases(args.data_dir, args.only)
    if not cases:
        print(f"No benchmark cases found in {args.data_dir}", file=sys.stderr)
        return 1

    now = datetime.now()
    run_id = now.strftime("%Y%m%d_%H%M%S")
    safe_label = "".join(ch if (ch.isalnum() or ch in "-_.") else "_" for ch in args.label)
    report_dir = args.out_dir / f"{safe_label}_{run_id}"
    results_dir = report_dir / "results"
    svgs_dir = report_dir / "svgs"
    results_dir.mkdir(parents=True, exist_ok=True)
    svgs_dir.mkdir(parents=True, exist_ok=True)

    print(f"=== NestingAlgo Benchmark: {args.label} ===")
    print(f"Cases discovered: {len(cases)} (from {args.data_dir})")
    print(f"Report output:    {report_dir}")

    case_results: list[dict[str, Any]] = []
    with ManagedServices(
        bin_dir=args.bin_dir,
        server_url=args.server_url,
        preview_url=args.preview_url,
        auto_start=not args.no_auto_start,
    ) as srv:
        for case_dir, req_path in cases:
            rec = run_single_case(
                case_dir=case_dir,
                req_path=req_path,
                server_url=srv.server_url,
                preview_url=srv.preview_url or "",
                run_id=run_id,
                results_dir=results_dir,
                svgs_dir=svgs_dir,
                poll_timeout=args.poll_timeout,
            )
            case_results.append(rec)

    summary = {
        "meta": {
            "label": args.label,
            "runId": run_id,
            "timestamp": now.strftime("%Y-%m-%d %H:%M:%S"),
            "dataDir": str(args.data_dir),
            "git": git_info(REPO_ROOT),
        },
        "aggregate": compute_aggregate(case_results),
        "cases": case_results,
    }

    comparison = None
    baseline_summary = None
    baseline_svg_map: dict[str, str] = {}
    if args.compare:
        baseline_summary = json.loads(args.compare.read_text(encoding="utf-8"))
        comparison = compute_comparison(summary, baseline_summary)
        summary["comparison"] = comparison
        baseline_svg_map = copy_baseline_svgs(baseline_summary, args.compare.parent, report_dir)

    summary_path = report_dir / "summary.json"
    csv_path = report_dir / "summary.csv"
    html_path = report_dir / "report.html"

    summary_path.write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
    write_csv(summary, csv_path)
    html_content = render_html_report(
        summary,
        report_dir,
        comparison=comparison,
        embed_svg=args.embed_svg,
        baseline_summary=baseline_summary,
        baseline_svg_map=baseline_svg_map,
    )
    html_path.write_text(html_content, encoding="utf-8")

    agg = summary["aggregate"]
    print("\n================ BENCHMARK SUMMARY ================")
    print(f"Label:          {args.label} ({summary['meta']['git']['branch']} @ {summary['meta']['git']['commit']})")
    print(f"Pass Rate:      {agg['successCases']}/{agg['totalCases']} ({agg['successRate']*100:.1f}%)")
    print(f"Parts Placed:   {agg['placedPartCount']}/{agg['totalPartsInput']} ({agg['placementRate']*100:.1f}%)")
    print(f"Total Sheets:   {agg['totalSheets']} (area: {agg['totalSheetAreaM2']:.4f} m^2)")
    print(f"Weighted Util:  {fmt_pct(agg['areaWeightedUtilization'])} (pkg: {fmt_pct(agg['areaWeightedPackageUtilization'])})")
    print(f"Nesting Time:   sum={agg['nestingDurationSumSec']:.2f}s, p50={fmt_sec(agg['nestingDurationP50Sec'], 2)}, p95={fmt_sec(agg['nestingDurationP95Sec'], 2)}, max={fmt_sec(agg['nestingDurationMaxSec'], 2)}")
    if comparison:
        ca = comparison["aggregate"]
        util_delta_str = f"{ca['utilizationDeltaPp']:+.2f} pp" if ca.get("utilizationDeltaPp") is not None else "N/A"
        print(f"vs {ca['baselineLabel']}: time={ca['nestingSumDeltaPct']}%, sheets={ca['totalSheetsDelta']:+d}, area={ca['totalAreaDeltaPct']}%, util={util_delta_str}")
    print("---------------------------------------------------")
    print(f"HTML Report:    {html_path}")
    print(f"CSV Summary:    {csv_path}")
    print(f"JSON Summary:   {summary_path}")
    print("===================================================")
    return 0 if agg["failedCases"] == 0 else 2


if __name__ == "__main__":
    sys.exit(main())
