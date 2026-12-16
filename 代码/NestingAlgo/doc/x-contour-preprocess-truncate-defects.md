# X-预处理截断与自重叠缺陷分析汇报

> **状态**：分析完成，待修复（未实施）
> **日期**：2026-07-22
> **范围**：`src/contour/` 预处理链路（`parse_dxf` → `intersect_truncate` → `build_topology`）
> **结论**：确认 2 个确定性几何预处理缺陷。与最初怀疑的「spline 无法处理」无关（spline 解析正常）。

---

## 0. 摘要（TL;DR）

| # | 缺陷 | 触发条件 | 现象 | 严重度 | 已复现 |
|---|------|---------|------|--------|--------|
| **A** | 完整图纸中 T 型相接未被顶点化 | 一条线段端点落在另一条线段内部（点在段上），且该段对在完整 pipeline 中未进入求交 | 本应 1 个外轮廓 → 输出多个外轮廓 | **高** | ✅ TX60001962-251229.dxf |
| **B** | 单图元「往返自重叠」不处理 | 单个图元走出一条边后又原路返回（完全反向共线重叠） | 该图元识别不出干净环，输出 0 外轮廓 | **中** | ✅ 构造探针 `(0,0)→(10,0)→(0,0)` |

**关于 SPLINE 的结论（纠正初始假设）**：当前实现能正确解析、离散化 SPLINE 实体，**不会导致解析失败或拓扑失败**。采样阶段用 Catmull-Rom 近似（忽略 knots/weights），仅对有理/非均匀样条存在几何误差，但不影响轮廓识别的成败。详见 §5。

---

## 1. 背景与触发场景

### 1.1 失败现象

用户报告：包含 SPLINE 的图纸在预处理与轮廓识别时失败。提供两张样本：

| 图纸 | 实体构成 | 预处理结果 | 期望 |
|------|---------|-----------|------|
| `40-050015A-024A-260227_step.dxf` | LINE×22, ARC×2, SPLINE×2 | outer=**3** | 1 |
| `TX60001962-251229.dxf` | LINE×14, ARC×8, SPLINE×4 | outer=**2** | 1 |

两张图均判定为 `outer_count_multi` 失败（套料要求 `outer_contours == 1`）。

### 1.2 分析工具

- `preprocess_test.exe`（`src/contour/preprocess_test_main.cpp`）：完整预处理 pipeline，输出每阶段统计 + 预处理后 DXF。
- `dxf_contour_checker.exe`（`tools/dxf_contour_checker/`）：与生产 `contour_worker` 同链路，批量校验。
- `topology_builder.cpp` 临时诊断注入（已移除、已重编译）：dump 每个环的 area/bbox/classification。
- 构造探针 DXF：隔离验证边界条件。

---

## 2. 缺陷 A：完整图纸 T 型相接未顶点化

### 2.1 证据：左右几何不对称

`TX60001962-251229.dxf` 是一个左右对称的零件（带左右两组凸耳 tab）。主矩形 body 的左右两条竖直边（x=482.45 与 x=517.55）各有一个 tab 通过水平短线连入，连接点都在 **y=495**。

对照源图纸与预处理输出，在 body 竖边上是否于 y=495 处注入顶点：

| 位置 | 连接的源图元 | 预处理后 body 竖边顶点 | 是否含 y=495 顶点 |
|------|------------|----------------------|------------------|
| 左 (482.45, 495) | `[8]` LINE (472.45→482.45) | 3 顶点：475, **495**, 525 | ✅ 正确打断 |
| 右 (517.55, 495) | `[12]` LINE (527.55→517.55) | **2 顶点：475, 525** | ❌ **未打断** |

预处理输出明证：

```
poly[3] LEFT  body edge: 3pts  has_y495_vertex=True   ys=[475.0, 495.0, 525.0]
poly[2] RIGHT body edge: 2pts  has_y495_vertex=False  ys=[475.0, 525.0]   ← 缺 495
```

### 2.2 后果

右侧 body 边在 y=495 没有顶点，于是 `[12]` 那条水平 tab 线（527.55→517.55）的端点 (517.55, 495) 悬空。半边拓扑中该 T 型相接点无法把 tab 与 body 正确「焊接」，导致：

- **右侧 tab + 右侧小圆角**自成一个小闭合环 → `cycle3`（area=40.6）
- 左侧因正确打断，tab 与 body 连成一体 → 没有产生多余环
- 最终 `cycle0`（左大环, area=2470）与 `cycle3`（右孤立小环, area=40.6）并存 → **outer=2**

理想结果：左右两侧对称，连成单一外轮廓（outer=1）。

### 2.3 拓扑环分类明细（TX60001962，来自临时诊断）

```
[cycle 0] area=2470.16  OUTER   bbox x[467.45,517.55] y[470,530]   ← 主轮廓（左半连通）
[cycle 1] area=2105.99  hole    bbox x[482.45,517.55] y[470,530]   ← 主轮廓内孔
[cycle 2] area= 364.16  discard bbox x[467.45,482.45] y[470,495]   ← 中间环（已丢弃）
[cycle 3] area=  40.61  OUTER   bbox x[524.55,529.05] y[477.5,487.5] ← ⚠️ 右孤立小环
[cycle 4] area=  40.61  hole    bbox x[470.95,475.45] y[477.5,487.5] ← 左孤立小环
```

`cycle3` 位于主轮廓右侧（x≈524~529），与主轮廓无几何连接，被独立判为第二个外轮廓——**这就是 outer=2 的直接来源**。

### 2.4 关键发现：缺陷不是「缺逻辑」，而是「完整 pipeline 中该段对未进入求交」

`entity_intersect_truncate.cpp` 的 `process_pair → intr_seg_arc → intr_line_line` **本身能处理**「端点落在对方线段内部」的 T 型相接（自检 AC2「T 交叉」PASS）。隔离探针验证：

| 探针 | 结果 |
|------|------|
| 通用 T 型 `(0,0)-(0,10)` + tab `(0,5)-(5,5)` | ✅ intersects=1，body 边打断成含 y=5 的 3 顶点 |
| **用 TX 原图右侧精确坐标**单独喂 | ✅ 也打断成含 495 的 3 顶点 |

**矛盾点**：把右侧那对段**单独**喂进去能正确打断，但在**完整原图**里却没打断。

**推断根因**：该段对在完整 pipeline 中未进入 `process_pair`。可能路径：
1. `candidate_pairs` 的网格分桶 + AABB 重叠预过滤将其过滤（两段在 x 方向相距约 10mm，AABB 可能落在不同桶，或 cell size 自适应退化）；
2. 更早的 `dedup` 步骤将其误判为共线/重复而提前合并；
3. 求交前置的「相邻段跳过」启发式误伤。

左右几何对称、坐标仅差 0.00005 级别，却只坏右侧——说明这是**数值容差 + pipeline 某处确定性遗漏**共同作用，非随机。

### 2.5 缺陷 A 修复方向（待实施）

在 `candidate_pairs` 产出配对之后、`process_pair` 调用之前，增加一个 **endpoint-projection 注入** 阶段：

- 遍历每条 TaggedSeg 的两端点 P；
- 查找所有「P 落在其内部（距 P 的投影 t∈(0,1) 且垂直距离 < `endpoint_snap_tol`）」的其他段；
- 将 P 作为切点注入到被穿过的段（按 `seg_param` 记录 CutInfo），**不依赖网格分桶配对**。

此方案绕过网格分桶的偶发遗漏，保证 T 型相接必然被顶点化。需注意避免与已有「端点相切不切分」逻辑冲突。

---

## 3. 缺陷 B：单图元往返自重叠不处理

### 3.1 当前处理矩阵

通过构造探针 + 源码核查，确认当前对「重叠」类情况的处理边界：

| 场景 | 处理模块 | 结果 |
|------|---------|------|
| 跨图元完全相同/反向重叠 | `entity_dedup`（`removed_exact` / `removed_reverse`） | ✅ 处理 |
| 同图元自相交交叉（蝴蝶结） | `intersect_truncate`（自交打断） | ✅ 处理 |
| **同图元往返自重叠**（出去又原路返回） | — | ❌ **不处理** |

### 3.2 探针验证

构造单图元开环 LW：`(0,0)→(10,0)→(0,0)`（走出 10 单位又原样返回）：

```
[intersect_truncate]
  input_count:            1
  output_count:           1
  intersects:             0       ← 无自交（两段共线，不相交）
  overlaps_removed:       0       ← 无重叠消除
  segments_after:         2       ← 两段都保留
[topology] outer_contours: 0      ← 识别不出环
```

两段重叠段在半边结构中互相成为 twin，最终该图元识别不出干净闭合环。

### 3.3 源码佐证

`entity_intersect_truncate.cpp` 中：

- **自交跳过相邻段**（`:1256-1287`）：同图元内段对求交前，跳过 `segIdx` 差 ≤1 的相邻段（含闭合首尾相邻）。这是正确的——相邻段共享端点本不该当交点。
- **反向重叠抵消已被移除**（`:1347` 注释）：

  > 「部分重叠：所有重叠(含反向部分重叠)统一走下方并集逻辑 —— 保长删短、尾巴并入，**不在主线挖洞**。原反向抵消(异或)会挖空长线破坏外轮廓，**已移除**。」

  即：同一条边被往返走两次（同图元反向自重叠）的去重，当前实现**故意不做**——因为之前的实现会误伤外轮廓（异或挖空）。

### 3.4 缺陷 B 修复方向（待实施）

在同图元段对里，**仅对「完全反向共线重叠」**生效（共享几何、方向相反、且非相邻段），保留一份、丢弃另一份。

**关键约束**：必须避开当年「挖空外轮廓」的回归。安全边界：
- 只处理**完全反向重叠**（起止点互换重合），**不**触碰部分重叠；
- 排除相邻段（与自交跳过逻辑一致）；
- 处理顺序放在自交打断之后、反向组装之前，避免影响已正确处理的部分重叠并集逻辑。

---

## 4. 与 SPLINE 的关系（纠正初始假设）

### 4.1 SPLINE 解析是完整的

`dxf_parser_adapter.cpp` 的 `SplineState` 正确捕获 SPLINE 全部字段：组码 70（closed）、71（degree）、10/20（控制点）、40（knots）、41（weights）。`make_spline_path` 打包成 `"S"` primitive，数据保留完整。

### 4.2 SPLINE 采样是近似（但不影响成败）

`semantic_contour_utils.h: sample_spline_points` 用 **Catmull-Rom 样条**近似，**忽略了 knots 与 weights**：

| SPLINE 类型 | 准确性 |
|------------|--------|
| 均匀三次 B-spline（degree=3, 等距节点, 权重全 1） | 近似可接受 |
| 非均匀节点分布 | 有误差（节点分布被忽略） |
| 有理曲线（权重≠1，圆/弧/椭圆常如此） | 误差明显 |
| degree=1 退化样条（=直线） | 准确 |

两张样本图的 SPLINE **全部是 degree=1 退化样条（即直线段）**，Python 复现验证端点完全匹配、坐标零漂移。**SPLINE 处理完全正常。**

### 4.3 结论

用户观察到「含 spline 的图纸失败」是**相关性，非因果性**。由 STEP/SolidWorks 导出的 DXF 常同时产出「degree=1 退化 SPLINE + 碎片几何」，真正导致 `outer_contours>1` 的是碎片几何与 T 型相接缺陷（缺陷 A），不是 SPLINE 实体类型本身。

> 真正的 SPLINE（degree≥2 曲线）当前为 Catmull-Rom 近似，存在几何误差但**不会导致解析或拓扑失败**。若未来需要圆/弧以有理样条形式出现时几何精确，可补 de Boor 真 NURBS 求值（独立改进项，非本汇报范围）。

---

## 5. 复现与验证资产

### 5.1 命令

```bash
# 完整预处理
./build/src/bin/Release/preprocess_test.exe <input.dxf> <output.dxf>

# 批量校验（与生产同链路）
./build/dxf_contour_checker/bin/dxf_contour_checker.exe <dir>

# intersect_truncate 自检（6 例）
./build/test/contour/Release/test_contour_debug_runner.exe <any.dxf>
# → AC1/AC2/AC4/AC5/AC6 全 PASS
```

### 5.2 关键数据点

| 图纸 / 探针 | intersects | overlaps_removed | outer | 期望 outer |
|------------|-----------|-----------------|-------|-----------|
| TX60001962（完整） | 5 | 0 | **2** | 1 |
| TX 右侧 T 段对（隔离） | 1 | 0 | — | 打断成功 |
| 探针 自重叠 `(0,0)→(10,0)→(0,0)` | 0 | 0 | **0** | 应去重为 1 段 |
| 探针 自相交（蝴蝶结） | 1 | 0 | — | ✅ PASS |

### 5.3 临时诊断（已移除）

`topology_builder.cpp` 曾临时注入 cycle dump（每个环的 area/bbox/kind），用于定位 outer=2 的来源。**已移除并重新编译，源码恢复干净**。

---

## 6. 建议后续行动

| 优先级 | 行动 | 范围 | 验证 |
|--------|------|------|------|
| P0 | **修复缺陷 A**（T-junction endpoint 注入） | `entity_intersect_truncate.cpp` | TX60001962 → outer=1；左侧对称性恢复 |
| P1 | **修复缺陷 B**（同图元完全反向自重叠去重） | `entity_intersect_truncate.cpp` | 自重叠探针 → 正确去重，不回归部分重叠 |
| P2 | SPLINE 真 NURBS 求值（de Boor） | `semantic_contour_utils.h` | 独立改进，非失败根因 |

修复 A、B 涉及预处理语义改动，建议走 `/xlocal` 流程，派 coderX 实施，并用 TX60001962、`40-050015A` 两张图 + 自重叠探针作为回归用例。

---

## 附录 A：相关源码定位

| 文件 | 关键符号 | 作用 |
|------|---------|------|
| `src/contour/dxf_parser_adapter.cpp` | `parse_dxf`, `make_spline_path`, `SplineState` | DXF 解析（含 SPLINE） |
| `src/common/core/semantic_contour_utils.h` | `sample_spline_points`, `primitive_to_points` | 采样离散化（Catmull-Rom 近似） |
| `src/contour/entity_intersect_truncate.cpp` | `intersect_truncate_paths`, `process_pair`, `intr_line_line`, `candidate_pairs` | 交点/重叠/截断（缺陷 A、B 所在） |
| `src/contour/topology_builder.cpp` | `build_topology`, `classify_rings_by_parent_tree` | 半边拓扑 + 环分类 |
| `src/contour/entity_dedup.cpp` | `dedup_contour_paths` | 跨图元去重（`removed_reverse` 有效） |
| `tools/dxf_contour_checker/` | `dxf_contour_checker_main.cpp` | 批量校验工具 |

## 附录 B：术语

- **T 型相接（T-junction）**：一条线段端点恰好落在另一条线段内部（非端点），形如 T。
- **自相交（self-intersection）**：单个图元的非相邻段相互穿越（蝴蝶结）。
- **往返自重叠（folded self-overlap）**：单个图元走出一条边后又沿同一条边原路返回。
- **degree=1 退化样条**：次数为 1 的样条，几何上等价于折线（直线段）。
