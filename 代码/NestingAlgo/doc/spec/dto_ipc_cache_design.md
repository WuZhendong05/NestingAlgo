# CNC 套料算法系统 — 公共 DTO / IPC / 缓存文件格式统一详细设计

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 统一定义跨模块共享的 DTO 分层、工作进程 IPC 行协议、轮廓缓存与任务快照文件格式 |
| 适用对象 | 架构师、后端开发、算法开发、测试、运维 |
| 版本 | V1.0 |
| 更新日期 | 2026-05-11 |
| 上游依据 | `system_design.md`、`prd.md`、`api.md`、`http_design.md`、`contour_design.md`、`nesting_design.md`、`projection_design.md` |

---

## 2. 文档定位与非目标

本文件不是新的业务模块设计，而是对跨模块共享契约的统一细化。目标是把 HTTP 主控、轮廓提取进程、套料算法进程、结果投射进程、缓存层和浏览器端共同依赖的数据语义、传输形状和落盘格式收口到一份文档中，避免同一对象在不同详细设计中出现命名相同但含义漂移的情况。

本文件覆盖三类内容：

1. 公共 DTO 分层与对象边界。
2. 主控与 worker 之间的 IPC 行协议。
3. `.ctr` 轮廓缓存、轮廓索引和任务快照文件格式。

非目标：

1. 不重新定义 REST API 字段契约，API 对外字段仍以 `api.md` 为准。
2. 不重写轮廓识别和套料优化算法流程，算法步骤仍以模块详细设计为准。
3. 不扩展独立的人工审核回传协议，一期仍不新增 `reviewResult` 契约。

---

## 3. 统一设计原则

1. `system_design.md` 是共享语义唯一上游源，本文件只做实现级细化，不改变其主键关系、字段含义和引用约束。
2. 共享对象按“语义对象 -> 边界 DTO -> IPC DTO -> 持久化对象”分层，外层可裁剪字段，内层不得改变含义。
3. IPC 只承载控制消息和小体量结构化数据，大几何体必须走缓存文件中转，不得内联到行 JSON。
4. `taskId + requestHash` 与内部 `contour_id` 是跨模块稳定引用，不得在任一边界层重新编码成不透明临时 ID；对外板材结果同时保留业务侧 `sheetId` 与算法侧 `sheetNo`，消费顺序以结果数组顺序为准，不从 `sheetId` 反推隐式序号。
5. 所有共享文件格式都必须支持原子写入、版本演进和启动恢复，不依赖“进程正常退出”这一前提。
6. 若 API 契约与内部结构存在一对多映射，应优先在 HTTP 边界层做投影，不把 API 包装结构硬塞回 worker 或缓存层。
7. 所有跨模块 JSON DTO、IPC 行协议与快照文件的解析、序列化与反序列化统一使用 `nlohmann/json`。

---

## 4. 公共 DTO 分层模型

```mermaid
flowchart LR
    Req[TaskSubmitRequest\n规范化输入快照]
    Version[TaskVersionRecord\n版本事实源]
    ContourTask[ContourTaskPayload\n轮廓 worker 任务]
    Ctr[CompactContourRecord\n.ctr 二进制]
    NestTask[NestingTaskPayload\n套料 worker 任务]
    Plan[PlacementPlan\n纯排样结果]
    ProjTask[ProjectionTaskPayload\n投射 worker 任务]
    Result[BusinessResult\n业务终态结果]
    Query[Task Query Wrapper\n任务查询包装对象]
    Editor[Result Editor Input\n前端加载模型]

    Req --> Version
    Req --> ContourTask
    ContourTask --> Ctr
    Req --> NestTask
    Ctr --> NestTask
    NestTask --> Plan
    Plan --> ProjTask
    ProjTask --> Result
    Version --> Query
    Result --> Query
    Result --> Editor
    Query --> Editor
```

### 4.1 分层与归属

| 层次 | 代表对象 | 序列化形态 | 主要生产者 | 主要消费者 |
| --- | --- | --- | --- | --- |
| Canonical 语义层 | `TaskSubmitRequest`、`TaskVersionRecord`、`DxfAccessDescriptor`、`CompactContourRecord`、`PlacementPlan`、`BusinessResult` | 进程内对象 | HTTP 主控、轮廓/套料/投射 worker | 所有内部模块 |
| API 边界层 | 任务查询包装对象、`BusinessResult`、`ContourDefinition` | HTTP JSON | HTTP 主控 | 外部调用方、结果编辑器 |
| Worker IPC 层 | `ContourTaskPayload`、`NestingTaskPayload`、`ProjectionTaskPayload`、`cancel` / `result` / `error` 消息 | 逻辑 DTO + 进程级 IPC（当前基线为文件/参数桥接） | HTTP 主控、worker | HTTP 主控、worker |
| 缓存持久化层 | `.ctr`、`index.json`、`task_index.snapshot.json`、`task_events.log` | 二进制或 JSON 文件 | 轮廓 worker、HTTP 主控 | 套料 worker、HTTP 主控、恢复流程 |
| 投影视图层 | `TaskQueryProjection`、`NormalizedEditorInput`、`SemanticContourJson` | 进程内或 JSON 投影对象 | HTTP 主控、前端适配层、轮廓 worker 导出器 | API 序列化器、浏览器组件、排障工具 |

说明：

1. `TaskQueryProjection` 和 `NormalizedEditorInput` 属于投影对象，不是新的 canonical 语义源。
2. `BusinessResult` 是终态业务结果根对象，可直接作为 `POST /nest` 终态幂等命中的响应体，也可嵌入任务查询包装对象的 `result` 字段。
3. `CompactContourRecord` 只属于内部几何格式，不能直接暴露到 API 或编辑器。
4. `SemanticContourJson` 是带图元语义的最精简 JSON 投影，只用于调试导出、人工审阅或轻量工具链接入，不替代 `.ctr`。

### 4.2 基础约定

| 项目 | 统一规则 | 适用范围 |
| --- | --- | --- |
| 版本键 | 任务版本唯一键为 `(taskId, requestHash)` | 主控状态、取消协议、快照恢复 |
| 几何引用 | 内部缓存 / IPC 继续使用 `contour_id`；对外 HTTP 结果层使用响应内 `contourId` 作为引用键 | `.ctr`、worker IPC、`contours[]`、`parts[]`、`unplacedParts[]` |
| 坐标精度 | 内部几何缓存使用 `q3 = 0.001 mm` 定点整数；面积使用 `q6 = 0.001 mm²` 定点整数 | `CompactContourRecord`、预处理轮廓缓存、本地几何缓存 |
| 对外坐标 | 对外 JSON 使用毫米浮点数，原点固定为 `bottom-left` | API 结果、前端渲染 |
| 时间格式 | 统一采用 ISO 8601 字符串 | API、心跳、快照、索引、日志 |
| 失败对象 | `FailureDetail = { errorId, message }`，不得只靠中文文案做分支判断；`unplacedParts[].failureReason` 仅保留 message 文本 | `failureDetails`、worker 失败消息、失败池展示 |
| 板排序 | 对外结果以 `sheets[]` 数组顺序为准；`sheetId` 是请求原样回传的业务标识，`sheetNo` 是算法生成的拼板号 | `sheets[]`、`sortNumber`、前端板排序 |
| 刀具列表 | 请求与失败池使用 `pbToolList`；板级使用 `pbTotalToolList` 去重汇总；已排零件实例不再单独回传正反面刀具列表 | 请求、结果、前端展示 |

---

## 5. 共享 DTO 详细定义

### 5.1 任务与版本 DTO

| DTO | 必含字段 | 语义要求 | 主要落点 |
| --- | --- | --- | --- |
| `TaskSubmitRequest` | `taskId`、`triggerType`、`timeoutSeconds`、`sheets[]`、`productionOrders[]` | 规范化快照中 `sheets[]` 必须包含 `sheetId`、`sizeType`、`utilization`、`partSpacing`、`length`、`width`、`height`、`material`、四边留边；`productionOrders[]` 必须包含 `morderNo`、`materialSpecification`、`planarGraphKey`、`panelMaterialCode`、`quantity`、`marginX`、`marginY`、`pbToolList` | HTTP 主控内存、`TaskVersionRecord.requestSnapshot`、套料任务输入 |
| `TaskVersionRecord` | `requestSnapshot`、`taskStatus`、`submittedAt`、`startedAt?`、`finishedAt?`、`lastAccessedAt`、`failureSummary?`、`result?`、`supersededByRequestHash?` | 是任务版本事实源；系统性 `FAILED` 和 `CANCELLED` 不得带 `result` | `taskVersionStore`、任务快照 |
| `LatestTaskIndexEntry` | `latestRequestHash`、`latestStatus`、`submittedAt`、`startedAt?`、`finishedAt?`、`isTerminal` | 只指向最新版本，不保存完整结果 | `latestTaskIndex`、任务快照 |
| `ActiveTaskRecord` | `workerType`、`workerId`、`stage`、`cancelRequestedAt?`、`heartbeatAt`、`cancelReason?` | 仅运行中存在，退出运行态后必须删除 | `activeTaskTable`、进程监控 |
| 任务查询包装对象 | `taskId`、`requestHash`、`taskStatus`、`submittedAt`、`startedAt?`、`finishedAt?`、`failureSummary?`、`result?`、`queuePosition?` | 仅是对 `TaskVersionRecord` 的外层投影；不回写内部状态源 | `GET /tasks/{taskId}`、`POST /nest` 未终态幂等命中 |

### 5.2 几何与授权 DTO

| DTO | 必含字段 | 语义要求 | 主要落点 |
| --- | --- | --- | --- |
| `DxfAccessDescriptor` | `sourceType`、`authorizedUrl?`、`canonicalPath?`、`morderNo`、`taskId`、`requestHash` | worker 只能消费该净化描述，不能消费原始 `planarGraphKey` 字符串 | contour `task.payload` |
| `CompactContourHeader` | `contourIdHash`、`primitiveCount`、`ringCount`、`holeCount`、`localOriginX_q3`、`localOriginY_q3`、`bboxWidth_q3`、`bboxHeight_q3`、`outerArea_q6`、`netArea_q6`、`flags` | 头部描述整个轮廓轻量摘要，供粗筛和快速校验 | `.ctr` 二进制头部 |
| `RingMeta` | `primitiveOffset`、`primitiveCount`、`bboxMinX_q3`、`bboxMinY_q3`、`bboxMaxX_q3`、`bboxMaxY_q3`、`signedArea_q6`、`flags` | `rings[0]` 永远为外轮廓，`rings[1..]` 为孔洞；ring 闭合由容器语义保证 | `.ctr` 二进制正文 |
| `PrimitiveMeta` | `dataOffset`、`dataLength`、`type`、`flags` | `.ctr` 中单个 primitive 的类型与载荷定位信息 | `.ctr` 二进制正文 |
| `CompactContourRecord` | `header`、`rings[]`、`primitives[]`、`payload` | 是缓存与套料输入的 canonical geometry format，完整保留 DXF primitive 语义 | `.ctr`、套料 worker 内存 |
| `SemanticContourJson` | `v`、`id?`、`q`、`qa`、`r[]` | `.ctr` 语义内容的最精简 JSON 投影；支持孔洞；用于结果投影和人工审阅 | HTTP 结果 `ContourDefinition.geometry`、审阅工具 |
| `ContourDefinition` | `contourId`、`morderNo`、`materialSpecification`、`boundingBox`、`geometry` | 对外结果层轮廓 envelope；几何本体使用嵌入式 `SemanticContourJson`；HTTP 结果层的 `contourId` 为响应内引用键 | `BusinessResult.contours[]` |

### 5.2.1 `SemanticContourJson`：带几何语义的最精简 JSON 投影

`SemanticContourJson` 用于在不丢失 `LINE/POLYLINE/LWPOLYLINE/ARC/CIRCLE/SPLINE` 几何语义的前提下，把单个轮廓及其孔洞投影成可读、可传输、可审阅的最精简 JSON。该对象是 `.ctr` canonical 语义内容的 JSON 投影，用于 HTTP `result.contours[].geometry` 和结果编辑器加载；生产求解、缓存命中和 IPC 控制路径仍以 `.ctr + contour_id` 为准。

推荐结构：

```json
{
  "v": 1,
  "id": "CTR-001",
  "q": 3,
  "qa": 3,
  "r": [
    [0, [["LW", 1, [0, 0, 0, 120000, 0, 0, 120000, 60000, 0, 0, 60000, 0]]]],
    [1, [["C", 60000, 30000, 8000]]],
    [1, [["S", 3, 0, [70000, 12000, 82000, 16000, 86000, 28000, 76000, 36000], [0, 0, 0, 0, 1, 1, 1, 1]]]]
  ]
}
```

字段规则：

| 键 | 含义 | 规则 |
| --- | --- | --- |
| `v` | schema 版本 | 当前固定为 `1` |
| `id` | 轮廓引用标识 | 独立对象单独传输时可填内部 `contour_id` 或对外 `contourId`；嵌入 `ContourDefinition.geometry` 时可省略并继承外层 `contourId` |
| `q` | 线性量化精度 | 当前固定为 `3`，表示所有长度坐标均为 `mm * 1000` 的整数 |
| `qa` | 角度量化精度 | 当前固定为 `3`，表示所有角度均为 `deg * 1000` 的整数 |
| `r` | ring 列表 | 每项形如 `[isHole, primitives[]]`；`0` 表示外轮廓，`1` 表示孔洞；`r[0]` 必须是外轮廓，`r[1..]` 为孔洞 |

图元元组定义：

| 元组 | 含义 | payload 规则 |
| --- | --- | --- |
| `["L", x0, y0, x1, y1]` | `LINE` | 两端点，单位为 `q` |
| `["P", closed, [x0, y0, x1, y1, ...]]` | `POLYLINE` | `closed ∈ {0,1}`；点列不重复闭合终点 |
| `["LW", closed, [x0, y0, bulge0, x1, y1, bulge1, ...]]` | `LWPOLYLINE` | `bulge_i` 作用于当前顶点到下一顶点；若 `closed=1`，最后一个 bulge 作用于末点到首点 |
| `["A", cx, cy, r, a0, a1, ccw]` | `ARC` | 圆心、半径、起止角；角度单位为 `qa`；`ccw ∈ {0,1}` |
| `["C", cx, cy, r]` | `CIRCLE` | 完整闭合圆，单位为 `q` |
| `["S", degree, closed, [cp...], [knots...]]` | 非有理 `SPLINE` | `cp` 为 `[x0, y0, x1, y1, ...]`；`knots` 为结点向量 |
| `["S", degree, closed, [cp...], [knots...], [weights...]]` | 有理 `SPLINE` | `weights` 仅在非全 1 时出现，以避免冗余 |

序列化规则：

1. 环闭合由 `r[]` 容器隐式保证，不重复写入末尾闭合点。
2. 不输出 `bbox`、面积、方向、法向量、瞬时求解视图等可派生字段；这些信息仍由 `.ctr` 或运行时对象承担。
3. 同一 ring 可以由多个异构 primitive 顺序组成；其排列顺序必须与拓扑拼接后的边界走向一致。
4. 原始 DXF 若为 `ARC/CIRCLE/SPLINE/LWPOLYLINE bulge`，语义 JSON 必须优先保留原始图元，不得先降级离散成点列再写入 JSON。
5. 该 JSON 的目标是“最小但保留语义”，因此字段名保持单字符短键，primitive 使用元组而不是对象数组。
6. 作为 `ContourDefinition.geometry` 嵌入输出时，推荐省略 `id` 以避免与外层 `contourId` 重复；作为独立 sidecar 文件时，`id` 必填。

### 5.3 终态结果 DTO

| DTO | 必含字段 | 语义要求 | 主要落点 |
| --- | --- | --- | --- |
| `BusinessResult` | `taskId`、`nestingDuration`、`coordinateOrigin`、`totalPartsInput`、`placedPartCount`、`unplacedPartCount`、`successfulMorders`、`failedMorders`、`failureDetails`、`contours[]`、`unplacedParts[]`、`sheets[]` | 仅允许出现在业务终态 `SUCCESS` / 业务性 `FAILED`；不再内嵌 `taskStatus`、整体 gross/net 或旧版根级间距字段 | 投射结果组装（`projection_worker`）、HTTP 响应、结果编辑器输入 |
| `SheetResult` | `sheetId`、`sheetNo`、`sizeType`、`materialCode`、`length`、`width`、`height`、`utilization`、`packageUtilizationRate`、`partCount`、`panelFrontSvgFileKey`、`panelBackSvgFileKey`、`panelFrontDxfFileKey`、`panelBackDxfFileKey`、`pbTotalToolList`、`orderResults[]`、`parts[]` | `sheetId` 必须等于请求中的 `sheets[].sheetId`；`sheetNo` 为算法生成拼板号；`partCount` 必须等于 `parts[]` 实例数 | `BusinessResult.sheets[]` |
| `SheetOrderResult` | `sheetNo`、`morderNo`、`quantity`、`area` | 表示某制令在单板内的汇总结果 | `SheetResult.orderResults[]` |
| `PartPlacement` | `sheetNo`、`morderNo`、`sortNumber`、`processingSequence`、`area`、`contourId`、`front`、`back` | `front/back` 均使用对外姿态语义；`front` 返回 `P` 点，`back` 返回镜像后的 `Q` 点 | `SheetResult.parts[]` |
| `UnplacedPart` | `morderNo`、`materialSpecification`、`contourId`、`quantity`、`pbToolList`、`marginX`、`marginY`、`failureReason` | 是失败池唯一数据源；`failureReason` 为展示文本，必须与 `failureDetails[morderNo].message` 一致 | `BusinessResult.unplacedParts[]` |
| `FailureDetail` | `errorId`、`message` | `failedMorders`、`failureDetails` 键集合和 `unplacedParts[]` 必须同源一致；稳定错误码只在此对象中提供 | 失败回传、worker 失败消息 |

### 5.4 一致性约束

1. `TaskVersionRecord.requestSnapshot` 必须能重算出当前 `requestHash`。
2. `LatestTaskIndexEntry.latestRequestHash` 必须始终指向仍存在的 `TaskVersionRecord`。
3. `SheetResult.parts[].contourId` 与 `UnplacedPart.contourId` 必须都能在 `ContourDefinition.contourId` 中找到唯一匹配。
4. `failedMorders[]`、`failureDetails` 键集合、`UnplacedPart.morderNo` 与 `UnplacedPart.failureReason` 必须同源一致。
5. `unplacedPartCount` 必须等于 `Σ(unplacedParts[].quantity)`，`placedPartCount` 必须等于全部 `parts[]` 实例总数。
6. 结果编辑器只读取终态 `BusinessResult` 及其外层查询包装对象，不回读原始请求重建失败池。

---

## 6. IPC 统一协议设计

### 6.1 传输层约束

1. 主控与 worker 共享统一的逻辑消息目录（`task/result/error/cancel/cancel_ack/cancelled/ping/pong/shutdown`），具体传输可以是管道、命名管道或文件桥接。
2. 设计基线：`contour_worker`、`nesting_worker` 与 `projection_worker` 都是由 HTTP 主控在启动时预拉起的常驻进程池成员；每类 worker 按 `0..count-1` 绑定固定 `workerId`，任务完成只释放槽位，不结束进程。
3. IPC 只承载控制消息和小体量结构化数据，禁止把 `CompactContourRecord` 或展开后的点列直接内联到 JSON。
4. worker 运行中一次只归属一个当前任务；主控需负责多任务并发调度，不依赖单 worker 乱序并行。
5. 除 `ping` / `pong` / `heartbeat` / `shutdown` 外，所有与任务关联的消息都必须携带 `taskId`，并建议统一携带 `requestHash`；所有消息都必须能由 `(workerType, workerId)` 归属到固定进程槽位。
6. **大结果分流（通用机制）**：任一 worker 完成结果序列化后，若 JSON 字节数超过 `ipc.maxInlineResultBytes`（默认 `524288`，即 512 KB）时，改为将结果写入临时文件 `{contourCacheDir}/tmp/{taskId}-{requestHash}-result.json`，IPC `result` 消息的 `data` 字段替换为 `{ "type": "file_ref", "path": "<绝对路径>" }`；主控读取临时文件后删除，再进行后续处理。是否超出阈值的判断在 worker 侧完成，主控根据 `data.type` 区分内联与文件引用两种读取路径。此机制适用于：① projection worker 输出 `BusinessResult`（含 `contours[]` 几何数据时体积较大）；② nesting worker 输出 `PlacementPlan`（多板多零件场景下 placement 数组可超阈值）。
7. `shutdown` 仅用于 worker 生命周期治理，不得被解释为单任务完成信号；HTTP 启动时也可先执行旧实例清理，再重建固定 `workerId` 槽位。
8. **nesting→主控 PlacementPlan 传输**：nesting worker 输出的 `PlacementPlan` 与 projection worker 输出的 `BusinessResult` 使用同一大结果分流机制。`PlacementPlan` 在典型任务（单板数十零件）下通常 < 512 KB 可内联传输；但在多板多零件场景（如 10+ 板 × 50+ 零件/板）下可能超过阈值，此时 nesting worker 应将 `PlacementPlan` 写入临时文件并通过 `file_ref` 回传路径，由主控读取后删除临时文件，再构造 `ProjectionTaskPayload` 转发给 projection worker。

说明：本章中的 JSON 示例描述的是**逻辑载荷形状**，不是要求所有平台都必须用 JSON Lines 逐行透传；只要边界字段与状态语义保持一致，具体载体可以是进程参数、输入文件、输出文件或管道消息。

### 6.2 公共消息信封

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `type` | string | 是 | 消息类型，如 `task`、`result`、`cancel` |
| `taskId` | string | 任务相关消息必填 | 任务业务键 |
| `requestHash` | string | 任务相关消息建议必填 | 任务版本键 |
| `payload` | object | `task` 时必填 | 主控下发任务载荷 |
| `data` | object | `result` 时必填 | worker 成功结果 |
| `reason` | object or string | `error` / `cancel` 时必填 | 失败或取消原因 |
| `status` | string | `result` / `error` 时必填 | `ok` 或 `error` |
| `stage` | string | `cancel_ack` 时必填 | 当前停留阶段 |
| `discardedPartialResult` | boolean | `cancelled` 时必填 | 是否已丢弃局部结果 |
| `ts` | string | `heartbeat` 时必填 | 心跳时间戳 |
| `workerType` | string | 是 | `contour`、`nesting` 或 `projection` |
| `workerId` | integer | 是 | 该类型内固定槽位编号，范围 `0..count-1` |

### 6.3 消息目录

| `type` | 方向 | 必含字段 | 说明 |
| --- | --- | --- | --- |
| `task` | 主控 -> worker | `workerType`、`workerId`、`taskId`、`requestHash`、`payload` | 分发制令级轮廓任务、任务级套料任务或任务级投射任务 |
| `cancel` | 主控 -> worker | `workerType`、`workerId`、`taskId`、`requestHash`、`reason` | 取消指定版本任务 |
| `ping` | 主控 -> worker | `type`、`workerType`、`workerId` | 主控主动探活 |
| `shutdown` | 主控 -> worker | `type`、`workerType`、`workerId` | 通知指定 worker 槽位优雅退出，不表示业务取消 |
| `result` | worker -> 主控 | `workerType`、`workerId`、`taskId`、`requestHash`、`status=ok`、`data` | 成功结果；轮廓 worker 只返回 `contour_id` 与轻量摘要，套料 worker 返回 `PlacementPlan`，投射 worker 返回完整 `BusinessResult` |
| `error` | worker -> 主控 | `workerType`、`workerId`、`taskId`、`requestHash`、`status=error`、`reason` | 执行错误；制令级失败必须保留 `morderNo` |
| `cancel_ack` | worker -> 主控 | `workerType`、`workerId`、`taskId`、`requestHash`、`stage` | 已收到取消请求，开始协作式停止 |
| `cancelled` | worker -> 主控 | `workerType`、`workerId`、`taskId`、`requestHash`、`discardedPartialResult=true` | 已安全停止，局部结果已丢弃 |
| `pong` | worker -> 主控 | `type`、`workerType`、`workerId` | 心跳响应 |
| `heartbeat` | worker -> 主控 | `type`、`workerType`、`workerId`、`ts` | 空闲时周期性主动心跳 |

### 6.4 Worker 任务载荷定义

#### 6.4.1 轮廓任务 `ContourTaskPayload`

```json
{
  "type": "task",
  "taskId": "NEST-001",
  "requestHash": "...",
  "payload": {
    "morderNo": "MO-001",
    "materialSpecification": "Model-A",
    "dxfAccessDescriptor": {
      "sourceType": "url",
      "authorizedUrl": "https://approved-domain/path/file.dxf",
      "taskId": "NEST-001",
      "requestHash": "...",
      "morderNo": "MO-001"
    },
    "curveFlattenTolerance": 0.01,
    "allowedLayerNames": []
  }
}
```

约束：

1. 一条 contour `task` 消息只允许对应一个 `morderNo`。
2. `curveFlattenTolerance` 仅用于后续几何内核的瞬时求解视图构建；轮廓 worker 落盘 `.ctr` 时不得据此把 primitive 离散化。
3. 轮廓成功 `result.data` 只返回 `morderNo`、`contour_id`、`dxfHash`、`cache`、`bboxWidth`、`bboxHeight`、`outerArea`、`netArea` 等轻量摘要，不得内联几何数据。
4. 制令级失败 `error.reason` 必须保留 `morderNo`、`errorId`、`message`，以便主控将其写入 `prefailedMorders` 或 `failureDetails`。

#### 6.4.2 套料任务 `NestingTaskPayload`

```json
{
  "type": "task",
  "taskId": "NEST-001",
  "requestHash": "...",
  "payload": {
    "request": {"...": "规范化请求快照"},
    "contourRefs": ["CTR-001", "CTR-002"],
    "orderContourMap": {
      "MO-001": "CTR-001",
      "MO-002": "CTR-002"
    },
    "prefailedMorders": {
      "MO-009": {"errorId": "DXF_PARSE_FAILED", "message": "..."}
    }
  }
}
```

约束：

1. `payload.request` 必须是规范化后的 `TaskSubmitRequest` 快照，而不是原始 HTTP 请求体。
2. `payload.contourRefs[]` 只传 `contour_id` 列表，不传几何点列。
3. `payload.orderContourMap` 必须覆盖所有可参与套料的制令，且值必须都能在 `payload.contourRefs[]` 中找到。
4. `payload.prefailedMorders` 只承接前置失败，不得混入套料阶段新增失败；新增失败由套料 worker 自行补充到终态结果。
5. 套料 worker 对 `.ctr` 的按 `contour_id` 读取属于跨模块共享能力，实现归属 `src/common/core/contour_cache_reader.h`；该 IPC 合同不要求 `nesting` 侧直接依赖 `src/contour/**` 私有实现。
6. 套料 worker 输出 `PlacementPlan`（纯坐标 + 板材元数据 + 统计摘要），不输出 `BusinessResult`。`BusinessResult` 的组装、SVG/DXF 生成和自验证由投射 worker 承担。

#### 6.4.3 投射任务 `ProjectionTaskPayload`

投射 worker 接收 nesting worker 输出的 `PlacementPlan`，完成结果组装、SVG/DXF 生成和自验证。

```json
{
  "type": "task",
  "taskId": "NEST-001",
  "requestHash": "...",
  "payload": {
    "request": {"...": "规范化请求快照"},
    "placementPlan": {
      "sheets": [
        {
          "seqNo": 0,
          "spec": {
            "sheetId": "ff1a0723c0dfffcd15d4b543417a7944",
            "sizeType": "S1",
            "length": 2440.0,
            "width": 1220.0,
            "height": 18.0,
            "material": "Q235",
            "marginTop": 10.0,
            "marginBottom": 10.0,
            "marginLeft": 10.0,
            "marginRight": 10.0
          },
          "placements": [
            {
              "placementId": "plc-001",
              "instanceId": "inst-001",
              "morderNo": "MO-001",
              "contourId": "CTR-001",
              "x": 125.0,
              "y": 85.0,
              "rotationDeg": 0.0,
              "rotatedWidth": 240.0,
              "rotatedHeight": 160.0,
              "area": 38400.0,
              "netArea": 36000.0,
              "placedInsideHole": false,
              "frontToolList": ["T01", "T02"],
              "backToolList": ["T01"]
            }
          ],
          "grossAreaUsed": 38400.0,
          "netAreaUsed": 36000.0,
          "pbTotalToolList": ["T01", "T02"]
        }
      ],
      "unplacedInstances": [...]
    },
    "contourRecords": {
      "CTR-001": { "outerContours": [...], "holes": [...], "boundingBox": {...} }
    },
    "fileUpload": {
      "url": "http://upload-server/path",
      "fieldName": "multipartFiles"
    }
  }
}
```

约束：

1. `payload.placementPlan` 来自 nesting worker 的纯算法输出，只包含放置坐标、板材元数据和统计摘要。
2. `payload.contourRecords` 提供轮廓几何数据，供投射 worker 生成 SVG/DXF。
3. `payload.fileUpload` 为可选透传配置，仅供投射 worker 落盘时参考（如输出路径约定）；实际文件上传与 key 回填由 HTTP 主控统一执行，worker 不得自行调用上传接口。
4. 投射 worker 输出 `BusinessResult`（此时四类文件 key 字段未回填）和 `sheetArtifactManifest[]`；HTTP 主控上传完成后回填 key，仅回填完整后才允许写入终态结果。
5. 投射 worker 同时负责结果自验证，输出前检查几何合法性和编号一致性。

### 6.5 时序与取消规则

1. 处于 `QUEUED` 的版本被取消时，主控直接写 `CANCELLED`，不向 worker 发送 `cancel`。
2. worker 收到 `cancel` 后必须先回 `cancel_ack`，随后在最近安全检查点停止，并最终回 `cancelled`。
3. 同一任务版本在 worker 侧只能产生一个终态消息分支：`result`、`error` 或 `cancelled` 三者互斥。
4. worker 一旦发送 `cancel_ack`，之后不得再发送 `result`。
5. 轮廓 worker、套料 worker 与投射 worker 都必须把 `shutdown` 视为进程生命周期指令，而不是业务取消。
6. 套料 worker 若发现 `payload.contourRefs[]` 对应 `.ctr` 文件缺失，且该 `contour_id` 仍属于 `activeContourRefs[(taskId, requestHash)]`，必须回报系统一致性错误 `contour_cache_missing`，由主控写入系统性 `FAILED`。
7. 单个任务的成功、失败或取消都不得导致 worker 进程退出；worker 只回到 `idle`，等待下一条任务。
8. worker 若因异常被主控强制回收并重建，新实例必须复用原 `workerId`，主控按 `(workerType, workerId, pid/generation)` 丢弃旧实例迟到消息。

---

## 7. 缓存文件格式统一设计

### 7.1 目录布局建议

```text
cache/
  contour/
    index.json
    CTR-xxxx.ctr
    CTR-yyyy.ctr
  task/
    task_index.snapshot.json
    task_events.log
```

说明：

1. `contour/` 由轮廓 worker 写入，主控和套料 worker 只读或做索引维护。
2. `task/` 由 HTTP 主控写入并在启动恢复时读取。
3. 不要求把 `activeTaskTable` 独立持久化；运行态在重启后统一降级为系统性 `FAILED(service_restarted)`。

### 7.2 `.ctr` 文件格式

`.ctr` 文件是 `CompactContourRecord` 的二进制容器。它既是轮廓缓存，也是套料算法的 canonical 语义输入。为避免宿主端序差异和未来演进失控，文件格式固定采用 little-endian 编码。

推荐文件头：

```cpp
struct CtrFileHeader {
    char magic[4];              // 固定为 "CTR1"
    uint16_t schemaVersion;     // 当前为 1
    uint16_t reserved;
    uint32_t payloadBytes;      // 后续 CompactContourRecord payload 总字节数
    uint32_t payloadCrc32;      // payload 完整性校验
};
```

`payload` 按以下顺序顺排写入：

1. `CompactContourHeader`
2. `RingMeta rings[header.ringCount]`
3. `PrimitiveMeta primitives[header.primitiveCount]`
4. `std::byte payload[]`

对应的内部结构：

```cpp
struct CompactContourHeader {
    uint64_t contourIdHash;
  uint32_t primitiveCount;
    uint16_t ringCount;
    uint16_t holeCount;
    int32_t localOriginX_q3;
    int32_t localOriginY_q3;
    int32_t bboxWidth_q3;
    int32_t bboxHeight_q3;
    int64_t outerArea_q6;
    int64_t netArea_q6;
    uint16_t flags;
};

struct RingMeta {
  uint32_t primitiveOffset;
  uint32_t primitiveCount;
    int32_t bboxMinX_q3;
    int32_t bboxMinY_q3;
    int32_t bboxMaxX_q3;
    int32_t bboxMaxY_q3;
    int64_t signedArea_q6;
    uint16_t flags;
};

struct PrimitiveMeta {
  uint32_t dataOffset;
  uint32_t dataLength;
  uint16_t type;
  uint16_t flags;
};
```

格式约束：

1. `rings[0]` 固定为外轮廓，`rings[1..]` 固定为孔洞。
2. `P/LW` 不重复存储闭合终点，闭环由 ring 容器语义保证。
3. `header.primitiveCount` 必须等于 `primitives.size()`。
4. `header.holeCount` 必须等于 `header.ringCount - 1`。
5. `contourIdHash` 用于快速校验 `contour_id` 是否与内容匹配，但 `contour_id` 字符串本身仍由文件名和索引维护。

推荐写入时序：

```text
write_contour_artifacts(record):
  1. serialize ctr payload
  2. 计算 ctr payloadBytes 与 payloadCrc32
  3. 写入 {contour_id}.ctr.tmp
  4. flush + fsync
  5. rename tmp -> {contour_id}.ctr
  6. 更新 contour/index.json
```

### 7.3 `contour/index.json` 格式

索引用于 `dxfHash -> contour_id` 的恢复与加速查询，不参与几何主数据存储。推荐索引项如下：

```json
{
  "dxfHash": "sha256...",
  "contour_id": "CTR-...",
  "file": "CTR-....ctr",
  "primitiveCount": 38,
  "ringCount": 3,
  "updatedAt": "2026-05-11T12:00:00+08:00",
  "lastAccessedAt": "2026-05-11T12:03:12+08:00"
}
```

规则：

1. 同一 `dxfHash` 命中同一缓存条目。
2. `contour_id` 必须可直接作为 `.ctr` 文件名 stem，且在目标文件系统中安全。
3. 删除 `.ctr` 文件前必须先更新索引；若文件删除失败，需回滚索引状态并记录告警。
4. 若索引存在但文件缺失，普通场景按 cache miss 重建；若该 `contour_id` 属于运行中任务 pin 集合，则按系统内部一致性错误处理。
5. `lastAccessedAt` 是 LRU 超时判定的唯一参考时间源；缓存命中时必须更新为当前时间并持久化（原子写入时序同 §7.2）；不得使用文件系统 `mtime/ctime/birthtime` 替代（详见 `contour_design.md §7.2.1`）。
6. `updatedAt` 仅在 `put()` 时设置，后续缓存命中不更新；`lastAccessedAt` 在 `put()` 时初始化为与 `updatedAt` 相同值。

### 7.4 `task_index.snapshot.json` 格式

该文件承载 HTTP 主控在重启后恢复 `taskVersionStore` 和 `latestTaskIndex` 所需的最小完整快照。推荐结构：

```json
{
  "schemaVersion": 1,
  "generatedAt": "2026-05-11T12:10:00+08:00",
  "taskVersions": [
    {
      "taskId": "NEST-001",
      "requestHash": "...",
      "record": {
        "requestSnapshot": {"...": "TaskSubmitRequest"},
        "taskStatus": "SUCCESS",
        "submittedAt": "2026-05-11T12:00:00+08:00",
        "startedAt": "2026-05-11T12:00:03+08:00",
        "finishedAt": "2026-05-11T12:00:48+08:00",
        "lastAccessedAt": "2026-05-11T12:05:18+08:00",
        "failureSummary": null,
        "result": {"...": "BusinessResult"},
        "supersededByRequestHash": null
      }
    }
  ],
  "latestTaskIndex": [
    {
      "taskId": "NEST-001",
      "latestRequestHash": "...",
      "latestStatus": "SUCCESS",
      "submittedAt": "2026-05-11T12:00:00+08:00",
      "startedAt": "2026-05-11T12:00:03+08:00",
      "finishedAt": "2026-05-11T12:00:48+08:00",
      "isTerminal": true
    }
  ]
}
```

恢复规则：

1. 启动时先恢复 `taskVersions[]`，再恢复 `latestTaskIndex[]`。
2. 快照中的 `QUEUED`、`RUNNING`、`CANCELLING` 版本在恢复时统一修正为系统性 `FAILED`，`failureSummary="service_restarted"`，且 `result=null`。
3. 若 `latestTaskIndex.latestRequestHash` 指向缺失版本，该索引项必须丢弃并记录告警。

### 7.5 `task_events.log` 格式

事件日志使用 JSON Lines 追加写入，承载状态迁移、入队、出队、终态写入和清理事件。推荐事件结构：

```json
{"ts":"2026-05-11T12:00:00+08:00","event":"accepted","taskId":"NEST-001","requestHash":"...","taskStatus":"QUEUED"}
{"ts":"2026-05-11T12:00:03+08:00","event":"started","taskId":"NEST-001","requestHash":"...","taskStatus":"RUNNING","workerType":"nesting"}
{"ts":"2026-05-11T12:00:48+08:00","event":"finished","taskId":"NEST-001","requestHash":"...","taskStatus":"SUCCESS"}
```

规则：

1. `task_events.log` 只追加，不原地重写。
2. 快照恢复时以 `task_index.snapshot.json` 为基准，`task_events.log` 只作为诊断与可选增量回放依据。
3. 单次事件必须足以定位到唯一版本，最少包含 `ts`、`event`、`taskId`、`requestHash`。

### 7.6 清理、pin 与原子性

1. 轮廓清理器只能删除未被 `activeContourRefs[(taskId, requestHash)]` 引用且已过期的 `.ctr` 条目。
2. 任务 LRU 只淘汰终态版本；活跃版本不得作为候选。
3. 若被淘汰的是 `latestTaskIndex` 当前指向的终态版本，必须在同一原子事务中删除索引项。
4. 文件写入统一采用“写临时文件 -> flush/fsync -> rename 覆盖”的原子写模式。
5. 快照写入失败不得破坏现有可恢复文件；必要时保留最近一次成功快照并记录 `ERROR` 日志。

---

## 8. 版本演进与兼容策略

1. API 字段变化优先通过 HTTP 边界层投影消化，除非其语义进入了 canonical 对象本身，否则不要倒逼 worker IPC 和 `.ctr` 格式同步变化。
2. `.ctr` 文件格式和 `task_index.snapshot.json` 都必须显式携带 `schemaVersion`，发生不兼容变更时递增版本号。
3. 对 `CompactContourRecord` 的新增字段，优先追加到文件 payload 尾部，避免破坏既有字段顺序。
4. 对 `BusinessResult` 的新增字段，优先先在 API 层和快照层扩展，再评估是否需要进入 worker 中间结果对象。
5. `SemanticContourJson` 若发生不兼容变更，递增其根字段 `v`，且尽量保持 `r[]` 元组位置语义稳定。
6. 若未来需要跨语言读取 `.ctr` 文件，不允许再依赖宿主编译器默认结构体对齐规则，必须继续按本文件定义的固定字节序和顺序读写。

---

## 9. 验证与测试关注点

1. DTO 一致性测试：`TaskSubmitRequest -> requestHash` 重算结果稳定，`TaskVersionRecord` 与 `latestTaskIndex` 始终原子一致。
2. IPC 合约测试：轮廓 worker 成功结果不内联几何；取消后不再输出 `result`；套料任务 `contourRefs[]` 与 `orderContourMap` 一致。
3. `.ctr` 回环测试：`CompactContourRecord` 写入再读回后，`primitiveCount`、`ringCount`、`outerArea_q6`、`netArea_q6` 和 primitive 载荷内容完全一致。
4. 缓存清理测试：被 pin 的 `.ctr` 不被误删；`latestTaskIndex` 指向的终态版本在 LRU 淘汰时同步删除索引。
5. 启动恢复测试：快照恢复后，未完成版本统一落为 `FAILED(service_restarted)`，终态结果不丢失。
6. 前端兼容测试：结果编辑器同时能读取任务查询包装对象与直接的 `BusinessResult`，且不依赖原始请求体重建失败池。
7. 语义 JSON 测试：`SemanticContourJson` 对同一混合图元轮廓的序列化结果稳定，且必须可由同一 `.ctr` 稳定投影生成，并覆盖 `LINE/POLYLINE/LWPOLYLINE/ARC/CIRCLE/SPLINE` 与孔洞组合场景。

---

## 10. 与其他详细设计的关系

1. [http_design.md](http_design.md) 负责 HTTP 入口、状态机、调度和恢复流程，本文件只定义其共享对象和文件格式边界。
2. [contour_design.md](contour_design.md) 负责 DXF 解析、拓扑识别、`SemanticContourJson` 投影和 `.ctr` 写入流程，本文件只定义 `DxfAccessDescriptor`、`CompactContourRecord`、`SemanticContourJson` 和索引格式。
3. [nesting_design.md](nesting_design.md) 负责套料求解与 `PlacementPlan` 输出，本文件只定义输入载荷和缓存引用规则。
4. [projection_design.md](projection_design.md) 负责结果组装（编号、坐标换算、利用率计算）、SVG/DXF 生成、自验证与 `BusinessResult` 输出，本文件只定义其输入载荷、终态对象和 IPC 契约。
5. [result_editor_design.md](result_editor_design.md) 负责浏览器端加载与编辑，本文件只定义其可依赖的终态结果与查询包装对象边界。

若后续任一模块详细设计需要修改共享对象、IPC 消息或缓存文件格式，应先修订本文件，再同步回写对应模块文档。
