# CNC 套料算法系统 — 结果投射模块详细设计

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 细化结果投射模块的进程职责、内部组件、数据流、结果组装、SVG/DXF 生成、自验证与错误处理方案 |
| 适用对象 | 架构师、后端开发、算法开发、测试 |
| 版本 | V1.0 |
| 更新日期 | 2026-06-04 |
| 本次补充 | V3.0 架构升级：从 nesting 模块剥离结果组装、SVG/DXF 生成、自验证职责至独立的 `projection_worker` 进程 |
| 上游依据 | `system_design.md`（§5A）、`nesting_design.md`（§11–§12）、`prd.md`、`api.md` |

---

## 2. 模块定位与设计目标

结果投射模块以独立 OS 进程运行，是套料算法与最终交付物之间的**展示层进程**。它接收套料算法输出的 `PlacementPlan`（放置坐标 + 板材元数据 + 统计摘要），执行结果组装（编号、坐标换算、利用率计算）、板材正/反面 SVG 预览生成、DXF 工程图导出与结果自验证，产出完整的 `BusinessResult` + 板材结果文件 manifest。

本模块负责：

1. 从 `PlacementPlan` 组装完整的 `BusinessResult`：编号分配（`sheetNo` / `sortNumber` / `processingSequence`）、正反面坐标换算（P/Q 点规则）、整体与板级利用率计算（`utilization` / `packageUtilizationRate`）、`contours[]` 组装、`unplacedParts[]` 组装、`failureDetails` 聚合。
2. 为每张板材生成正/反面 SVG 预览（`previewSvg`）：零件轮廓 + 序号标签 + 板材边框。
3. 为每张板材导出正/反面 DXF 工程图：`BOARD` / `PART` / `HOLE` 图层结构。
4. 对组装结果执行自验证：几何合法性、编号唯一性、间距达标、刀具约束、`minSheetCount` 守约、尾板规则、反面坐标可复算等。
5. 输出 `sheetArtifactManifest[]`，由 HTTP 主控消费后上传文件并回填 `fileKey`。

本模块不负责：

1. 排样优化算法、余料回填、硬约束校验、`minSheetCount` 估算——这些由 nesting 模块承担。
2. DXF 资源访问安全校验——由 HTTP 主控承担。
3. 对外 API 响应组装与文件上传——由 HTTP 主控承担。
4. 结果编辑插件的前端渲染——由浏览器端模块承担。
5. `sheetNo` 原子发号——由主控或任务上下文内的原子生成器承担。

设计原则：

1. **算法与展示解耦**：nesting worker 只输出纯坐标数据（`PlacementPlan`），不关心编号规则、SVG 渲染或 DXF 格式。
2. **CPU 密集独立**：SVG 路径计算、DXF 实体生成、坐标变换为 CPU 密集操作，独立进程不影响 `http_server` 的 I/O 响应能力。
3. **故障隔离**：SVG/DXF 生成崩溃只影响当前任务展示，nesting 的 `PlacementPlan` 已算好可重试。
4. **可独立扩缩容**：`projectionWorkerCount` 独立配置，不与 contour/nesting 共用进程池。

### 2.1 与 HTTP 主控的边界

HTTP 主控对投射模块只可见 `ProjectionTaskPayload` 输入与 `BusinessResult` + `sheetArtifactManifest[]` / `error` 输出，不可见以下对象或实现细节：

1. SVG 路径生成、DXF 实体编码、坐标换算的具体算法。
2. 结果自验证的逐项校验逻辑。
3. `TaskContext`、`OrderContext` 等运行期上下文对象的内部结构。

实现基线：`projection_worker.exe` 必须作为 HTTP 主控启动的常驻进程池成员运行，由主控按配置数量预先拉起，并按 `0..count-1` 分配固定 `workerId`。主控只负责构造 `ProjectionTaskPayload`、把任务派发到指定 `workerId`、读取结果并更新任务状态，不得以内联库调用替代该边界。单个投射任务完成后 worker 返回空闲态，不退出进程。

### 2.2 与 nesting 模块的职责边界

| 职责 | nesting 模块 | 投射模块 |
| --- | --- | --- |
| 排样优化算法 | ✅ | — |
| 余料回填 | ✅ | — |
| 硬约束校验 | ✅ | — |
| `minSheetCount` 估算 | ✅ | — |
| `PlacementPlan` 输出 | ✅ | — |
| 结果编号（`sheetNo` / `sortNumber` / `processingSequence`） | — | ✅ |
| 正反面坐标换算（P/Q 点规则） | — | ✅ |
| 利用率计算 | — | ✅ |
| `contours[]` 组装 | — | ✅ |
| `unplacedParts[]` 组装 | — | ✅ |
| SVG 预览生成 | — | ✅ |
| DXF 工程图导出 | — | ✅ |
| 结果自验证 | — | ✅ |

---

## 3. 进程内架构设计

### 3.1 组件划分

```mermaid
flowchart TD
    Main[ProjectionWorkerMain\n消息循环]
    Loader[TaskContextLoader\n构建组装上下文]
    Assembler[ResultAssembler\n结果组装\n编号/坐标换算/利用率/contours]
    SvgRenderer[SheetSvgRenderer\n板材正/反面 SVG 预览生成]
    DxfExporter[SheetDxfExporter\n板材正/反面 DXF 工程图导出]
    Validator[ResultValidator\n结果自验证]
    Serializer[ResultSerializer\nJSON 序列化]
    IPC[IpcReporter\nresult/error/cancelled]

    Main --> Loader --> Assembler --> SvgRenderer --> DxfExporter --> Validator --> Serializer --> IPC
```

### 3.2 执行阶段

| 阶段 | 说明 | 对外状态 |
| --- | --- | --- |
| `assembling` | 结果组装：编号分配、坐标换算、利用率计算、`contours[]` / `unplacedParts[]` 组装 | `RUNNING` |
| `rendering` | SVG 预览生成 + DXF 工程图导出 | `RUNNING` |
| `validating` | 结果自验证 | `RUNNING` |
| `serializing` | JSON 序列化 + manifest 输出 | `RUNNING` |

### 3.3 进程生命周期规则

1. `projection_worker` 为常驻进程；服务启动时由 HTTP 主控统一拉起，不按任务临时创建。
2. 每个 `projection_worker` 在所属类型内拥有固定 `workerId`，从 `0` 递增分配；任务、取消、心跳、异常归因都通过 `(workerType=projection, workerId)` 绑定。
3. 单个 worker 在任一时刻只处理一个 task version；任务完成、失败或取消后只回到 `idle`，不得因为业务终态而退出进程。
4. 进程退出只允许由三类原因触发：收到主控 `shutdown`、HTTP 启动阶段清理旧代 worker、健康检查/超时判定后的强制回收与拉起替代实例。
5. worker 若因异常被重启，新进程必须继承原 `workerId` 槽位；主控必须丢弃旧进程的迟到回包。

### 3.4 业务抽象与可替换分层

投射模块采用"上层稳定业务语义，下层可替换渲染/导出能力"的分层原则：

| 层级 | 模块组 | 主要职责 | 允许替换的内容 | 不允许越界的内容 |
| --- | --- | --- | --- | --- |
| L1 | `Worker Orchestrator` | 任务接收、阶段推进、取消、超时、IPC、日志 | 进程模型、消息协议实现 | 直接决定编号或坐标规则 |
| L2 | `Result Assembly` | 编号分配、坐标换算、利用率计算、`contours[]` / `unplacedParts[]` 组装 | 编号策略、利用率口径 | 直接生成 SVG/DXF |
| L3 | `Artifact Rendering` | SVG 路径生成、DXF 实体编码、文件写入 | SVG 样式、DXF 图层结构 | 直接修改组装结果字段 |
| L4 | `Result Validation` | 几何/业务不变量校验 | 校验项增减、断言策略 | 直接修复校验失败 |
| L5 | `Serialization` | JSON 序列化、manifest 输出 | 序列化库选择 | 改变 `BusinessResult` 契约 |

依赖方向必须保持单向：

```text
Worker Orchestrator
  -> Result Assembly
  -> Artifact Rendering
  -> Result Validation
  -> Serialization
  -> BusinessResult + sheetArtifactManifest[] (输出)
```

实现要求：

1. `Result Assembly` 不得依赖 SVG/DXF 渲染库。
2. `Artifact Rendering` 不得反向修改组装后的 `BusinessResult` 字段。
3. `Result Validation` 不得修复校验失败，只记录与断言。
4. 各层只通过 `TaskContext` / `BusinessResult` / `SheetResult` 等域模型传递数据，不通过全局变量耦合。

### 3.5 源代码目录结构

```text
src/projection/
├── CMakeLists.txt
├── projection_worker_main.h/.cpp          ← L1 Worker Orchestrator（对外入口）
├── projection_worker_process_main.cpp     ← L1 进程入口
├── domain/                                ← 投射模块域模型
│   └── projection_context.h               ← 投射运行上下文
├── assembly/                              ← L2 Result Assembly
│   ├── result_assembler.h/.cpp            ← 编号/坐标换算/利用率/contours 组装
│   ├── sheet_number_allocator.h/.cpp      ← sheetNo 分配
│   ├── coordinate_transformer.h/.cpp      ← 正反面坐标换算
│   └── utilization_calculator.h/.cpp      ← 利用率计算
├── rendering/                             ← L3 Artifact Rendering
│   ├── sheet_svg_renderer.h/.cpp          ← 板材正/反面 SVG 预览生成
│   ├── sheet_dxf_exporter.h/.cpp          ← 板材正/反面 DXF 工程图导出
│   └── sheet_artifact_export.h/.cpp       ← 文件导出编排与 manifest 生成
├── validation/                            ← L4 Result Validation
│   └── result_validator.h/.cpp            ← 结果自验证
└── serialization/                         ← L5 Serialization
    └── result_serializer.h/.cpp           ← JSON 序列化
```

目录与 include 规则：

1. L1 `projection_worker_main.*` 留在根目录以保持进程级入口路径稳定。
2. 各层目录只存放该层的实现文件；CMake 以 `${CMAKE_CURRENT_SOURCE_DIR}`（= `src/projection/`）为 include 根。
3. 对 `src/common/`、`src/3rd/` 的引用从各子目录向上两级：`#include "../../common/logging.h"`。
4. `src/projection/` 不得 include `src/nesting/` 或 `src/contour/` 下的实现头；凡跨模块共享的 `.ctr` 读取、语义 primitive 解码与 ring hydration 能力，统一归属 `src/common/core/**`。
5. `src/projection/` 不得 include `src/nesting/domain/nesting_model.h`；投射模块的域模型（`ProjectionContext` 等）应定义在 `src/projection/domain/` 下，通过 IPC 载荷反序列化或 `src/common/core/` 共享类型获取数据。

---

## 4. 输入输出与数据建模

### 4.1 输入载荷

投射模块通过 IPC 接收主控下发的任务消息：

```json
{
  "type": "task",
  "taskId": "NEST-001",
  "requestHash": "...",
  "payload": {
    "placementPlan": {
      "sheets": [
        {
          "sheetId": "SHEET-001",
          "sizeType": "s1",
          "spec": { "length": 2440, "width": 1220, "height": 18, "materialCode": "STEEL" },
          "placements": [
            {
              "morderNo": "PO-001",
              "contour_id": "CTR-001",
              "x": 100.5,
              "y": 200.3,
              "rotationDeg": 90.0,
              "placedInsideHole": false,
              "parentPlacementId": null
            }
          ],
          "pbTotalToolList": ["T1", "T2"]
        }
      ],
      "unplacedInstances": [
        { "instanceId": "INST-003", "morderNo": "PO-002", "contour_id": "CTR-002" }
      ]
    },
    "taskContext": {
      "taskId": "NEST-001",
      "requestHash": "...",
      "triggerType": "1",
      "partGap": 5.0,
      "minUtilizationRate": 0.3,
      "orderContexts": [
        {
          "morderNo": "PO-001",
          "quantity": 10,
          "contour_id": "CTR-001",
          "marginX": 2.0,
          "marginY": 2.0,
          "pbToolList": [{"toolNo": "T1"}, {"toolNo": "T2"}]
        }
      ],
      "sheetSpecs": [
        { "sizeType": "s1", "length": 2440, "width": 1220, "height": 18, "materialCode": "STEEL", "utilization": 0.3 }
      ],
      "contourRefs": ["CTR-001", "CTR-002"]
    },
    "failureDetails": {
      "PO-009": { "errorId": "DXF_PARSE_FAILED", "message": "..." }
    }
  }
}
```

### 4.2 运行时上下文

| 对象 | 关键字段 | 说明 |
| --- | --- | --- |
| `ProjectionContext` | `taskId`、`requestHash`、`triggerType`、`partGap`、`minUtilizationRate`、`cancelToken` | 单任务投射上下文 |
| `OrderProjection` | `morderNo`、`quantity`、`contour_id`、`marginX` / `marginY`、`pbToolList` | 单制令投射上下文 |
| `SheetProjection` | `sheetId`、`spec`、`placements[]`、`pbTotalToolList` | 单板投射上下文 |
| `ContourRecord` | `contourId`、`geometry`（`CompactContourRecord`）、`boundingBox` | 轮廓几何记录 |

### 4.3 输出

| 方向 | 数据 | 说明 |
| --- | --- | --- |
| 输出 | `BusinessResult` | 完整业务结果：`sheets[]`（含 `sheetNo`、`parts`、利用率）、`contours[]`、`unplacedParts[]`、`failureDetails` |
| 输出 | `sheetArtifactManifest[]` | 本地导出文件清单：每张板 4 个文件（`front.svg`、`back.svg`、`front.dxf`、`back.dxf`） |

### 4.4 推荐结构体

```cpp
// 投射运行上下文（从 IPC payload 反序列化构建）
struct ProjectionContext {
    std::string taskId;
    std::string requestHash;
    std::string triggerType;        // "1" = auto, "2" = manual
    double partGap;
    double minUtilizationRate;
    std::vector<OrderProjection> orderContexts;
    std::vector<SheetSpec> sheetSpecs;
    std::unordered_map<std::string, ContourRecord> contourRecords;  // contour_id -> record
    std::unordered_map<std::string, FailureDetail> failureDetails;   // morderNo -> detail
    CancelToken cancelToken;
};

struct OrderProjection {
    std::string morderNo;
    int quantity;
    std::string contour_id;
    double marginX;
    double marginY;
    std::vector<ToolDTO> pbToolList;
};

// 板材结果文件清单条目
struct SheetArtifactManifest {
    std::string sheetNo;
    std::string frontSvgPath;
    std::string backSvgPath;
    std::string frontDxfPath;
    std::string backDxfPath;
};
```

---

## 5. 结果组装详细设计

### 5.1 `sheetNo` 分配

1. `result.sheets[].sheetId` 直接回传请求中的板材标识，不在投射阶段重新生成。
2. 首次有零件提交到某块实际输出板时才申请 `sheetNo`。
3. `sheetNo` 格式：`PB{yyMMdd}{ns当日时间戳}`，其中 `ns` 为当日纳秒级时间戳。
4. `sheetNo` 由主控或任务上下文内的原子生成器发号，不能在并发子流程中各自本地累加；同一任务内必须保证生成时间不重复。

### 5.2 正反面坐标

正反面统一以板材左下角为全局坐标原点。单零件未旋转时原始外接矩形左下角记为 `Q`；将 `Q` 向左平移 `marginX`、向下平移 `marginY` 后得到余量参考点 `P`。对外结果中：`front.x/front.y` 输出 `P` 点坐标，`back.x/back.y` 输出镜像后的 `Q` 点坐标。

正面直接使用板材左下角坐标系，反面按规则计算：

$$
back.x = Q_x
$$

$$
back.y = sheet.width - Q_y
$$

$$
back.rotation = -front.rotation
$$

补充说明：

1. `front.rotation` / `back.rotation` 均表示零件绕对应参考点的姿态角，结果角度范围固定为 `[-180°, 180°]`。
2. `h_{rotated}` 仍可用于派生旋转后 AABB、边界校验和画布显示，但不再参与 `back.y` 的正式输出公式。
3. 轮廓局部坐标应与 `contour_design.md` 保持一致，即以原始外接矩形左下角作为局部原点存储与复原。

> **验证案例**：
>
> - 正面 `rotation = 0°` → 反面 `rotation = 0°`
> - 正面 `rotation = 90°` → 反面 `rotation = -90°`
> - 正面 `rotation = 45°` → 反面 `rotation = -45°`

### 5.3 `sortNumber`

按制令聚合后，依照 `result.sheets[]` 输出顺序（等价于 `sheetNo` 生成顺序）遍历每块板上的该制令零件，连续编号从 1 开始。

### 5.4 `processingSequence`

每张板按正面包围盒自下向上分行、行内从左向右扫描。制令按首次出现的位置分组，组内保持扫描顺序，按组展开后从 1 到 N 连续编号。跨板实例号仍由 `sortNumber` 表示。

一期仅处理板面工件。未来若启用孔洞内嵌套，原规划将嵌套工件排在非嵌套工件之后，届时需确认该先后约束与制令连续性的优先级。

### 5.5 `contours[]` 组装

组装原则：

1. 对所有出现在 `sheets[].parts[]` 与 `unplacedParts[]` 中的 `contour_id` 去重。
2. 从同一份 `.ctr` canonical 语义数据组装 `ContourDefinition`：`boundingBox` 摘要来自 `CompactContourRecord`，`geometry` 由该 `.ctr` 直接投影为 `SemanticContourJson`。
3. 对外 `ContourDefinition.contourId` 由内部 `contour_id` 投影得到；`ContourDefinition.geometry` 采用嵌入式 `SemanticContourJson`，默认省略 `id`，由外层 `contourId` 提供唯一标识。
4. `ContourDefinition.boundingBox` 使用外轮廓 AABB 宽高。

投射模块通过 `src/common/core/contour_cache_reader.h` 按 `contour_id` 读取 `.ctr`，通过 `src/common/core/semantic_contour_utils.h` 解码语义 primitive 并投影为 JSON。投射模块不得直接依赖 `src/contour/` 下的实现头。

### 5.6 利用率

整体与板级利用率均以板材总面积为分母，不扣除留边。

利用率判定必须显式区分 `triggerType`：

1. `result.sheets[].utilization = 零件 area（投影面积）之和 / (sheet.length × sheet.width)`。
2. `result.sheets[].packageUtilizationRate = 零件 projectedArea（包围盒面积）之和 / (sheet.length × sheet.width)`。
3. 当 `triggerType = "1"`（自动触发）时，结果组装阶段会校验"除尾板外，每块板的 `utilization` 都必须大于等于该板材项的 `sheets[].utilization` 阈值"；若存在非尾板低于阈值，则返回业务性 `FAILED`。尾板识别仅依赖结果顺序中的末尾唯一板，且尾板 `sizeType` 必须属于所有兼容板材类型中对当前尾板布局 `utilization` 最高的类型；实现不得通过"最低单板利用率重排"或其它临时逃逸规则改变这一判定。
4. 当 `triggerType = "2"`（手动触发）时，仍需计算并返回板级 `utilization`、`packageUtilizationRate`，但**不**以 `sheets[].utilization` 作为失败判定条件。
5. 手动触发仅豁免利用率目标，不豁免尺寸、边距、间距、刀具和 `minSheetCount` 等其它硬约束。

### 5.7 `BusinessResult` 根对象字段落地

结果组装器必须显式产出以下 API 必填字段；其中 `result.sheets[].panelFrontSvgFileKey` / `panelBackSvgFileKey` / `panelFrontDxfFileKey` / `panelBackDxfFileKey` 由 HTTP 主控基于 `sheetArtifactManifest` 上传完成后回填到每块板中，投射模块只负责组装字段与顺序，不直接承担文件上传职责：

1. `result.taskId`：取当前任务 `taskId`。
2. `result.nestingDuration`：从套料 worker 开始处理该任务到投射组装完成的耗时，单位秒。
3. `result.coordinateOrigin`：固定为 `bottom-left`。
4. `result.totalPartsInput`：过滤 `quantity=0` 后的有效输入实例总数。
5. `result.placedPartCount`：所有 `sheets[].parts[]` 实例数量总和。
6. `result.unplacedPartCount`：所有 `unplacedParts[].quantity` 之和。
7. `result.successfulMorders` / `result.failedMorders`：由完整成板判定与回填终态共同决定。
8. `result.failureDetails`：键为 `morderNo`，值为 `{ errorId, message }`。
9. `result.contours` / `result.unplacedParts` / `result.sheets`：均为必填；无数据时返回空数组或空对象，不得省略。
10. 结果编辑插件若需板材正反面预览 SVG，必须基于 `result.contours[] + result.sheets[].parts[]` 在本地临时生成；该预览不属于对外 API 返回字段。
11. `result.sheets[].panelFrontSvgFileKey` / `panelBackSvgFileKey` / `panelFrontDxfFileKey` / `panelBackDxfFileKey`：由 HTTP 主控在消费 `sheetArtifactManifest`、调用文件上传接口成功后回填；worker 输出阶段必须保证本地文件已存在，但不得自行伪造 key。
12. `sheetArtifactExport` 产生的本地结果文件保留策略由顶层全局配置 `debugMode` 控制：`true` 时保留本地 `svg/dxf` 文件，`false` 时由 HTTP 主控在任务成功持久化终态结果后统一删除，worker 不直接负责清理。

### 5.8 `result.sheets[]` 与 `result.sheets[].parts[]` 字段落地

对外 `sheets[]` 字段必须逐项映射到 API 契约：

1. `result.sheets[].sheetId`：原样回传请求中的 `sheets[].sheetId`。
2. `result.sheets[].sheetNo`：`PB{yyMMdd}{ns当日时间戳}`。
3. `result.sheets[].panelFrontSvgFileKey` / `panelBackSvgFileKey` / `panelFrontDxfFileKey` / `panelBackDxfFileKey`：对应 `sheetArtifactExport` 产生的四个本地文件，经 HTTP 主控调用文件上传接口成功后回填的文件 key。
4. `result.sheets[].sizeType`、`materialCode`、`length`、`width`、`height`：直接取自被选中的 `SheetSpec` 与请求板材配置。
5. `result.sheets[].utilization` / `packageUtilizationRate`：按单板口径计算。
6. `result.sheets[].partCount`：等于该板 `parts[]` 的实例数。
7. `result.sheets[].pbTotalToolList`：板内零件按 `toolNo` 去重后的总刀具清单。
8. `result.sheets[].orderResults[]`：按 `morderNo` 聚合的单板数量与面积汇总。

对外 `result.sheets[].parts[]` 字段必须逐项映射到 API 契约：

1. `morderNo`：零件所属制令号。
2. `sortNumber`：按 `sheetNo` 生成时间升序跨板连续编号。
3. `processingSequence`：按本板制令首次出现顺序成组连续编号，`parts[]` 按该字段升序输出。
4. `area`：零件投影面积，使用原始 DXF 外轮廓面积，单位 mm²。
5. `projectedArea`：零件包围盒面积，使用原始 DXF 包围盒的长乘宽，单位 mm²。
6. `contourId`：结果内轮廓引用，对应 `result.contours[].contourId`。
7. `front` / `back`：均为必填布局对象，字段为 `x`、`y`、`rotation`；其中 `front.x/front.y` 表示 `P` 点坐标，`back.x/back.y` 表示镜像后的 `Q` 点坐标。

### 5.9 尾板规格优化与位置保持

算法不变量：**尾板就是求解阶段最后完成的一块板；其 `sizeType` 必须优先匹配所有兼容板材类型中对当前尾板布局 `utilization` 最高的那类**。

投射模块的尾板处理规则：

1. `PlacementPlan.sheets` 的末尾板即为 solver 确认的尾板，投射模块保持其顺序不变。
2. 结果组装按 `PlacementPlan.sheets` 原序输出 `result.sheets`，不做尾板重排。
3. 结果验证器以 `index + 1 == sheets.size()` 识别尾板；任何更早的板若低于对应板材的 `utilization` 阈值，或尾板 `sizeType` 不是所有兼容板材类型里对当前尾板布局 `utilization` 最高的类型，都必须直接报错。

---

## 6. SVG 预览生成详细设计

### 6.1 输出规格

每张板材生成两个 SVG 文件：

| 文件 | 内容 |
| --- | --- |
| `front.svg` | 正面预览：板材边框 + 零件轮廓 + 序号标签 |
| `back.svg` | 反面预览：板材边框 + 零件轮廓（镜像坐标） + 序号标签 |

### 6.2 SVG 结构

```xml
<svg xmlns="http://www.w3.org/2000/svg"
     width="{sheet.length}" height="{sheet.width}"
     viewBox="0 0 {sheet.length} {sheet.width}">
  <!-- 板材边框 -->
  <rect x="0" y="0" width="{sheet.length}" height="{sheet.width}"
        fill="none" stroke="#333" stroke-width="1"/>

  <!-- 零件轮廓组 -->
  <g class="parts">
    <!-- 每个零件 -->
    <g class="part" data-morder="{morderNo}" data-sort="{sortNumber}">
      <path d="{轮廓路径}" fill="#E8E8E8" stroke="#666" stroke-width="0.5"/>
      <!-- 孔洞（若有） -->
      <path d="{孔洞路径}" fill="white" stroke="#666" stroke-width="0.5"/>
      <!-- 序号标签 -->
      <text x="{cx}" y="{cy}" text-anchor="middle" dominant-baseline="central"
            font-size="10" fill="#333">{sortNumber}</text>
    </g>
  </g>
</svg>
```

### 6.3 坐标系

- SVG 坐标系原点在左上角，Y 轴向下。
- 业务坐标系原点在板材左下角，Y 轴向上。
- 生成 SVG 时需做 Y 轴翻转：`svgY = sheet.width - businessY`。

### 6.4 轮廓路径生成

投射模块通过 `src/common/core/semantic_contour_utils.h` 从 `.ctr` 解码语义 primitive，按以下规则生成 SVG `<path>` 的 `d` 属性：

| Primitive 类型 | SVG 路径命令 |
| --- | --- |
| `LINE` | `L x y` |
| `ARC` | `A rx ry x-rot large-arc sweep x y` |
| `CIRCLE` | 拆分为两段半圆弧 `A` |
| `POLYLINE` / `LWPOLYLINE` | 逐点 `L`，含 bulge 时转为 `A` |
| `SPLINE` | 按精度采样为折线 `L` |

### 6.5 序号标签位置

序号标签放置在零件旋转后 AABB 的中心点：

$$
labelX = (aabbMinX + aabbMaxX) / 2
$$

$$
labelY = sheet.width - (aabbMinY + aabbMaxY) / 2
$$

---

## 7. DXF 工程图导出详细设计

### 7.1 输出规格

每张板材生成两个 DXF 文件：

| 文件 | 内容 |
| --- | --- |
| `front.dxf` | 正面工程图：`BOARD` / `PART` / `HOLE` 图层 |
| `back.dxf` | 反面工程图：`BOARD` / `PART` / `HOLE` 图层（镜像坐标） |

### 7.2 DXF 图层结构

| 图层名 | 颜色 | 内容 |
| --- | --- | --- |
| `BOARD` | 白色 (7) | 板材外框矩形 |
| `PART` | 青色 (4) | 零件外轮廓 |
| `HOLE` | 红色 (1) | 零件内孔洞 |

### 7.3 DXF 实体类型

| 几何元素 | DXF 实体 |
| --- | --- |
| 直线段 | `LINE` |
| 圆弧 | `ARC` |
| 圆 | `CIRCLE` |
| 折线 | `LWPOLYLINE`（含 bulge） |

### 7.4 坐标系

DXF 使用与业务一致的 `bottom-left` 坐标系，不做 Y 轴翻转。反面 DXF 使用 §5.2 的镜像坐标公式。

### 7.5 文件导出与 manifest

1. 导出路径：`{taskArtifactDir}/{taskId}/{sheetNo}/`。
2. 每块板导出 4 个文件：`front.svg`、`back.svg`、`front.dxf`、`back.dxf`。
3. 导出完成后，投射模块通过 IPC 回传 `sheetArtifactManifest[]`，manifest 中不得内联文件内容，只回传路径与元数据。
4. `front.svg` / `back.svg` 的图形内容必须与结果编辑插件本地临时预览采用同一板、同一侧、同一编号规则；允许在文件版里增加元数据注释，但不得改变几何与编号语义。
5. `front.dxf` / `back.dxf` 需表达对应板材侧别的完整套料结果，坐标原点与 `front/back` 结构化字段保持同一 `bottom-left` 业务口径。

---

## 8. 结果自验证详细设计

### 8.1 验证项

| 验证项 | 方法 | 失败处理 |
| --- | --- | --- |
| 边界合法 | 所有 placement AABB 在可用区域内 | `error` 日志 + debug 断言 |
| 零件不重叠 | 逐对原始轮廓多边形相交检查 | `error` 日志 + debug 断言 |
| 间距达标 | 调试模式下最近点距离校验 | `error` 日志 |
| 板级刀具 ≤ 24 | `pbTotalToolList` 按 `toolNo` 去重计数 | `error` 日志 + 断言 |
| `sortNumber` 唯一 | 哈希集合去重 | `error` 日志 + 断言 |
| `processingSequence` 连续 | 排序后检查 `1..N` | `error` 日志 + 断言 |
| 结果文件 SVG 编号一致 | `front.svg` / `back.svg` 中的圆形序号必须与 `processingSequence` 一致，同一制令的加工号在本板内连续 | `error` 日志 + 断言 |
| 板材结果文件存在性 | 每块板在 worker 出口前都必须存在 `front.svg` / `back.svg` / `front.dxf` / `back.dxf` 四个本地文件，且 manifest 记录齐全 | `error` 日志 + 断言 |
| 失败制令无残留 | `failedMorders` 与板内零件交集为空 | `error` 日志 + 断言 |
| `minSheetCount` 守约 | 每制令实际占用板数 ≥ `minSheetCount` | `error` 日志 + 断言 |
| 尾板唯一性（auto-trigger） | 仅允许末尾这 1 块板低于阈值，其余任意板低于阈值都直接报错 | `error` 日志 + 断言 |
| 反面坐标可复算 | 对每个 placement 用 §5.2 公式独立计算 `back.*` 并与对外字段比对 | `error` 日志 + 断言 |
| `contours[]` 完整性 | `result.contours[]` 必须同时覆盖 `sheets[].parts[].contourId` 和 `unplacedParts[].contourId` 的所有引用 | `error` 日志 + 断言 |
| 利用率阈值（auto-trigger） | 非尾板 `utilization` ≥ 对应板材 `sheets[].utilization` 阈值 | 业务性 `FAILED` |

### 8.2 自验证边界

生产环境不因自验证失败中止进程，但必须：

1. 写入 `failureSummary` 或 `error` 日志。
2. 对外保持系统性失败/业务失败契约一致。
3. 测试环境关闭 `NDEBUG` 时直接断言失败，方便尽早暴露缺陷。

---

## 9. 取消、超时与错误处理

### 9.1 安全检查点

| 检查点 | 时机 |
| --- | --- |
| 结果组装前 | 进入 `assembling` 阶段前 |
| SVG 生成前 | 每张板开始生成 SVG 前 |
| DXF 导出前 | 每张板开始导出 DXF 前 |
| 自验证前 | 进入 `validating` 阶段前 |
| JSON 序列化前 | 进入 `serializing` 阶段前 |

### 9.2 取消协议

1. 收到 `cancel` 后立即回 `cancel_ack`。
2. 在最近安全点终止，不输出局部 `result`。
3. 释放任务级临时状态与已生成的中间文件。
4. 回复 `cancelled`。

### 9.3 错误分类

| 场景 | 分类 | 对外表现 |
| --- | --- | --- |
| 自动触发任务利用率不达标 | 业务错误 | `taskStatus=FAILED` 且返回业务结果 |
| 手动触发任务利用率不达标 | 非失败条件 | 继续返回满足其它硬约束的结果 |
| `.ctr` 缺失或损坏 | 系统错误 | `taskStatus=FAILED` 且不返回 `result` |
| SVG/DXF 生成异常 | 系统错误 | `taskStatus=FAILED` 且不返回 `result` |
| worker 编排期未处理异常 | 系统错误 | `taskStatus=FAILED`，`errorId=PROJECTION_UNHANDLED_EXCEPTION` |
| 超时 | 系统错误 | `taskStatus=FAILED` 且不返回 `result` |

---

## 10. IPC 协议

### 10.1 消息格式

投射模块使用与 nesting 模块统一的 worker IPC 逻辑协议：

```text
主控 → 投射进程 (stdin):
    {"type":"task","taskId":"...","requestHash":"...","payload":{...}}
    {"type":"cancel","taskId":"...","requestHash":"...","reason":"user_cancel|superseded|timeout|worker_crash"}
    {"type":"ping"}
    {"type":"shutdown"}

投射进程 → 主控 (stdout):
    {"type":"result","taskId":"...","status":"ok","data":{...}}
    {"type":"error","taskId":"...","status":"error","reason":"..."}
    {"type":"cancel_ack","taskId":"..."}
    {"type":"cancelled","taskId":"..."}
    {"type":"pong"}
```

### 10.2 result 消息载荷

```json
{
  "type": "result",
  "taskId": "NEST-001",
  "status": "ok",
  "data": {
    "businessResult": { "...": "完整 BusinessResult JSON" },
    "sheetArtifactManifest": [
      {
        "sheetNo": "PB260604001",
        "frontSvgPath": "/artifacts/NEST-001/PB260604001/front.svg",
        "backSvgPath": "/artifacts/NEST-001/PB260604001/back.svg",
        "frontDxfPath": "/artifacts/NEST-001/PB260604001/front.dxf",
        "backDxfPath": "/artifacts/NEST-001/PB260604001/back.dxf"
      }
    ]
  }
}
```

### 10.3 任务执行链路

```mermaid
sequenceDiagram
    participant HTTP as HTTP 主控
    participant Projection as 投射进程

    HTTP->>Projection: task + PlacementPlan + TaskContext 摘要
    Projection->>Projection: 结果组装（编号/坐标换算/利用率）
    Projection->>Projection: 读取 .ctr 构建 contours[]
    Projection->>Projection: SVG 预览生成（正/反面）
    Projection->>Projection: DXF 工程图导出（正/反面）
    Projection->>Projection: 结果自验证
    Projection-->>HTTP: BusinessResult + sheetArtifactManifest[]
```

---

## 11. 日志规范

投射模块使用 **spdlog v1.17.0** 异步 logger，命名为 `projection`，同时写控制台与滚动文件：

```cpp
init_logger("projection", "logs/projection.log", spdlog::level::info);
auto log = spdlog::get("projection");
```

### 11.1 业务日志

| 日志事件名 | 级别 | 触发时机 | 必含字段 |
| --- | --- | --- | --- |
| `projection_task_received` | info | 从主控接收到投射任务 | `taskId`、`requestHash` |
| `projection_assembly_completed` | info | 结果组装完成 | `taskId`、`sheetCount`、`placed`、`unplaced` |
| `projection_svg_completed` | info | SVG 预览生成完成 | `taskId`、`sheetCount`、`fileCount` |
| `projection_dxf_completed` | info | DXF 工程图导出完成 | `taskId`、`sheetCount`、`fileCount` |
| `projection_validation_passed` | info | 自验证全部通过 | `taskId` |
| `projection_validation_failed` | warn | 自验证发现违规 | `taskId`、`violations[]` |
| `projection_result_sent` | info | 结果回传主控 | `taskId`、`status`、`manifestCount` |
| `projection_cancel_received` | info | 收到取消请求 | `taskId`、`reason` |
| `projection_cancel_completed` | info | 取消处理完成 | `taskId` |
| `projection_error` | error | 系统性错误 | `taskId`、`errorId`、`message` |

---

## 12. 测试策略

### 12.1 单元测试

| 测试类别 | 覆盖内容 |
| --- | --- |
| 坐标换算 | P/Q 点公式、反面镜像、角度取反、边界案例（rotation = 0°/90°/180°/-180°） |
| 编号分配 | `sortNumber` 跨板连续、`processingSequence` 单板内排序、孔洞零件编号追加 |
| 利用率计算 | 单板/整体利用率、`packageUtilizationRate`、auto-trigger 阈值判定 |
| `contours[]` 组装 | 去重、几何投影、`boundingBox` 提取 |
| 尾板规则 | 末尾尾板保持、规格优化、非尾板阈值校验 |
| SVG 生成 | 路径正确性、坐标翻转、序号标签位置 |
| DXF 导出 | 图层结构、实体类型、坐标一致性 |
| 自验证 | 各验证项的正向/反向案例 |

### 12.2 集成测试

| 测试类别 | 覆盖内容 |
| --- | --- |
| 端到端投射 | 从 `PlacementPlan` 输入到 `BusinessResult` + manifest 输出的完整链路 |
| IPC 通信 | task/result/cancel/cancelled 消息的正确收发 |
| 取消响应 | 各阶段取消的及时响应与资源清理 |
| 错误恢复 | `.ctr` 缺失、SVG/DXF 生成异常的错误传播 |

### 12.3 回归测试

1. `BusinessResult` 契约字段完整性回归。
2. 与结果编辑插件的 SVG 兼容性回归。
3. 与 HTTP 主控的 manifest 消费链路回归。

---

*本文档为结果投射模块的详细设计基线。若后续 SVG 样式、DXF 图层结构、验证项或 `BusinessResult` 契约发生变化，应优先修订对应章节。*
