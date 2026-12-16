#!/usr/bin/env python3
"""
自动化压力测试脚本 —— 针对套料算法 HTTP API (POST /nest, GET /tasks/{taskId}, POST /tasks/{taskId}/cancel)

功能特性:
  - 单任务超时控制 (timeoutSeconds)
  - 批次任务个数 & 批次最大等待时间
  - 交互式 开始/停止 测试 (Ctrl+C / 回车停止)
  - 保存每次任务的发送时间、状态、耗时、结果等重要信息到本地 JSON 文件
  - 支持导入历史测试文件并进行查询、统计、筛选

用法:
  # 运行压力测试
  python script/auto_stress_test.py run --batch-size 5 --task-timeout 300 --batch-wait 600

  # 指定 API 地址和 X-Api-Key
  python script/auto_stress_test.py run --api-base http://127.0.0.1:8080 --api-key mykey

  # 查询历史测试结果
  python script/auto_stress_test.py query --history-file script/stress_results/stress_summary_latest.json

  # 查询并筛选
  python script/auto_stress_test.py query --history-file results.json --status SUCCESS --task-id NEST
"""

from __future__ import annotations

import argparse
import asyncio
import json
import signal
import sys
import time
from dataclasses import dataclass, field, asdict
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional

try:
    import aiohttp
except ImportError:
    print("缺少依赖: aiohttp。请执行: pip install aiohttp", file=sys.stderr)
    sys.exit(1)

# ---------------------------------------------------------------------------
# 常量
# ---------------------------------------------------------------------------
SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
DEFAULT_CONFIG_PATH = REPO_ROOT / "config.json"
DEFAULT_STRESS_CONFIG_PATH = SCRIPT_DIR / "stress_config.json"
DEFAULT_RESULTS_DIR = SCRIPT_DIR / "stress_results"
DEFAULT_API_BASE = "http://127.0.0.1:8080"
DEFAULT_POLL_INTERVAL = 2.0
TERMINAL_STATUSES = {"SUCCESS", "FAILED", "CANCELLED"}

# ---------------------------------------------------------------------------
# 数据结构
# ---------------------------------------------------------------------------


@dataclass
class TaskRecord:
    """单个任务的完整记录"""
    task_id: str
    request_hash: Optional[str] = None
    submitted_at: Optional[str] = None
    first_response_status: Optional[int] = None
    first_response_body: Optional[Any] = None
    final_status: Optional[str] = None
    final_result: Optional[Any] = None
    polling_count: int = 0
    total_elapsed_seconds: Optional[float] = None
    error_message: Optional[str] = None
    batch_index: int = 0
    file_keys: List[str] = field(default_factory=list)
    timeout_seconds: int = 300

    def to_dict(self) -> Dict[str, Any]:
        return asdict(self)

    @staticmethod
    def from_dict(d: Dict[str, Any]) -> "TaskRecord":
        return TaskRecord(**d)


@dataclass
class BatchResult:
    """一批次测试的汇总"""
    batch_index: int
    start_time: str
    end_time: Optional[str] = None
    task_count: int = 0
    success_count: int = 0
    failed_count: int = 0
    cancelled_count: int = 0
    timeout_count: int = 0
    error_count: int = 0
    avg_elapsed: Optional[float] = None
    tasks: List[TaskRecord] = field(default_factory=list)


@dataclass
class StressTestConfig:
    """压力测试配置"""
    api_base: str = DEFAULT_API_BASE
    api_key: Optional[str] = None
    batch_size: int = 5
    task_timeout: int = 300
    batch_max_wait: int = 600
    poll_interval: float = DEFAULT_POLL_INTERVAL
    results_dir: str = str(DEFAULT_RESULTS_DIR)
    # ---- 新增: 多文件测试配置 ----
    file_keys: List[str] = field(default_factory=lambda: [
        "c1acf9788c08452cbc332a7a902c2e8d",
    ])
    max_files_per_task: int = 15
    batch_interval: float = 1.0


# ---------------------------------------------------------------------------
# 工具函数
# ---------------------------------------------------------------------------


def now_iso() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def load_config() -> dict:
    """加载项目 config.json"""
    p = DEFAULT_CONFIG_PATH
    if p.exists():
        with open(p, "r", encoding="utf-8") as f:
            return json.load(f)
    return {}


def load_stress_config(filepath: str) -> Optional[dict]:
    """加载压力测试专用配置文件"""
    p = Path(filepath)
    if p.exists():
        with open(p, "r", encoding="utf-8") as f:
            return json.load(f)
    return None


def calc_task_timeout(base_timeout: int, file_count: int, max_files: int) -> int:
    """根据文件数量动态计算超时时间: 文件越多，超时越大"""
    if file_count <= 1:
        return base_timeout
    # 线性放大: base_timeout * (1 + (file_count-1) / max_files)
    ratio = 1.0 + (file_count - 1) / max(max_files, 1)
    return int(base_timeout * ratio)


def make_request_body(cfg: StressTestConfig, seq: int, file_keys: List[str]) -> dict:
    """生成第 seq 个任务的请求体，使用指定的文件 key 列表"""
    task_id = f"NEST-STRESS-{seq:06d}"
    file_count = len(file_keys)
    timeout = calc_task_timeout(cfg.task_timeout, file_count, cfg.max_files_per_task)

    # 安全检查：确保至少有 1 个文件 key
    if not file_keys:
        print(f"  ⚠ 警告: 任务 {task_id} 没有文件 key，使用默认 key")
        file_keys = [cfg.file_keys[0]] if cfg.file_keys else ["c1acf9788c08452cbc332a7a902c2e8d"]
        file_count = len(file_keys)

    production_orders = []
    for fi, fk in enumerate(file_keys):
        production_orders.append({
            "morderNo": f"MO-STRESS-{seq:06d}-{fi+1:03d}",
            "materialSpecification": "24031101X38-260129",
            "planarGraphKey": fk,
            "panelMaterialCode": "Q235",
            "quantity": 5,
            "marginX": 1.5,
            "marginY": 1.5,
            "pbToolList": [
                {
                    "equipmentNo": "CNC-01",
                    "toolNo": "T01",
                    "toolName": "CNC Tool",
                    "toolHolderModel": "BT40",
                    "overhangLength": 50.0,
                    "effectiveLength": 100.0,
                    "cuttingEdgeLength": 80.0
                }
            ],
        })

    return {
        "taskId": task_id,
        "triggerType": "1",
        "timeoutSeconds": timeout,
        "sheets": [
            {
                "sheetId": f"stress-sheet-{seq:06d}",
                "sizeType": "S1",
                "utilization": 0.85,
                "partSpacing": 11.0,
                "length": 2440.0,
                "width": 1220.0,
                "height": 18.0,
                "material": "Q235",
                "marginTop": 10.0,
                "marginBottom": 10.0,
                "marginLeft": 10.0,
                "marginRight": 10.0,
            }
        ],
        "productionOrders": production_orders,
    }


def build_headers(cfg: StressTestConfig) -> dict:
    headers = {"Content-Type": "application/json", "Accept": "application/json"}
    if cfg.api_key:
        headers["X-Api-Key"] = cfg.api_key
    return headers


def distribute_file_keys(cfg: StressTestConfig, batch_seq_start: int) -> List[List[str]]:
    """
    为一批次中的每个任务分配文件 key。
    规则:
      - 每个任务至少分到 1 个文件 key（不够时循环复用）
      - 每个任务最多 max_files_per_task 个文件 key
      - 尽量均匀分配，所有 key 都被覆盖
    """
    import random
    keys_pool = list(cfg.file_keys)
    if not keys_pool:
        print("  ⚠ 警告: file_keys 为空，所有任务将没有文件！")
        return [[] for _ in range(cfg.batch_size)]

    num_tasks = cfg.batch_size
    max_per_task = cfg.max_files_per_task

    # 如果 key 不够每个任务分 1 个，循环复用 key
    while len(keys_pool) < num_tasks:
        keys_pool.extend(cfg.file_keys)

    random.shuffle(keys_pool)

    # 每个任务先分 1 个，保证每个任务至少有 1 个 key
    assignments = [[k] for k in keys_pool[:num_tasks]]
    remaining = keys_pool[num_tasks:]

    # 剩余 key 随机分配给各任务（不超过 max_per_task）
    for k in remaining:
        candidates = [i for i, a in enumerate(assignments) if len(a) < max_per_task]
        if not candidates:
            break
        idx = random.choice(candidates)
        assignments[idx].append(k)

    return assignments


def summarize_body(body: Any, max_len: int = 300) -> Any:
    """截断过长的响应体用于记录"""
    if not isinstance(body, dict):
        if isinstance(body, str) and len(body) > max_len:
            return body[:max_len] + "..."
        return body
    summary = {}
    for key in ("taskId", "taskStatus", "requestHash", "queuePosition",
                 "submittedAt", "startedAt", "finishedAt", "failureSummary",
                 "code", "reason"):
        if key in body:
            summary[key] = body[key]
    if "result" in body and isinstance(body["result"], dict):
        r = body["result"]
        summary["result"] = {
            "taskId": r.get("taskId"),
            "nestingDuration": r.get("nestingDuration"),
            "totalPartsInput": r.get("totalPartsInput"),
            "placedPartCount": r.get("placedPartCount"),
            "unplacedPartCount": r.get("unplacedPartCount"),
            "successfulMorders": r.get("successfulMorders"),
            "failedMorders": r.get("failedMorders"),
            "sheetCount": len(r.get("sheets", [])),
        }
    return summary


# ---------------------------------------------------------------------------
# 核心压力测试逻辑
# ---------------------------------------------------------------------------


class StressTestRunner:
    """异步压力测试执行器"""

    def __init__(self, cfg: StressTestConfig):
        self.cfg = cfg
        self._stop_requested = False
        self._results_dir = Path(cfg.results_dir)
        self._results_dir.mkdir(parents=True, exist_ok=True)

    def request_stop(self):
        self._stop_requested = True

    @property
    def should_stop(self) -> bool:
        return self._stop_requested

    async def _submit_and_poll(self, session: aiohttp.ClientSession,
                                seq: int, batch_idx: int,
                                file_keys: List[str]) -> TaskRecord:
        """提交单个任务并轮询至终态（一定会等到终态或单任务超时）"""
        body = make_request_body(self.cfg, seq, file_keys)
        task_id = body["taskId"]
        headers = build_headers(self.cfg)
        record = TaskRecord(
            task_id=task_id,
            batch_index=batch_idx,
            file_keys=list(file_keys),
            timeout_seconds=body.get("timeoutSeconds", self.cfg.task_timeout),
        )
        t0 = time.monotonic()
        # 单任务超时：使用任务自身的 timeoutSeconds
        task_timeout = record.timeout_seconds
        
        print(f"  [{task_id}] 🚀 开始提交任务 (文件数: {len(file_keys)}, 超时: {task_timeout}s)")

        # ---- 阶段1: 提交 ----
        try:
            print(f"  [{task_id}] 📤 POST /nest ...")
            async with session.post(
                f"{self.cfg.api_base}/nest",
                json=body, headers=headers,
                timeout=aiohttp.ClientTimeout(total=30),
            ) as resp:
                record.first_response_status = resp.status
                print(f"  [{task_id}] 📥 收到响应: HTTP {resp.status}")
                try:
                    resp_body = await resp.json()
                    print(f"  [{task_id}] 📋 响应体: {json.dumps(summarize_body(resp_body), ensure_ascii=False)[:200]}")
                except Exception:
                    text = await resp.text()
                    resp_body = {"raw": text[:200]}
                    print(f"  [{task_id}] 📋 响应文本: {text[:200]}")
                record.first_response_body = summarize_body(resp_body)
                record.submitted_at = now_iso()

                if resp.status == 200 and isinstance(resp_body, dict):
                    status = resp_body.get("taskStatus")
                    print(f"  [{task_id}] 🔍 任务状态: {status}")
                    if status in TERMINAL_STATUSES:
                        print(f"  [{task_id}] ✅ 任务立即完成: {status}")
                        record.final_status = status
                        record.final_result = summarize_body(resp_body.get("result"))
                        record.total_elapsed_seconds = time.monotonic() - t0
                        return record
                    record.request_hash = resp_body.get("requestHash")
                    print(f"  [{task_id}] 🔑 RequestHash: {record.request_hash}")
                elif resp.status == 202 and isinstance(resp_body, dict):
                    record.request_hash = resp_body.get("requestHash")
                    print(f"  [{task_id}] ⏳ 任务已接受 (202), RequestHash: {record.request_hash}")
                else:
                    code = resp_body.get("code", "UNKNOWN") if isinstance(resp_body, dict) else "UNKNOWN"
                    print(f"  [{task_id}] ❌ 提交失败: HTTP {resp.status}, code={code}")
                    record.final_status = "ERROR"
                    record.error_message = f"HTTP {resp.status} code={code}"
                    record.total_elapsed_seconds = time.monotonic() - t0
                    return record
        except (aiohttp.ClientError, asyncio.TimeoutError) as e:
            print(f"  [{task_id}] ❌ 提交异常: {type(e).__name__}: {e}")
            record.final_status = "ERROR"
            record.error_message = f"提交异常: {type(e).__name__}: {e}"
            record.total_elapsed_seconds = time.monotonic() - t0
            return record

        # ---- 阶段2: 轮询（等待至终态或单任务超时） ----
        print(f"  [{task_id}] 🔄 开始轮询任务状态...")
        while not self.should_stop:
            elapsed = time.monotonic() - t0
            if elapsed > task_timeout:
                print(f"  [{task_id}] ⏰ 单任务超时 ({task_timeout}s)")
                record.final_status = "TIMEOUT"
                record.error_message = f"单任务超时 ({task_timeout}s)"
                record.total_elapsed_seconds = elapsed
                return record

            try:
                async with session.get(
                    f"{self.cfg.api_base}/tasks/{task_id}",
                    headers=headers,
                    timeout=aiohttp.ClientTimeout(total=10),
                ) as resp:
                    record.polling_count += 1
                    if resp.status == 200:
                        try:
                            data = await resp.json()
                            status = data.get("taskStatus")
                            print(f"  [{task_id}] 🔄 轮询 #{record.polling_count}: 状态={status}, 耗时={elapsed:.1f}s")
                        except Exception:
                            print(f"  [{task_id}] ⚠ 轮询 #{record.polling_count}: JSON 解析失败")
                            await asyncio.sleep(self.cfg.poll_interval)
                            continue
                        if status in TERMINAL_STATUSES:
                            # 提取失败原因
                            failure_summary = data.get("failureSummary")
                            if status == "FAILED" and failure_summary:
                                print(f"  [{task_id}] ❌ 失败原因: {json.dumps(failure_summary, ensure_ascii=False)[:300]}")
                                record.error_message = json.dumps(failure_summary, ensure_ascii=False)[:500]
                            elif status == "FAILED":
                                # 尝试从 result 中提取错误信息
                                result = data.get("result", {})
                                if isinstance(result, dict):
                                    failed_morders = result.get("failedMorders", [])
                                    if failed_morders:
                                        print(f"  [{task_id}] ❌ 失败工单: {json.dumps(failed_morders[:2], ensure_ascii=False)[:300]}")
                                        record.error_message = f"failedMorders: {json.dumps(failed_morders[:2], ensure_ascii=False)[:500]}"
                            print(f"  [{task_id}] ✅ 任务完成: {status}, 总耗时={elapsed:.1f}s, 轮询次数={record.polling_count}")
                            record.final_status = status
                            record.final_result = summarize_body(data.get("result"))
                            record.total_elapsed_seconds = time.monotonic() - t0
                            return record
                    elif resp.status == 404:
                        print(f"  [{task_id}] ❌ 任务未找到 (404)")
                        record.final_status = "ERROR"
                        record.error_message = "TASK_NOT_FOUND"
                        record.total_elapsed_seconds = time.monotonic() - t0
                        return record
                    else:
                        print(f"  [{task_id}] ⚠ 轮询 #{record.polling_count}: HTTP {resp.status}")
            except (aiohttp.ClientError, asyncio.TimeoutError) as e:
                print(f"  [{task_id}] ⚠ 轮询 #{record.polling_count}: 网络异常 {type(e).__name__}")
                pass  # 网络波动，继续轮询

            await asyncio.sleep(self.cfg.poll_interval)

        # 用户手动停止
        print(f"  [{task_id}] ⏹ 用户手动停止")
        record.final_status = "CANCELLED"
        record.error_message = "用户手动停止测试"
        record.total_elapsed_seconds = time.monotonic() - t0
        return record

    async def run_batch(self, session: aiohttp.ClientSession,
                        batch_idx: int, start_seq: int) -> BatchResult:
        """运行一批测试，每个任务使用不同的文件 key 组合
        
        重要：必须等待所有任务都达到终态后，才会返回并进入下一批次
        """
        batch = BatchResult(
            batch_index=batch_idx,
            start_time=now_iso(),
            task_count=self.cfg.batch_size,
        )
        # 分配文件 key
        file_key_assignments = distribute_file_keys(self.cfg, start_seq)
        
        # 创建所有任务
        tasks = [
            self._submit_and_poll(session, start_seq + i, batch_idx, file_key_assignments[i])
            for i in range(self.cfg.batch_size)
        ]
        
        print(f"  ⏳ 等待所有 {self.cfg.batch_size} 个任务完成...")
        
        # 使用 asyncio.gather 等待所有任务完成（这是关键：必须等所有任务都返回结果）
        records = await asyncio.gather(*tasks, return_exceptions=True)
        
        print(f"  ✅ 所有任务已完成，正在统计结果...")

        for r in records:
            if isinstance(r, Exception):
                record = TaskRecord(
                    task_id="unknown",
                    final_status="ERROR",
                    error_message=f"并发异常: {type(r).__name__}: {r}",
                    batch_index=batch_idx,
                )
            else:
                record = r
            batch.tasks.append(record)
            if record.final_status == "SUCCESS":
                batch.success_count += 1
            elif record.final_status == "FAILED":
                batch.failed_count += 1
            elif record.final_status == "CANCELLED":
                batch.cancelled_count += 1
            elif record.final_status == "TIMEOUT":
                batch.timeout_count += 1
            else:
                batch.error_count += 1

        elapsed_list = [t.total_elapsed_seconds for t in batch.tasks if t.total_elapsed_seconds is not None]
        if elapsed_list:
            batch.avg_elapsed = sum(elapsed_list) / len(elapsed_list)
        batch.end_time = now_iso()
        return batch

    async def run(self) -> List[BatchResult]:
        """运行压力测试主循环"""
        all_batches: List[BatchResult] = []
        connector = aiohttp.TCPConnector(limit=100)
        
        print("  [DIAG] runner.run() 开始执行")
        test_start_time = time.monotonic()

        print("=" * 60)
        print("  套料算法 HTTP API 压力测试")
        print("=" * 60)
        print(f"  API 地址:           {self.cfg.api_base}")
        print(f"  批次任务数:          {self.cfg.batch_size}")
        print(f"  基础超时:            {self.cfg.task_timeout}s")
        print(f"  批次最大等待:        {self.cfg.batch_max_wait}s")
        print(f"  批次间隔:            {self.cfg.batch_interval}s")
        print(f"  轮询间隔:            {self.cfg.poll_interval}s")
        print(f"  文件 key 列表:       {len(self.cfg.file_keys)} 个")
        print(f"  每任务最大文件数:    {self.cfg.max_files_per_task}")
        print(f"  结果目录:            {self.cfg.results_dir}")
        print("-" * 60)
        print("  按 Ctrl+C 或 回车键 停止测试")
        print("=" * 60)

        async with aiohttp.ClientSession(connector=connector) as session:
            batch_idx = 0
            seq = 1
            while not self.should_stop:
                batch_idx += 1
                print(f"\n>>> 开始第 {batch_idx} 批次 ({self.cfg.batch_size} 个任务) ...")
                batch_t0 = time.monotonic()
                batch = await self.run_batch(session, batch_idx, seq)
                batch_elapsed = time.monotonic() - batch_t0
                all_batches.append(batch)
                seq += self.cfg.batch_size
                self._print_batch_summary(batch)
                print(f"  ⏱ 批次总耗时: {batch_elapsed:.2f}s")
                self._save_results(all_batches)
                if self.should_stop:
                    print(f"  ⚠ should_stop=True, 退出批次循环")
                    break
                print(f"  💤 批次间隔等待 {self.cfg.batch_interval}s ...")
                await asyncio.sleep(self.cfg.batch_interval)

        print("\n" + "=" * 60)
        print("  压力测试结束")
        print("=" * 60)
        test_elapsed = time.monotonic() - test_start_time
        print(f"  [DIAG] 测试总耗时: {test_elapsed:.2f}s")
        print(f"  [DIAG] 完成批次数: {len(all_batches)}")
        print(f"  [DIAG] should_stop: {self.should_stop}")
        self._print_overall_summary(all_batches)
        self._save_results(all_batches)
        print("  [DIAG] runner.run() 执行完毕")
        return all_batches

    def _print_batch_summary(self, batch: BatchResult):
        print(f"  ┌─ 批次 {batch.batch_index} 结果 ────────────────────")
        print(f"  │ 开始: {batch.start_time}")
        print(f"  │ 结束: {batch.end_time}")
        print(f"  │ 总数: {batch.task_count}")
        print(f"  │ ✅ SUCCESS:  {batch.success_count}")
        print(f"  │ ❌ FAILED:   {batch.failed_count}")
        print(f"  │ ⏹ CANCELLED: {batch.cancelled_count}")
        print(f"  │ ⏰ TIMEOUT:   {batch.timeout_count}")
        print(f"  │ ⚠ ERROR:     {batch.error_count}")
        if batch.avg_elapsed is not None:
            print(f"  │ 平均耗时:    {batch.avg_elapsed:.2f}s")
        print(f"  └────────────────────────────────────")

    def _print_overall_summary(self, batches: List[BatchResult]):
        total = sum(b.task_count for b in batches)
        success = sum(b.success_count for b in batches)
        failed = sum(b.failed_count for b in batches)
        cancelled = sum(b.cancelled_count for b in batches)
        timeout = sum(b.timeout_count for b in batches)
        error = sum(b.error_count for b in batches)
        elapsed_list = [
            t.total_elapsed_seconds
            for b in batches for t in b.tasks
            if t.total_elapsed_seconds is not None
        ]
        avg_elapsed = sum(elapsed_list) / len(elapsed_list) if elapsed_list else 0.0

        print(f"  总批次:     {len(batches)}")
        print(f"  总任务数:   {total}")
        if total:
            print(f"  ✅ SUCCESS:  {success}  ({success/total*100:.1f}%)")
            print(f"  ❌ FAILED:   {failed}  ({failed/total*100:.1f}%)")
        print(f"  ⏹ CANCELLED: {cancelled}")
        print(f"  ⏰ TIMEOUT:   {timeout}")
        print(f"  ⚠ ERROR:     {error}")
        if avg_elapsed:
            print(f"  平均耗时:   {avg_elapsed:.2f}s")

    def _save_results(self, batches: List[BatchResult]):
        """保存最终统计摘要到单个 JSON 文件（覆盖写入）"""
        filepath = self._results_dir / "stress_summary.json"

        # 计算累计汇总
        total_tasks = sum(b.task_count for b in batches)
        total_success = sum(b.success_count for b in batches)
        total_failed = sum(b.failed_count for b in batches)
        total_cancelled = sum(b.cancelled_count for b in batches)
        total_timeout = sum(b.timeout_count for b in batches)
        total_error = sum(b.error_count for b in batches)
        elapsed_list = [
            t.total_elapsed_seconds
            for b in batches for t in b.tasks
            if t.total_elapsed_seconds is not None
        ]
        avg_elapsed = sum(elapsed_list) / len(elapsed_list) if elapsed_list else None

        summary = {
            "generated_at": now_iso(),
            "config": {
                "api_base": self.cfg.api_base,
                "batch_size": self.cfg.batch_size,
                "task_timeout": self.cfg.task_timeout,
                "batch_max_wait": self.cfg.batch_max_wait,
                "poll_interval": self.cfg.poll_interval,
                "batch_interval": self.cfg.batch_interval,
                "max_files_per_task": self.cfg.max_files_per_task,
                "file_keys_count": len(self.cfg.file_keys),
            },
            "total_batches": len(batches),
            "total_tasks": total_tasks,
            "total_success": total_success,
            "total_failed": total_failed,
            "total_cancelled": total_cancelled,
            "total_timeout": total_timeout,
            "total_error": total_error,
            "avg_elapsed": avg_elapsed,
        }

        try:
            with open(filepath, "w", encoding="utf-8") as f:
                json.dump(summary, f, ensure_ascii=False, indent=2)
            print(f"  📁 统计摘要已保存: {filepath}")
        except OSError as e:
            print(f"  ⚠ 保存统计摘要失败: {e}", file=sys.stderr)


# ---------------------------------------------------------------------------
# 历史查询模块
# ---------------------------------------------------------------------------


class HistoryQuery:
    """历史测试结果查询"""

    def __init__(self, filepath: str):
        self.filepath = Path(filepath)
        if not self.filepath.exists():
            print(f"错误: 文件不存在: {filepath}", file=sys.stderr)
            sys.exit(1)
        with open(self.filepath, "r", encoding="utf-8") as f:
            self.data = json.load(f)

    def print_summary(self):
        """打印总体概览"""
        cfg = self.data.get("config", {})
        batches = self.data.get("batches", [])
        total_tasks = sum(
            b.get("task_count", b.get("taskCount", len(b.get("tasks", []))))
            for b in batches
        )
        total_success = sum(b.get("success_count", b.get("successCount", 0)) for b in batches)
        total_failed = sum(b.get("failed_count", b.get("failedCount", 0)) for b in batches)
        total_cancelled = sum(b.get("cancelled_count", b.get("cancelledCount", 0)) for b in batches)
        total_timeout = sum(b.get("timeout_count", b.get("timeoutCount", 0)) for b in batches)
        total_error = sum(b.get("error_count", b.get("errorCount", 0)) for b in batches)

        print("=" * 60)
        print("  历史测试结果概览")
        print("=" * 60)
        print(f"  文件:          {self.filepath}")
        print(f"  生成时间:      {self.data.get('generated_at', 'N/A')}")
        print(f"  API 地址:      {cfg.get('api_base', cfg.get('apiBase', 'N/A'))}")
        print(f"  批次任务数:    {cfg.get('batch_size', cfg.get('batchSize', 'N/A'))}")
        print(f"  单任务超时:    {cfg.get('task_timeout', cfg.get('taskTimeout', 'N/A'))}s")
        print(f"  批次最大等待:  {cfg.get('batch_max_wait', cfg.get('batchMaxWait', 'N/A'))}s")
        print("-" * 60)
        print(f"  总批次:        {len(batches)}")
        print(f"  总任务数:      {total_tasks}")
        if total_tasks > 0:
            print(f"  ✅ SUCCESS:     {total_success}  ({total_success/total_tasks*100:.1f}%)")
            print(f"  ❌ FAILED:      {total_failed}  ({total_failed/total_tasks*100:.1f}%)")
        print(f"  ⏹ CANCELLED:   {total_cancelled}")
        print(f"  ⏰ TIMEOUT:     {total_timeout}")
        print(f"  ⚠ ERROR:       {total_error}")
        print("=" * 60)

    def query_tasks(self, status: Optional[str] = None,
                    task_id: Optional[str] = None,
                    batch_index: Optional[int] = None,
                    show_all: bool = False):
        """查询任务明细"""
        batches = self.data.get("batches", [])
        results: List[tuple[int, dict]] = []

        for batch in batches:
            b_idx = batch.get("batch_index", batch.get("batchIndex", 0))
            if batch_index is not None and b_idx != batch_index:
                continue
            for t in batch.get("tasks", []):
                t_status = t.get("final_status") or t.get("finalStatus")
                t_id = t.get("task_id") or t.get("taskId", "")
                if status and t_status != status:
                    continue
                if task_id and task_id not in t_id:
                    continue
                results.append((b_idx, t))

        if not results:
            print("未找到匹配的任务记录。")
            return

        print(f"\n找到 {len(results)} 条匹配记录:\n")
        print(f"{'批次':>4} | {'任务ID':<36} | {'终态':<12} | {'耗时(s)':<8} | {'错误信息'}")
        print("-" * 110)
        for b_idx, t in results:
            t_id = t.get("task_id") or t.get("taskId", "N/A")
            t_status = t.get("final_status") or t.get("finalStatus", "N/A")
            elapsed_val = t.get("total_elapsed_seconds") or t.get("totalElapsedSeconds")
            elapsed = f"{elapsed_val:.1f}" if elapsed_val is not None else "N/A"
            err = t.get("error_message") or t.get("errorMessage") or ""
            print(f"{b_idx:>4} | {t_id:<36} | {str(t_status):<12} | {elapsed:<8} | {err}")

        if show_all:
            print("\n详细记录:\n")
            for b_idx, t in results:
                t_id = t.get("task_id") or t.get("taskId", "N/A")
                print(f"--- 批次 {b_idx} | {t_id} ---")
                for k, v in t.items():
                    print(f"  {k}: {v}")
                print()


# ---------------------------------------------------------------------------
# CLI 入口
# ---------------------------------------------------------------------------


def parse_cli_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="套料算法 HTTP API 自动化压力测试工具",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
使用示例:
  # 运行压力测试
  %(prog)s run --batch-size 5 --task-timeout 300 --batch-wait 600

  # 指定 API 地址和 API Key
  %(prog)s run --api-base http://10.14.1.82:8080 --api-key mykey

  # 查询历史结果
  %(prog)s query --history-file script/stress_results/stress_summary_latest.json

  # 查询并筛选
  %(prog)s query --history-file results.json --status SUCCESS --task-id NEST
        """,
    )
    subparsers = parser.add_subparsers(dest="command", help="子命令: run | query")

    # ---- run ----
    run_p = subparsers.add_parser("run", help="运行压力测试")
    run_p.add_argument("--config", default=None,
                       help=f"压力测试配置文件路径 (默认: {DEFAULT_STRESS_CONFIG_PATH})")
    run_p.add_argument("--api-base", default=None,
                       help=f"API 基础地址 (默认从 config.json 读取或 {DEFAULT_API_BASE})")
    run_p.add_argument("--api-key", default=None,
                       help="X-Api-Key (默认从 config.json 读取)")
    run_p.add_argument("--batch-size", type=int, default=5,
                       help="每批次任务个数 (默认: 5)")
    run_p.add_argument("--task-timeout", type=int, default=300,
                       help="单任务基础超时秒数，文件越多自动放大 (默认: 300)")
    run_p.add_argument("--batch-wait", type=int, default=600,
                       help="批次最大等待时间(秒) (默认: 600)")
    run_p.add_argument("--batch-interval", type=float, default=1.0,
                       help="每批任务间隔时间(秒) (默认: 1.0)")
    run_p.add_argument("--poll-interval", type=float, default=DEFAULT_POLL_INTERVAL,
                       help=f"轮询间隔秒数 (默认: {DEFAULT_POLL_INTERVAL})")
    run_p.add_argument("--results-dir", default=str(DEFAULT_RESULTS_DIR),
                       help=f"结果保存目录 (默认: {DEFAULT_RESULTS_DIR})")
    run_p.add_argument("--file-keys", default=None, nargs="+",
                       help="文件 planarGraphKey 列表 (默认从 config.json 读取)")
    run_p.add_argument("--max-files-per-task", type=int, default=15,
                       help="每个任务最大文件数 (默认: 15)")
    run_p.add_argument("--dry-run", action="store_true",
                       help="仅打印请求配置和请求体，不实际发送请求（用于自测验证）")

    # ---- query ----
    query_p = subparsers.add_parser("query", help="查询历史测试结果")
    query_p.add_argument("--history-file", required=True,
                         help="历史结果 JSON 文件路径")
    query_p.add_argument("--status", default=None,
                         choices=["SUCCESS", "FAILED", "CANCELLED", "TIMEOUT", "ERROR"],
                         help="按终态筛选")
    query_p.add_argument("--task-id", default=None,
                         help="按任务 ID 关键词筛选")
    query_p.add_argument("--batch", type=int, default=None,
                         help="按批次序号筛选")
    query_p.add_argument("--show-all", action="store_true",
                         help="显示每条记录的完整详情")

    return parser.parse_args()


def main():
    args = parse_cli_args()

    # ---- query 子命令 ----
    if args.command == "query":
        hq = HistoryQuery(args.history_file)
        hq.print_summary()
        if args.status or args.task_id or args.batch is not None:
            hq.query_tasks(
                status=args.status,
                task_id=args.task_id,
                batch_index=args.batch,
                show_all=args.show_all,
            )
        return

    if args.command != "run":
        print("请指定子命令: run 或 query。使用 -h 查看帮助。", file=sys.stderr)
        sys.exit(1)

    # ---- 构建配置 ----
    project_cfg = load_config()
    
    # 加载 stress_config.json（如果存在）
    stress_cfg_data = load_stress_config(args.config or str(DEFAULT_STRESS_CONFIG_PATH))
    
    cfg = StressTestConfig()
    cfg.batch_size = args.batch_size
    cfg.task_timeout = args.task_timeout
    cfg.batch_max_wait = args.batch_wait
    cfg.poll_interval = args.poll_interval
    cfg.results_dir = args.results_dir

    # 从 stress_config.json 覆盖配置
    if stress_cfg_data:
        print(f"  [DIAG] 已加载 stress_config.json: {args.config or DEFAULT_STRESS_CONFIG_PATH}")
        if "apiBase" in stress_cfg_data:
            cfg.api_base = stress_cfg_data["apiBase"]
        if "apiKey" in stress_cfg_data and stress_cfg_data["apiKey"]:
            cfg.api_key = stress_cfg_data["apiKey"]
        if "batchSize" in stress_cfg_data:
            cfg.batch_size = stress_cfg_data["batchSize"]
        if "taskTimeout" in stress_cfg_data:
            cfg.task_timeout = stress_cfg_data["taskTimeout"]
        if "batchMaxWait" in stress_cfg_data:
            cfg.batch_max_wait = stress_cfg_data["batchMaxWait"]
        if "batchInterval" in stress_cfg_data:
            cfg.batch_interval = stress_cfg_data["batchInterval"]
        if "pollInterval" in stress_cfg_data:
            cfg.poll_interval = stress_cfg_data["pollInterval"]
        if "resultsDir" in stress_cfg_data:
            cfg.results_dir = stress_cfg_data["resultsDir"]
        if "maxFilesPerTask" in stress_cfg_data:
            cfg.max_files_per_task = stress_cfg_data["maxFilesPerTask"]
        if "fileKeys" in stress_cfg_data and stress_cfg_data["fileKeys"]:
            cfg.file_keys = stress_cfg_data["fileKeys"]
            print(f"  [DIAG] 从 stress_config.json 加载了 {len(cfg.file_keys)} 个 fileKeys")
    else:
        print(f"  [DIAG] 未找到 stress_config.json，使用默认配置")

    # CLI 参数覆盖 stress_config.json
    if args.api_base:
        cfg.api_base = args.api_base.rstrip("/")
    if args.api_key is not None:
        cfg.api_key = args.api_key
    if args.file_keys:
        cfg.file_keys = args.file_keys
    if args.max_files_per_task != 15:
        cfg.max_files_per_task = args.max_files_per_task

    # 从 project config.json 读取 apiKey（如果还没设置）
    if not cfg.api_key:
        api_key = project_cfg.get("security", {}).get("apiKey", "")
        if api_key and api_key != "*":
            cfg.api_key = api_key

    # 诊断：打印最终配置
    print(f"  [DIAG] 最终配置:")
    print(f"    api_base:          {cfg.api_base}")
    print(f"    api_key:           {'***' + cfg.api_key[-4:] if cfg.api_key else '(无)'}")
    print(f"    batch_size:        {cfg.batch_size}")
    print(f"    task_timeout:      {cfg.task_timeout}s")
    print(f"    batch_max_wait:    {cfg.batch_max_wait}s")
    print(f"    batch_interval:    {cfg.batch_interval}s")
    print(f"    poll_interval:     {cfg.poll_interval}s")
    print(f"    file_keys:         {len(cfg.file_keys)} 个")
    print(f"    max_files_per_task:{cfg.max_files_per_task}")
    print(f"    results_dir:       {cfg.results_dir}")

    # ---- dry-run 模式：仅打印请求配置，不实际发送 ----
    if args.dry_run:
        print("\n" + "=" * 60)
        print("  DRY-RUN 模式：仅打印请求配置，不实际发送请求")
        print("=" * 60)
        
        # 模拟第一批次的文件分配
        file_key_assignments = distribute_file_keys(cfg, 1)
        print(f"\n  第 1 批次文件分配:")
        for i, keys in enumerate(file_key_assignments):
            print(f"    任务 {i+1}: {len(keys)} 个文件 -> {keys}")
        
        # 打印前 3 个任务的请求体
        print(f"\n  前 {min(3, cfg.batch_size)} 个任务的请求体:")
        for i in range(min(3, cfg.batch_size)):
            body = make_request_body(cfg, i + 1, file_key_assignments[i])
            print(f"\n  --- 任务 {i+1} (seq={i+1}) ---")
            print(f"  taskId: {body['taskId']}")
            print(f"  timeoutSeconds: {body['timeoutSeconds']}")
            print(f"  sheets: {len(body['sheets'])} 个")
            print(f"  productionOrders: {len(body['productionOrders'])} 个")
            for j, po in enumerate(body['productionOrders'][:2]):  # 只显示前 2 个
                print(f"    [{j+1}] morderNo={po['morderNo']}, planarGraphKey={po['planarGraphKey']}, quantity={po['quantity']}")
            if len(body['productionOrders']) > 2:
                print(f"    ... 还有 {len(body['productionOrders']) - 2} 个工单")
        
        print("\n" + "=" * 60)
        print("  DRY-RUN 完成，未发送任何请求")
        print("=" * 60)
        return

    # ---- 启动测试 ----
    runner = StressTestRunner(cfg)

    # 注册信号处理
    loop = asyncio.new_event_loop()
    asyncio.set_event_loop(loop)

    def signal_handler():
        print("\n\n⚠ 收到停止信号，正在优雅停止...")
        runner.request_stop()

    try:
        loop.add_signal_handler(signal.SIGINT, signal_handler)
        loop.add_signal_handler(signal.SIGTERM, signal_handler)
    except NotImplementedError:
        pass  # Windows

    # 后台监听回车键
    async def wait_enter():
        try:
            loop = asyncio.get_event_loop()
            reader = asyncio.StreamReader()
            protocol = asyncio.StreamReaderProtocol(reader)
            await loop.connect_read_pipe(lambda: protocol, sys.stdin)
            print("  [DIAG] wait_enter: stdin 管道已连接，等待用户输入...")
            while not runner.should_stop:
                line = await reader.readline()
                if not line:
                    # EOF: stdin 已关闭（非交互终端），安静退出
                    print("  [DIAG] wait_enter: stdin EOF，停止监听（不影响测试）")
                    # 不再 request_stop，让 runner.run() 自行完成
                    # 保持挂起直到 runner 完成或被取消
                    while not runner.should_stop:
                        await asyncio.sleep(1.0)
                    return
                # 有实际输入
                print("\n⚠ 检测到回车键，正在停止测试...")
                runner.request_stop()
                break
        except Exception as e:
            print(f"  [DIAG] wait_enter: 异常 {type(e).__name__}: {e}（不影响测试）")
            # 不 request_stop，让 runner.run() 继续执行
            while not runner.should_stop:
                await asyncio.sleep(1.0)

    async def main_async():
        run_task = asyncio.create_task(runner.run())
        enter_task = asyncio.create_task(wait_enter())
        print("  [DIAG] main_async: 两个任务已创建，开始执行...")
        
        done, pending = await asyncio.wait(
            [run_task, enter_task],
            return_when=asyncio.FIRST_COMPLETED,
        )
        
        print(f"  [DIAG] main_async: wait 返回, done={len(done)}, pending={len(pending)}")
        
        # 检查哪个任务先完成
        for t in done:
            if t is run_task:
                exc = t.exception()
                if exc:
                    print(f"  ❌ runner.run() 异常退出: {type(exc).__name__}: {exc}", file=sys.stderr)
                else:
                    print("  [DIAG] runner.run() 已完成")
                enter_task.cancel()
                try:
                    await enter_task
                except asyncio.CancelledError:
                    pass
            elif t is enter_task:
                print("  [DIAG] wait_enter() 先完成（可能是 stdin EOF）")
                # 如果 runner 还没完成，继续等待
                if not run_task.done():
                    print("  [DIAG] runner.run() 仍在运行，继续等待完成...")
                    try:
                        await run_task
                    except Exception as exc:
                        print(f"  ❌ runner.run() 异常退出: {type(exc).__name__}: {exc}", file=sys.stderr)
                else:
                    exc = run_task.exception()
                    if exc:
                        print(f"  ❌ runner.run() 异常退出: {type(exc).__name__}: {exc}", file=sys.stderr)
                    else:
                        print("  [DIAG] runner.run() 已完成")
        
        # 确保 run_task 完成
        if not run_task.done():
            print("  [DIAG] 等待 runner.run() 最终完成...")
            try:
                await run_task
            except Exception as exc:
                print(f"  ❌ runner.run() 异常退出: {type(exc).__name__}: {exc}", file=sys.stderr)

    try:
        loop.run_until_complete(main_async())
    except KeyboardInterrupt:
        runner.request_stop()
        loop.run_until_complete(asyncio.sleep(1))
    finally:
        loop.close()


if __name__ == "__main__":
    main()
