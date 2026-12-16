# CNC 套料算法系统 — 套料算法模块详细设计

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 描述套料算法模块（`nesting_worker`）的设计：它解决什么问题、如何分解、每个阶段为什么这样决策、以及结果如何被保证正确 |
| 适用对象 | 算法开发、后端开发、测试、运维 |
| 版本 | V4.1 |
| 更新日期 | 2026-12-14 |
| 代码基线 | `src/nesting/**`、`src/common/**`、`src/3rd/SVGNest/**` 工作区当前版本 |
| 本次修订 | 全文以代码逐函数核对重写。删除已迁移至投射模块的"结果组装 / 编号 / 正反面坐标 / SVG-DXF 导出"章节，删除代码中不存在的取消令牌、MER 剪枝、BVH 索引、`minSheetCount` 分散约束等旧设计；补充 Pair Tile / SVGNest / 配对互锁快路径、候选锚点与比较器、尾板规格优化与货架重排、板材组合筛选、确定性后处理链、尾料切料等现行逻辑。函数名与常量集中在附录 A/B/C，正文只讲设计 |
| 上游文档 | `system_design.md`、`prd.md`、`algorithm-strategy.md` |

---

## 2. 模块定位

### 2.1 仓库范围

本仓库（`algo_module`）**只是一个排样求解器**：输入一份任务快照，输出一份 `PlacementPlan`（每块板用了什么规格、每个零件放在哪里）。它由外部 HTTP 主控以子进程方式拉起，不监听端口、不管理任务生命周期、不解析 DXF、不生成 SVG/DXF。

```mermaid
flowchart LR
    subgraph 外部模块["外部模块（不在本仓库）"]
        HTTP[HTTP 主控<br/>任务队列 / 超时 / 取消]
        Contour[轮廓提取<br/>DXF → .ctr]
        Proj[投射模块<br/>编号 / 正反面 / SVG / DXF]
    end
    subgraph 本仓库["本仓库 nesting_worker"]
        Main[任务编排]
        Solver[排样求解]
        Check[几何校验 / 尾料切料]
    end
    HTTP -- key=value 任务快照 --> Main
    Contour -- .ctr 文件 --> Main
    Main --> Solver --> Check
    Check -- JSON PlacementPlan --> HTTP
    HTTP -. PlacementPlan .-> Proj
```

| 职责 | 在本仓库 | 说明 |
| --- | :---: | --- |
| 进程入口、输入协议、JSON 输出 | ✅ | `nesting_worker_process_main.cpp` |
| 任务编排 | ✅ | `nesting_worker_main.cpp` |
| 订单预检、最小板数估算、尾料切料 | ✅ | `business/` |
| 几何内核、NFP/IFP 缓存 | ✅ | `geometry/`、`src/3rd/SVGNest/` |
| 候选枚举、放置、比较器、尾板、板材组合 | ✅ | `solver/` |
| 碰撞 / 间距 / 越界判定 | ✅ | `constraint/` |
| 制令级回退与回填 | ✅ | `repair/` |
| 刀具**数量**上限 | ✅ | 合并去重后 ≤ 24 |
| 刀具半径 / 工艺间距 / 内圆角检查 | ❌ | 不在本仓库 |
| 序号标注（`sortNumber` / `processingSequence`） | ❌ | 契约仅保留字段声明 |
| 正反面坐标换算、SVG / DXF 生成 | ❌ | 由投射模块基于 `PlacementPlan` 完成 |

### 2.2 设计目标与不变量

1. **确定性**：同一输入重复运行得到同一结果。不使用随机数（顺序变体中的模拟退火使用固定种子），并行只加速候选计算、不改变决策。
2. **制令完整性**：一个制令（`morder`）要么全部放下，要么整体回退进入回填；绝不把半成品当作成功。
3. **硬约束优先**：边距、零件间距、刀具数量上限、板材物理可放，任何一项不满足的候选位不会被提交。
4. **利用率规则**：自动触发任务（`triggerType=1`）除最后一块板外，每块板的毛面积利用率必须 ≥ 阈值；最后一块板的规格类型必须是对当前布局利用率最高的类型。手动触发任务不检查利用率。
5. **最小废料**：完整方案出来后，还会尝试用更小总板面积的板材组合重排一遍。

---

## 3. 运行方式与数据契约

### 3.1 进程与协议

`nesting_worker.exe` 有两种运行模式：

| 模式 | 触发 | 行为 |
| --- | --- | --- |
| 单任务 | 默认 | 读一个输入文件（或 stdin），求解，写一个输出文件，退出 |
| 持久 | `--persistent` | 从 stdin 读取以空行分隔的任务块，逐个执行并回复 `done=<退出码>`；收到 `command=shutdown` 退出 |

命令行参数：`--json`（输出 JSON）、`--output <路径>`、`--error-output <路径>`，位置参数为输入文件路径。

**输入**是逐行 `key=value` 文本。与算法直接相关的字段：

| key | 含义 | 对算法的影响 |
| --- | --- | --- |
| `trigger_type` | `1` 自动触发，其它为手动 | 决定是否检查利用率（§2.2 第 4 条） |
| `timeout_seconds` | 任务超时（默认 300） | **不是**全局截止时间，只用来派生各阶段的时间预算（§9.8） |
| `part_gap` | 请求级零件间距 | 每张板可用 `partSpacing` 覆盖 |
| `sheet` | 板材规格（12 字段） | 可用区 = 板材减去四边边距 |
| `order` | 制令（8 字段） | 含数量、余量、刀具列表、轮廓引用 |
| `prefailed` | 上游已判失败的制令 | 直接标记失败、不参与排样 |
| `trimming` 及 `trimming_*` | 尾料切料开关与参数 | 见 §8.4 |
| `enable_hole_nesting` | 孔洞嵌套开关 | 默认关闭 |
| `contour_cache_dir` | `.ctr` 轮廓缓存目录 | |

**尺寸轴向**：内部 `SheetSpec.width` 对应外部协议的 `length`（X 轴），`SheetSpec.height` 对应 `width`（Y 轴）。坐标原点在板材左下角，零件 `(x, y)` 指其旋转后包围盒的左下角。

**输出**：成功时输出 `{taskId, status, taskStatus, trimmingApplied, nestingDuration, placementPlan}`；失败时额外带 `failureDetails` 与 `taskFailureDetail`。`placementPlan.sheets[].placements[]` 即最终排样。

### 3.2 核心数据模型

求解器内部围绕以下对象运转（定义在 `common/nesting_contract.h`）：

```mermaid
classDiagram
    class TaskContext {
        triggerType
        timeoutSeconds
        minUtilizationRate
        partGap
        trimming*
        sheetSpecs[]
        orderContexts[]
        contourRecords{}
        maxToolMerge = 24
        maxCandidatesPerSheet = 4096
        maxRefillIterations = 10
    }
    class SheetSpec {
        sheetId
        sizeType
        utilization
        partSpacing
        width, height
        material, thickness
        margin*
    }
    class OrderContext {
        morder_no
        quantity
        contour_id
        blankAllowance
        frontToolList
        backToolList
        status
        boundingBox
        symmetryFold
    }
    class PartInstance {
        instanceId
        morder_no
        contour_id
        bboxWidth, bboxHeight
        outerArea
    }
    class SheetRuntime {
        spec
        seqNo
        sheetId
        placements[]
        grossAreaUsed
    }
    class PlacementRuntime {
        x, y, rotationDeg
        rotatedWidth, rotatedHeight
        placedInsideHole
        parentPlacementId
    }
    class PlacementPlan {
        sheets[]
        unplacedInstances[]
    }
    TaskContext --> SheetSpec
    TaskContext --> OrderContext
    OrderContext ..> PartInstance : quantity 展开
    PlacementPlan --> SheetRuntime
    SheetRuntime --> PlacementRuntime
    PartInstance ..> PlacementRuntime : 落位后
```

几个贯穿全文的概念：

| 概念 | 含义 |
| --- | --- |
| **制令（morder）** | 一行订单，含数量 N；展开成 N 个零件实例。制令是业务成败的最小单位 |
| **板材规格（SheetSpec）** | 一种可选的板材；一个任务可提供多种规格，求解器不预设优先级 |
| **板（SheetRuntime）** | 实际开出来的一块板，引用一个规格，上面有若干放置 |
| **可用区** | 板材减去四边边距后的矩形，所有零件必须完全落在其中 |
| **有效间距** | `spec.partSpacing > 0 ? spec.partSpacing : context.partGap`，同板所有零件对之间必须满足 |
| **尾板** | `plan.sheets` 中最后一块板，享有利用率豁免 |
| **毛面积（grossArea）** | 零件外轮廓面积（含孔洞），用于利用率计算 |

---

## 4. 总体流程

```mermaid
flowchart TD
    A[接收任务<br/>解析 key=value] --> B[构建 TaskContext<br/>展开制令]
    B --> C[加载轮廓<br/>读 .ctr，环过滤]
    C -->|缺文件 / 预处理失败| F1[FAILED<br/>CONTOUR_REFERENCE_LOAD_FAILED]
    C --> D[预检<br/>板材合法性 / 刀具数 / 可放性]
    D -->|板材非法| F2[FAILED<br/>ORDER_PRECHECK_FAILED]
    D --> E[展开零件实例<br/>按面积等 5 级键排序]
    E --> G[回填循环<br/>refill_remaining_parts]
    G --> H[几何终态校验<br/>越界 / 重叠 / 间距 / 利用率]
    H -->|不通过| F3[FAILED<br/>PLACEMENT_GEOMETRY_INVALID]
    H --> I[尾料切料<br/>只改尾板尺寸]
    I --> J[组装任务摘要<br/>输出 PlacementPlan]
```

几点设计意图：

- **预检失败分两级**。板材规格非法、轮廓尺寸缺失会让整个任务失败（任务级）；刀具超限、零件放不进最大板只让该制令失败（订单级），其它制令继续。
- **几何校验在切料之前**。校验用的是原始边距与尺寸，切料只缩小尾板规格、不动任何坐标，因此校验通过的方案切料后依然合法。
- **任务状态的判定**：`taskStatus = SUCCESS` 当且仅当没有失败制令。

---

## 5. 预处理

### 5.1 上下文构建

- 利用率阈值 `minUtilizationRate` **只看第一张板**的 `utilization` 字段；第一张板未填时才用请求级 `min_utilization_rate`。
- `quantity ≤ 0` 的制令直接丢弃，不进入上下文。
- 在 `prefailed` 中的制令标记为 `Failed`，沿用上游错误码，后续不排样。

### 5.2 轮廓加载与规范化

每个制令通过 `contour_id` 从缓存目录读取 `.ctr` 文件（`CTR3` 文本格式，带 CRC32 校验；`contour_id` 是 DXF 源文本的 SHA-256）。读取后做规范化：

1. 圆弧、样条等曲线离散为折线（圆弧步长 7.5°），不做 Douglas-Peucker 简化。
2. 整体平移使外轮廓包围盒左下角落在原点。
3. 计算 `outerArea`（外轮廓面积）与 `netArea`（扣除孔洞）。若外轮廓未覆盖包围盒的 95% 且面积小于包围盒，用包围盒面积兜底——保证利用率口径不会因细碎轮廓被低估。

**环过滤**：一个零件的轮廓可能有嵌套环（外轮廓 → 台阶 → 孔 → 岛 …）。求解只保留**最外层环**和**最内层孔**，中间的"台阶环"丢弃。这样 L 形件的凹角仍可用于互锁，而真正的孔洞才能作为嵌套目标。

**对称折数**：只有"无孔、轴对齐矩形"才被识别为对称（正方形 4 重、长方形 2 重），其它轮廓一律视为不对称。对称折数决定旋转角的枚举上限：4 重只试 0°/90°，2 重试 0°/90°/180°，其它试 0°/90°/180°/270°。

### 5.3 预检规则

| 规则 | 条件 | 结果 | 级别 |
| --- | --- | --- | --- |
| 板材缺失 | 没有任何板材规格 | 任务失败 | 任务级 |
| 板材非法 | 宽高 ≤ 0，或扣除边距后无可用区 | 任务失败 | 任务级 |
| 轮廓尺寸缺失 | 包围盒宽高 ≤ 0 | 任务失败 | 任务级 |
| 刀具超限 | 正面 ∪ 背面刀具 id 去重后 > 24 | `TOOL_LIMIT_EXCEEDED` | 订单级 |
| 零件放不下 | 在面积最大的板上，任何旋转姿态都放不进可用区 | `PART_CANNOT_FIT` | 订单级 |

"零件放不下"的判定同时用两种口径：几何网格法（按包围盒在可用区内能排几个）和面积法（可用区面积 ÷ 单件足迹面积），取较大者。任一口径算出能放 ≥ 1 个即通过。

> 预检会顺带估算每个制令的"最少需要几块板"（`minSheetCount`），但**放置引擎不把它当约束**。它只用于判定 `PART_CANNOT_FIT`。

### 5.4 实例展开与放置顺序

每个制令展开为 N 个实例（`instanceId = 制令号-I序号`），然后按以下键排序，作为首轮放置顺序：

1. 外轮廓面积 **降序**（大件先放，占据底部左侧的最佳位置）
2. 包围盒长边降序
3. 对称折数升序
4. 制令号升序
5. 实例序号升序

这个顺序不是唯一的：§6.2 会介绍求解器会尝试多种顺序并择优。

---

## 6. 放置求解总览

### 6.1 三层结构

求解分为三层，自外向内：

```mermaid
flowchart TD
    subgraph L7["回填层（repair/refill_coordinator）"]
        R1[refill_remaining_parts<br/>制令级：成功锁定 / 失败回退]
    end
    subgraph Variant["顺序层"]
        V1[build_instance_order_variants<br/>生成若干放置顺序]
        V2[place_best_variant<br/>每个顺序跑一遍，better_plan 择优]
    end
    subgraph L5["引擎层（solver/placement_engine）"]
        E1[place_parts<br/>Full 放置 + 板材组合优化]
        E2[place_parts_heuristic<br/>快路径 → 主循环 → 后处理]
    end
    R1 --> V2 --> E1 --> E2
```

- **回填层**关心"哪些制令完整成功、哪些要推倒重来"。
- **顺序层**关心"按什么顺序放零件更容易成功"。
- **引擎层**关心"给定一个顺序，怎样把每个零件放到最合适的位置"。

### 6.2 顺序变体

首轮放置使用三种来源的顺序：

| 来源 | 说明 |
| --- | --- |
| 面积降序 | §5.4 的默认顺序，首轮固定作为第 0 个变体 |
| 模拟退火引导 | 零件数 ≥ 32 时，用"代理货架"模型做一次快速的模拟退火（固定种子 42），产出 ≤ 2 个顺序；首轮要求顺序必须以最大件开头 |
| 规则排序 | 宽降序、高降序、长边降序（首轮跳过"面积升序"，避免最小件占住左下角） |

首轮变体总数上限 3 个；回填轮不设上限且允许面积升序。每个变体跑完 `place_parts` 后用统一比较器 `better_plan` 择优：未放数少 → 完整制令多 → 已放数多 → 毛利用率高 → 总板面积小 → 板数少 → 左下角件面积大。一旦已有完整方案且耗时超过预算（超时的 10%，夹在 10~60 秒），剩余变体不再尝试。

### 6.3 引擎入口 `place_parts`

```
place_parts(零件列表, 已有板):
    plan = place_parts_heuristic(零件列表, 已有板, Full 模式)
    若 有已有板 或 零件为空 或 没全部放下 或 只有 1 种板材规格:
        return plan
    若 plan 耗时已超过组合预算:
        return plan
    尝试用更小总板面积的板材组合重排（§7.5）
    成功则替换 plan
    return plan
```

### 6.4 主流程 `place_parts_heuristic`

```mermaid
flowchart TD
    S[开始] --> P1{Pair Tile<br/>同轮廓偶数件?}
    P1 -->|成功且全放| RET1[返回]
    P1 --> P2{SVGNest<br/>单制令同轮廓?}
    P2 -->|成功且不劣于基线| RET2[返回]
    P2 --> P3{混合批次<br/>有可互锁子集?}
    P3 -->|是| SEED[种子铺到第一张板顶部]
    P3 -->|否| LOOP
    SEED --> LOOP[主循环：逐件放置 §6.5]
    LOOP --> POST[后处理链 §8.1]
    POST --> RET3[返回]
```

三条快路径的目标相同：**对高度重复的批次，跳过逐件搜索，直接构造一个高质量的整板方案**。任何一条快路径都有明确的采纳门槛，不满足就无损回落到通用主循环。

---

## 7. 放置策略

### 7.1 快路径一：Pair Tile（纯同构批次）

**适用场景**：整批零件是同一轮廓、数量为偶数、没有已开板。典型如 N 个 L 形件。

**核心思想**：两件以互补角度（如 0° 与 180°）互锁成一个"砖"（tile），砖的包围盒明显小于两件单独并排。然后把砖当作一个整体，按网格铺满整板。

```mermaid
flowchart LR
    subgraph 并排["并排：宽 2W"]
        A1[件 0°]
        A2[件 0°]
    end
    subgraph 互锁["互锁：宽 W + δ"]
        B1[件 0°]
        B2[件 180°]
    end
```

**砖的构造**：

1. 枚举 6 组旋转对 `(0,180) (0,0) (0,90) (0,270) (90,270) (90,90)`，每组分别沿 X 轴、Y 轴滑动，最多 12 个候选砖。
2. 滑动距离用二分法求"刚好不重叠且满足间距"的最小偏移，迭代 36 次。合法性判定为：轮廓不相交、无顶点侵入对方内部、两轴方向都满足间距。
3. 砖尺寸 = 两件包围盒在滑动方向上的并集。

**采纳门槛**（任一不满足即回落）：

| 门槛 | 目的 |
| --- | --- |
| 砖面积 ≤ 2 × 单件包围盒 × 0.95 | 互锁必须真的缩小 |
| 所有 `(砖 × 规格)` 组合中，总板面积 ≤ 单件包围盒网格基线 | 整批板材消耗不能比"不互锁直接排"更差 |
| 终态几何校验通过 | 兜底 |

规格选择遍历所有 `(砖 × 规格)` 组合，取"板数 × 单板面积"最小。

### 7.2 快路径二：SVGNest（单制令复杂轮廓）

**适用场景**：单制令、同轮廓、零件有孔或外轮廓顶点 > 5（即不是简单矩形/三角形）、件数 ≤ 256、件数 × 顶点数 ≤ 65536。

对每种板材规格，调用一次内置的 SVGNest 引擎（基于遗传算法的排样）。当前配置下 `populationSize = 1`、4 个旋转角，即退化为一次确定性的贪心排样。每种规格的结果经过尾板规格优化和几何校验后，按"未放数 → 板数 → 尾板利用率 → 总板面积"择优。整条路径同样要求"全部放下且总板面积 ≤ 包围盒基线"才采纳。

### 7.3 快路径三：混合批次种子

**适用场景**：批次里有多种轮廓，但某种轮廓有 ≥ 4 件且能互锁。

只处理能互锁的那一组：算出砖，选一张能放下全部对的板，把砖**靠顶边**铺成一条带，剩余零件交给主循环。靠顶是为了把左下角——BLF 最先填的区域——留给通用流程。

### 7.4 配对互锁绑定（主循环内）

对主循环中的同轮廓重复件，两两绑定成"锚件 + 伙伴件"。当锚件被取出时，尝试把整块砖一起放到某张板上：

- 先在所有已开板上找位置（优先早期板），找不到再开一张能容纳砖的最小板。
- 找不到则退化为普通单件放置，伙伴件留在队列中按单件处理。

这条路径与 Pair Tile 的区别：Pair Tile 要求整批同构并直接铺满；配对绑定是主循环的一部分，能与其它零件混排。

### 7.5 主循环：单件放置决策

```mermaid
flowchart TD
    A[取出队首零件] --> B{配对互锁?}
    B -->|是且落位成功| Z[下一件]
    B --> C[在所有已开板上搜索候选位<br/>NFP 锚点 + 合法性检查]
    C --> D{有候选?}
    D -->|否| D1{稠密重试<br/>板上有足够空间?}
    D1 -->|是| D2[自由空间网格搜索]
    D2 --> E
    D1 -->|否| E
    D -->|是| D3{候选落在更晚的板<br/>而早期板仍有空间?}
    D3 -->|是| D4[稠密重试早期板]
    D4 --> E
    D3 -->|否| E{有候选?}
    E -->|否| F[新板搜索<br/>在所有规格中比较]
    E -->|是| G
    F --> G{候选是新板或晚板<br/>且早期板有空间?}
    G -->|是| H[压紧早期板后重试]
    H --> I
    G -->|否| I{候选是新板?}
    I -->|是| J{吸收重排<br/>欠利用率板 + 本件}
    J -->|成功| Z
    J -->|失败| K
    I -->|否| K[落位]
    K --> L{板上第 2 件?}
    L -->|是| M[立即压紧该板]
    L -->|否| N
    M --> N[孔洞嵌套（默认关）]
    N --> Z
```

每一步的设计意图：

| 步骤 | 为什么这样做 |
| --- | --- |
| **先搜已开板，再考虑新板** | 优先填满已有板，减少开板数 |
| **稠密重试** | NFP 锚点只落在"紧贴"位置，对 L 形/U 形件围成的不规则口袋可能找不到入口；稠密重试在自由空间网格上暴力搜索 |
| **只在"无候选"或"落在更晚板"时稠密重试** | 已经在同一张板上找到位置就不再折腾，保证确定性 |
| **压紧早期板后重试** | 早期板可能因为零件间有冗余间隙而"看起来放不下"；先把它们压紧，再试一次 |
| **吸收重排** | 即将开新板时，把本件和某张欠利用率的板一起重排，让本件落在旧板上而非开新板 |
| **板上第 2 件时立即压紧** | 早期就把两件贴紧，为后续件腾出连续空间 |
| **无候选 → 未放置** | 不强行放置；留给后处理与回填 |

### 7.6 候选位从哪里来

对每个 `(板, 零件, 旋转角)`，候选位置来自三个来源，按优先级合并：

```mermaid
flowchart LR
    subgraph NFP["① 精确 NFP 区域法"]
        n1[IFP 允许区<br/>减去每个已放件的禁区]
    end
    subgraph Pocket["② 凹角口袋锚点"]
        n2[已放件外轮廓的凹角<br/>沿角平分线 / 邻边偏移]
    end
    subgraph Grid["③ 笛卡尔网格"]
        n3[X 轴锚点 × Y 轴锚点<br/>边距 / 已放件边 / 凹角]
    end
    NFP --> Merge[按 (y, x) 排序去重<br/>总数不超过 4096]
    Pocket --> Merge
    Grid --> Merge
```

**① 精确 NFP 区域法**是主力。`IFP`（内部拟合多边形）表示零件参考点可以活动的范围——即板材可用区减去零件自身形状；每个已放件的间隙 NFP 表示"会碰到它的禁区"。候选点取自：IFP 顶点中不在任何禁区内的、禁区顶点落在 IFP 内的、IFP 边与禁区边的交点。这些点恰好是"紧贴某个邻居"的位置，正是 BLF 想要的。

为控制成本，当零件顶点数 > 256 或板上零件很多时跳过此法。

**② 凹角口袋锚点**专为 L/U 形件设计：已放件外轮廓的每个凹角，沿角平分线和两条邻边向外偏移若干距离，生成"能塞进口袋"的候选点。

**③ 笛卡尔网格**是兜底：X 轴锚点集合（左边距、每个已放件的左边和右边加间距、凹角 x）× Y 轴锚点集合（下边距、每个已放件的下边和上边加间距、凹角 y）。超过 1024 点时等距抽样。

**间隙 NFP 的构造**：不直接对轮廓做 Minkowski 和，而是用 SVGNest 的轨道法——两件分别向外膨胀间距的一半，计算 NFP 后再平移回原参考点。

### 7.7 候选位如何选优

**已有板候选比较器**（按顺序比较，取首个有差异的维度）：

| 序 | 维度 | 偏好 | 设计意图 |
| --- | --- | --- | --- |
| 1 | 板序号 | 小 | 先填早期板 |
| 2 | 板上同制件数 | 多 | 同制令零件聚集 |
| 3 | 板毛利用率 | 高 | 填得越满越好 |
| 4 | 板剩余面积 | 小 | 同上 |
| 5 | 整板占用包络面积 | 小 | 包络越小，剩余空间越连续。**差异超过 5% 才比较**，近等时跳过，避免为了微小包络差异牺牲邻接 |
| 6 | 到最近已放件的距离 | 近 | 末件不漂到远处 |
| 7 | 占用包络高度 | 小 | 压低高度 |
| 8 | 占用包络宽度 | 小 | |
| 9 | y | 小 | 经典 BL |
| 10 | x | 小 | |
| 11 | 轮廓质心 y | 小 | 同锚点下 0°/180° 姿态决胜：宽边朝下 |
| 12 | 轮廓质心 x | 小 | |
| 13 | 旋转角 | 小 | 最终兜底 |

其中"占用包络"指加入候选后整板所有零件的包围盒并集面积。**当尾料切料开启时，包络宽/高会先向下取整到"最小切料尺寸减边距"**——在最小尺寸以内堆叠不增加切料成本，这是零代价的。

**新板候选比较器**：

| 序 | 维度 | 偏好 | 设计意图 |
| --- | --- | --- | --- |
| 1 | 放置后完整制令数 | 多 | |
| 2 | 放置后已放件数 | 多 | |
| 3 | 该规格能容纳的剩余件数 | 多 | 避免开了板却放不下后面的件 |
| 4 | 双方都能一块装完时 | 尾板利用率高 / 板面积小 | 尾板别开太大 |
| 5 | 预估总板面积（板数 × 单板面积） | 小 | 整批材料最省 |
| 6 | 预估板数 | 小 | |
| 7 | 能否一块装完剩余件 | 是 | |
| 8 | 预估填充率 | 高 | |
| 9 | 预估尾板利用率 | 高 | |
| 10 | 放置后总板数 | 小 | |
| 11 | 板毛利用率 | 高 | |
| 12 | 剩余面积 | 小 | |
| 13 | 规格名 | 字典序小 | 确定性 |
| 14 | 质心 y / x | 小 | 首件宽边朝下、靠左下 |
| 15 | y / x / 旋转角 | 小 | |

"预估总板面积"由该规格对剩余零件的容纳能力推算：面积法（剩余总面积 ÷ 可用区）与网格法（剩余件数 ÷ 单件网格容量）取大，再加上放不下的件数。

**空板种子右移**：新板第一件若质心偏左（窄边朝左），且后续还有同轮廓件，求解器会在二分范围内把种子尽量右移，让第二件能以互补姿态放进同一张板。若原位或最右位都能放下第二件则不动。

---

## 8. 开板、尾板与后处理

### 8.1 开板决策

新开板时遍历**所有**板材规格，用 §7.7 的新板比较器选优。唯一的前置过滤是板材组合预算（§8.5）：若当前正在尝试某个特定组合，只能开预算内还有余量的规格。

**尾板预算只告警不拒绝**。放置过程中会检测"这块板是否注定达不到利用率阈值"，但只记录告警日志，不拒绝候选。真正的利用率裁决在终态校验（§9.3）和后处理（§8.3 的合并/重排）完成——放置阶段的局部判断太容易误杀可行解。

### 8.2 尾板策略

**尾板的定义**：`plan.sheets` 的最后一块。只有一块板时它既是首板也是尾板。

**尾板规则**（仅自动触发且阈值 > 0 时生效）：

1. 非尾板：毛面积利用率 ≥ 阈值。
2. 尾板：利用率豁免，但 `sizeType` 必须属于"对当前尾板布局利用率最高的规格类型"集合。集合的求法：遍历所有材质、厚度一致且可用区能容纳尾板布局的规格，算 `grossArea ÷ 板面积`，取最大者（并列全收）。

**尾板规格优化**在每次完整放置后执行，分三个分支，按成本从低到高尝试；一旦某个分支找到更优的尾板规格，后续分支不再执行：

```mermaid
flowchart TD
    S[尾板布局] --> A{存在更小规格<br/>能直接装下当前布局?}
    A -->|是| A1[直接换板<br/>平移或整体旋转 90°]
    A -->|否| B{尾板面积 > 候选小板<br/>且有多余重排预算?}
    B -->|是| B1[在候选小板上重排尾板零件<br/>最多 1 次 / 8 秒]
    B -->|否| C{开启了尾料切料?}
    B1 -->|失败| C
    C -->|是| C1[货架重排：按高度降序填行]
    C -->|否| K[保持原样]
    C1 -->|切料成本严格更低| D[采用新布局，板不变]
    C1 -->|无改进| K
    A1 --> D
    B1 -->|成功| D
```

| 分支 | 做法 | 成本 |
| --- | --- | --- |
| **直接换板（rematerialize）** | 当前布局的包围盒能放进某个更小规格（可旋转 90°），直接换规格、平移零件 | 低，总是执行 |
| **目录重排（catalog replan）** | 把尾板零件在候选小板上重排一次 | 中，只试 1 次，8 秒预算 |
| **货架重排（shelf_reshape）** | 尾料切料开启时，把尾板零件按高度降序排成若干行 | 低，确定性 |

**货架重排**的细节：行宽默认取"最小切料长度减边距"，零件按高度降序逐行填入；若零件在当前姿态超宽但旋转 90° 后能放入最小长度则自动转 90°；若仍超宽，行宽按需加宽。采用条件是**切料后成本严格低于原布局**（切料成本 = `max(布局宽 + 右边距, 最小长度) × max(布局高 + 上边距, 最小宽度)`）。板本身不变，切料交给下一环节。

### 8.3 后处理链

主循环结束后依次执行：

| 序 | 动作 | 说明 |
| --- | --- | --- |
| 1 | 整板贴边 | 每张板整体平移，使最左/最下零件贴到边距 |
| 2 | 尾板同规格重排 | 板数 ≥ 2 时，把尾板零件单独重排一次，布局面积更小才采纳 |
| 3 | 重落位 + 压紧 | 每张板：把零件逐个取下用 NFP 重找位置；再整体向左下压紧 |
| 4 | 回填未放置件 | 压紧腾出空间后，把之前放不下的件重新尝试 |
| 5 | 合并前板 | 把后面板上的零件搬到前面有空位的板上，空板删除 |
| 6 | 再次压紧 | 若 4 或 5 有改动 |
| 7 | 合并稀疏板 | 两张利用率都低的板，尝试合并到一张 |
| 8 | 尾板规格优化 | §8.2 |
| 9 | 尾板剩余件合并 | 尾板只剩 ≤ 2 件时再试一次搬到前板 |

**压紧**（`gap_safe_tighten_sheet`）：每个零件作为刚体（含其孔内子件）反复"下滑 → 左移"，每次 0.5 mm，直到碰到邻居或边界；最多 10 轮。间隙判定沿用放置时的同一套几何函数，保证压紧后仍然合法。

### 8.4 尾料切料

尾料切料是业务层后处理，在几何校验**之后**执行。它只修改尾板的 `spec.width/height`，不动任何零件坐标。

```mermaid
flowchart TD
    A[trimming = 1?] -->|否| X[不切]
    A -->|是| B[找尾板：最后一个有零件的板]
    B --> C[算右侧余量 gapX<br/>和顶部余量 gapY]
    C --> D{两者都 ≤ trimmingGap?}
    D -->|是| X
    D -->|否| E[紧贴尺寸 = ceil(零件最大 x + 右边距)<br/>ceil(零件最大 y + 上边距)]
    E --> F{紧贴尺寸 ≥ 最小尺寸?}
    F -->|是| H
    F -->|否| G[扩张到最小尺寸]
    G --> G1{扩张后超过原板?}
    G1 -->|是| X2[不切 min_exceeds_original]
    G1 -->|否| G2{自动触发 且<br/>扩张后利用率 < 阈值?}
    G2 -->|是| X3[不切 min_expand_utilization_fail]
    G2 -->|否| H[新尺寸 = min(目标尺寸, 原板)]
    H --> I{真的变小了?}
    I -->|否| X
    I -->|是| J[修改尾板规格<br/>trimmingApplied = 1]
```

切料只缩右边和上边，下边距与左边距不变。

### 8.5 板材组合优化

完整方案出来后，若任务提供多种规格，求解器会尝试"总板面积更小的板材组合"：

1. 枚举所有总面积小于当前方案、且能容纳每个零件的多重集（如"2 大 + 1 小"）。
2. 按总面积升序，最多试 5 个组合。每个组合先用 Screen 模式（只跑主循环、不后处理）快速验证，可行且面积更小再用 Full 模式打磨。
3. 任何一步失败或超预算即停止，保留原方案。

组合预算会传入主循环：新开板只能开预算内还有余量的规格，尾板优化也只做"直接换板"以免改变组合。

---

## 9. 约束、回填与正确性保证

### 9.1 放置时的合法性检查

每个候选位提交前经过 `legal_on_sheet`，按成本从低到高：

| 序 | 检查 | 方式 |
| --- | --- | --- |
| 0 | 占用栅格粗筛 | 2 mm 栅格（已按间距膨胀），命中后再做轮廓级检查 |
| 1 | 越界 | **用轮廓而不是包围盒**逐顶点判断——允许 L 形件的空角伸出可用区边界 |
| 2 | 与每个已放件的重叠与间距 | 先 AABB 快速接受（不重叠且距离 ≥ 间距），再精确轮廓相交 / 距离 |
| 3 | 刀具数量 | 板上已有刀具 ∪ 本件刀具 ≤ 24 |
| 4 | 制令存在 | 已退化为形式检查 |
| 5 | 尾板预算 | 只告警 |

精度口径：几何容差 1e-3 mm；轮廓在 NFP 缓存预处理时按 0.001 mm 量化，验证代码复现同一量化流程，确保"算出来的候选"与"验出来的结果"一致。

### 9.2 制令级回退与回填

```mermaid
flowchart TD
    A[当前待放制令集合] --> B[place_best_variant<br/>多顺序尝试，择优]
    B --> C{本轮有制令<br/>完整成功?}
    C -->|否| D[所有未锁定制令标记失败<br/>回滚本轮全部放置<br/>返回已锁定板]
    C -->|是| E[锁定成功制令的板与件]
    E --> F[释放失败制令占用的区域]
    F --> G[剩余制令重排：<br/>能放进释放区域的小件优先]
    G --> H{超时余量 < 20%<br/>或轮次 ≥ 10?}
    H -->|是| I[剩余制令标记失败]
    H -->|否| A
```

设计要点：

- **锁定**：一旦某个制令在某一轮完整放下，它的零件就从后续所有轮次中移除，所在板成为"已锁定板"传给下一轮。
- **释放**：失败制令的零件从板上删除（含其孔内子件），释放出的区域尺寸记录下来。
- **回填排序**：下一轮把"能放进某个释放区域"的零件排在前面，其次面积升序——首轮按面积降序是为了让大件占好位置，回填轮按小件优先是为了填碎片。
- **无进展即停**：某一轮没有任何新制令成功，就不再继续，避免无意义的重排。

### 9.3 终态校验

回填结束后，`nesting_worker_main` 对最终 `PlacementPlan` 做一次完整校验，任一项失败整个任务返回 `PLACEMENT_GEOMETRY_INVALID`：

| 序 | 检查 | 失败原因 |
| --- | --- | --- |
| 1 | 每件轮廓在可用区内（容差 1e-3） | `placement out of bounds` |
| 2 | 孔内件的父件存在、孔路径可解析、确实在孔内 | `hole placement ...` |
| 3 | 任意两件轮廓不相交（孔内件与其父件除外） | `placement overlap` |
| 4 | 任意两件满足有效间距 | `placement gap violation` |
| 5 | 利用率规则（§8.2） | `non-tail sheet utilization below minimum` / `tail sheet sizeType ...` |

这是最后一道防线：快路径、后处理链的任何环节若产生了非法方案，都会在这里被拦截，而不是流向下游。

### 9.4 孔洞嵌套（默认关闭）

开启后，每放下一件，求解器尝试把剩余的小件塞进它的孔洞：孔环按间距内缩后计算 IFP，候选件旋转固定 0°，必须完全在孔内且与同孔兄弟件满足间距。孔内件通过 `parentPlacementId` 与 `holePath` 记录父子关系，终态校验时会跳过父子间的重叠检查。嵌套深度上限 32，宿主顶点数 > 2048 或孔数 > 32 时跳过。

### 9.5 并行与确定性

多核只用于**候选计算**：已开板按"板 × 旋转角"拆成任务并行评估，每个 worker 返回局部最优；主线程用 §7.7 的固定比较器规约，提交（写板、生成板 ID）始终串行。线程数默认取硬件并发数；只有板数或旋转角数量足够多时才建线程池。

### 9.6 几何缓存

同一任务内，旋转后的轮廓、NFP、IFP 会被反复使用。缓存以几何身份为键（轮廓 ID + 毫度旋转角 [+ 间距]），16 分片 LRU，容量 8192。并发未命中时同键只有一个线程计算，其它线程等待结果。

---

## 10. 错误处理与可观测性

### 10.1 时间预算

`timeout_seconds` **不是**硬截止。本模块没有取消令牌，进程级超时由父进程负责。它只用来派生：

| 阶段 | 预算 | 夹取 |
| --- | --- | --- |
| 回填循环 | 剩余时间 < 20% 时停止 | — |
| 顺序变体搜索 | 超时 × 10% | 10 ~ 60 秒 |
| 稠密重试 | 超时 × 5% | 30 ~ 180 秒 |
| 吸收重排 | 超时 × 2% | 10 ~ 60 秒 |
| 板材组合筛选 | 超时 × 5% | 15 ~ 90 秒 |
| 尾板重排 | 固定 8 秒 | — |

### 10.2 错误分类

| 场景 | 分类 | 对外表现 |
| --- | --- | --- |
| 制令预检失败（刀具超限 / 放不下） | 业务 | 该制令进 `failedMorders`，任务继续 |
| 制令无法完整放置 | 业务 | `PLACEMENT_INCOMPLETE`，任务 FAILED |
| 自动触发利用率不达标 | 系统 | `PLACEMENT_GEOMETRY_INVALID` |
| 手动触发利用率不达标 | 非失败 | 不检查 |
| `.ctr` 缺失 / 损坏 | 系统 | `CONTOUR_REFERENCE_LOAD_FAILED` |
| 板材规格非法 / 轮廓尺寸缺失 | 系统 | `ORDER_PRECHECK_FAILED` |
| 几何校验失败 | 系统 | `PLACEMENT_GEOMETRY_INVALID` |
| 未捕获异常 | 系统 | `NESTING_UNHANDLED_EXCEPTION` |

### 10.3 关键日志

日志为 JSON 行，写入 `logs/nesting.log`（logger `nesting`）。排查问题时最常用的事件：

| 阶段 | 事件 | 看什么 |
| --- | --- | --- |
| 任务 | `nesting_task_received` / `nesting_complete` | 任务进出、状态、板数 |
| 快路径 | `placement_pair_tile_path_used` / `placement_svgnest_path_used` / `placement_pair_tile_seed_path_used` | 走了哪条快路径 |
| 快路径 | `placement_pair_tile_path_skipped` / `placement_svgnest_plan_rejected` | 为什么没走快路径（`reason` 字段） |
| 主循环 | `placement_heuristic_path_started` / `placement_heuristic_path_completed` | 主循环进出 |
| 主循环 | `sheet_created` | 每次开板的规格与决策依据 |
| 主循环 | `part_placed` / `placement_no_candidate` | 每件落在哪 / 为什么放不下（含各阶段拒绝计数） |
| 主循环 | `placement_candidate_search_profile` | 单件搜索的详细画像（各阶段耗时、候选数） |
| 尾板 | `tail_sheet_spec_optimization_evaluated` / `tail_sheet_spec_downsized` | 每个候选规格的取舍 |
| 组合 | `placement_sheet_combo_optimizer_*` | 是否尝试了更小组合、是否替换 |
| 回填 | `refill_round_completed` / `refill_no_progress` / `refill_incomplete` | 回填轮次与终止原因 |
| 切料 | `tail_sheet_trimming_applied` / `tail_sheet_trimming_skipped` | 切料结果与原因 |

---

## 11. 测试

`test/nesting/` 下的测试按策略分组：

| 可执行 | CTest 名 | 覆盖 |
| --- | --- | --- |
| `test_nesting` | `nesting_tests` | BLF 主循环（L/U 形口袋、互锁、单板装下）、占用栅格、重叠守卫、混合种子、组合最小废料、新板偏好、尾板换板、首件位置 |
| `test_nesting_svgnest_gate` | `nesting_svgnest_gate_tests` | SVGNest 准入门槛 |
| `test_wide_top_seed` | `nesting_wide_top_seed` | 空板首件宽边朝下、不同边距下的位置 |
| `test_combo_screen` | `nesting_combo_screen_tests` | 板材组合 Screen → Full |
| `test_tail_trimming` | `nesting_tail_trimming_tests` | 尾料切料单元规则 |
| `test_tail_trim_aware` | `nesting_tail_trim_aware_tests` | 切料感知的包络取整 |
| `test_tail_trim_early_path` | `nesting_tail_trim_early_path_tests` | 快路径采纳后的尾板优化 |
| `test_tail_trim_strip` | `nesting_tail_trim_strip_tests` | 货架重排、超宽件、行宽自适应 |
| `test_nesting_partial` | `nesting_partial_tests` | 部分制令失败后的回填 |
| `test_nesting_contour2_full` | `nesting_contour2_full_tests` | 利用率阈值守卫 |

---


## 附录 A. 函数索引

| 主题 | 函数 | 文件 |
| --- | --- | --- |
| 进程入口 | `main` / `run_single_task` / `run_persistent_loop` / `parse_input` | `nesting_worker_process_main.cpp` |
| 任务编排 | `run_nesting_worker_impl` | `nesting_worker_main.cpp` |
| 上下文 | `build_task_context` / `expand_part_instances` / `enumerate_rotations` | `domain/task_context_builder.cpp` |
| 轮廓加载 | `load_contour_reference` / `estimate_symmetry_fold` | `geometry/contour_reference_loader.cpp` |
| 轮廓规范化 | `preprocess_contour_with_svgnest` | `common/core/svgnest_preprocessor.cpp` |
| 环过滤 | `filter_nesting_rings` | `geometry/nesting_ring_filter.cpp` |
| 预检 | `precheck_order` | `business/order_precheck.cpp` |
| 最小板数 | `estimate_order_min_sheet_count` / `max_placements_on_sheet` | `business/min_sheet_estimator.cpp` |
| 尾料切料 | `apply_tail_sheet_trimming` | `business/tail_sheet_trimmer.cpp` |
| NFP 缓存 | `NfpCacheManager::get_or_create_clearance_nfp` / `get_or_create_sheet_ifp` / `get_or_create_hole_ifp` / `get_or_create_preprocessed_contour` | `geometry/nfp_cache_manager.cpp` |
| NFP 计算 | `svgnest::no_fit_polygon` / `no_fit_polygon_rectangle` / `offset_shape` | `3rd/SVGNest/svgnest_geometry.cpp` |
| 候选枚举 | `LibNest2dEngine::enumerate_sheet_candidates` / `enumerate_hole_candidates` | `solver/libnest2d_engine.cpp` |
| 候选锚点 | `allowed_region_candidate_points` / `append_reflex_pocket_anchors` / `fallback_sheet_candidates` / `merge_sheet_candidates_preserving_row_fill` | `solver/libnest2d_engine.cpp` |
| 引擎入口 | `place_parts` / `place_parts_heuristic` | `solver/placement_engine.cpp` |
| Pair Tile | `try_place_with_pair_tiles` / `compute_pair_tile_candidates` / `find_min_pair_offset` | `solver/placement_engine.cpp` |
| SVGNest 路径 | `try_place_with_svgnest` / `can_try_svgnest_core` | `solver/placement_engine.cpp` |
| 混合种子 | `try_seed_mixed_pair_tiles` | `solver/placement_engine.cpp` |
| 配对互锁 | `bind_interlock_pairs` / `find_interlock_pose_on_sheet` | `solver/placement_engine.cpp` |
| 已有板搜索 | `best_existing_candidate_parallel` / `best_existing_candidate_for_rotation` / `best_existing_dense_free_space_retry` | `solver/placement_engine.cpp` |
| 新板搜索 | `best_new_sheet_candidate_parallel` / `best_new_sheet_candidate_on_spec` / `nudge_empty_sheet_seed_for_follow_up` | `solver/placement_engine.cpp` |
| 比较器 | `better_existing_candidate` / `better_new_sheet_candidate` / `better_plan` | `solver/placement_engine.cpp` / `repair/refill_coordinator.cpp` |
| 合法性 | `legal_on_sheet` / `plan_geometry_valid` / `placement_plan_geometry_valid` | `solver/placement_engine.cpp` |
| 几何判定 | `placements_overlap_geometry` / `placements_satisfy_min_gap` / `placement_contour_inside_bounds` / `placement_fits_host_hole` | `constraint/placement_geometry.cpp` |
| 尾板 | `optimize_tail_sheet_spec_for_utilization` / `try_replan_tail_on_spec` / `plan_satisfies_tail_sheet_utilization` / `highest_tail_layout_utilization_size_types` | `solver/placement_engine.cpp` |
| 后处理 | `gap_safe_tighten_sheet` / `reseat_sheet_parts_denser` / `consolidate_later_parts_to_earlier_sheets` / `merge_sparse_sheets_by_replan` / `continue_fill_unplaced_after_tighten` / `try_absorb_instance_into_underfilled_sheets` | `solver/placement_engine.cpp` |
| 板材组合 | `try_place_with_min_waste_sheet_combination` / `enumerate_sheet_combination_budgets` / `budget_allows_new_sheet` | `solver/placement_engine.cpp` |
| 回填 | `refill_remaining_parts` / `place_best_variant` / `build_instance_order_variants` / `sort_refill_candidates` / `keep_only_orders` | `repair/refill_coordinator.cpp` |
| 顺序变体 | `build_sa_order_variants` | `solver/sa_orchestrator.cpp` |
| 孔洞嵌套 | `place_into_holes` | `constraint/hole_nesting_engine.cpp` |
| 占用栅格 | `build_occupancy_grid` / `collides_aabb` / `collides_loops` | `solver/pixel_rasterizer.cpp` |
| 输出 | `serialize_nesting_plan_wrapper_json` / `serialize_business_result_json` | `nesting_worker_process_main.cpp` / `common/core/business_result_json.cpp` |

## 附录 B. 关键常量

| 常量 | 值 | 含义 |
| --- | --- | --- |
| `kGeometryTolerance` | 1e-3 mm | 相交 / 间距判定容差 |
| `kEpsilon` | 1e-9 | 数值比较 |
| Q3 量化 | 0.001 mm | NFP 缓存预处理时的坐标量化 |
| 占用栅格 | 2 mm | 粗筛格子尺寸 |
| `kEnvelopeNearEqualRatio` | 0.05 | 包络面积近等阈值 |
| `maxToolMerge` | 24 | 板上刀具数上限 |
| `maxCandidatesPerSheet` | 4096 | 每板每旋转候选上限 |
| `maxRefillIterations` | 10 | 回填轮次上限 |
| `maxNfpCacheEntries` | 8192 | 缓存条目上限 |
| `rotationAngleStep` | 90 | 旋转步长（度） |
| `kMaxSvgNestInstanceCount` / `kMaxSvgNestVertexBudget` | 256 / 65536 | SVGNest 准入 |
| `kMaxPairTileContourVertices` | 8192 | Pair Tile 轮廓顶点上限 |
| Pair Tile 二分次数 | 36 | 最小间距搜索 |
| `kMaxExactCandidateContourVertices` | 256 | 超过则跳过精确 NFP 法 |
| `kMaxFallbackGridPoints` | 1024 | 笛卡尔网格上限 |
| `kMaxDensePoints` / `kMaxPhaseBPoints` / `kMaxLegalChecks` | 4096 / 2048 / 2500 | 稠密重试规模 |
| `kTailReplanBudgetMs` | 8000 | 尾板重排预算 |
| `kConsolidateBudgetMs` / `kSparseDenseBudgetMs` | 15000 / 8000 | 后处理预算 |
| `kMaxComboScreenEvaluations` | 5 | 板材组合尝试数 |
| `kMaxTailReplanAttempts` / `kMaxAbsorbReplanAttempts` / `kMaxMergeReplanAttemptsPerRound` | 1 / 2 / 4 | 各重排次数上限 |
| 压紧步长 / 轮数 | 0.5 mm / 10 | `gap_safe_tighten_sheet` |
| `kTrimmingEpsilon` | 1e-6 | 尾料切料容差 |

## 附录 C. 完整日志事件清单

| 阶段 | 事件 |
| --- | --- |
| 进程 | `nesting_worker_starting` `nesting_worker_finished` `nesting_worker_input_open_failed` `nesting_worker_input_parse_failed` `nesting_worker_process_exception` |
| 编排 | `nesting_task_received` `nesting_complete` `nfp_cache_inflight_summary` `contour_refs_load_failed` `order_precheck_failed` `placement_plan_validation_failed` `nesting_unhandled_exception` `part_instances_expanded` |
| 预处理 | `task_context_built` `contour_ref_loaded` `contour_refs_loaded` `order_precheck_completed` `contour_ref_missing` `contour_cache_missing` `sheet_spec_missing` `sheet_spec_invalid` `order_contour_missing` `contour_preprocess_failed` `min_sheet_estimate_zero` `min_sheet_estimated` |
| 回填 | `refill_round_completed` `refill_variant_selection_completed` `refill_variant_search_cutoff` `refill_no_progress` `refill_incomplete` `refill_variant_timing` `strategy_timing_summary` |
| 快路径 | `placement_pair_tile_path_entered` `placement_pair_tile_path_skipped` `placement_pair_tile_path_used` `placement_pair_tile_path_rejected` `placement_pair_tile_compute_failed` `placement_pair_tile_preferred_over_svgnest` `placement_pair_tile_seed_path_entered` `placement_pair_tile_seed_path_skipped` `placement_pair_tile_seed_path_used` `placement_pair_tile_seed_path_rejected` `placement_svgnest_skipped` `placement_svgnest_path_started` `placement_svgnest_path_evaluated` `placement_svgnest_path_used` `placement_svgnest_plan_rejected` |
| 主循环 | `placement_heuristic_path_started` `placement_heuristic_path_completed` `placement_parallel_pool_created` `placement_interlock_pairs_bound` `placement_interlock_pair_placed` `sheet_created` `part_placed` `placement_candidate_search_profile` `new_sheet_spec_selection_evaluated` `placement_no_candidate` `placement_opened_under_threshold_sheet` |
| 后处理 | `placement_sparse_sheets_merged` `tail_sheet_spec_optimization_evaluated` `tail_sheet_spec_downsized` `tail_sheet_spec_rematerialize_aborted` |
| 组合 | `placement_sheet_combo_optimizer_started` `placement_sheet_combo_optimizer_budget_cutoff` `placement_sheet_combo_optimizer_evaluated` `placement_sheet_combo_optimizer_used` `placement_sheet_combo_optimizer_completed` `placement_sheet_combo_optimizer_skipped` |
| 切料 | `tail_sheet_trimming_applied` `tail_sheet_trimming_skipped` |
| 孔 | `hole_depth_limit_exceeded` `hole_nesting_skipped_complex_host` `hole_bounds_rejected` `hole_part_placed` |
| 缓存 | `nfp_cache_hit` `nfp_cache_miss` `nfp_contour_geometry_hit` `nfp_contour_geometry_miss` `nfp_polygon_hit` `nfp_polygon_miss` `nfp_clearance_polygon_hit` `nfp_clearance_polygon_miss` `ifp_sheet_hit` `ifp_sheet_miss` `ifp_hole_hit` `ifp_hole_miss` `nfp_solve_context_hit` `nfp_solve_context_miss` `nfp_inflight_dimension_wait` `nfp_inflight_contour_wait` `nfp_inflight_polygon_wait` |
| 调试埋点 | `DEBUG_BUDGET_START` `DEBUG_BUDGET_LOOP` `DEBUG_BUDGET_VIOLATED_EXISTING` `DEBUG_BUDGET_NEW` `DEBUG_BUDGET_NEW_UNDER` |

---

本文档为套料算法模块的设计基线。若后续修改放置比较器、尾板策略、快路径守卫或输入协议，应同步修订对应章节与附录。
