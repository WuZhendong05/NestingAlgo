# NestingAlgo Benchmark 评测工具

零第三方依赖（仅需 Python 3.9+ 标准库），用于对 `benchmark_data/` 下的真实生产工单进行一键批量评测、生成带真实板材 SVG 排样预览图的可视化 HTML 报告，并支持不同代码版本 / 新旧求解核之间的量化 A/B 对比。

## 目录约定

- **工单数据集**：`d:\14418\NestingAlgo\benchmark_data\`（已 `.gitignore`，不入库）
  - 每个工单一个子目录，目录内放请求 JSON（优先匹配 `_request_local.json` → `request.json` → `_request_prod.json`）及对应的 `.dxf` 文件。
  - 工具会自动将 `productionOrders[].planarGraphKey` 的文件名映射到当前工单目录的真实 `.dxf` 绝对路径，不会修改原始 JSON。
- **评测报告输出**：`d:\14418\NestingAlgo\benchmark_reports\<label>_<timestamp>\`（已 `.gitignore`）
  - `report.html`：可直接在浏览器离线打开的可视化报告（汇总 KPI、可排序总表、逐板正反面 SVG 预览 + 点击放大）
  - `summary.csv`：可直接导入 Excel 的指标表
  - `summary.json`：机器可读的完整指标，供后续 `--compare` 做基线对比
  - `svgs/`：每张板材的正/反面真实排样 SVG
  - `results/`：每个工单的完整 HTTP 返回 JSON

## 常用命令

### 1. 跑当前版本并生成报告
（若本地 `127.0.0.1:8080` 已运行服务则自动复用；若未运行则自动拉起临时 `file_server` 与 `http_server`，跑完自动清理）

```powershell
python tools\benchmark\run_benchmark.py --label vendor-baseline-v1.0
```

### 2. 优化后与历史基线做 A/B 对比
报告中会自动标出每个工单的耗时变化（`%`）、用板数变化、实耗板面积变化（`%`）、利用率变化（`pp`）以及回归失败告警：

```powershell
python tools\benchmark\run_benchmark.py `
  --label fix-partspacing-and-dense-filter `
  --compare benchmark_reports\vendor-baseline-v1.0_20261216_160000\summary.json
```

### 3. 只跑特定几个工单（快速调试单个 badcase）

```powershell
python tools\benchmark\run_benchmark.py --label debug-one --only 63471824
```

### 4. 生成单文件自包含 HTML（方便直接微信/钉钉发给团队看）

```powershell
python tools\benchmark\run_benchmark.py --label shareable-report --embed-svg
```
