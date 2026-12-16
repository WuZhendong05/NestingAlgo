# CNC 套料算法系统 — 轮廓提取模块详细设计

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 细化轮廓提取模块的进程职责、解析流程、缓存格式、取消协议与质量校验实现 |
| 适用对象 | 架构师、算法开发、后端开发、测试 |
| 版本 | V1.3 |
| 更新日期 | 2026-05-26 |
| 上游依据 | `system_design.md`、`prd.md`、`api.md` |

---

## 2. 模块定位与边界

轮廓提取模块以独立 OS 进程运行，负责接收主控下发的 `DxfAccessDescriptor`，完成 DXF 获取、解析、拓扑识别、全语义图元规范化、`.ctr` 语义结构序列化及缓存写入，并通过 IPC 回传 `contour_id` 引用。

本模块负责：

1. 防御性复核 DXF 资源访问描述，阻断未授权 URL、本地路径穿越、UNC 与 reparse point 风险。
2. 执行文件大小校验、DXF 内容哈希与轮廓缓存查询。
3. 从 `LINE/POLYLINE/ARC/CIRCLE/LWPOLYLINE/SPLINE` 等实体中重建单顶层外轮廓和孔洞集合。
4. 统一完成单位换算、图层过滤、语义图元投影、方向标准化、定点量化和 `CompactContourRecord` 构建，且不得把 `ARC/CIRCLE/LWPOLYLINE bulge/SPLINE` 预先离散化为点列写入主缓存。
5. 原子写入 `.ctr` 文件，并在缓存命中时先验证 `.ctr` 内的几何语义结构完整可读；若缓存内容损坏或语义结构无效，必须删除/重建后再返回 `contour_id`。
6. 凡涉及 IPC 行协议、调试上下文和日志载荷中的 JSON 解析、序列化与反序列化，统一使用 `nlohmann/json`。

本模块不负责：

1. 套料求解与板材放置。
2. 对外 API JSON 结果展开。
3. 任务版本状态机和 LRU 版本缓存治理。

共享归属约束：

1. `.ctr` 的写入、损坏重建、调试 sidecar 导出仍由 `src/contour/**` 负责。
2. 但凡其他模块也会复用的 `.ctr` 读取/CRC 校验、语义 primitive 解码、semantic ring 到 loops 的 hydration 等能力，统一归属 `src/common/core/**`，不得要求 `nesting`、`http` 等模块直接链接 `contour_lib`。
3. `src/contour/semantic_contour_utils.h` 只保留兼容入口职责，其实现必须转发到 `src/common/core/semantic_contour_utils.h`；共享语义规则的唯一设计基线在 `common/core`。

---

## 3. 进程内架构设计

### 3.1 组件划分

```mermaid
flowchart TD
    Loop[ContourWorkerMain\n消息循环]
    Guard[AccessGuard\nURL/路径复核]
    Loader[DxfSourceLoader\n下载/读盘/文件大小校验]
    Hasher[ContentHasher\nSHA-256]
    Cache[ContourCacheStore\n命中查询/原子写入]
    Parser[DxfParserAdapter\n实体读取]
    Builder[TopologyBuilder\n环拼接/外轮廓+孔洞识别]
    SemanticProjector[SemanticProjector\n语义图元投影/min-json]
    Normalizer[ContourNormalizer\n方向/局部原点/q3-qa 定点]
    Serializer[CompactContourSerializer\n二进制序列化]
    IPC[IpcReporter\nresult/error/cancel_ack]

    Loop --> Guard --> Loader --> Hasher --> Cache
    Cache -->|miss| Parser --> Builder --> SemanticProjector --> Normalizer --> Serializer --> Cache
    Cache --> IPC
```

### 3.2 主循环

```text
process start:
  bind configured workerType=contour and fixed workerId
  enter message loop
  wait for next task/cancel/ping/shutdown
  run single contour task when assigned
  write contour_id or error to IPC output carrier
  return to idle state
  exit only on explicit shutdown or host cleanup
```

说明：轮廓进程一次只执行一个制令级解析任务；并行度由多进程池承担，而不是单进程多线程。

常驻进程规则：

1. `contour_worker` 由 HTTP 主控在服务启动时按配置数量预拉起，并按 `0..count-1` 分配固定 `workerId`。
2. `workerId` 对应进程槽位而不是任务实例；任务完成后进程继续存活，返回空闲态等待下一条 `task`。
3. 进程退出不是任务正常完成的一部分；只有收到主控 `shutdown`、服务启动时被清理旧实例、或健康检查判定异常时才允许退出。
4. 单个 worker 在任一时刻只处理一个制令级 contour task；主控通过 `(workerType=contour, workerId)` 追踪该任务的整个生命周期。

---

## 4. 输入输出与 IPC 契约

### 4.1 输入载荷

本章描述逻辑载荷。HTTP 需将载荷发送给已绑定固定 `workerId` 的常驻 `contour_worker` 进程；具体载体可为命名管道、stdin/stdout、专属输入输出文件或其他等价 IPC 机制，并不要求运行时必须是 JSON Lines stdin/stdout。

主控向轮廓进程下发的核心载荷如下：

约束：一条 contour `task` 消息只对应一个 `morderNo`，主控需按制令拆分任务并并行分发；轮廓进程不处理“单消息内多制令”的批量模式。

```json
{
  "type": "task",
  "taskId": "NEST-001",
  "requestHash": "...",
  "payload": {
    "morderNo": "PO-001",
    "materialSpecification": "Model-A",
    "dxfAccessDescriptor": {
      "sourceType": "url",
      "authorizedUrl": "https://approved-domain/path/file.dxf",
      "taskId": "NEST-001",
      "requestHash": "...",
      "morderNo": "PO-001"
    },
    "curveFlattenTolerance": 0.01,
    "allowedLayerNames": []
  }
}
```

说明：`curveFlattenTolerance` 若被后续几何内核使用，只能用于套料 worker 内部的瞬时求解视图构建，不得控制 `.ctr` 落盘格式。

### 4.2 成功输出

逻辑成功结果如下；当前实现可通过输出文件或其他轻量 IPC 载体承载该结果：

```json
{
  "type": "result",
  "taskId": "NEST-001",
  "requestHash": "...",
  "status": "ok",
  "data": {
    "morderNo": "PO-001",
    "contour_id": "CTR-...",
    "dxfHash": "...",
    "cache": "hit",
    "bboxWidth": 1250.0,
    "bboxHeight": 860.0,
    "outerArea": 845233.817,
    "netArea": 812100.114
  }
}
```

### 4.3 失败输出

逻辑失败结果如下；当前实现可通过错误输出文件或其他轻量 IPC 载体承载该结果：

```json
{
  "type": "error",
  "taskId": "NEST-001",
  "requestHash": "...",
  "status": "error",
  "reason": {
    "morderNo": "PO-001",
    "errorId": "DXF_PARSE_FAILED",
    "message": "DXF 轮廓解析失败：检测到多个并列顶层外轮廓"
  }
}
```

约束：

1. 成功输出不得内联几何数据。
2. 失败输出必须保留 `morderNo`，以便主控按制令级失败继续流程。
3. 取消后只允许输出 `cancel_ack` 和 `cancelled`，不得再输出 `result`。
4. 轮廓进程一次只归属并处理一个制令级 contour task；主控若要并行处理多个制令，应发送多条独立消息。

---

## 5. 核心数据结构设计

### 5.1 运行时对象

| 对象 | 字段 | 说明 |
| --- | --- | --- |
| `DxfAccessDescriptor` | `sourceType`、`authorizedUrl`、`canonicalPath`、`taskId`、`requestHash`、`morderNo` | 已授权资源描述 |
| `DxfLoadBuffer` | `bytes`、`byteSize`、`sourceFingerprint` | DXF 原始内容缓冲 |
| `RawEntity` | `type`、`layerName`、`geometry` | Parser 产出的抽象实体 |
| `RawLoopCandidate` | `segments[]`、`closed`、`bbox` | 拓扑拼接前的候选闭环 |
| `SemanticPrimitive` | `code`、`payload[]` | 保留原始 `LINE/POLYLINE/LWPOLYLINE/ARC/CIRCLE/SPLINE` 语义的最小图元元组 |
| `SemanticRing` | `isHole`、`primitives[]` | 拓扑已闭合的单个边界环，允许由多种 primitive 顺序组成 |
| `SemanticContourJson` | `v`、`id`、`q`、`qa`、`r[]` | `.ctr` 的 JSON 投影；用于 HTTP 结果 `geometry`、结果编辑器和人工复核 |
| `NormalizedRing` | `primitives[]`、`signedArea`、`bbox`、`isHole` | 已完成方向规范化的语义环 |
| `PrimitiveMeta` | `type`、`dataOffset`、`dataLength`、`flags` | `.ctr` 中单个 primitive 的定位元数据 |
| `CompactContourRecord` | `header`、`rings[]`、`primitives[]`、`payload` | 内部 canonical geometry format，完整保留 DXF primitive 语义 |
| `ContourCacheEntryMeta` | `contour_id`、`dxfHash`、`primitiveCount`、`updatedAt` | 缓存索引元数据 |

### 5.2 紧凑结构定义

`.ctr` 采用“ring 元数据 + primitive 元数据 + 定点语义载荷”的内部格式，禁止把曲线类 primitive 预先离散成点池：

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

### 5.3 语义图元 JSON 投影

`SemanticContourJson` 是 `.ctr` 语义内容的 JSON 投影，用于在不丢失原始几何语义的前提下，以最精简 JSON 表示单个轮廓及其孔洞。投射模块（`projection_worker`）读取该投影组装 `ContourDefinition.geometry`，最终由 HTTP 主控返回给结果编辑器。

推荐结构：

```json
{
  "v": 1,
  "id": "CTR-001",
  "q": 3,
  "qa": 3,
  "r": [
    [0, [["P", 1, [0, 0, 120000, 0, 120000, 60000, 0, 60000]]]],
    [1, [["C", 60000, 30000, 8000]]],
    [1, [["A", 30000, 18000, 6000, 0, 180000, 1], ["L", 24000, 18000, 36000, 18000]]]]
  ]
}
```

图元元组定义：

| 元组 | 对应图元 | 说明 |
| --- | --- | --- |
| `["L", x0, y0, x1, y1]` | `LINE` | 两端点，坐标单位为 `q` |
| `["P", closed, [x0, y0, x1, y1, ...]]` | `POLYLINE` | `closed=1` 表示首尾隐式闭合，不重复末点 |
| `["LW", closed, [x0, y0, bulge0, x1, y1, bulge1, ...]]` | `LWPOLYLINE` | bulge 保留到 JSON，不在该层离散 |
| `["A", cx, cy, r, a0, a1, ccw]` | `ARC` | 角度单位为 `qa` |
| `["C", cx, cy, r]` | `CIRCLE` | 单图元即可形成完整 ring |
| `["S", degree, closed, [cp...], [knots...]]` 或 `["S", degree, closed, [cp...], [knots...], [weights...]]` | `SPLINE` | 仅在权重非全 1 时写 `weights[]` |

设计规则：

1. 该 JSON 与 `.ctr` 在同一份规范化语义数据上生成，确保 `ARC/CIRCLE/SPLINE/LWPOLYLINE bulge` 全量保有原始语义。
2. `r[0]` 固定为外轮廓，`r[1..]` 固定为孔洞；ring 闭合由容器语义保证，不重复末点。
3. 不写入 `bbox`、面积、方向、瞬时求解视图等派生字段，最小化 JSON 体积。
4. 同一 ring 可由多个异构 primitive 顺序组成；顺序必须与边界走向一致。
5. `.ctr` 是套料、缓存命中与语义回传的唯一 canonical geometry format；`SemanticContourJson` 是 `.ctr` 的 JSON 投影，由投射模块消费后组装到对外 API 结果中。

### 5.4 `.ctr` 文件建议格式

```text
| magic "CTR1" (4B) |
| version (2B) |
| reserved (2B) |
| headerLength (4B) |
| payloadLength (4B) |
| CompactContourHeader |
| RingMeta[ringCount] |
| PrimitiveMeta[primitiveCount] |
| primitivePayload[payloadLength] |
| trailer crc32 (4B) |
```

设计要求：

1. 使用小端编码，跨平台读取前必须显式转换。
2. 写入顺序采用临时文件 `*.tmp` + `fsync` + `rename`，防止半写文件被读取。
3. 读取时先检查 `magic/version/crc32`，失败视为缓存损坏并触发重建。

---

## 6. 处理流程详细设计

### 6.1 总流程

```mermaid
flowchart TD
    Start([收到 contour task]) --> CheckCancel0{取消标记?}
    CheckCancel0 -->|是| Cancelled0[返回 cancelled]
    CheckCancel0 -->|否| Guard[防御性复核授权描述]
    Guard --> Load[读取/下载 DXF]
    Load --> Size[文件大小校验]
    Size --> Hash[计算 SHA-256]
    Hash --> CacheCheck{缓存命中?}
    CacheCheck -->|是| Hit[更新 lastAccessedAt 并持久化 index.json]
    CacheCheck -->|否| Parse[实体解析]
    Parse --> Topology[闭环拼接与拓扑识别]
    Topology --> Semantic[语义图元投影/min-json]
    Semantic --> Normalize[单位换算/方向标准化/q3-qa]
    Normalize --> Persist[写入 .ctr]
    Persist --> Hit
    Hit --> CheckCancel1{取消标记?}
    CheckCancel1 -->|是| Cancelled1[返回 cancelled]
    CheckCancel1 -->|否| Success[返回 contour_id]
```

### 6.2 授权复核

虽然主控已完成授权，本模块仍需做防御性检查：

1. `sourceType=url` 时再次校验 scheme 为 `http/https`。
2. `sourceType=url` 时必须使用全局 `config.json -> contour.allowedDxfDomains` 做 host 白名单复核；空列表表示 URL 下载全部拒绝。
3. 白名单项支持 `host` 与 `host:port` 两种格式；域名项命中自身及其子域名，IP 字面量仍为精确匹配；带端口项按 URL 规范化后的有效端口比较。
4. `sourceType=local_path`时拒绝 UNC，检查 `canonicalPath` 是否为绝对路径。
5. 拒绝 `authorizedUrl` 和 `canonicalPath` 同时为空或同时存在。
6. `taskId/requestHash/morderNo` 不能为空，以便日志追踪和取消匹配。

HTTPS 下载实现约束：

1. 当前实现通过系统可执行 `curl` 完成 HTTPS 下载，并统一传入 `downloadCaCertPath` 做 CA 校验。
2. 该策略要求部署环境提供可调用的 `curl` 命令；Windows 使用 `curl.exe`，类 Unix 环境使用 `curl`。
3. 若部署环境启用了 `downloadHttpsEnabled=true` 却缺少可执行 `curl` 或 CA 文件无效，运行时应按 `DXF_PARSE_FAILED` 处理。

### 6.3 文件读取与大小校验

实现要求：

1. 网络下载采用流式读取，累计字节数超过 `maxDxfFileSizeMB` 立即中断。
2. 本地文件在完整读入前先做文件长度检查；若文件系统不提供准确长度，再采用分块读取并累计判断。
3. 超限视为制令级业务失败 `DXF_PARSE_FAILED`，不得写入缓存。

### 6.4 缓存命中路径

命中条件：

1. `dxfHash` 对应缓存索引存在。
2. `.ctr` 文件存在且校验通过。
3. 文件未被清理器删除或损坏。

命中后动作：

1. 更新缓存索引 `lastAccessedAt` 为当前时间（ISO 8601），并持久化 `index.json`（原子写入时序同 §7.3）。
2. 返回 `contour_id` 与几何摘要。
3. 不重新解析 DXF。

补充约束：

1. `lastAccessedAt` 更新是 LRU 超时判定的唯一参考时间源；不得用文件系统 `mtime/ctime/birthtime` 替代（见 §7.2.1）。
2. 若 `index.json` 暂时不可写（磁盘满/权限问题），命中仍可返回结果，但必须记录 `contour_cache_index_update_failed` 告警日志，且该条目的超时判定回退到 `updatedAt`（写入时间），直到索引恢复可写。

### 6.5 解析与实体标准化

支持实体：

| 实体类型 | 处理方式 |
| --- | --- |
| `LINE` | 语义投影保留 `L`；按原始端点参与闭环拼接 |
| `POLYLINE` | 语义投影保留 `P`；按顶点序列参与闭环拼接 |
| `ARC` | 语义投影保留 `A`；按圆心、半径、起止角参与拓扑和后续求解 |
| `CIRCLE` | 语义投影保留 `C`；单 primitive 即可形成完整 ring |
| `LWPOLYLINE` | 语义投影保留 `LW`；bulge 保留在 canonical 语义中 |
| `SPLINE` | 语义投影保留 `S`；控制点、结点和权重原样进入 canonical 语义 |

解析前置规则：

1. 先读取 `$INSUNITS`，统一转为 mm。
2. 再执行图层过滤，`DEFPOINTS` 永久忽略。
3. 对坐标做容差归并，避免端点因微小误差无法闭环。

### 6.6 闭环拼接与拓扑识别

#### 6.6.1 环构建算法

```text
build_loops(segments):
  1. 按端点建立邻接表，端点坐标按 epsilon 归桶
  2. 从未访问边开始深度遍历，拼出最大闭合链
  3. 若链首尾距离 <= epsilon，则记为 closed ring
  4. 若存在 open chain，则直接失败：开口轮廓
```

#### 6.6.2 外轮廓/孔洞判定

步骤：

1. 对每个闭环计算带符号面积与 AABB。
2. 对每个环执行包含关系判断，构建 parent-child 树。
3. 只允许一个顶层外轮廓；若存在多个顶层且彼此不包含，判定失败。
4. 顶层环为外轮廓，其直接子环为孔洞；更深层级在一期不支持，视为异常输入。

失败条件：

1. 开口轮廓。
2. 自交轮廓。
3. 多个并列顶层外轮廓。
4. 无法稳定判定孔洞归属。

### 6.7 语义量化与局部坐标规范化

#### 6.7.1 坐标与角度量化

量化公式：

$$
x_{q3} = round(x_{mm} \times 1000), \quad y_{q3} = round(y_{mm} \times 1000)
$$

角度量化公式：

$$
	heta_{qa} = round(\theta_{deg} \times 1000)
$$

约束：

1. `LINE/POLYLINE/LWPOLYLINE` 顶点、`ARC/CIRCLE` 的圆心与半径、`SPLINE` 的控制点全部按 `q3` 写入 `.ctr`。
2. `ARC` 起止角以及其他角度字段按 `qa` 写入 `.ctr`。
3. 量化只改变数值表达形式，不得改变 primitive 类型与边界语义。

#### 6.7.2 局部原点选择

局部原点选择：外轮廓 AABB 左下角，记录到 `localOriginX_q3`、`localOriginY_q3`。

派生规则：

1. `.ctr` 内所有坐标 payload 相对局部原点存储。
2. `bboxWidth_q3`、`bboxHeight_q3`、`outerArea_q6`、`netArea_q6` 仍作为摘要保留在 header 中。
3. 求解器若需要多边形或采样点列，只允许在 worker 内部基于 `.ctr` 瞬时派生，不得写回主缓存或覆盖 canonical primitive。

### 6.8 方向标准化

规则：

1. 外轮廓强制 CCW，面积应为正。
2. 孔洞强制 CW，面积应为负。
3. 若方向不符则反转 ring 内 primitive 顺序，并同步修正各 primitive 的走向字段。
4. `P/LW` 不重复写入闭合终点，ring 闭合由容器语义保证。

### 6.9 `contour_id` 与缓存索引

本详细设计不强制固定 `contour_id` 字符串格式，但必须满足：

1. 同一 `dxfHash` 命中同一缓存条目。
2. `contour_id` 可作为 `.ctr` 文件名 stem，且在文件系统中安全。
3. `contour_id` 与 `dxfHash` 的映射需记录到索引文件，重启后可恢复。
4. `.ctr` 文件与索引文件均存储于 `config.json -> contour.cacheDir` 指定的目录下（见 §7.1）。

推荐索引项：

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

时间字段语义：

- `updatedAt`：`.ctr` 文件写入时刻，仅在 `put()` 时设置，后续缓存命中不更新。
- `lastAccessedAt`：最近一次有效访问时刻，`put()` 时初始化为与 `updatedAt` 相同值，每次缓存命中时更新为当前时间并持久化到 `index.json`。此字段是 LRU 超时判定的唯一参考时间源（见 §7.2.1）。

---

## 7. 缓存与清理协同设计

### 7.1 缓存目录

轮廓 worker 写入 `geometry.processingRevision=1`，标记支持负法向 OCS 曲线转 WCS XY 的当前处理流程。按 DXF 内容哈希命中缓存时，只有处理版本一致且几何预处理有效才复用；缺少版本或版本不一致时，重新解析原图并覆盖同一缓存条目。这样升级程序后不会继续使用旧程序产生的偏移轮廓和错误孔分类。解析或预处理语义再次改变时，应同步提升处理版本。

轮廓缓存目录由全局 `config.json -> contour.cacheDir` 配置项控制：

1. 若 `contour.cacheDir` 为非空字符串，则使用该路径作为轮廓缓存根目录；支持绝对路径和相对于 `config.json` 所在目录的相对路径。
2. 若 `contour.cacheDir` 为空或未配置，则使用默认路径 `cache/contour/`（相对于 `config.json` 所在目录）。
3. 服务启动时必须确保缓存目录存在且可写；若目录不存在则自动创建，创建失败则记录 `contour_cache_dir_unavailable` 告警日志并拒绝启动。

缓存目录布局：

```text
{contour.cacheDir}/
  index.json
  CTR-xxxx.ctr
  CTR-yyyy.ctr
```

### 7.2 清理规则

1. 清理器只处理超过 `contour.cacheExpireHours` 的条目。
2. 若 `contour_id` 出现在 `activeContourRefs[(taskId, requestHash)]` 中，则视为 pinned，禁止删除。
3. 清理器删除文件前先删索引，删除失败需回滚索引状态并记录告警。
4. 若读取时发现索引存在但文件缺失，返回缓存 miss 并重建；若该条目属于运行中任务的 pin 集合，则由主控按系统性错误处理。

### 7.2.1 `lastAccessedAt` 更新机制（LRU 超时参考时间）

缓存超时判定以 `lastAccessedAt` 为起始参考时间，**不得使用文件系统修改时间 (`mtime`) 或新建时间 (`ctime/birthtime)`**，原因如下：

1. `.ctr` 文件在首次 `put()` 时写入后，缓存命中路径只读取 payload 不重写文件；文件 `mtime` 反映的是首次创建时间而非最近访问时间。
2. 若以文件创建时间作为超时起始参考，频繁使用的缓存条目也会在创建后 `cacheExpireHours` 小时被误删。
3. 不同操作系统对 `ctime/birthtime` 的语义不一致（Linux `ctime` 是 inode 变更时间而非创建时间），不可作为跨平台参考。

实现要求：

1. **缓存命中时必须更新 `lastAccessedAt`**：`load_by_id()` 返回有效文档后，必须将 `index.json` 中对应条目的 `lastAccessedAt` 更新为当前时间（ISO 8601 格式），并持久化索引文件。
2. **缓存写入时初始化 `lastAccessedAt`**：`put()` 写入新 `.ctr` 时，`index.json` 中对应条目的 `lastAccessedAt` 初始值等于 `updatedAt`（即写入时刻）。
3. **清理器判定依据**：清理器扫描 `index.json`，对每个非 pinned 条目计算 `now - lastAccessedAt > cacheExpireHours`；满足条件的条目进入删除候选集。
4. **索引持久化原子性**：`lastAccessedAt` 更新必须与 `index.json` 写入使用与 §7.3 相同的原子写入时序（tmp + rename），防止中途崩溃导致索引损坏。

### 7.2.2 清理器运行机制

清理器由 HTTP 主控进程管理，不依赖 contour worker 进程：

1. HTTP 主控启动时根据 `contour.cleanupIntervalHours` 创建定时清理线程（或定时器回调）。
2. 每次清理执行以下步骤：
   - 加载 `contour/index.json`。
   - 对每个条目检查 `now - lastAccessedAt > cacheExpireHours` 且不在 `activeContourRefs` pin 集合中。
   - 对满足条件的条目：先从索引中移除，再删除对应 `.ctr` 文件；文件删除失败时回滚索引并记录 `contour_cache_cleanup_file_delete_failed` 告警。
   - 持久化更新后的 `index.json`（原子写入时序）。
   - 记录 `contour_cache_cleanup_completed` 日志，包含 `expiredCount`、`pinnedCount`、`remainingCount`。
3. 清理器运行期间 contour worker 正常读写缓存；清理器与 worker 之间通过 `index.json` 文件锁或进程级互斥体协调，避免并发读写导致索引不一致。
4. 若 `index.json` 不存在或损坏，清理器跳过本次执行并记录 `contour_cache_index_missing` 告警；不主动删除任何 `.ctr` 文件。

### 7.3 原子写入时序

```text
write_ctr(record):
  1. serialize -> bytes
  2. write {contour_id}.ctr.tmp
  3. flush + fsync
  4. rename tmp -> .ctr
  5. update index.json
```

---

## 8. 取消与容错设计

### 8.1 安全检查点

本模块至少在以下节点检查取消标记：

1. 远程连接前。
2. 下载分块读取之间。
3. 本地文件打开后。
4. 实体解析前。
5. 拓扑识别完成后、写缓存前。

### 8.2 取消协议

1. 收到 `cancel` 立即回复 `cancel_ack`。
2. 在最近安全点停止执行，不再写入 `.ctr` 或结果消息。
3. 若已生成临时文件，需删除 `*.tmp`。
4. 最终回复 `cancelled`。

补充约束：

1. 取消只终止当前任务，不结束 `contour_worker` 进程本身；回复 `cancelled` 后该 `workerId` 返回 `idle`。
2. `shutdown` 是独立于 `cancel` 的生命周期指令，只在服务停机或启动清理旧实例时触发。
3. 若主控因超时/异常决定强制终止 worker，也必须在进程池内保留原 `workerId` 槽位并拉起替代进程复位该编号。

### 8.3 容错策略

| 场景 | 处理 |
| --- | --- |
| 解析库抛异常 | 捕获后映射为 `DXF_PARSE_FAILED` |
| 缓存文件 CRC 错误 | 删除损坏文件并重建 |
| URL 下载超时 | 视为 `DXF_PARSE_FAILED` |
| 非法单位值 | 降级为 mm，记录 `warn` |

---

## 9. 日志与指标

### 9.0 spdlog v1.17.0 初始化（轮廓提取进程）

轮廓提取进程使用 **spdlog v1.17.0** 异步 logger，命名为 `contour`，同时写控制台与滚动文件（详见 `system_design.md §11.1.1`）：

```cpp
init_logger("contour", "logs/contour.log", spdlog::level::info);
auto log = spdlog::get("contour");
```

业务字段通过 `nlohmann::json` 序列化后传入 `log->warn("{}", ctx.dump())` 输出，日志格式与全局约定保持一致。

### 9.1 关键日志点

#### 9.1.1 业务跳转日志

| 日志事件名 | 级别 | 触发时机 | 必含字段 |
| --- | --- | --- | --- |
| `contour_task_received` | info | 从主控接收到轮廓提取任务 | `taskId`、`requestHash`、`morderNo` |
| `contour_cache_hit` | info | 按 `dxfHash` 命中缓存，跳过解析 | `taskId`、`morderNo`、`contour_id`、`dxfHash` |
| `contour_cache_miss` | info | 缓存未命中，开始完整解析流程 | `taskId`、`morderNo`、`dxfHash` |
| `contour_serialized` | info | `CompactContourRecord` 写入 `.ctr` 完成 | `taskId`、`morderNo`、`contour_id`、`primitiveCount`、`ringCount` |
| `contour_cache_rebuilt` | info | 缓存条目损坏已删除并重新写入 | `taskId`、`morderNo`、`contour_id`、`dxfHash` |
| `contour_result_sent` | info | `contour_id` 引用已通过 IPC 回传主控 | `taskId`、`morderNo`、`contour_id` |
| `contour_cancel_ack` | info | 收到取消指令，已回复 `cancel_ack` | `taskId`、`stage` |

#### 9.1.2 关键风险点日志

| 日志事件名 | 级别 | 风险点 | 必含字段 |
| --- | --- | --- | --- |
| `dxf_access_denied` | warn | URL 不在白名单或本地路径穿越被拒绝 | `morderNo`、`sourceType`、`url_or_path`、`reason` |
| `allowed_domains_empty` | warn | `allowedDxfDomains=[]`，URL 下载全部拒绝（在启动时检测并输出一次） | — |
| `dxf_size_exceeded` | warn | DXF 文件超过 `maxDxfFileSizeMB`，制令级失败 | `morderNo`、`byteSize`、`limit_bytes` |
| `dxf_download_timeout` | warn | URL 下载超时，视为 `DXF_PARSE_FAILED` | `morderNo`、`url`、`elapsed_ms` |
| `topology_invalid` | warn | 拓扑识别失败（开口/自交/多顶层外轮廓） | `morderNo`、`reason`、`entity_count` |
| `unit_fallback` | warn | DXF `$INSUNITS` 非法，降级为 mm | `morderNo`、`raw_value` |
| `contour_cache_crc_error` | warn | `.ctr` 文件 CRC 校验失败，已删除并触发重解析 | `morderNo`、`contour_id`、`ctr_path` |
| `contour_cache_index_update_failed` | warn | 缓存命中后 `lastAccessedAt` 更新写入 `index.json` 失败（磁盘满/权限等） | `contour_id`、`reason` |
| `contour_cache_cleanup_completed` | info | 清理器完成一次扫描 | `expiredCount`、`pinnedCount`、`remainingCount` |
| `contour_cache_cleanup_file_delete_failed` | warn | 清理器删除 `.ctr` 文件失败，已回滚索引 | `contour_id`、`ctr_path`、`reason` |
| `contour_cache_index_missing` | warn | 清理器扫描时 `index.json` 不存在或损坏，跳过本次清理 | — |

### 9.2 指标建议

| 指标 | 类型 | 说明 |
| --- | --- | --- |
| `contour_parse_total` | counter | 总解析次数 |
| `contour_cache_hit_total` | counter | 缓存命中次数 |
| `contour_parse_duration_ms` | histogram | 单制令解析耗时 |
| `contour_primitive_count` | histogram | 语义 primitive 数量分布 |
| `dxf_size_bytes` | histogram | DXF 文件大小分布 |

---

## 10. 测试设计

### 10.1 单元测试

1. `$INSUNITS` 单位换算测试。
2. 图层过滤白名单/关键字排除双模式测试。
3. `ARC/CIRCLE/LWPOLYLINE bulge/SPLINE` 写入 `.ctr` 后 primitive 类型与关键参数保持不变测试。
4. CCW/CW 方向标准化测试。
5. 开口、自交、多顶层外轮廓识别测试。

### 10.2 集成测试

1. URL 模式和本地路径模式授权成功路径。
2. `allowedDxfDomains=[]` 时 URL 被拒绝。
3. 缓存 miss -> 写入 -> 再次命中。
4. 运行中任务 pin 期间清理器不删除 `.ctr`。
5. 取消发生在下载、解析、写缓存前的不同阶段。
6. 缓存命中后 `lastAccessedAt` 更新：命中前 `lastAccessedAt=T1`，命中后 `lastAccessedAt` 变为当前时间 `T2 > T1`，且 `index.json` 已持久化。
7. 清理器超时淘汰：构造 `lastAccessedAt` 超过 `cacheExpireHours` 的条目，触发清理后 `.ctr` 和索引均被删除。
8. 清理器 pin 保护：构造超时条目但 `contour_id` 在 `activeContourRefs` 中，触发清理后该条目不被删除。
9. 清理器文件删除失败回滚：构造超时条目但 `.ctr` 文件设为不可删除（权限锁定），清理后索引条目保留且记录 `contour_cache_cleanup_file_delete_failed` 告警。
10. `index.json` 不可写时的降级：缓存命中但 `index.json` 写入失败，仍返回结果但记录 `contour_cache_index_update_failed` 告警，超时判定回退到 `updatedAt`。

### 10.3 回归样本池建议

至少准备以下 DXF 基线样本：

1. 单外轮廓、无孔洞。
2. 单外轮廓、多个孔洞。
3. 含 `ARC`、`CIRCLE`、`LWPOLYLINE bulge`、`SPLINE` 的混合图形。
4. 非法样本：开口、自交、多顶层并列外轮廓、超大文件。

---

## 11. 实施约束与交付清单

1. 解析库优先采用 `libdxfrw`；拓扑和基础几何建议组合使用 `CGAL`、`Boost.Geometry`、`Clipper2`；日志采用 `spdlog v1.17.0`（logger 名称 `contour`）。
2. 所有几何内部计算统一使用 mm、`q3` 和 `qa` 定点；`.ctr` 必须保留 DXF 原始 primitive 语义，不允许在 contour 模块落盘前离散化。
3. `.ctr` 文件与缓存索引的读写必须有版本号，避免未来结构升级无法兼容。
4. 轮廓提取进程需要交付以下代码单元：

   - `contour_worker_main.*`
   - `dxf_source_loader.*`
   - `dxf_parser_adapter.*`
   - `topology_builder.*`
   - `contour_normalizer.*`
  - `semantic_ctr_builder.*`
   - `compact_contour_serializer.*`
   - `contour_cache_store.*`
  - 与其他模块共享的读取/语义工具统一位于 `src/common/core/contour_cache_reader.h`、`src/common/core/semantic_contour_utils.h`

本文档作为轮廓提取模块的详细设计基线，后续若 `CompactContourRecord` 或 `.ctr` 文件协议升级，应同步更新缓存格式、取消语义与测试样本章节。
