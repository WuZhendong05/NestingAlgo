# CNC 套料算法系统 — 系统概要设计

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 定义套料算法系统的顶层架构、模块划分、进程模型、通信机制和运维策略 |
| 适用对象 | 架构师、后端开发、算法开发、前端开发、运维、测试 |
| 版本 | V3.0 |
| 更新日期 | 2026-06-04 |
| 修订说明 | V3.0 架构升级：新增结果投射模块（`projection_worker`）作为独立进程，将原 nesting 模块中的结果组装、SVG/DXF 生成职责剥离到投射模块；nesting 模块输出精简为纯算法结果（`PlacementPlan`），实现算法与展示完全解耦；HTTP 主控任务执行链路从 contour→nesting 扩展为 contour→nesting→projection；进程池配置新增 `projectionWorkerCount`；新增设计决策 D-29（投射模块独立进程） |
| 历史修订 | V2.7 架构师三次校核（基于 V2.2）：明确 §7.1 进程模型为”spawn-per-task 当前基线”与”长驻进程池目标架构”两个阶段，消除文档矛盾；§7.2 新增 IPC 消息实现状态声明表；补充 §7.2.1 `.ctr` 缺失重试与幂等写保护；补充 §7.2.2 多轮廓进程取消路由与 SIGKILL 消息丢弃规则；重写 §7.3 加入退避熔断、Windows 强制终止机制、忙时心跳语义；补充 §7.4 Windows 信号等价；优化 §9.2 并发控制规则（轮廓阶段容量精确定义、部分制令失败推进策略、`waiting_nesting` 公平性与积压上限）；新增 §3.5.1.2 `taskVersionStore` 持久化策略；§3.5.1.1 增加重启清理孤儿临时文件步骤；`activeTaskTable` 新增 `contourWorkerIds[]` 支持多轮廓进程取消路由；新增 `GET /tasks/{taskId}` 可选 `stage` 调试字段与 `errorId` 可重试/不可重试分类；新增设计决策 D-22～D-28 及对应风险缓解；2026-05-26 补充 `.ctr` 为保留全部 DXF primitive 语义的 canonical geometry format，并明确 HTTP/系统层仅消费 `.ctr` 引用与投影结果，任何点列/采样视图仅为 worker-local 瞬时数据；同步补充结果编辑模块预览/编辑双模式；2026-05-29 新增板材结果文件交付链路 |
| 本次补充 | 2026-06-04 新增结果投射模块（projection_worker），nesting 模块输出精简为 PlacementPlan，算法与展示完全解耦 |
| 关联文档 | `prd.md`（V3.2）、`api.md` |

---

## 2. 系统架构总览

### 2.1 架构原则

1. **多进程隔离**：轮廓提取、套料计算与结果投射为独立 OS 进程，崩溃不互相影响。
2. **主控协调**：HTTP 业务模块作为主控进程，统一管理子进程生命周期、任务调度和健康监控。
3. **配置驱动**：所有运行参数（进程数、队列深度、超时等）通过 `config.json` 集中管理。
    其中 HTTP 响应 gzip 压缩由全局配置 `server.gzipEnabled` 控制；服务启动时按该布尔值调用 `httplib::Server::set_compress(...)`，字段缺省时按关闭处理。
    同时，HTTP 监听端口必须按单实例独占方式绑定；无论 Windows 还是 Linux，只要目标端口已被其他进程占用，`http_server` 都必须在启动阶段立即报错退出，不得依赖 `SO_REUSEADDR/SO_REUSEPORT` 继续监听。
    同时，顶层全局配置 `debugMode` 作为唯一调试开关：`true` 时保留 contour 调试导出与 nesting worker 导出的本地 `svg/dxf` 文件，`false` 时在任务成功持久化终态结果后由 HTTP 主控自动清理 nesting 结果文件。
4. **无框架依赖**：前端可视化组件纯 HTML5+JS，不依赖任何第三方框架或 CDN。
5. **私有化部署优先**：所有依赖自包含，不假设外网可达。
6. **JSON 统一解析**：所有 JSON 解析、对象映射、序列化与反序列化统一使用 `nlohmann/json`，不得混用其他 JSON 库。
7. **边界硬约束**：HTTP 主控只允许依赖公共 DTO、配置和 IPC 契约；不得直接 include 或 link contour/nesting 的解析、缓存、拓扑、预处理、求解与结果校验实现。

### 2.2 五大模块

| 模块 | 进程模型 | 职责 |
| --- | --- | --- |
| HTTP 业务模块 | **主控进程**（单实例） | HTTP 接口、任务队列、幂等缓存、子进程调度与健康管理；消费投射模块返回的板材结果文件清单，调用文件上传接口回填 SVG/DXF 文件 key；仅经由 IPC 调度 contour/nesting/projection worker |
| 轮廓提取模块 | **独立工作进程**（N 实例，可配置） | DXF 下载/读取、轮廓解析、缓存写入 |
| 套料算法模块 | **独立工作进程**（M 实例，可配置） | **纯算法**：套料优化计算、余料回填；输出 `PlacementPlan`（放置坐标 + 板材元数据 + 统计摘要），不涉及结果组装、SVG/DXF 生成或文件导出 |
| 结果投射模块 | **独立工作进程**（P 实例，可配置） | 接收套料算法的 `PlacementPlan`，执行结果组装（编号、坐标换算、利用率计算）、板材正/反面 SVG 预览生成、DXF 工程图导出、结果自验证，输出完整 `BusinessResult` + 本地文件 manifest |
| 结果编辑模块 | **浏览器端插件**（纯 HTML/JS） | 二维可视化渲染、基于结构化结果本地生成板级正反面预览 SVG、人工拖拽编辑、添加工件、两点测量、底部信息栏联动、提交外部业务系统 |

### 2.3 系统拓扑图

```mermaid
flowchart TB
    ExtSys["外部业务系统\n(排产池 / 审核 / 下游传递)"]

    subgraph Main["① HTTP 业务模块（主控进程）"]
        direction TB
        API["HTTP Server · RESTful API\nPOST /nest\nGET /tasks/{taskId}\nPOST /tasks/{taskId}/cancel"]
        Sched["任务调度引擎\n优先级队列 | 幂等缓存 LRU | 状态机管理"]
        PPM["子进程管理器 ProcessPool\n健康监控/心跳检测 | 僵死检测/自动重启 | 负载均衡/任务分发"]
        API --> Sched --> PPM
    end

    subgraph CW["② 轮廓提取工作进程 ×N"]
        direction TB
        C1["DXF 获取\nURL下载 / 本地读取"]
        C2["实体解析\nLINE/POLYLINE/ARC/CIRCLE/LWPOLYLINE/SPLINE"]
        C3["拓扑识别\n外轮廓 + 孔洞 | 合法性校验"]
        C4["语义规范化 & 缓存\n完整 primitive 语义 | q3/qa 定点"]
        C1 --> C2 --> C3 --> C4
    end

    subgraph NW["③ 套料算法工作进程 ×M"]
        direction TB
        N1["排样优化引擎\nlibnest2d 核心求解 + SVGNest C++ 迁移版轮廓预处理"]
        N2["硬约束校验\n间距/刀具/深度/留边/minSheet"]
        N3["完整成板 + 最小废料组合目标求解"]
        N4["余料回填迭代"]
        N5["输出 PlacementPlan\n纯坐标 + 板材元数据 + 统计摘要"]
        N1 --> N2 --> N3 --> N4 --> N5
    end

    subgraph PW["④ 结果投射工作进程 ×P"]
        direction TB
        P1["结果组装\nPlacementPlan → BusinessResult\n编号/坐标换算/利用率计算"]
        P2["SVG 预览生成\n板材正/反面 previewSvg"]
        P3["DXF 工程图导出\n板材正/反面 dxf"]
        P4["结果自验证\n几何合法性 / 编号唯一性"]
        P1 --> P2 --> P3 --> P4
    end

    subgraph FE["⑤ 结果编辑模块（浏览器端）"]
        direction TB
        F1["预览与渲染\n非编辑模式: 基于 contours[] + sheets[].parts[] 本地生成正反面预览 SVG\n编辑模式: Canvas 二维绘制板材/零件/孔洞 | 轮廓高亮/选中态 | 视图缩放/平移"]
        F2["交互编辑\n平移/旋转/删除 | 失败池拖入 | 底部信息栏联动 | 完成应用后同步刷新本地预览 SVG 缓存"]
        F3["编辑结果提交\n仅提交到外部业务系统 | 不回调算法服务"]
        F1 --> F2 --> F3
    end

    ExtSys -->|"HTTP/JSON"| Main
    Main -->|"IPC 管道/消息队列"| CW
    Main -->|"IPC 管道/消息队列"| NW
    Main -->|"IPC 管道/消息队列"| PW
    NW -->|"PlacementPlan 文件"| PW
    Main -.-|"JSON 结果加载"| FE
```

---

## 3. 模块一：HTTP 业务模块（主控进程）

### 3.1 定位

HTTP 业务模块是整个系统的**唯一入口和调度中枢**，以单一主进程运行，负责对外提供 RESTful API、对内协调所有工作进程。

### 3.2 内部组件

```mermaid
flowchart TD
    subgraph HTTPModule["HTTP 业务模块内部结构"]
        Server["HTTP Server\n路由注册 | 中间件链 | 请求体解析与校验\nAPI Key认证 / 参数校验 / 请求日志"]
        Sched["任务调度引擎 TaskScheduler\n优先级队列(FIFO) | 状态机管理器 | 幂等缓存LRU taskCache"]
        PPM["子进程管理器 ProcessPoolManager\n进程池(N+M) | 心跳检测(定时Ping) | 僵死重启(自动Fork)\n负载均衡(轮询) | 优雅关闭(SIGTERM) | 退出码分析"]
    end
    Server --> Sched --> PPM
```

### 3.3 任务状态机

```mermaid
stateDiagram-v2
    direction TB

    [*] --> QUEUED : POST /nest 参数校验通过 (202 Accepted)
    QUEUED --> RUNNING : 调度器出队，分配工作进程
    QUEUED --> CANCELLED : POST /cancel\n直接终态，无需 CANCELLING

    RUNNING --> SUCCESS : 套料完成，所有制令完整成板
    RUNNING --> FAILED : 业务性失败（利用率/预检/解析）\n→ 返回 result + 已完整成板部分\n或系统性失败（超时/异常/取消超时）\n→ 不返回 result
    RUNNING --> CANCELLING : POST /cancel

    CANCELLING --> CANCELLED : 工作单元安全停止\n（≤30s，超时强制终止）

    SUCCESS --> [*]
    FAILED --> [*]
    CANCELLED --> [*]
```

状态转换规则：

| 源状态 | 目标状态 | 触发条件 |
| --- | --- | --- |
| — | `QUEUED` | 参数校验通过，入队成功 |
| `QUEUED` | `RUNNING` | 调度器分配工作进程 |
| `QUEUED` | `CANCELLED` | 收到取消请求（直接终态，无需 CANCELLING） |
| `RUNNING` | `CANCELLING` | 收到取消请求 |
| `CANCELLING` | `CANCELLED` | 工作单元安全停止 / 30s 超时强制终止 |
| `RUNNING` | `SUCCESS` | 套料完成，所有制令完整成板 |
| `RUNNING` | `FAILED` | 业务性失败（利用率/预检/解析），或系统性失败（超时/异常） |

### 3.4 API 认证与安全

所有接口强制 API Key 认证（`config.json` 中 `security.apiKey` 非空且不为 `"*"` 时）：

```mermaid
flowchart LR
    Req(["请求"]) --> Extract["提取 X-Api-Key 头"]
    Extract --> Compare{"比对 config.security.apiKey\n非空且不为 *"}
    Compare -->|匹配| BizLogic["进入业务逻辑"]
    Compare -->|"不匹配 / 缺失"| Reject["HTTP 401\n{code: UNAUTHORIZED}"]
```

### 3.4.1 DXF 资源访问安全时序

DXF 访问控制必须在真正发起网络或磁盘 IO 之前完成。访问授权职责放在主控进程，轮廓进程只消费已净化的资源描述，不能直接使用用户请求中的原始 `planarGraphKey`。

```mermaid
flowchart LR
    Req["POST /nest 已通过 API Key 与参数校验"] --> Split["逐条 productionOrder 判定资源模式\nURL / 本地绝对路径 / 文件 Key"]
    Split --> UrlCheck["URL 模式\nscheme 仅允许 http/https\nhost 命中 contour.allowedDxfDomains\n域名项支持子域名匹配"]
    Split --> PathCheck["本地路径模式\n拒绝 UNC\n规范化路径\n解析最终真实路径"]
    Split --> FileKeyCheck["文件 Key 模式\nPOST {contour.apsFilePreviewUrl} (FB-MES V1.2)\nContent-Type: application/json\n请求体: [\"<planarGraphKey>\"]\n从响应 data[0].url 字段提取下载 URL\n提取后同 URL 模式做 scheme/host 校验"]
    FileKeyCheck --> UrlCheck
    UrlCheck --> Descriptor["主控生成 dxfAccessDescriptor\n仅含经授权 URL 或 canonicalPath"]
    PathCheck --> Prefix{"最终真实路径位于 allowedDxfBaseDirs 内?"}
    Prefix -->|是| Descriptor
    Prefix -->|否| Fail["该制令标记失败\nDXF_PARSE_FAILED"]
    Descriptor --> Worker["轮廓进程按授权描述访问资源\n并做防御性复核"]
```

落地规则：

1. 主控进程对每个 `productionOrders[].planarGraphKey` 先做模式识别与授权校验，再决定是否派发给轮廓进程。
2. 本地路径模式在 Windows 上除拒绝 UNC 路径外，还需解析目录联接（junction）、符号链接或其他 reparse point；校验对象是最终真实路径，而不是原始字符串前缀。
3. 轮廓进程 IPC 入参不再接收原始 `planarGraphKey`，而是接收 `dxfAccessDescriptor`：`sourceType`、`authorizedUrl` 或 `canonicalPath`、`morderNo`、`taskId`、`requestHash`。
4. 安全校验失败属于制令级业务失败：写入 `failureDetails[morderNo]`，错误码为 `DXF_PARSE_FAILED`，其余制令继续执行。
5. 轮廓缓存键仍以 DXF 内容 SHA-256 为准；安全描述只决定“能否访问”，不参与轮廓缓存键计算。
6. `contour.allowedDxfDomains=[]` 明确表示**禁止所有 URL 下载**，仅允许本地路径模式；空数组不是“放开所有域名”。白名单项支持 `host` 与 `host:port`；域名项命中自身及其子域名，IP 字面量保持精确匹配。

### 3.5 幂等、版本索引与缓存

> **已知行为 — 浮点截断**：请求体规范化步骤将所有浮点数四舍五入保留 3 位小数，这是一种有意的精度截断。相差小于 `0.0005` 的浮点参数在规范化后将产生相同 `requestHash` 并命中同一缓存版本。调用方若需强制触发新一轮计算（而非复用缓存），应使用不同 `taskId` 提交，而不是依赖微小的参数差异。

```mermaid
flowchart TD
    Start(["POST /nest 请求"]) --> Normalize["① 规范化请求体（六条规则）\n• 排除 taskId 字段\n• 过滤 quantity=0 的制令\n• productionOrders 按 morderNo 升序，pbToolList 按 toolNo 升序\n• sheets 按 sizeType、sheetId 升序\n• timeoutSeconds / sheets[].utilization 缺省回填默认值\n• 浮点保留 3 位小数（四舍五入）"]
    Normalize --> Hash["② 计算 requestHash (SHA-256)"]
    Hash --> Exact{"③ 查询 taskVersionStore[(taskId, requestHash)]"}
    Exact -->|命中| ExactHit["返回该版本当前状态/结果\n不重复入队"]
    Exact -->|未命中| Latest{"④ 查询 latestTaskIndex[taskId]"}
    Latest -->|无记录| Accept["受理新版本并写入 QUEUED"]
    Latest -->|终态版本| Accept
    Latest -->|"QUEUED / RUNNING / CANCELLING"| Supersede["对旧最新版本发起 supersede 取消\n并受理新版本"]
    Supersede --> Accept
    Accept --> Switch["原子更新 latestTaskIndex -> 新 requestHash"]
```

### 3.5.1 任务版本存储模型

| 存储对象 | 键 | 内容 | 用途 |
| --- | --- | --- | --- |
| `taskVersionStore` | `(taskId, requestHash)` | 完整请求快照、状态、提交/完成时间戳、`lastAccessedAt`、`failureSummary`、完整 `result`、取消元数据、`supersededByRequestHash` | 幂等命中、历史版本保留、LRU 淘汰主体 |
| `latestTaskIndex` | `taskId` | `latestRequestHash`、最新状态、提交/开始/完成时间、是否终态 | 支撑 `GET /tasks/{taskId}` 始终返回最新版本 |
| `activeTaskTable` | `(taskId, requestHash)` | `workerType`、`contourWorkerIds[]`（轮廓阶段多值）/ `nestingWorkerId`（套料阶段单值）、`stage`、`cancelRequestedAt`、最近心跳、取消原因 | 取消路由、超时控制、进程故障归因；轮廓阶段一个任务可有多个并发 contour 进程，取消时需逐一路由 |

落地规则：

1. `POST /nest` 先查 `taskVersionStore[(taskId, requestHash)]`。若命中，则直接返回该版本的当前状态或终态结果，不重复创建队列项。
2. `GET /tasks/{taskId}` 只通过 `latestTaskIndex[taskId]` 解析到最新版本；即使旧版本仍保留在 `taskVersionStore` 中，也不参与任务查询结果选择。
3. 当同一 `taskId` 收到不同 `requestHash` 的新请求时，主控进程先对旧最新版本写入 `supersededByRequestHash=<newHash>`，再受理新版本，并在新版本进入 `QUEUED` 时原子切换 `latestTaskIndex`。
4. `taskCacheCapacity` 以 `(taskId, requestHash)` 版本条目数为容量基线，但 `QUEUED/RUNNING/CANCELLING` 条目属于**活跃版本**，不得作为 LRU 候选；因此在活跃版本较多时，总条目数允许短时高于 `taskCacheCapacity`，待存在可淘汰终态条目时再收敛。
5. LRU 候选集合为所有终态条目（`SUCCESS/FAILED/CANCELLED`），**但处于 `finishedAt + cache.minResultRetentionSeconds` 保护窗口内的终态版本不得被淘汰**；超出保护窗口后才进入正常 LRU 候选。这确保调用方在套料完成后的短时间内可通过 `GET /tasks/{taskId}` 可靠获取结果。
6. 若被淘汰条目恰为 `latestTaskIndex[taskId]` 当前指向的终态版本，主控进程必须在同一原子更新内同步删除该 `latestTaskIndex` 映射；后续 `GET /tasks/{taskId}` 或 `POST /tasks/{taskId}/cancel` 统一按 `TASK_NOT_FOUND` 处理。
7. `activeTaskTable` 仅保存运行态路由与监控信息，不能替代 `taskVersionStore` 的版本快照；活跃版本只有在进入终态且解除运行态 pin 后，才可进入 LRU 候选集合。
8. 主控进程重启后需先恢复 `taskVersionStore` 与 `latestTaskIndex`；恢复流程必须包含孤儿任务修正步骤（见下文），确保所有残留的 `RUNNING/CANCELLING` 版本都落入终态后才开放对外服务。

#### 3.5.1.1 重启后孤儿任务修正规则

服务启动完成、对外接受请求**之前**，`RecoveryManager` 必须执行以下步骤：

1. 扫描 `taskVersionStore` 中所有 `taskStatus ∈ {QUEUED, RUNNING, CANCELLING}` 的版本（孤儿候选集合）。
2. 对每个孤儿版本：
   - 将 `taskStatus` 设置为系统性 `FAILED`。
   - 写入 `failureSummary = "服务重启，任务中止（service_restarted）"`。
   - 置 `result = null`（系统性 FAILED 不返回业务结果）。
   - 更新 `finishedAt` 为当前时间。
3. 对 `latestTaskIndex` 中所有指向孤儿版本的条目，同步将 `latestStatus` 更新为 `FAILED`、`isTerminal = true`。
4. 清空 `activeTaskTable`（恢复时运行态表必须为空，旧条目全部失效）。
5. 扫描 `contourCacheDir` 下所有 `*.ctr.tmp` 孤儿临时文件并删除；孤儿临时文件由进程半写后崩溃遗留，重启前必须清除，防止后续缓存读取到不完整内容。
6. 持久化修正后的快照，记录 `WARN` 日志 `orphan_tasks_recovered`，包含孤儿任务数量、各 `(taskId, requestHash)` 和已删除临时文件列表。

此步骤确保重启后不存在永远处于 `RUNNING` 的版本，`GET /tasks/{taskId}` 和 `POST /tasks/{taskId}/cancel` 对所有历史任务均能返回确定性终态结果。

#### 3.5.1.2 `taskVersionStore` 持久化策略

`taskVersionStore` 是重启恢复和孤儿任务修正的基础，**必须持久化**；纯内存实现会导致重启后所有历史版本丢失，孤儿修正逻辑形同虚设。

| 属性 | 要求 |
| --- | --- |
| **存储介质** | 本地文件（推荐 JSON Lines 快照 + 增量追加日志）或嵌入式 KV（如 LMDB / SQLite）；禁止仅内存存储 |
| **写入时机** | 每次状态机迁移后立即落盘（write-ahead / append-only）；`finishedAt` 与 `result` 在终态写入时原子刷盘 |
| **读取时机** | 主控启动时加载全量快照；增量日志回放到最新状态后再开放对外服务 |
| **fsync 要求** | 终态写入（`SUCCESS` / `FAILED` / `CANCELLED`）必须 `fsync` 后才可回传 HTTP 响应；过渡态允许异步刷盘 |
| **原子性** | 快照写入采用临时文件 + rename；增量日志追加为原子追加（O_APPEND） |
| **容量** | 受 `taskCacheCapacity` LRU 约束；LRU 淘汰时同步删除对应存储条目 |
| **跨平台** | Windows 下用 `FlushFileBuffers`；Linux 下用 `fsync`；由 `StorageAdapter` 抄象层隔离 |

> **最小实现路径**：一期可采用单文件 JSON 快照（启动时全量加载，每次状态迁移追加写 journal），重启时回放 journal 重建内存状态；生产运营时替换为 LMDB 以支持大 `taskCacheCapacity`。

### 3.5.2 版本化读写语义

| 场景 | 处理语义 |
| --- | --- |
| 相同 `taskId` + 相同 `requestHash` 再次 `POST /nest` | 命中同一版本；若版本仍在 `QUEUED/RUNNING/CANCELLING`，返回该版本当前状态；若已终态，直接返回缓存结果 |
| 相同 `taskId` + 不同 `requestHash`，旧最新版本为终态 | 直接创建新版本，旧版本保留 |
| 相同 `taskId` + 不同 `requestHash`，旧最新版本为 `QUEUED/RUNNING/CANCELLING` | 旧版本进入 supersede 取消流程；新版本一经受理即成为 `latestTaskIndex` 指向版本 |
| 某 `taskId` 的当前最新版本被 LRU 淘汰 | 同步删除 `latestTaskIndex[taskId]`；后续查询/取消返回 `TASK_NOT_FOUND` |
| `GET /tasks/{taskId}` | 始终返回 `latestTaskIndex` 指向版本，不暴露旧版本选择逻辑 |

---

## 4. 模块二：轮廓提取模块（独立工作进程）

### 4.1 定位

每个轮廓提取进程是**独立的 OS 进程**，通过 IPC 接收主控进程分发的轮廓提取任务，完成 DXF 解析后回传结构化轮廓数据。

### 4.2 进程配置

| 配置项 | 说明 | 默认值 |
| --- | --- | --- |
| `workers.contourWorkerCount` | 轮廓提取进程池大小 | 2 |
| 说明 | 在全局 `config.json` 中独立配置，只控制 contour 进程池，不与 nesting 共用 | — |
| 进程模型 | 每个进程独立，互不共享内存 | — |
| 调度策略 | 主控进程轮询分发（空闲优先） | — |

### 4.3 内部流程

```mermaid
flowchart TD
    Fork(["主控进程 Fork → 进程启动"]) --> Wait["等待任务消息\nIPC 接收 stdin/pipe/socket"]
    Wait -->|收到任务| SecCheck["接收 dxfAccessDescriptor\n防御性复核\n域名白名单 | 路径穿越防护 | UNC/符号链接"]
    SecCheck --> Fetch["DXF 获取\n仅访问经主控授权的 URL 或 canonicalPath"]
    Fetch --> SizeCheck["文件大小校验\n> maxDxfFileSizeMB → DXF_PARSE_FAILED"]
    SizeCheck --> SHA["SHA-256 计算\n查询轮廓缓存"]
    SHA -->|缓存命中| IPC["IPC 返回 contour_id\n几何数据经 .ctr 缓存文件中转"]
    SHA -->|缓存未命中| Parse["DXF 解析\n$INSUNITS读取 | 图层过滤 | 实体提取\nLINE/POLYLINE/ARC/CIRCLE/LWPOLYLINE/SPLINE"]
    Parse --> Topology["拓扑识别\n单顶层外轮廓 + 孔洞 | 开口/自交/并列顶层外轮廓校验"]
    Topology --> Semantic["语义规范化\n保留 LINE/POLYLINE/LWPOLYLINE/ARC/CIRCLE/SPLINE"]
    Semantic --> WriteCache["写入语义 .ctr 缓存"]
    WriteCache --> IPC
    IPC --> Loop(["等待下一个任务 → 循环"])
    Loop --> Wait
```

### 4.4 轮廓缓存

| 属性 | 说明 |
| --- | --- |
| 缓存键 | DXF 文件内容 SHA-256（与 URL/路径无关） |
| 存储位置 | `cache.contourCacheDir` |
| 过期策略 | LRU，从 `lastAccessedAt`（最后访问时间）起算 `cache.cacheExpireHours`；不得使用文件系统 `mtime/ctime/birthtime` 替代 |
| 清理周期 | `cache.cleanupIntervalHours` |

补充约束：

1. `maxDxfFileSizeMB` 必须在完整读入解析前完成校验；超限直接判定该制令 `DXF_PARSE_FAILED`，且不写入轮廓缓存。
2. 任何被 `activeContourRefs[(taskId, requestHash)]` 引用的 contour cache artifacts（至少包括 `.ctr`）在任务终态前都视为 pinned；若启用调试导出文件则一并视为 pinned；缓存清理器不得删除 pinned 文件。
3. `activeContourRefs` 写入（pin 操作）与缓存清理器扫描之间必须使用互斥锁（或读写锁）保护临界区；禁止在无锁状态下同时读写 `activeContourRefs` 映射和执行文件删除，以防“刚加入 pin 集合的条目被清理器同时删除”的 race。
4. 缓存命中时必须更新 `index.json` 中对应条目的 `lastAccessedAt` 为当前时间并持久化；此更新是 LRU 超时判定的唯一参考时间源（详见 `contour_design.md §7.2.1`）。
5. 清理器由 HTTP 主控进程按 `contour.cleanupIntervalHours` 定时触发，扫描 `index.json` 中 `now - lastAccessedAt > cacheExpireHours` 且不在 pin 集合中的条目进行删除；详见 `contour_design.md §7.2.2`。

### 4.5 DXF 单位换算规则

读取 DXF 头部 `$INSUNITS` 变量确定原始单位，统一换算为 mm 后再进行轮廓识别。

读取优先级：`$INSUNITS` 变量 → 文件头注释 → 默认 mm（系数 1）。

| `$INSUNITS` 值 | 含义 | 换算系数（→ mm） | 备注 |
| --- | --- | --- | --- |
| `0` | 无单位 | 1 | 视为 mm |
| `1` | 英寸（Inch） | 25.4 | — |
| `4` | 毫米（mm） | 1 | — |
| `5` | 厘米（cm） | 10 | — |
| `6` | 米（m） | 1000 | — |
| 其他 | 不支持的值 | 1（降级） | 记录 `WARN` 日志；**不因此使制令失败**（HC-02 确认） |

### 4.6 图层过滤双层策略

配置项 `nesting.allowedLayerNames` 控制模式切换：

```mermaid
flowchart TD
    Start(["图层过滤决策"]) --> Check{"allowedLayerNames 非空?"}
    Check -->|"是 · 白名单模式"| Whitelist["仅处理白名单内图层\n其余图层全部忽略"]
    Check -->|"否 · 关键字排除模式（默认）"| KeywordExclude["忽略图层名含以下关键字的图层\nannotation / dimension / text / title\n（大小写不敏感）"]
    Whitelist --> Always["始终忽略 DEFPOINTS 图层\n（两种模式均生效）"]
    KeywordExclude --> Always
```

### 4.7 轮廓 ring 方向标准化

| 轮廓类型 | ring 方向 | 带符号面积（Shoelace 公式） |
| --- | --- | --- |
| 外轮廓 | **逆时针（CCW）** | 正值 |
| 孔洞 | **顺时针（CW）** | 负值 |

标准化算法：计算带符号面积；若实际方向不符则反转 ring 内 primitive 顺序并同步修正 primitive 走向字段，确保后续 `contains` 拓扑判断一致性。

### 4.8 轮廓紧凑数据结构与语义 JSON 投影

为同时满足“数据占用小”“准确表达外轮廓/内孔”“保留 CNC 图元语义”“便于排料算法高效计算”四个目标，系统在**内部计算、缓存与算法输入层**统一采用保留全部 DXF primitive 语义的紧凑轮廓结构，在**对外 API 层**使用 `ContourDefinition.geometry = SemanticContourJson` 作为该结构的 JSON 投影。核心原则如下：

1. **单一 canonical 几何源**：`.ctr` 既是轮廓缓存，也是套料算法读取的唯一 canonical geometry format；任何求解视图都只能从 `.ctr` 派生。
2. **语义保真**：`LINE/POLYLINE/LWPOLYLINE/ARC/CIRCLE/SPLINE` 必须以原始 primitive 类型写入 `.ctr`，不得在轮廓阶段统一降级为展开点列。
3. **ring + primitive 双层索引**：外轮廓和孔洞通过 `RingMeta` 定位，每个 ring 再通过 `PrimitiveMeta` 引用本环 primitive 序列，避免为保留语义而引入对象树膨胀。
4. **定点整数表达**：坐标统一使用 `q3`，角度统一使用 `qa`，在保留 primitive 类型的前提下减少浮点误差并保持跨平台稳定序列化。
5. **局部坐标归一化**：以外轮廓包围盒左下角为局部原点存储 primitive 数值载荷，降低坐标量级，提升缓存压缩率与 CPU cache 命中率。
6. **重派生数据按需瞬时化**：若某几何内核需要折线、采样点列、NFP 输入轮廓或旋转包围盒，只允许在套料 worker 内存中临时派生，不写回主轮廓缓存。

#### 4.8.1 内部结构定义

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

struct CompactContourRecord {
    CompactContourHeader header;
    std::vector<RingMeta> rings;
    std::vector<PrimitiveMeta> primitives;
    std::vector<std::byte> payload;
};
```

字段语义：

| 结构 | 字段 | 说明 |
| --- | --- | --- |
| `CompactContourHeader` | `primitiveCount` / `ringCount` / `holeCount` | 整个轮廓的总 primitive 数、总环数和内孔数；约定 `rings[0]` 永远为外轮廓，`rings[1..]` 为孔洞 |
| `CompactContourHeader` | `localOriginX_q3` / `localOriginY_q3` | 局部坐标系原点；对外恢复坐标时再叠加该偏移 |
| `CompactContourHeader` | `bboxWidth_q3` / `bboxHeight_q3` | 外轮廓包围盒宽高，供快速越界判断和板面粗筛 |
| `CompactContourHeader` | `outerArea_q6` / `netArea_q6` | 外轮廓面积与净面积，采用平方毫米定点整数，便于利用率与排序直接复用 |
| `RingMeta` | `primitiveOffset` / `primitiveCount` | 当前环在 primitive 表中的起始偏移和数量；闭环由 ring 容器语义保证 |
| `RingMeta` | `bbox*` | 当前环局部包围盒，供 hole contain、快速剔除和孔洞排样子问题预筛 |
| `RingMeta` | `signedArea_q6` | 用于区分外轮廓/孔洞和校验方向；外轮廓为正，孔洞为负 |
| `PrimitiveMeta` + `payload` | 语义 primitive 表 | primitive 头部和定点载荷分离，既保留类型语义，又维持紧凑二进制布局 |

#### 4.8.2 为什么该结构占用更小

| 设计点 | 节省点 |
| --- | --- |
| `RingMeta` + `PrimitiveMeta` | 避免对象树、字符串键和重复 primitive 封装开销 |
| primitive 语义直接存主缓存 | 不再需要“离散缓存 + 语义 sidecar”双主数据模型 |
| `q3/qa` 定点数值 | 相比 `double` 坐标/角度，载荷更紧凑且跨平台稳定 |
| 局部坐标归一化 | 点值更小，更利于后续二进制压缩和 CPU cache locality |
| 重派生数据不持久化 | 凸包、边法向量、旋转包围盒等只在 worker 本地短暂存在，不扩大轮廓缓存体积 |

#### 4.8.3 为什么该结构更利于排料算法

| 能力 | 支撑方式 |
| --- | --- |
| 快速粗筛 | 直接读取 `CompactContourHeader` 和 `RingMeta.bbox*` 做 AABB 级剔除 |
| 语义求解 | 可按 primitive 类型构建圆弧、样条、bulge 等特定内核视图，而不是被迫从点列反推 |
| 孔洞识别 | `rings[0]` 为外轮廓、`rings[1..]` 为孔洞的统一索引模型，便于净面积计算和可视化镂空渲染（一期不做孔洞嵌套排样） |
| 利用率计算 | `outerArea_q6` / `netArea_q6` 可直接累加，不必重复对点列做 shoelace 计算 |
| 排样排序与启发式 | `bboxWidth_q3`、`bboxHeight_q3`、`outerArea_q6` 可直接作为零件排序特征 |

#### 4.8.4 轮廓缓存与 API 的边界映射

对外 `ContourDefinition.geometry` 直接从 `.ctr` 的 canonical 语义内容投影为 `SemanticContourJson`，不得依赖单独的“语义 sidecar 才能恢复 primitive 类型”。

| 内部紧凑结构 | 对外结果结构 | 说明 |
| --- | --- | --- |
| `SemanticContourJson.r[]` | `contours[].geometry.r[]` | 保留外轮廓/孔洞关系以及原始 primitive 顺序 |
| `bboxWidth_q3` / `bboxHeight_q3` | `contours[].boundingBox.width/height` | 保持对外字段不变 |
| `contour_id` | `contours[].contourId` | 内部 `contour_id` 在对外结果层投影为 `contourId`，继续作为板内零件与失败池的引用键 |
| `outerArea_q6` / `netArea_q6` | 不直接外露 | 供内部利用率和排序使用；若后续 API 需要可再增量开放 |

补充约束：

1. `CompactContourRecord` 是**内部 canonical geometry format**；`ContourDefinition` 是对外结果格式，二者职责不能混用。
2. 轮廓缓存优先存储 `CompactContourRecord` 二进制 blob；对外 `ContourDefinition.geometry` 是 `.ctr` 内容的 JSON 投影。
3. 若后续轮廓预处理派生缓存或旋转包围盒预计算被证明收益显著，新增缓存也应作为 worker-local acceleration cache，而不是直接膨胀主轮廓缓存结构。

---

## 5. 模块三：套料算法模块（独立工作进程）

### 5.1 定位

每个套料算法进程是**独立的 OS 进程**，通过 IPC 接收主控进程分发的套料计算任务，在获取轮廓数据后**专注于排样优化算法**，输出精简的 `PlacementPlan`（放置坐标 + 板材元数据 + 统计摘要）。结果组装、SVG/DXF 生成、文件导出等展示层职责由结果投射模块（§5A）承担。

### 5.2 进程配置

| 配置项 | 说明 | 默认值 |
| --- | --- | --- |
| `workers.nestingWorkerCount` | 套料算法进程池大小 | 2 |
| 说明 | 在全局 `config.json` 中独立配置，只控制 nesting 进程池，不与 contour 共用 | — |
| 进程模型 | 每个进程独立，互不共享内存 | — |
| 调度策略 | 主控进程轮询分发（空闲优先） | — |

### 5.3 内部流程

```mermaid
flowchart TD
    Fork(["主控进程 Fork → 进程启动"]) --> Wait["等待任务消息\nIPC 接收（含轮廓引用）"]
    Wait -->|收到任务| Pre["预处理\n零件实例展开 | marginX/marginY 扩展 | minSheetCount计算"]
    Pre --> PreToolCheck["零件级刀具预检（FR01-R5）\n逐制令: distinct(pbToolList.toolNo) > 24 → 制令级失败\n写入 failedMorders；其余制令继续"]
    PreToolCheck --> GeoPrep["轮廓预处理与求解上下文构建\nSVGNest C++ 迁移版负责轮廓归一化/路径兼容\nlibnest2d 负责候选位搜索与多边形排样计算\n任务级缓存仅保存预处理几何与求解上下文"]
    GeoPrep --> Optimize["排样优化\n默认由 libnest2d 执行核心排样搜索\n对高数量重复复杂轮廓可先尝试 Pair Tile 快路径\n结合 Bottom-Left 语义、旋转步长与硬约束校验\n板材边界/四边留边/零件间距/板级合并刀具 ≤24/minSheet\n组合级最小废料目标求解"]
    Optimize --> Judge["完整成板判定\n失败制令整体回退"]
    Judge -->|"存在失败制令释放空间"| Refill["余料回填迭代\n同任务内其他制令重新尝试填入"]
    Refill -->|"迭代至无更多可填入"| Output
    Judge -->|无失败| Output["输出 PlacementPlan\nsheets[].placements[] | unplacedInstances[]\n板材元数据 | 统计摘要"]
    Output --> IPC["IPC 返回 PlacementPlan"]
    IPC --> Loop(["等待下一个任务 → 循环"])
    Loop --> Wait
```

> **V3.0 变更说明**：结果组装（编号、坐标换算、利用率计算）、SVG 预览生成、DXF 工程图导出、结果自验证已移至结果投射模块（§5A）。nesting worker 的输出从 `BusinessResult` 精简为 `PlacementPlan`，只包含算法产出的放置坐标与板材运行态数据。

### 5.4 优化目标（五级优先级）

| 优先级 | 目标 | 说明 |
| --- | --- | --- |
| 1 | 最大化完整成板制令数 | `successfulMorders` 数量优先 |
| 2 | 最大化完整成板零件总数 | 次优先 |
| 3 | 最小化总板材面积/废料面积 | 完整可行方案中优先选择 `Σ(sheet.length × sheet.width)` 最小的多张、多类型板材组合；因零件面积固定，等价于最小废料 |
| 4 | 最小化总板数 | 总板材面积相同时减少板材张数 |
| 5 | 最大化整体板材利用率并保持确定性 | 以 `utilization`、`packageUtilizationRate` 与稳定几何作为 tie-break |

### 5.4.1 混合板材规格选择约束

1. `sheets[]` 中各 `sizeType` **不设置显式优先级、默认优先级或“先大后小/先小后大”规则**。
2. 只要满足硬约束，排样引擎可在任意迭代中自由选择任一板材规格；最终完整可行规格组合必须由 5.4 节目标驱动，并以总板材面积最小作为完整方案的板材组合选择规则。
3. 5.5.1 中“面积最大板材规格”仅用于 `minSheetCount` 估算基准，**不得**被实现为实际排样时的规格优先策略。
4. 对完整可行初始方案，套料 worker 需执行组合级最小废料校验：枚举总面积小于当前方案的板材多重集合，按总面积升序作为硬预算重跑放置；首个完整可行预算即替换当前方案，若不存在更小可行组合则保留当前方案。

### 5.5 关键算法设计

#### 5.5.1 `minSheetCount` 精确 Trial-Placement 估算

**目的**：为每个制令计算必须分散到的最小板数下界（`minSheetCount`），防止零件集中到过少的板材上。

公式：`minSheetCount = ⌈quantity / maxPlacementsOnLargestSheet⌉`

```text
估算步骤:

1. 从 `sheets[]` 中选取 `length × width` 面积最大的板材规格 `S_max`
2. 计算 S_max 可用区域（扣除四边留边）
3. 以实际零件多边形（含 `marginX/marginY` 扩展）+ 当前板材 `partSpacing` 间距约束，
    在可用区域内执行 libnest2d 试放求解，保留 Bottom-Left 语义
4. 遍历 rotationAngleStep 步长内的旋转角度，取最优放置角度
5. 记录最大放置数量 maxPlacementsOnLargestSheet
6. 若 maxPlacementsOnLargestSheet = 0 → 单件无法放入最大板 → 该制令判定失败
7. minSheetCount = ceil(quantity / maxPlacementsOnLargestSheet)
```

#### 5.5.2 最小安全净间距保守近似（`minSafeGap`）

排样引擎**不**对零件轮廓执行 Minkowski 几何膨胀，而以保守近似阈值作为两零件原始轮廓最近点欧氏距离的合规下界：

```text
minSafeGap(A, B, sheet) = max(marginX_A, marginY_A)
                         + sheet.partSpacing
                         + max(marginX_B, marginY_B)
```

间距检测：以两零件**原始轮廓**最近点欧氏距离度量，结果必须 ≥ `minSafeGap(A, B, sheet)`。保守近似即为合规下界，无需额外安全余量。

#### 5.5.3 Pair Tile 重复件互锁快路径

**目的**：对“同一复杂轮廓的大批量重复件”提供一个比通用 BLF 更直接的高收益快路径。典型场景是两个同款件在 `0°/180°` 或等价旋转关系下可互锁，形成明显小于“两个单件 bbox 直接拼接”的组合 bbox。

```text
输入: 同 contour_id 重复件集合 P、板材规格集合 sheets[]

1. 前置条件检查:
    - P 全部共享同一 contour_id
    - 数量为偶数
    - 轮廓可取得外轮廓 loops
2. 枚举有限组旋转 pair（当前实现 6 组）以及 slideX / slideY 两个贴靠轴
3. 对每组候选:
    a. 旋转并归一化两份轮廓 A、B
    b. 沿单轴二分搜索最小 offset，使 A/B 满足:
        - transformed_outer_contours_intersect == false
        - loops_have_interior_vertex == false
    c. 在该 offset 基础上沿滑动轴额外加上 minSafeGap，生成 2-up pair tile
4. 对每个 tile 与每个 `sheetSpec` 计算 bbox 网格容量:
    pairsPerSheet = floor((usableWidth + gap) / (tileWidth + gap))
                      × floor((usableHeight + gap) / (tileHeight + gap))
    其中 gap = minSafeGap(A, B, sheetSpec)
5. 在全部 (tile × sheetSpec) 组合中，选择 totalSheetArea = sheetCount × sheetArea 最小的方案
6. 若该方案严格优于单件 bbox 基线，则直接生成排样结果；否则回落到常规 libnest2d/BLF 流程
```

说明：

1. Pair Tile 只处理“先把两个同款件合成为 tile，再按 bbox 网格密铺”的局部子问题，不改变任务级完整成板目标、最小废料板材组合规则、`minSheetCount`、尾板识别和余料回填规则。
2. 该快路径当前是 `placement_engine.cpp` 的实现级启发式，不要求外部 API、IPC 协议或结果结构新增字段。
3. Pair Tile 内部**不**依赖通用 polygon-distance helper 判定 pair 内部最小间距，因为复杂 L 形轮廓会出现假零值；当前以“不相交 + 无内部顶点侵入 + 滑动轴补 `minSafeGap`”作为保守可行判据。
4. 网格规格选择必须比较整批总板材面积，不能只看单 tile bbox 面积；否则会出现“局部 tile 更小但整板装载更差”的误选。
5. 已验证收益案例：100 件 E015 L 形件可由原先单 S1 板 gross 约 `0.366` 提升到单 s3 板 gross 约 `0.488`。

#### 5.5.4 孔洞嵌套（一期不实现）

> **设计决策**：一期不做零件内嵌套套料。零件仅排布于板面可用区域，不嵌套进其他零件的孔洞内。孔洞仍需正确识别和渲染（用于轮廓净面积计算和可视化镂空表现），但不作为排样子问题空间。`minHoleInscribedCircleDiameter` 和 `maxHoleNestingDepth` 配置项保留但不生效。
```

深度计数起点：从**最外层零件**算起（板材本身不计入深度）。

#### 5.5.5 余料回填迭代算法

```text
首轮排样完成后执行余料回填:

WHILE True:
  1. F ← { 所有存在未排实例的制令 }
  2. 若 F = ∅ → 退出（全部成板）
  3. 将 F 中所有制令的已排实例从 sheets[].parts 移除（释放板面空间）
  4. R ← { 同任务内仍有待排实例、且尚未写入 successfulMorders 的制令 }
  5. 若 R = ∅ → 退出（无可回填制令）
  6. 对 R 在当前释放的板面空白区域发起回填排样（满足全部硬约束）
  7. S ← 本轮回填成功的制令集合 → 写入 successfulMorders
  8. F' = R \ S → 保留在 failedMorders，整体回退其已排实例
  9. 若 S = ∅ → 退出（本轮无新制令成功，终止迭代防无限循环）

注: 跨任务余料空间不复用（HC-04 确认）
```

#### 5.5.6 贪心放置排序策略

排样引擎在贪心放置阶段，对零件实例按以下规则排列后依次尝试放置：

| 优先级 | 排序键 | 方向 | 说明 |
| --- | --- | --- | --- |
| 1 | 外轮廓面积（`outerArea_q6`） | 降序 | 大零件优先占据空间，减少后续边角碎片 |
| 2 | 包围盒长边（`max(bboxWidth_q3, bboxHeight_q3)`） | 降序 | 面积相同时，长条形零件优先，降低板材碎片化率 |
| 3 | `morderNo` | 升序 | 面积与包围盒均相同时，保证排序确定性 |

排序在预处理阶段（实例展开并完成刀具预检后）一次性完成，不在放置迭代中重复计算。

### 5.6 结果组装与编号规则

#### 5.6.1 `sheetNo` 生成（并发安全）

- `result.sheets[].sheetId` 原样回传请求中的板材标识
- `result.sheets[].sheetNo` 格式：`PB{yyMMdd}{ns当日时间戳}`
- `yyMMdd`：生成日期
- `ns`：当日纳秒级时间戳
- 生成时机：板材**首次被分配零件时**（非板材对象创建时）
- 并发安全：多个套料子任务并发时，通过互斥锁或原子 CAS 操作保证同一任务内生成时间单调递增且不重复
- `ns` 最大的 `sheetNo` 对应最后完成的尾板；多板结果中尾板规格需优先收敛到非尾板里按类型聚合后 `utilization` 最高的 `sizeType`

#### 5.6.2 尾板识别规则

| 规则 | 说明 |
| --- | --- |
| 识别方式 | `sheetNo` 中 `ns` 最大的板为尾板，**全局唯一**；结果输出保持该末尾顺序，不再按最低单板利用率重排 |
| 规格收敛 | 多板结果中，先按非尾板 `sizeType` 聚合 `utilization`，尾板优先收敛到聚合利用率最高且能容纳当前尾板布局的类型；若无可用非尾板类型，再按尾板局部 `utilization`、板面积、`sizeType` 字典序选择兼容规格 |
| 并发确定性 | 以最后完成零件分配的子任务产出的最后一块板为准；`sheetNo` 的 `ns` 时间戳保证结果确定性，规格收敛仅改变尾板 `sizeType`，不改变尾板唯一性 |
| 单板任务 | 整批任务仅排出 1 块板时，该板自动视为尾板 |
| 豁免范围 | 仅末尾唯一尾板可豁免当前板材项 `sheets[].utilization` 阈值；仅对自动触发任务（`triggerType="1"`）有效，非尾板不得被临时改判为尾板 |

#### 5.6.3 正反面坐标换算

坐标系原点固定为板材**左下角**（`bottom-left`），x 轴向右，y 轴向上。

单零件未旋转时原始外接矩形左下角记为 `Q`；将 `Q` 向左平移 `marginX`、向下平移 `marginY` 后得到余量参考点 `P`。`front` 面输出 `P` 点坐标，`back` 面输出镜像后的 `Q` 点坐标。

| 字段 | 公式 | 说明 |
| --- | --- | --- |
| `front.x` | `= Px` | 余量参考点 `P` 的 x 坐标 |
| `front.y` | `= Py` | 余量参考点 `P` 的 y 坐标 |
| `back.x` | `= Qx` | 原始外接矩形点 `Q` 的 x 坐标 |
| `back.y` | `= sheet.width − Qy` | `Q` 点镜像后的 y 坐标 |
| `back.rotation` | `= -front.rotation` | 结果角度范围固定为 `[-180°, 180°]` |

说明：`h_rotated` 仍可用于推导旋转后 AABB 与越界校验，但不再作为 `back.y` 的输出口径。`front.rotation = 0` 时，零件保持原始姿态，仅将 `P` 点平移到 `(front.x, front.y)`。

利用率计算口径：`utilization = 零件投影面积之和 / (sheet.length × sheet.width)`，`packageUtilizationRate = 零件包围盒面积之和 / (sheet.length × sheet.width)`；分母**不扣除四边留边**，自动触发任务的达标判定使用请求板材项 `sheets[].utilization`。

#### 5.6.4 `sortNumber` 编号规则

- 从 `1` 开始，**同一制令下**跨所有板材连续累加
- 跨板顺序按 `result.sheets[]` 输出顺序（等价于 `sheetNo` 生成顺序）
- `morderNo + sortNumber` 组合**全局唯一**（不可重复）

#### 5.6.5 `processingSequence` 编号规则

- 单块板内从 `1` 开始连续不重复
- 固定排序规则（确定性，与实际走刀无关）：
  1. 以零件放置后 AABB 左下角 y 坐标**从小到大**（左下角优先）
  2. y 值相同时按 x 坐标**从小到大**
- 此字段仅作为确定性参考序号；实际加工顺序由 NC 系统自行决定

### 5.7 终态结果 JSON 契约

终态返回分为两层：

1. **任务查询包装对象**：对应 `GET /tasks/{taskId}` 的外层结构，字段为 `taskId`、`requestHash`、`taskStatus`、`queuePosition`、`submittedAt`、`startedAt`、`finishedAt`、`failureSummary`、`result?`。
2. **业务结果对象 `result`**：仅在 `SUCCESS` 与**业务性** `FAILED` 时返回；`CANCELLED` 与系统性 `FAILED` 不返回 `result`，以保证“不返回部分结果”的契约。

#### 5.7.1 `result` 对象必填字段

`result` 对象一旦出现，必须完整包含以下字段：`taskId`、`nestingDuration`、`coordinateOrigin`、`totalPartsInput`、`placedPartCount`、`unplacedPartCount`、`successfulMorders`、`failedMorders`、`failureDetails`、`contours`、`unplacedParts`、`sheets`。

#### 5.7.2 终态矩阵

| 终态 | `result` 是否返回 | 说明 |
| --- | --- | --- |
| `SUCCESS` | 是 | 返回完整板材结果；`failedMorders=[]`，`failureDetails={}`，`unplacedParts=[]` |
| 业务性 `FAILED` | 是 | 允许返回已完整成板的 `sheets[]`、对应 `contours[]` 以及失败池 `unplacedParts[]` |
| 系统性 `FAILED` | 否 | 外层仅返回 `taskStatus=FAILED`、时间戳和 `failureSummary`；不返回局部板材或失败池 |
| `CANCELLED` | 否 | 外层仅返回 `taskStatus=CANCELLED`、时间戳；不返回 `result` |

#### 5.7.3 业务结果对象不变量

1. `unplacedPartCount = Σ(unplacedParts[].quantity)`。
2. `failedMorders` 必须与 `failureDetails` 的键集合一致；`failureDetails[morderNo].message` 必须与 `unplacedParts[].failureReason` 文本完全一致，稳定错误码仅通过 `failureDetails[morderNo].errorId` 提供。
3. 任一出现在 `failedMorders` 中的制令，不得出现在任何 `sheets[].parts[]` 中。
4. `contours[]` 必须覆盖所有被 `sheets[].parts[].contourId` 与 `unplacedParts[].contourId` 引用的轮廓，且每个 `contours[].geometry` 都必须采用 `SemanticContourJson` 嵌入式结构；前端不得依赖原始请求体补几何。
5. `unplacedParts[]` 按 `morderNo` 升序排序；同一 `morderNo` 下按 `contourId` 升序排序，保证失败池渲染确定性。
6. 每块板内 `processingSequence` 必须按左下角到右上角顺序从 `1` 连续编号且不重复，`parts[]` 必须按 `processingSequence` 升序输出；每个制令的 `sortNumber` 必须按 `result.sheets[]` 输出顺序跨板连续累加。

### 5.8 接口与结果契约落地表

本节用于把 PRD 的 FR-01、FR-06、FR-07 落到 HTTP 主控、结果组装器与前端消费字段，避免实现阶段只看到原则描述而缺少可执行字段约束。字段命名和对象结构需与 `api.md` 保持一致。

#### 5.8.1 FR-01 请求校验与错误码落地表

| 场景 | 校验时机 | 处理动作 | 对外/对内语义 |
| --- | --- | --- | --- |
| 缺少 `taskId`、`triggerType`、`sheets[]`、`productionOrders[]` 等必填字段，或字段类型/格式非法 | HTTP 主控接入层，入队前 | 拒绝请求 | 返回 HTTP 400 `INVALID_REQUEST`，任务不进入状态机 |
| `productionOrders[].morderNo` 重复 | HTTP 主控接入层，入队前 | 拒绝请求 | 返回 HTTP 400 `INVALID_REQUEST`，任务不入队 |
| `sheets[]` 为空 | HTTP 主控接入层，入队前 | 拒绝请求 | 返回 HTTP 400 `INVALID_REQUEST`，任务不入队 |
| `marginX < 0` 或 `marginY < 0` | HTTP 主控接入层，入队前 | 拒绝请求 | 返回 HTTP 400 `INVALID_REQUEST`；`0` 合法 |
| `sheets[].partSpacing < 0` | HTTP 主控接入层，入队前 | 拒绝请求 | 返回 HTTP 400 `INVALID_REQUEST`；`0` 合法 |
| `sheets[].utilization` 不在 `[0, 1]` | HTTP 主控接入层，入队前 | 拒绝请求 | 返回 HTTP 400 `INVALID_REQUEST`；`0` 合法，表示该板材不限利用率下限 |
| `timeoutSeconds` 不在 `[1, 3600]` | HTTP 主控接入层，入队前 | 拒绝请求 | 返回 HTTP 400 `INVALID_REQUEST` |
| `triggerType` 不为 `"1"` 或 `"2"` | HTTP 主控接入层，入队前 | 拒绝请求 | 返回 HTTP 400 `UNSUPPORTED_TRIGGER_TYPE` |
| 单个制令 `quantity = 0` | 请求规范化后、实例展开前 | 跳过该制令 | 不写入失败池；若跳过后无有效制令，则返回 HTTP 400 `NO_VALID_ORDERS` |
| 单制令 `distinct(pbToolList.toolNo) > 24` | 套料进程预检阶段 | 制令级失败，任务继续 | 写入 `failedMorders` 与 `failureDetails[morderNo] = { errorId: "TOOL_LIMIT_EXCEEDED", message: ... }`；不返回 HTTP 400 |
| `planarGraphKey` 不可访问、本地文件不存在、URL/路径安全校验失败、URL 下载超时，或 DXF 文件大小超过 `maxDxfFileSizeMB` | 主控授权阶段 + 轮廓提取阶段 | 制令级失败，任务立即中断该制令后续处理 | 写入 `failedMorders` 与 `failureDetails[morderNo] = { errorId: "DXF_PARSE_FAILED", message: ... }`；不返回 HTTP 400 |

#### 5.8.2 `result.sheets[]` 落地字段

| 路径 | 必填 | 落地规则 | 说明 |
| --- | --- | --- | --- |
| `result.sheets[].sheetId` | 是 | 直接回传请求中的 `sheets[].sheetId` | 业务侧用于回溯原始板材配置 |
| `result.sheets[].sheetNo` | 是 | 算法生成的拼板号 | 对外结果排序、生产追踪与文件结果以此为主键 |
| `result.sheets[].panelFrontSvgFileKey` | 是 | 当前板材正面 SVG 文件上传文件服务器后的 key | 上传接口固定为 `POST {baseUrl}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload`，请求字段 `multipartFiles`，响应取 `0.fileKey`；仅在上传成功后写入终态结果 |
| `result.sheets[].panelBackSvgFileKey` | 是 | 当前板材反面 SVG 文件上传文件服务器后的 key | 与 `panelFrontSvgFileKey` 同步保证 |
| `result.sheets[].panelFrontDxfFileKey` | 是 | 当前板材正面 DXF 文件上传文件服务器后的 key | 用于下游下载或转存 |
| `result.sheets[].panelBackDxfFileKey` | 是 | 当前板材反面 DXF 文件上传文件服务器后的 key | 与 `panelFrontDxfFileKey` 同步保证 |
| `result.sheets[].utilization` | 是 | `Σ(板内已排零件 area，即投影面积) / (sheet.length × sheet.width)` | 自动触发任务中，除全局尾板外均需满足请求板材项 `utilization` |
| `result.sheets[].packageUtilizationRate` | 是 | `Σ(板内已排零件 projectedArea，即包围盒面积) / (sheet.length × sheet.width)` | 仅作展示与分析，不参与自动触发达标判定 |
| `result.sheets[].partCount` | 是 | 等于该板 `parts[]` 实例数量 | 用于前端汇总与结果自检 |
| `result.sheets[].pbTotalToolList` | 是 | 板内所有零件按 `toolNo` 去重后的总刀具清单 | 用于展示；硬约束按 `toolNo` 去重口径校验 |
| `result.sheets[].orderResults[]` | 是 | 每个制令在单板内的数量与面积汇总 | 供外部系统与前端快速汇总 |
| `result.sheets[].parts[]` | 是 | 仅包含完整成板制令的零件实例 | 任一失败制令的零件不得残留在任何板内 |

#### 5.8.3 `result.unplacedParts[]` 关键字段

| 路径 | 必填 | 落地规则 | 说明 |
| --- | --- | --- | --- |
| `result.unplacedParts[].morderNo` | 是 | 取自失败制令标识 | 必须同时出现在 `failedMorders` 中 |
| `result.unplacedParts[].materialSpecification` | 是 | 取自请求中的物料规格描述 | 供失败池和审核界面直接展示 |
| `result.unplacedParts[].contourId` | 是 | 指向 `result.contours[]` 中的轮廓定义 | 前端不得回读原始请求体补几何 |
| `result.unplacedParts[].quantity` | 是 | 当前失败池中该条目的未排数量 | `unplacedPartCount = Σ(quantity)` |
| `result.unplacedParts[].pbToolList` | 否 | 原样回传制令总刀具清单 | 用于前端展示和外部系统二次校验 |
| `result.unplacedParts[].marginX/marginY` | 是 | 原样回传单边余量 | 供失败池拖入和二次校验复用 |
| `result.unplacedParts[].failureReason` | 是 | 展示文本，必须与 `failureDetails[morderNo].message` 完全一致 | 稳定错误码需从 `failureDetails[morderNo].errorId` 读取 |

补充约束：

1. `unplacedParts[]` 仅由终态结果提供，是失败池唯一数据源。
2. `unplacedParts[]` 必须按 `morderNo` 升序、同 `morderNo` 下按 `contourId` 升序输出。
3. 任一出现在 `successfulMorders` 中的制令，不得出现在 `unplacedParts[]` 中。

#### 5.8.4 `result.contours[]` 关键字段

| 路径 | 必填 | 落地规则 | 说明 |
| --- | --- | --- | --- |
| `result.contours[].contourId` | 是 | 结果内引用键 | 被 `sheets[].parts[]` 与 `unplacedParts[]` 通过 `contourId` 关联 |
| `result.contours[].boundingBox.width/height` | 是 | 取外轮廓 AABB 宽高 | 供前端粗筛、缩放和信息展示 |
| `result.contours[].geometry.v` | 是 | 当前固定为 `1` | 语义几何 JSON 版本号 |
| `result.contours[].geometry.q` | 是 | 当前固定为 `3` | 长度量化精度，表示坐标单位为 `mm * 1000` |
| `result.contours[].geometry.qa` | 是 | 当前固定为 `3` | 角度量化精度，表示角度单位为 `deg * 1000` |
| `result.contours[].geometry.r[]` | 是 | 每项为 `[isHole, primitives[]]` | `r[0]` 必须为外轮廓，`r[1..]` 为孔洞 |

补充约束：

1. `result.contours[].contourId` 在 HTTP 结果中仅作为响应内引用键，不暴露内部 hash；内部算法、缓存与 IPC 仍使用原始 hash 型 `contour_id`。
2. `result.contours[].geometry` 采用嵌入式 `SemanticContourJson`，默认省略 `id`；其标识由外层 `contourId` 提供。
3. `primitives[]` 必须支持 `L/P/LW/A/C/S` 六类图元元组，分别对应 `LINE/POLYLINE/LWPOLYLINE/ARC/CIRCLE/SPLINE`。
4. 任何存在原始曲线语义的轮廓，均不得在 HTTP 结果中先降级为纯点列再返回。

### 5.9 核心数据与公共数据定义

本节定义系统概要阶段的 canonical data model，供 HTTP 主控、轮廓提取进程、套料算法进程、缓存层和浏览器端组件共享同一语义。实现阶段可映射为 C++ DTO / IPC DTO / 持久化对象，但字段含义、主键关系和引用约束不得偏离本节定义。

#### 5.9.1 核心数据定义

| 数据对象 | 生命周期 / 归属 | 主键 / 引用 | 核心字段 | 说明 |
| --- | --- | --- | --- | --- |
| `TaskSubmitRequest` | HTTP 主控接入层；从 `POST /nest` 受理到版本化入队 | 业务主键 `taskId`；版本键 `requestHash` 由规范化后计算 | `taskId`、`triggerType`、`timeoutSeconds`、`sheets[]`、`productionOrders[]` | 规范化快照中 `sheets[]` 必须包含 `sheetId`、`sizeType`、`utilization`、`partSpacing`、`length`、`width`、`height`、`material`、四边留边；`productionOrders[]` 必须包含 `morderNo`、`materialSpecification`、`planarGraphKey`、`panelMaterialCode`、`quantity`、`marginX`、`marginY`、`pbToolList` |
| `TaskVersionRecord` | `taskVersionStore` 缓存条目 | `(taskId, requestHash)` | `requestSnapshot`、`taskStatus`、`submittedAt`、`startedAt`、`finishedAt`、`lastAccessedAt`、`failureSummary`、`result`、`supersededByRequestHash` | 系统内最核心的任务版本记录；幂等命中、状态查询和 LRU 淘汰均以此为基础 |
| `LatestTaskIndexEntry` | `latestTaskIndex` | `taskId` | `latestRequestHash`、`latestStatus`、`submittedAt`、`startedAt`、`finishedAt`、`isTerminal` | `GET /tasks/{taskId}` 的解析入口；仅保存最新版本视图，不保存完整业务结果 |
| `ActiveTaskRecord` | `activeTaskTable`；仅运行中存在 | `(taskId, requestHash)` | `workerType`、`contourWorkerIds[]`（stage=contour_extracting 时为活跃 contour 进程 PID/句柄列表）、`nestingWorkerId`（stage=nesting 时有值）、`projectionWorkerId`（stage=projecting 时有值）、`stage`、`cancelRequestedAt`、`heartbeatAt`、`cancelReason` | 用于取消路由、超时控制、进程异常归因与心跳观测；`contourWorkerIds[]` 随每个制令任务的 contour 进程启动/结束动态增删 |
| `DxfAccessDescriptor` | 主控授权后下发至轮廓进程 | 逻辑引用 `taskId + requestHash + morderNo` | `sourceType`、`authorizedUrl`、`canonicalPath`、`morderNo`、`taskId`、`requestHash` | 已净化的 DXF 访问描述；轮廓进程不得消费原始 `planarGraphKey` |
| `CompactContourRecord` | 轮廓缓存、轮廓进程输出、套料进程输入的内部格式 | `contour_id` | `header`、`rings[]`、`primitives[]`、`payload` | 内部紧凑轮廓主数据，详见 4.8 节；用于低占用缓存和高效几何计算 |
| `SemanticContourJson` | HTTP `geometry` 嵌入结构或独立投影对象 | `contourId`（独立形态） / 内部 `contour_id` | `v`、`id?`、`q`、`qa`、`r[]` | 保留 `LINE/POLYLINE/LWPOLYLINE/ARC/CIRCLE/SPLINE` 语义的最简几何 JSON；HTTP 嵌入时允许省略 `id` |
| `ContourDefinition` | 终态 `result.contours[]` 对外结果格式 | `contourId` | `contourId`、`morderNo`、`materialSpecification`、`boundingBox`、`geometry` | 由 `CompactContourRecord` 的摘要字段与 `SemanticContourJson` 组合生成；供板内零件与失败池零件通过 `contourId` 引用 |
| `BusinessResult` | 业务终态 `SUCCESS` / 业务性 `FAILED` 时生成 | 逻辑从属 `TaskVersionRecord.result` | `taskId`、`nestingDuration`、`coordinateOrigin`、`totalPartsInput`、`placedPartCount`、`unplacedPartCount`、`successfulMorders`、`failedMorders`、`failureDetails`、`contours[]`、`unplacedParts[]`、`sheets[]` | 对外回传和前端渲染使用的业务结果根对象；结果编辑器基于其中的结构化板材与轮廓数据临时生成预览，`sheets[]` 仅返回四个结果文件 key 与结构化定位结果 |
| `SheetResult` | `BusinessResult.sheets[]` | `sheetNo` | `sheetId`、`sheetNo`、`sizeType`、`materialCode`、`length`、`width`、`height`、`utilization`、`packageUtilizationRate`、`partCount`、`panelFrontSvgFileKey`、`panelBackSvgFileKey`、`panelFrontDxfFileKey`、`panelBackDxfFileKey`、`pbTotalToolList`、`orderResults[]`、`parts[]` | 表示任务内一块实际生成板；`sheetId` 回传业务板材标识，`sheetNo` 表示实际输出板；四个 `panel*FileKey` 用于文件服务器集成 |
| `SheetArtifactDescriptor` | nesting worker 导出并由主控上传的中间对象 | `sheetNo + side + format` | `sheetId`、`sheetNo`、`side`、`format`、`localPath`、`contentType`、`fileKey?` | 表示单个板材结果文件的本地导出与上传状态；`side ∈ {front, back}`，`format ∈ {svg, dxf}`；仅系统内部使用，不对外暴露本地路径 |
| `PartPlacement` | `SheetResult.parts[]` | 组合键 `sheetNo + morderNo + sortNumber` | `sheetNo`、`morderNo`、`sortNumber`、`processingSequence`、`area`、`projectedArea`、`contourId`、`front`、`back` | `area` 为投影面积，`projectedArea` 为包围盒面积；`front/back` 分别使用 `P/Q` 坐标换算规则 |
| `UnplacedPart` | `BusinessResult.unplacedParts[]` | 逻辑键 `morderNo + contourId` | `morderNo`、`materialSpecification`、`contourId`、`quantity`、`pbToolList`、`marginX`、`marginY`、`failureReason` | 表示失败池中的未排零件聚合条目，是前端失败池唯一数据源 |
| `FailureDetail` | `BusinessResult.failureDetails[morderNo]` | 逻辑从属 `morderNo` | `errorId`、`message` | 统一承载业务失败原因；对外展示用 `message`，程序判断优先依赖 `errorId` |

#### 5.9.2 公共数据定义

| 公共类型 | 结构 / 枚举 | 约束 | 适用范围 |
| --- | --- | --- | --- |
| `TaskStatus` | `QUEUED` / `RUNNING` / `CANCELLING` / `SUCCESS` / `FAILED` / `CANCELLED` | 只能按 3.3 节状态机流转 | API 外层状态、缓存状态、运行态表 |
| `RunStage` | `contour_extracting` / `waiting_nesting` / `nesting` / `waiting_projection` / `projecting` / `assembling` | 仅用于内部 `RUNNING/CANCELLING` 细分阶段；对外仍统一映射为 `taskStatus=RUNNING/CANCELLING`；`GET /tasks/{taskId}` 在 `taskStatus=RUNNING/CANCELLING` 时可携带可选字段 `debug.stage`（仅调试用途，API 合同不保证稳定性） | `activeTaskTable.stage`、调度与取消路由 |
| `TriggerType` | `"1"` / `"2"` | `"1"`=自动触发，`"2"`=手动触发；其他值直接拒绝 | 请求入参、利用率判定 |
| `SourceType` | `url` / `local_path` | 与 `DxfAccessDescriptor` 绑定；不得混入未授权第三值 | DXF 授权描述、轮廓进程输入 |
| `WorkerType` | `contour` / `nesting` / `projection` | 用于 `ActiveTaskRecord` 和进程监控 | 调度、取消、监控 |
| `CancelReason` | `user_cancel` / `superseded` / `timeout` / `worker_crash` | 仅用于任务取消或异常终止归因 | 主控与工作进程取消协议 |
| `CoordinateOrigin` | `bottom-left` | 当前版本固定值，不允许按板材规格切换原点 | `result.coordinateOrigin`、前端渲染、下游坐标解释 |
| `Point2D` | `{ x: number, y: number }` | 长度单位 mm | 瞬时求解视图中的采样点、几何计算、布局坐标 |
| `BoundingBox` | `{ width: number, height: number }` | 对外结果至少包含宽高；内部可扩展最小点坐标，但不得改变对外语义 | `ContourDefinition.boundingBox`、旋转后 AABB 计算 |
| `PolygonRing` | `Point2D[]` | 首尾闭合；外轮廓 CCW，孔洞 CW；仅表示由 `.ctr` 派生的瞬时多边形视图 | worker 内部几何计算 |
| `SemanticPrimitiveTuple` | `L/P/LW/A/C/S` 元组 | 位置语义固定，不允许改成具名对象数组 | `SemanticContourJson.r[].primitives[]` |
| `SemanticRing` | `[isHole, primitives[]]` | `isHole ∈ {0,1}`；`r[0]` 必须为外轮廓 | `SemanticContourJson.r[]` |
| `SemanticContourJson` | `{ v, id?, q, qa, r }` | HTTP 嵌入形态允许省略 `id`；独立投影对象形态必须包含 `id` | `ContourDefinition.geometry` |
| `MarginPair` | `{ marginX: number, marginY: number }` | 单边余量；`marginX >= 0`、`marginY >= 0` | 请求入参、失败池回传、间距计算 |
| `Pose2D` | `{ x: number, y: number, rotation: number }` | 坐标原点为板材左下角；角度单位为度 | `PartPlacement.front`、`PartPlacement.back` |
| `ToolDTOList` | `ToolDTO[]` | 制令与失败池保留完整 ToolDTO；板级 `pbTotalToolList` 以 `toolNo` 去重汇总 | 输入制令、板级汇总、前端展示 |
| `FailureDetail` | `{ errorId: string, message: string }` | `errorId` 作为稳定分支依据；不得只依赖中文 `message` 做业务判断 | `failureDetails`、`failureReason` |
| `RetryPolicy`（辅助分类） | `retryable` / `non_retryable` | 见下方 `errorId` 分类表；调用方据此决定是否重提交 | HTTP 客户端重试逻辑 |

**`errorId` 可重试/不可重试分类**：

| `errorId` | 分类 | 说明 |
| --- | --- | --- |
| `DXF_PARSE_FAILED` | 不可重试 | DXF 本身解析失败，重试结果相同；除非替换 DXF 文件 |
| `DXF_ACCESS_DENIED` | 不可重试 | URL/路径安全校验失败，重试无意义；需检查配置 |
| `DXF_SIZE_EXCEEDED` | 不可重试 | 文件超限，重试无意义 |
| `TOPOLOGY_INVALID` | 不可重试 | 轮廓几何本身不合法（开口/自交） |
| `TOOL_COUNT_EXCEEDED` | 不可重试 | 制令刀具数超限，需业务层修正 |
| `NO_VALID_PLACEMENT` | 不可重试 | 所有零件都无法在给定板材上放置 |
| `UTILIZATION_BELOW_THRESHOLD` | 不可重试（业务性失败） | 利用率低于当前板材项 `sheets[].utilization`；重试结果相同 |
| `TASK_TIMEOUT` | **可重试** | 超时可尝试更大 `timeoutSeconds` 或更少制令重提 |
| `SERVICE_RESTARTED` | **可重试** | 服务重启中断，重提交后会重新计算 |
| `WORKER_CRASH` | **可重试** | 进程崩溃偶发，重试可能成功；若连续失败则检查环境 |
| `CONTOUR_CACHE_MISSING` | **可重试**（一次） | 极短 race window；主控已重试一次，若仍失败可重提 |
| `INTERNAL_ERROR` | **可重试**（有限次） | 内部一致性错误；若持续出现则需排查服务状态 |

补充公共类型：

| 类型 | 结构 | 约束 | 用途 |
| --- | --- | --- | --- |
| `UtilizationMetrics` | `{ utilization, packageUtilizationRate }` | 取值区间 `[0, 1]`；分母固定为板材总面积 `length × width` | 板级利用率输出 |
| `IsoTimestamp` | ISO 8601 字符串 | 统一时区表达；用于提交、开始、完成时间 | API 返回、日志、缓存元数据 |

#### 5.9.3 关键引用关系与一致性约束

1. `TaskVersionRecord.requestSnapshot` 必须保存规范化后的 `TaskSubmitRequest`，以保证 `requestHash` 可复算、缓存命中可追溯。
2. `LatestTaskIndexEntry.latestRequestHash` 必须引用一个仍存在于 `taskVersionStore` 的版本；若版本被 LRU 淘汰，该索引必须同步删除。
3. `SheetResult.parts[].contourId` 与 `UnplacedPart.contourId` 必须都能在 `ContourDefinition.contourId` 中找到唯一匹配。
4. `failedMorders[]`、`failureDetails` 键集合、`UnplacedPart.morderNo` 和 `UnplacedPart.failureReason` 必须保持同源一致。
5. `SheetResult.sheetNo` 对应的生成时间必须全任务唯一且单调递增，用于尾板识别、`sortNumber` 跨板顺序和前端板材稳定排序。
6. `PartPlacement.front/back` 与 `Pose2D` 的字段语义必须一致，禁止在前端或下游重新解释为 DXF 原点偏移。

---

### 5.10 libnest2d / SVGNest 求解上下文与任务级缓存

#### 5.10.1 求解上下文类型定义

| 类型 | 全称 | 含义 | 用途 |
| --- | --- | --- | --- |
| PreprocessedContour | 预处理轮廓 | 由 SVGNest C++ 迁移版生成的标准化轮廓、孔洞、方向和局部坐标信息 | 作为 libnest2d 的输入几何 |
| PlacementContext | 排样上下文 | 板材规格、旋转步长、留边、间距参数、候选板集合、任务级约束 | 驱动 libnest2d 求解 |
| LibraryCacheEntry | 库缓存条目 | 轮廓预处理结果、试放中间状态、局部包围盒与排序特征 | 提升同任务内重复试放效率 |

`PreprocessedContour` 和 `PlacementContext` 的坐标与 `CompactContourRecord` 复用相同的定点整数体系（`q3 = 0.001 mm`），但它们仅是由 `.ctr` 派生的 worker-local 瞬时求解视图，不构成新的 canonical geometry。

#### 5.10.2 缓存策略

libnest2d / SVGNest 的中间结果为**任务级内存缓存**，生命周期与套料进程处理该任务的上下文绑定，**不写入磁盘，不跨任务复用**：

| 缓存键 | 说明 |
| --- | --- |
| `(contour_id, rot_deg, sheet_sizeType)` | 轮廓预处理缓存：相同零件形状 × 旋转角 × 板材规格 → 标准化轮廓与边界信息相同 |
| `(taskId, requestHash, sheet_sizeType)` | 求解上下文缓存：同一任务内的板材集合、间距、留边与优先级信息可复用 |

- 缓存容量由 `nesting.maxNfpCacheEntries` 控制（默认 `50000` 条）。
- 超出容量时按 LRU 淘汰最久未访问的条目。
- 不跨任务复用的原因：不同任务可能使用不同 `rotationAngleStep`、板材组合和余量参数，若复用会导致求解上下文冲突。

#### 5.10.3 构建时机与计算方法

```mermaid
flowchart TD
    Init(["零件实例展开 & 刀具预检完成"]) --> OnDemand{"排样循环中首次需要\n特定 (contour_id, rot_deg, sheet_sizeType) 对?"}
    OnDemand -->|"缓存命中"| UseCache["直接使用预处理轮廓 / 上下文"]
    OnDemand -->|"缓存未命中"| Calc["调用 SVGNest 兼容层完成轮廓标准化\n再交由 libnest2d 执行试放/碰撞/边界搜索"]
    Calc --> WriteCache["写入任务级内存缓存 (LRU)"]
    WriteCache --> UseCache
    UseCache --> PlaceDecision["判断合法放置位\n= libnest2d 搜索结果 ∩ 业务硬约束"]
```

**按需构建策略**（不全量预构建）：排样主循环在实际需要放置某个零件或板材规格时才构建对应的预处理轮廓和求解上下文，避免启动阶段在大型任务（多制令 × 高旋转档数）下因全量预处理导致延迟过高。

#### 5.10.4 计算复杂度参考

| 参数 | 典型值（K=20 种零件, θ=1°, S=360 档） | 说明 |
| --- | --- | --- |
| 不重复预处理轮廓数（上界） | K × S = 7,200 | 实际因缓存命中率高，计算量远小于上界 |
| 不重复求解上下文数（上界） | K × S × 板材规格数 | 极端上界；按需构建下实际构建数量 << 上界 |
| 单个轮廓标准化与试放 | 由 libnest2d/SVGNest 实现 | 复杂度取决于多边形顶点数和候选位数量 |
| 任务级缓存命中后重复放置成本 | 近似 O(1) 到 O(log n) | 受缓存结构和候选位枚举影响 |

libnest2d / SVGNest 的预处理和试放在实践中可占套料总耗时的主要部分，特别是在 `rotationAngleStep=1°` 且零件轮廓复杂时，是性能分析和优化的关键路径之一。

---

### 5.11 结果几何合法性自验证

套料进程在结果组装（`Assemble` 步骤）前，对每块板已排零件执行以下自验证。验证仅用于调试与质量保障，生产环境下若触发任一项则记录 `ERROR` 日志并写入 `failureSummary`；不因自验证失败而中止服务，但测试环境应启用断言（`NDEBUG` 关闭时 `assert`）。

| 验证项 | 检测方式 | 处理 |
| --- | --- | --- |
| 零件未越出板材边界（含四边留边） | 所有零件旋转后 AABB 与可用区比较 | 不通过 → ERROR 日志 + 断言 |
| 零件间轮廓无重叠 | 逐对检查 libnest2d 碰撞约束是否被违反 | 不通过 → ERROR 日志 + 断言 |
| 零件间距满足 `minSafeGap` | 抽样计算原始轮廓最近点距离（O(n²) 成本，仅在调试模式全量验证） | 不通过 → ERROR 日志 |
| 板级合并刀具 ≤ 24 | `pbTotalToolList` 按 `toolNo` 去重后计数 | 不通过 → ERROR 日志 + 断言 |
| `sortNumber` 和 `processingSequence` 无重复 | 集合去重后与原数组大小比较 | 不通过 → ERROR 日志 + 断言 |
| 失败制令零件不出现在任何 `sheets[].parts[]` 中 | `failedMorders` 与板内零件 `morderNo` 交集为空 | 不通过 → ERROR 日志 + 断言 |

---

## 5A. 模块四：结果投射模块（独立工作进程）

### 5A.1 定位

结果投射模块是套料算法与最终交付物之间的**展示层进程**。它接收套料算法输出的 `PlacementPlan`，执行结果组装、文件导出与自验证，产出完整的 `BusinessResult` + 板材结果文件 manifest。

设计原则：

1. **算法与展示解耦**：nesting worker 只输出纯坐标数据，不关心编号规则、SVG 渲染或 DXF 格式。
2. **CPU 密集独立**：SVG 路径计算、DXF 实体生成、坐标变换为 CPU 密集操作，独立进程不影响 http_server 的 I/O 响应能力。
3. **故障隔离**：SVG/DXF 生成崩溃只影响当前任务展示，nesting 的 PlacementPlan 已算好可重试。

### 5A.2 进程配置

| 配置项 | 说明 | 默认值 |
| --- | --- | --- |
| `workers.projectionWorkerCount` | 结果投射进程池大小 | 2 |
| 说明 | 在全局 `config.json` 中独立配置，不与 contour/nesting 共用 | — |
| 进程模型 | 每个进程独立，互不共享内存 | — |
| 调度策略 | 主控进程轮询分发（空闲优先） | — |

### 5A.3 内部流程

```mermaid
flowchart TD
    Fork(["主控进程 Fork → 进程启动"]) --> Wait["等待任务消息\nIPC 接收 PlacementPlan + TaskContext 摘要"]
    Wait -->|收到任务| Assemble["结果组装\nPlacementPlan → SheetResult/PartPlacement\n编号分配（sheetNo/sortNumber/processingSequence）\n正反面坐标换算（P/Q 点规则）\n利用率计算（gross/net/package）\ncontours[] 组装 | unplacedParts[] 组装"]
    Assemble --> SvgPreview["SVG 预览生成\n板材正/反面 previewSvg\n零件轮廓 + 序号标签 + 板材边框"]
    SvgPreview --> DxfExport["DXF 工程图导出\n板材正/反面 dxf\nBOARD/PART/HOLE 图层"]
    DxfExport --> Validate["结果自验证\n边界合法 / 零件不重叠 / 间距达标\n刀具 ≤24 / 编号唯一 / 失败制令无残留\nminSheetCount 守约 / 尾板规则 / 反面坐标可复算"]
    Validate --> Serialize["JSON 序列化\nBusinessResult + sheetArtifactManifest[]"]
    Serialize --> IPC["IPC 返回结果"]
    IPC --> Loop(["等待下一个任务 → 循环"])
    Loop --> Wait
```

### 5A.4 输入输出

| 方向 | 数据 | 说明 |
| --- | --- | --- |
| 输入 | `PlacementPlan` | nesting worker 的纯算法输出：sheets[].placements[]（坐标、旋转、轮廓引用）、unplacedInstances[] |
| 输入 | `TaskContext` 摘要 | taskId、sheetSpecs、orderContexts（含 contourRecords 引用）、partGap、triggerType、minUtilizationRate 等组装所需上下文 |
| 输出 | `BusinessResult` | 完整业务结果：sheets[]（含 sheetNo、parts、利用率）、contours[]、unplacedParts[]、failureDetails |
| 输出 | `sheetArtifactManifest[]` | 本地导出文件清单：每张板 4 个文件（front.svg、back.svg、front.dxf、back.dxf） |

### 5A.5 与 nesting 模块的职责边界

| 职责 | nesting 模块 | 投射模块 |
| --- | --- | --- |
| 排样优化算法 | ✅ | — |
| 余料回填 | ✅ | — |
| 硬约束校验 | ✅ | — |
| minSheetCount 估算 | ✅ | — |
| 结果编号（sheetNo/sortNumber/processingSequence） | — | ✅ |
| 正反面坐标换算 | — | ✅ |
| 利用率计算 | — | ✅ |
| SVG 预览生成 | — | ✅ |
| DXF 工程图导出 | — | ✅ |
| 结果自验证 | — | ✅ |
| contours[] 组装 | — | ✅ |
| unplacedParts[] 组装 | — | ✅ |

---

## 6. 模块五：结果编辑模块（浏览器端 HTML/JS 插件）

### 6.1 定位

纯 HTML5 + 原生 JavaScript 实现的前端可视化组件，在浏览器中运行，不依赖任何框架或外部 CDN。页面主要分为“信息栏”和“可视化编辑区”两大部分，用于审核员查看套料结果、在非编辑模式下直接展示板级正/反面 SVG 预览图、在编辑模式下进行人工调整，并把关键状态收敛到底部自适应信息栏。

### 6.2 组件结构

```mermaid
flowchart TD
    subgraph IndexHTML["index.html（单文件组件）"]
        InfoBar["信息栏\n完成套料板材列表 | 工件列表 | 完成编辑按钮"]
        VisualArea["可视化编辑区\n工具栏（移动 / 旋转 / 撤销 / 重做 / 应用 / 丢弃）\n编辑区（固定尺寸画布，拖拽 / 微移 / 缩放 / 平移）\n底部信息栏（缩放 / 当前板 / 当前工件 / 坐标 / 交互提示，自适应换行）"]
    end

    IndexHTML --> InfoBar
    IndexHTML --> VisualArea
```

### 6.3 交互能力

| 操作 | 说明 | 约束 |
| --- | --- | --- |
| 板材选择 | 在完成套料板材列表中切换板材 | 选中后刷新可视化编辑区；非编辑模式直接切换对应侧别的本地临时预览 SVG |
| 新增待编辑板材 | 按板材类型人工新增待编辑板材 | 新增后可直接切换和编辑 |
| 添加工件 | 从未排工件下拉列表中选择工件名与轮廓缩略图并加入当前板材 | 新增后必须同步刷新工件列表与未排工件计数 |
| 平移 | 拖拽零件改变位置，或输入 X/Y 偏移量执行相对移动 | 不可拖出板材边界 |
| 旋转 | 以包围盒中心旋转，或输入角度精确旋转 | 角度步长与算法一致 |
| 测量 | 进入测量模式后按两点取距 | 仅生成前端可视化测量结果，不写回业务数据 |
| 撤销 / 重做 | 回退或恢复上一步编辑 | 仅作用于当前本地编辑栈 |
| 应用 / 丢弃 | 提交或放弃当前本地编辑 | 必须同步刷新工件列表；应用后需重建当前板本地正反面预览 SVG 缓存 |
| 底部信息栏 | 底部自适应显示缩放、当前板材、当前工件、坐标、测量结果、未排工件数与交互提示 | 仅做状态呈现，不新增算法接口 |
| 完成编辑 | 结束当前会话并提交宿主系统 | **不提交算法服务**；退出前需确保本地正反面预览 SVG 缓存已与当前编辑结果同步 |
| 视图缩放 / 平移 | 鼠标滚轮以鼠标位置为中心缩放，空白处按压拖动画布 | 画布容器尺寸固定 |

### 6.4 数据流向

```mermaid
flowchart LR
    JSON["算法服务 JSON 结果"] -->|浏览器加载| UI["信息栏 + 可视化编辑区"]
    UI -->|人工编辑操作| LocalState["本地编辑态"]
    LocalState -->|完成编辑| ExtSys["外部业务系统\n接收编辑结果 + 二次校验"]
```

**关键约束**：编辑模块**不**调用算法服务接口，所有编辑结果提交路径仅指向外部业务系统。

**显示模式约束**：非编辑模式下，当前板材应基于 `result.contours[] + result.sheets[].parts[]` 直接生成正面预览 SVG，并支持切换生成反面预览 SVG；进入编辑模式后切换为 Canvas 交互视图。应用/完成编辑后，返回预览模式时必须展示重建后的最新双面 SVG，不得残留旧图。

**轮廓完整性约束**（FR-07 §9 / §5.7.3 第4条）：终态 `result.contours[]` 必须同时覆盖 `sheets[].parts[].contour_id` 和 `unplacedParts[].contour_id` 的所有引用；前端渲染信息栏、工件列表与可视化编辑区时，**不得**回溯原始请求体补几何数据。

---

## 7. 进程管理与健康监控

### 7.1 进程池模型

> **实现阶段说明**：进程管理分两个演进阶段。当前 **Windows 基线（spawn-per-task）**：主控按需 `CreateProcess` 拉起 worker，worker 处理完单个任务后退出，主控轮询进程句柄等待退出读取输出文件；此模式下 `ping/pong/heartbeat/shutdown` 消息**不适用**，进程生命周期由任务生命周期决定。**目标架构（长驻进程池）**：主控在启动时预 fork N+M+P 个 worker，worker 进程在消息循环中持续接收任务，IPC 全套消息均生效；此阶段的健康监控、心跳和优雅关闭规则方可完整执行。两个阶段的**逻辑 IPC 字段语义不变**，只是传输层和进程生命周期不同。

```mermaid
flowchart TD
    Main["主控进程（HTTP 业务模块）"]
    Main -->|fork| CW1["轮廓提取进程 #1\nIPC worker contract"]
    Main -->|fork| CW2["轮廓提取进程 #2\nIPC worker contract"]
    Main -->|fork| CWN["… 共 contourWorkerCount 个"]
    Main -->|fork| NW1["套料算法进程 #1\nIPC worker contract"]
    Main -->|fork| NW2["套料算法进程 #2\nIPC worker contract"]
    Main -->|fork| NWM["… 共 nestingWorkerCount 个"]
    Main -->|fork| PW1["结果投射进程 #1\nIPC worker contract"]
    Main -->|fork| PW2["结果投射进程 #2\nIPC worker contract"]
    Main -->|fork| PWP["… 共 projectionWorkerCount 个"]
```

### 7.2 进程通信协议

采用**统一的 worker IPC 逻辑协议**。逻辑消息仍为 `task/result/error/cancel/cancel_ack/cancelled/ping/pong/shutdown`，但具体传输可按平台实现选择。当前 Windows 实现基线以 `CreateProcess` 拉起外部 worker，并通过命令行参数与输入/输出临时文件交换载荷；后续若切换到管道/命名管道，不得改变逻辑字段语义：

```text
主控 → 工作进程 (stdin):
    {"type":"task","taskId":"...","requestHash":"...","payload":{...}}
    {"type":"cancel","taskId":"...","requestHash":"...","reason":"user_cancel|superseded|timeout|worker_crash"}
  {"type":"ping"}
    {"type":"shutdown"}

工作进程 → 主控 (stdout):
  {"type":"result","taskId":"...","status":"ok","data":{...}}
  {"type":"error","taskId":"...","status":"error","reason":"..."}
    {"type":"cancel_ack","taskId":"...","requestHash":"...","stage":"placement_loop"}
    {"type":"cancelled","taskId":"...","requestHash":"...","discardedPartialResult":true}
  {"type":"pong"}
  {"type":"heartbeat","ts":"2026-05-09T10:30:00+08:00"}
```

消息类型：

| 类型 | 方向 | 说明 |
| --- | --- | --- |
| `task` | 主控→工作 | 分发任务 |
| `cancel` | 主控→工作 | 取消指定 `(taskId, requestHash)` 的运行中任务 |
| `ping` | 主控→工作 | 心跳探测 |
| `result` | 工作→主控 | 任务完成结果 |
| `error` | 工作→主控 | 任务执行错误 |
| `cancel_ack` | 工作→主控 | 已收到取消请求，任务进入协作式停止 |
| `cancelled` | 工作→主控 | 已完成安全停止，局部结果已丢弃 |
| `pong` | 工作→主控 | 心跳响应 |
| `heartbeat` | 工作→主控 | 工作进程主动心跳（空闲时周期性发送） |
| `shutdown` | 主控→工作 | 通知进程优雅退出 |

#### 7.2.0 当前基线消息实现状态

| 消息类型 | spawn-per-task 基线状态 | 长驻进程池目标状态 | 说明 |
| --- | --- | --- | --- |
| `task` | ✅ 已实现（命令行参数 + 输入文件） | ✅ | 当前通过 CLI 参数传递，后续改为 stdin 管道 |
| `result` | ✅ 已实现（输出文件读取） | ✅ | 当前通过输出文件读取，后续改为 stdout |
| `error` | ✅ 已实现（错误文件读取） | ✅ | 同上 |
| `cancel` | ✅ 基线实现（`TerminateProcess`） | ✅ | 基线通过强制终止进程实现；长驻池通过管道发送消息 |
| `cancel_ack` | ❌ 不适用（spawn-per-task 无 IPC 通道） | ✅ | 长驻池目标阶段实现 |
| `cancelled` | ❌ 不适用（进程退出即代表取消完成） | ✅ | 长驻池目标阶段实现 |
| `ping` | ❌ 不适用 | ✅ | 长驻池目标阶段实现 |
| `pong` | ❌ 不适用 | ✅ | 长驻池目标阶段实现 |
| `heartbeat` | ❌ 不适用 | ✅ | 长驻池目标阶段实现 |
| `shutdown` | ❌ 不适用（进程天然单次退出） | ✅ | 长驻池目标阶段实现 |

> **V3.0 补充说明**：`projection_worker` 的 IPC 消息实现状态与 `nesting_worker` 一致：spawn-per-task 基线下 `task` / `result` / `error` / `cancel` 已实现（通过命令行参数 + 输入/输出文件），`cancel_ack` / `cancelled` / `ping` / `pong` / `heartbeat` / `shutdown` 为长驻进程池目标阶段能力。

> 当前基线下的”进程存活检测”通过 `WaitForSingleObject` / `GetExitCodeProcess` 轮询句柄完成，不依赖 `ping/pong`。健康监控中的 ping 超时规则仅在长驻进程池目标架构下生效。

### 7.2.1 大型轮廓数据传输机制

IPC 行协议用于控制消息和小数据（任务指令、状态回报）。`CompactContourRecord` 可能包含大量 primitive 元数据和定点语义载荷（典型复杂零件可达 5–50 KB），**不适合内联于行 JSON**，否则会导致管道阻塞和高反序列化开销。因此采用**缓存文件中转**策略：

```mermaid
flowchart LR
    Contour["轮廓提取进程"] -->|"序列化为二进制 blob\n写入 contourCacheDir/{contour_id}.ctr"| CacheFile["轮廓缓存文件"]
    Contour -->|"IPC 回报 contour_id\n（不内联几何数据）"| Main["主控进程"]
    Main -->|"IPC task 消息中\npayload.contourRefs[]\n仅传 contour_id 列表"| Nesting["套料算法进程"]
    Nesting -->|"按 contour_id 直接\n读取 .ctr 缓存文件"| CacheFile
```

传输协议规则：

1. 轮廓提取进程完成解析后，将保留完整 DXF primitive 语义的 `CompactContourRecord` 二进制序列化写入轮廓缓存文件（路径 `{contourCacheDir}/{contour_id}.ctr`），再通过 IPC 管道发送 `result` 消息中只含 `contour_id`。
2. 主控进程向套料进程下发 `task` 消息时，`payload.contourRefs` 字段为 `contour_id` 列表，不内联几何数据。
3. 套料进程收到任务后，直接读取缓存文件加载 `CompactContourRecord`，无需主控进程再次传输几何体。
4. 此机制与 §4.4 轮廓缓存的文件落地路径共用，不引入额外存储路径。
5. 主控进程为每个运行中版本维护 `activeContourRefs[(taskId, requestHash)] -> { contour_id... }`；只要任务处于 `RUNNING/CANCELLING`，其引用的 contour cache artifacts（至少包括 `.ctr`）都必须保持 pinned，清理器只能扫描未 pinned 且已过期条目。
6. 套料进程若收到 `payload.contourRefs[]` 后发现对应 `.ctr` 文件缺失，应先等待最多 **200 ms 并重试一次**（应对轮廓进程刚完成 rename 但 IO 尚未可见的极短 race window）；重试仍缺失，且该 `contour_id` 仍属于 `activeContourRefs`，视为系统内部一致性错误：该版本写入系统性 `FAILED`，并记录 `ERROR` 日志 `contour_cache_missing`。
6a. 两个 contour 进程同时写相同 `dxfHash` 的 `.ctr` 文件时，均采用“先写 `*.ctr.tmp`，再 rename 到 `*.ctr`”；若 rename 时目标文件已存在（另一进程已写完），视为写入成功（幂等 rename）；任何情况下不得覆盖已通过 CRC 校验的完整 `.ctr` 文件。
7. HTTP 边界层在组装 `result.contours[]` 时必须直接从对应 `.ctr` 投影 `SemanticContourJson`；若 `.ctr` 缺失、损坏或无法投影，而该 `contour_id` 仍属于 `activeContourRefs` 或当前终态结果所需轮廓集合，视为系统内部一致性错误：不得返回缺几何的 `contours[]`。

### 7.2.1A 板材结果文件导出与上传链路

板材结果文件采用“worker 本地导出，主控 HTTP 上传”的双阶段链路，确保几何导出与外部文件服务集成边界清晰：

```mermaid
flowchart LR
    Projection["projection worker"] -->|"按 sheetNo 导出 4 个本地文件\nfront.svg / back.svg / front.dxf / back.dxf"| LocalDir["taskArtifactDir/{taskId}/{sheetNo}/"]
    Projection -->|"IPC result + sheetArtifactManifest[]\n仅含本地路径/side/format/contentType"| Main["HTTP 主控"]
    Main -->|"按固定 POST 上传接口\n逐文件调用 multipartFiles"| FileServer["文件服务器"]
    FileServer -->|"返回 file key"| Main
    Main -->|"回填 front/back SVG/DXF file key\n写入 taskVersionStore 终态结果"| Result["GET /tasks/{taskId} 返回结果"]
```

落地规则：

1. projection worker 接收到 `PlacementPlan` 后，完成结果组装并为每张板材同步导出四个本地文件：正面/反面 SVG 与正面/反面 DXF；导出路径推荐为 `{taskArtifactDir}/{taskId}/{sheetNo}/{front|back}.{svg|dxf}`。
2. projection worker 通过 IPC 返回 `BusinessResult` 和 `sheetArtifactManifest[]`；manifest 至少包含 `sheetNo`、`side`、`format`、`localPath`、`contentType`。
3. 文件上传接口固定约束如下：
    - 接口基础地址：全局配置 `fileUpload.fileCommitHost`
    - 接口路径：`/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload`
    - 完整 URL：`POST {fileUpload.fileCommitHost}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload`
    - 请求方式：`POST`
    - 请求数据类型：`multipart/form-data`
    - 表单字段名：`multipartFiles`
    - 响应数据口径：数组元素对象至少包含 `fileKey`、`fileName`；单文件上传时主控从数组元素提取当前文件 key（字段 `fileKey`）
    - 接口定义详见 `doc/input/FB-MES接口调用_V1.2.md`
4. HTTP 主控按 `sheetArtifactManifest[]` 调用上述文件上传接口，并把统一命名的 `fileKey` 回填到业务结果中。
5. 主控在 `taskVersionStore` 持久化终态结果前，必须把 `panelFrontSvgFileKey`、`panelBackSvgFileKey`、`panelFrontDxfFileKey`、`panelBackDxfFileKey` 回填到对应 `result.sheets[]`。
6. 任一文件上传失败、上传响应缺失 key、文件不存在、或上传后 key 回填不完整时，当前任务不得进入 `SUCCESS` 或可带 `result` 的业务性 `FAILED`；该场景统一按系统性失败处理，不返回部分 `result`。
7. 当顶层 `debugMode = false` 时，HTTP 主控仅可在成功写入终态结果后清理 `taskArtifactDir` 下的临时导出文件；当顶层 `debugMode = true` 时必须保留这些文件供调试排查。
8. 失败、取消、上传异常或未形成可返回终态 `result` 的场景下，HTTP 主控不得自动删除该任务的本地结果文件。

### 7.2.2 任务级取消协议

1. `shutdown` 仅用于进程生命周期管理，**不能**替代业务级任务取消；业务取消一律通过 `cancel(taskId, requestHash)` 完成。
2. 处于 `QUEUED` 的版本收到取消请求时，主控进程直接写入 `CANCELLED`，不向工作进程发送 `cancel`。
3. 处于 `RUNNING` 的版本收到取消请求时，主控进程立即将该版本状态写为 `CANCELLING`，并依据 `activeTaskTable` 路由取消：
    - `stage=contour_extracting`：向 `activeTaskTable[(taskId, requestHash)].contourWorkerIds[]` 中所有存活的进程逐一发送 `cancel`（长驻池模式）或调用 `TerminateProcess` 终止（spawn-per-task 基线）。
    - `stage=nesting/assembling`：向 `nestingWorkerId` 对应进程发送 `cancel`。
    - `stage=waiting_projection/projecting`：向 `projectionWorkerId` 对应进程发送 `cancel`。
    - 任一 `cancel` 发送失败（进程已退出）不视为错误，主控继续等待其余进程或直接推进至 `CANCELLED`。
4. 工作进程收到 `cancel` 后必须先回复 `cancel_ack`，随后在最近的安全检查点停止任务，并保证不写入任何局部 `result` 或缓存条目；安全停止完成后发送 `cancelled`。
5. 安全检查点最少包括：
    - 轮廓进程：远程连接前、下载分块间、文件打开后、DXF 解析前、缓存写入前。
    - 套料进程：每轮放置迭代结束后、每轮余料回填结束后、结果组装前、缓存写入前。
6. 主控进程在发送 `cancel` 后启动 30s 取消超时计时器：
    - 在超时前收到 `cancelled`：写入 `CANCELLED`。
    - 超时仍未完成：强制终止对应工作进程并重启进程池实例（参见 §7.3）；若该版本的取消原因是用户取消或 supersede 替换，则仍写入 `CANCELLED`；若并非取消流程中的异常退出，则写入系统性 `FAILED`。
    - **SIGKILL/TerminateProcess 竞态**：一旦主控已发出强制终止指令，取消流程即视为结束，此后到达的任何 `cancelled` / `pong` 消息一律丢弃，不得因此改变已写入的最终任务状态。

### 7.3 健康监控与僵死重启

```mermaid
flowchart TD
    Timer(["定时器触发\nhealthCheckIntervalSeconds 默认5s"]) --> Traverse["遍历所有工作进程"]
    Traverse --> Ping["① 发送 ping 消息"]
    Ping --> WaitPong{"等待 pong 响应\npingTimeoutSeconds"}
    WaitPong -->|正常| Reset["重置失败计数器"]
    WaitPong -->|超时| Incr["failureCount++"]
    Reset --> Alive{"② 检查进程是否存活\nOS 信号"}
    Incr --> Alive
    Alive -->|"僵尸/退出"| Restart["立即重启进程"]
    Alive -->|存活| Threshold{"③ failureCount ≥ 阈值?"}
    Threshold -->|是| MarkDead["标记僵死 → SIGKILL → 重启"]
    Threshold -->|否| Continue["继续监控"]
    Restart --> Timer
    MarkDead --> Timer
    Continue --> Timer
```

重启策略：

| 场景 | 检测方式 | 处理 |
| --- | --- | --- |
| 进程异常退出 | `waitpid`（Linux）/ `WaitForSingleObject`（Windows） | 立即重启新进程替代 |
| 进程僵死（无响应） | 连续 N 次 ping 超时（仅长驻进程池模式） | 强制终止 → 重启新进程 |
| 进程返回非零退出码 | 退出码分析 | 记录日志 → 重启新进程 |
| 进程内存泄漏 | 周期性 RSS 检查（可选） | 超过阈值 → 优雅重启 |

**强制终止跨平台实现**：

| 平台 | 优雅关闭 | 强制终止 |
| --- | --- | --- |
| Linux | `SIGTERM` → 等待 → `SIGKILL` | `SIGKILL` |
| Windows | 关闭 stdin 管道 / Job Object 通知 → 等待 | `TerminateProcess(handle, 1)` |

> Windows 没有 `SIGTERM`，不得在代码中直接使用 POSIX 信号常量；`ProcessManager` 接口需封装跨平台行为，底层 Windows 实现使用 `TerminateProcess` 或 Job Object `SetInformationJobObject(JobObjectExtendedLimitInformation)` 完成强制终止和资源回收。

**重启退避与崩溃熳断**：

为防止进程因配置错误或共享资源争用而反复崩溃形成进程风暴，重启必须遵循以下规则：

| 规则 | 说明 |
| --- | --- |
| 首次重启 | 立即重启（0 ms 延迟） |
| 第 2 次重启 | 延迟 500 ms |
| 第 3 次及以后 | 延迟 `min(500 × 2^(n-2), 30000)` ms（指数退避，上限 30 s） |
| 熳断阈值 | 滚动 60 s 内崩溃次数 ≥ `maxRestartCount`（默认 5）时触发熳断 |
| 熳断行为 | 停止对该 slot 的进一步重启，记录 `ERROR` 日志 `worker_crash_loop`，运行中任务全部标记为系统性 `FAILED`，`GET /health` 返回降级状态 |
| 熳断恢复 | 仅支持运维手动操作（重启整个服务） |

> 配置项 `workers.maxRestartCount`（默认 5）控制熳断阈值；`workers.restartBackoffBaseMs`（默认 500）控制退避基数。

**心跳检查与忙时行为（仅长驻进程池模式）**：

1. 健康检查定时器以 `healthCheckIntervalSeconds`（默认 5 s）周期触发，对所有工作进程发送 `ping`。
2. 若进程正在执行计算密集型任务（nesting 阶段），其 `pong` 响应可能延迟 1–2 s 以上；`failureCount` 只在**连续** `maxPingFailures` 次超时后才累加，单次超时不计入。
3. 进程有任务正在执行时，若 ping 超时次数低于 `maxPingFailures`，**不触发重启**；以避免正常计算期间因短暂 pong 延迟误杀进程。
4. OS 级存活检查（`kill -0` / `GetExitCodeProcess`）与 ping 独立进行；进程已退出时立即重启，不等待 ping 超时周期。

重启时的任务处理：

| 原进程状态 | 处理方式 |
| --- | --- |
| 空闲（无任务执行中） | 直接重启，无影响 |
| 正在执行任务 | 无有效取消请求时，任务标记为系统性失败 `FAILED`，不返回部分结果；存在有效取消请求时，写入 `CANCELLED`；新进程重新入池 |

### 7.4 优雅关闭

```mermaid
flowchart TD
    Signal(["收到 SIGTERM / SIGINT（Linux）\n或 Ctrl+C / Service Stop（Windows）"]) --> StopAccept["① HTTP Server 停止接受新请求\n返回 503"]
    StopAccept --> WaitTasks["② 等待当前运行中任务完成\ngracefulShutdownTimeoutSeconds 默认30s"]
    WaitTasks --> SendShutdown["③ 向所有工作进程发送 shutdown 消息"]
    SendShutdown --> WaitExit["④ 等待工作进程安全退出"]
    WaitExit --> Timeout{"超时未退出?"}
    Timeout -->|是| ForceKill["⑤ SIGKILL（Linux）/ TerminateProcess（Windows）强制终止"]
    Timeout -->|否| Persist["⑥ 持久化缓存索引 → 退出"]
    ForceKill --> Persist
```

---

## 8. 配置管理

### 8.1 配置文件

`config.json` 位于可执行程序同目录，修改后重启生效。
其中 `server.gzipEnabled` 控制 HTTP 响应 gzip 压缩开关，默认关闭。

### 8.2 完整配置项

```json
{
    "debugMode": false,
    "server": {
        "host": "0.0.0.0",
        "port": 8080,
                "gracefulShutdownTimeoutSeconds": 30,
                                "gzipEnabled": false
    },
  "task": {
    "maxConcurrentTasks": 4,
    "maxQueueSize": 20,
    "defaultTimeoutSeconds": 300,
        "defaultSheetUtilization": 0.85,
    "taskCacheCapacity": 1000
  },
  "workers": {
    "contourWorkerCount": 2,
    "nestingWorkerCount": 2,
    "projectionWorkerCount": 2,
    "healthCheckIntervalSeconds": 5,
    "pingTimeoutSeconds": 3,
    "maxPingFailures": 3
  },
  "nesting": {
    "minHoleInscribedCircleDiameter": 30.0,
    "maxHoleNestingDepth": 0,
    "rotationAngleStep": 1.0,
    "curveFlattenTolerance": 0.01,
    "allowedLayerNames": [],
    "maxNfpCacheEntries": 50000,
    "maxRefillIterations": 10
  },
  "cache": {
    "dxfCacheDir": "./cache/dxf",
    "contourCacheDir": "./cache/contour",
    "cacheExpireHours": 72,
    "cleanupIntervalHours": 24,
    "maxDxfFileSizeMB": 50,
    "minResultRetentionSeconds": 300
  },
"fileUpload": {
    "fileCommitHost": "http://10.14.1.82:9080",
    "url": "http://10.14.1.82:9080/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload",
    "fieldName": "multipartFiles",
    "responseFileKeyField": "0.fileKey",
    "apiKeyHeader": "",
    "apiKey": ""
  },
  "contour": {
     "downloadTimeoutSeconds": 5,
     "allowedDxfDomains": ["localhost", "127.0.0.1"],
     "downloadHttpsEnabled": false,
     "downloadCaCertPath": "./certs/ca.pem",
     "apsFilePreviewUrl": "https://test-fb-mes.yiheda.com/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/filePreview",
     "apsFilePreviewTimeoutSeconds": 10,
     "apsFilePreviewApiKey": ""
   },
  "security": {
    "allowedDxfDomains": [],
    "allowedDxfBaseDirs": ["./dxf_input"],
    "apiKey": "your-api-key"
  },
  "ipc": {
    "maxInlineResultBytes": 524288
  },
  "logging": {
    "level": "info",
    "dir": "./logs",
    "maxFileSizeMB": 100,
    "maxBackupFiles": 10
  }
}
```

### 8.3 配置项分类说明

| 配置组 | 作用域 | 热更新 |
| --- | --- | --- |
| `server` | HTTP Server 绑定与关闭 | 否 (重启生效) |
| `task` | 任务队列、超时、利用率默认值、缓存容量 | 否 (重启生效) |
| `workers` | 工作进程池大小和健康监控参数 | 否 (重启生效) |
| `nesting` | 套料算法参数（孔洞约束、旋转步长、离散精度、图层白名单、任务级缓存容量） | 否 (重启生效) |
| `cache` | 缓存路径、过期策略、清理周期、DXF 文件大小上限、最新终态结果保留时间 | 否 (重启生效) |
| `fileUpload` | 板材结果文件上传接口配置：`fileCommitHost` 为文件上传接口基础地址，拼接固定路径 `/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload` 构成完整上传 URL（接口定义见 `doc/input/FB-MES接口调用_V1.2.md`）；`url` 保留为兼容回退（当 `fileCommitHost` 为空时回退使用） | 否 (重启生效) |
| `contour` | DXF 获取参数（下载超时、域名白名单、FB-MES 文件预览接口配置）；`apsFilePreviewUrl` 为 FB-MES V1.2 文件预览接口完整 URL（接口定义见 `doc/input/FB-MES接口调用_V1.2.md`） | 否 (重启生效) |
| `security` | API Key、DXF 访问白名单 | 否 (重启生效) |
| `logging` | 日志级别、路径、轮转 | 否 (重启生效) |

### 8.4 nesting 配置组关键参数说明

| 配置项 | 类型 | 默认值 | 有效范围 | 说明 |
| --- | --- | --- | --- | --- |
| `rotationAngleStep` | number (度) | `1.0` | `1, 2, 5, 15, 30, 45, 90` | 旋转候选角度步长；步长越小排样质量越高但轮廓试放与候选位搜索耗时线性增加（1° 时约占总耗时 20%–40%）；建议生产环境使用 `5` 或 `1`，精度测试使用 `1`；**不可通过单任务请求参数覆盖，仅支持配置文件修改后重启生效** |
| `minHoleInscribedCircleDiameter` | number (mm) | `30.0` | `> 0` | 孔洞内切圆直径下限（一期不生效，保留配置定义） |
| `maxHoleNestingDepth` | integer | `0` | `0–10` | 最大孔洞递归嵌套深度；`0` 表示不启用孔洞嵌套（一期默认） |
| `curveFlattenTolerance` | number (mm) | `0.01` | `0.001–1.0` | 瞬时求解视图的曲线近似容许值；仅影响套料 worker 内部派生的多边形/NFP 视图精度，不改变 `.ctr` 中保存的 primitive 语义 |
| `allowedLayerNames` | array(string) | `[]` | — | DXF 图层白名单；空数组表示接受所有图层 |
| `maxNfpCacheEntries` | integer | `50000` | `1000–500000` | 每个套料任务轮廓预处理与求解上下文缓存最大条目数（LRU 淘汰） |
| `maxRefillIterations` | integer | `10` | `1–100` | 余料回填最大迭代轮次；超过此轮次后未完成制令转入失败池；另外当剩余超时时间少于 `timeoutSeconds × 20%` 时也提前终止回填 |

### 8.5 cache 配置组关键参数说明

| 配置项 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `cacheExpireHours` | integer | `72` | 任务版本从最后访问时间起算的 LRU 过期时间（小时） |
| `minResultRetentionSeconds` | integer | `300` | 任务终态版本的最短保留时间（秒）。在 `finishedAt + minResultRetentionSeconds` 之内，即使 LRU 容量触顶，该版本也**不得**被淘汰，以确保调用方在套料完成后的短暂窗口内仍能查询到结果。超过此时间后恢复正常 LRU 淘汰资格。 |

---

## 9. 数据流与任务生命周期

### 9.1 任务完整生命周期

```mermaid
flowchart TD
    S1(["Step 1: POST /nest"]) --> Auth["API Key认证\n参数校验（必填/格式/范围）"]
    Auth -->|通过| FilterQ0["过滤 quantity=0 制令"]
    Auth -->|失败| Rej["400 / 401 拒绝"]
    FilterQ0 -->|"存在有效制令"| S2
    FilterQ0 -->|"无有效制令"| NoValid["400 NO_VALID_ORDERS"]
    S2["Step 2: 幂等与版本判断\nrequestHash=SHA-256(规范化请求体)\n查询 taskVersionStore + latestTaskIndex"]
    S2 -->|缓存命中| CacheHit["200 OK 直接返回"]
    S2 -->|未命中| S3
    S3{"Step 3: 入队 & 冲突处理"}
    S3 -->|队列已满| Full["429 QUEUE_FULL"]
    S3 -->|"旧最新版本 QUEUED/RUNNING/CANCELLING"| CancelOld["旧版本 supersede 取消\n新版本切换为 latest"]
    CancelOld --> Enqueue
    S3 -->|"旧任务已终态/无冲突"| Enqueue["写入状态机 QUEUED\n202 Accepted（异步）"]
    Enqueue --> S4["Step 4: 调度器出队\nQUEUED→RUNNING | 分配空闲轮廓提取进程"]
    S4 --> S5["Step 5: 轮廓提取（并行）\n主控先完成 DXF 访问授权与路径规范化\n每个制令→轮廓提取进程\n按 dxfAccessDescriptor 获取文件→大小校验→解析→缓存写入\n仅返回 contour_id 引用"]
    S5 --> S5b["Step 5b: 轮廓完成判定\n全部制令成功 → waiting_nesting\n部分制令失败 → 失败制令写入 failureDetails，剩余成功制令继续推进 nesting\n全部制令失败 → 任务直接终态 FAILED（跳过套料）"]
    S5b --> S6["Step 6: 套料计算\n套料进程按 contour_id 从 contourCacheDir 读取 .ctr\n预处理(实例展开/minSheetCount)\n排样优化(libnest2d + 五级目标)\n成板判定→失败制令回退\n余料回填迭代 | 结果组装"]
    S6 --> S6b["Step 6b: 结果投射\n投射进程按 PlacementPlan 组装 BusinessResult\n生成板级正/反面 SVG + DXF 本地文件\n结果自验证 | 输出 sheetArtifactManifest[]"]
    S6b --> S7["Step 7: 写入缓存 & 回传\n业务终态写入 taskVersionStore\n原子维护 latestTaskIndex\nGET /tasks/{taskId} 始终查询 latest"]
    S8(["Step 8（可选）: 取消\nPOST /tasks/{taskId}/cancel"])
    S8 -->|QUEUED| DC["→ CANCELLED（直接）"]
    S8 -->|RUNNING| GC["发送 cancel(taskId, requestHash)\n→ CANCELLING → CANCELLED"]
```

### 9.2 并发控制

```mermaid
flowchart TD
    Queue["任务队列\nFIFO · maxQueueSize 上限"] --> Sched["调度器（每轮检查）\n出队条件: RUNNING 任务数 < maxConcurrentTasks\n且存在轮廓阶段处理容量\n任务先进入 RUNNING.contour_extracting"]
    Sched --> CPool["轮廓提取进程池\ncontourWorkerCount 个\n（多任务制令可并行提取）"]
    Sched --> NPool["套料算法进程池\nnestingWorkerCount 个\n（消费 stage=waiting_nesting 的任务）"]
    Sched --> PPool["结果投射进程池\nprojectionWorkerCount 个\n（消费 stage=waiting_projection 的任务）"]
    CPool --> CDXF["空闲进程 → 分配下一个待提取制令 DXF\n（多任务的制令可并发提取）"]
    NPool --> NTask["空闲进程 → 分配所有制令已提取完成的套料任务\nstage: waiting_nesting -> nesting"]
    PPool --> PTask["空闲进程 → 分配套料完成的投射任务\nstage: waiting_projection -> projecting"]
```

并发控制规则：

1. `maxConcurrentTasks` 控制同时处于内部运行阶段（`contour_extracting`、`waiting_nesting`、`nesting`、`waiting_projection`、`projecting`、`assembling`）的**任务**数上限；对外状态仍统一显示为 `RUNNING`。
2. `QUEUED → RUNNING` 的准入条件只要求：① 当前运行中任务数 < `maxConcurrentTasks`；② 存在轮廓提取处理容量。**不以空闲套料或投射进程为前置条件**。”存在轮廓提取处理容量”的精确定义：当前 `contour_extracting` 阶段活跃的**制令级**任务数 < `contourWorkerCount`（即至少还有一个 contour worker 槽位可接受新制令）。
3. 轮廓提取、套料与投射形成**三阶段流水线**：轮廓提取进程可并行服务多个任务的不同制令；一旦某任务的全部制令均提取完成（含部分制令因解析失败而提前终止的情况），任务内部阶段轮为 `waiting_nesting`，待空闲套料进程可用时再推进到 `nesting`；套料完成后阶段轮为 `waiting_projection`，待空闲投射进程可用时推进到 `projecting`。
4. **部分制令失败的推进策略**：同一任务中，若部分制令 contour 提取失败（写入 `failureDetails`），其余已成功提取的制令**仍应推进**到套料阶段，不因局部失败阻塞整体流程；仅当任务所有制令全部 contour 失败时，跳过套料阶段直接写入任务级 `FAILED`。
5. **`waiting_nesting` / `waiting_projection` 阶段调度公平性**：多个任务同时处于等待阶段时，对应进程空闲后按 `FIFO`（按进入等待阶段的时间戳）选择下一个任务推进；不允许因任务大小差异影响队列顺序。
6. **`waiting_nesting` 积压上限**：`waiting_nesting` 状态的任务数量已被 `maxConcurrentTasks` 间接限制（所有 RUNNING 子状态之和 ≤ `maxConcurrentTasks`）；若所有 nesting worker 持续饱和，积压的 `waiting_nesting` 任务不会超过 `maxConcurrentTasks - nestingWorkerCount`，已有上界。`waiting_projection` 同理。

---

## 10. 部署架构

### 10.1 单机部署

```mermaid
flowchart TB
    ExtSys["外部业务系统"] -->|"HTTP → :8080"| HTTPPort
    subgraph Host["宿主机（Linux/Win）"]
        subgraph Service["套料算法服务（单实例）"]
            HTTPPort["HTTP Server :8080"]
            CW["轮廓提取进程 ×2"]
            NW["套料算法进程 ×2"]
            PW["结果投射进程 ×2"]
            HTTPPort --> CW
            HTTPPort --> NW
            HTTPPort --> PW
        end
        FS["文件系统\n./config.json\n./cache/dxf/\n./cache/contour/\n./logs/\n./dxf_input/（本地DXF目录）"]
    end
    Browser["浏览器"] -->|"HTTP静态文件 或 file://"| HTML["结果编辑模块（静态HTML）"]
```

### 10.2 操作系统兼容性

| 平台 | 进程管理 | IPC 方式 |
| --- | --- | --- |
| Ubuntu 24.04 LTS | `fork()` / `posix_spawn()` | 进程级 IPC（可为管道或文件桥接），逻辑协议保持一致 |
| Windows 10/11 x64 | `CreateProcess` | 当前基线为命令行参数 + 输入/输出临时文件；后续可演进为命名管道 |

跨平台抽象：封装 `ProcessManager` 接口，底层按 OS 选择实现。

### 10.3 资源规划建议

以下资源建议仅用于容量规划和实施 sizing，**不直接等价于性能 SLA 承诺**；最终性能签收以 10.4 节约定的冻结数据集与固定执行环境实测结果为准。

| 配置 | 建议值 | 说明 |
| --- | --- | --- |
| CPU | 4 核+ | 1 主控 + N 轮廓 + M 套料 + P 投射 |
| 内存 | 8 GB+ | 含 DXF 缓存和套料计算 |
| 磁盘 | 50 GB+ | DXF 缓存 + 轮廓缓存 + 日志 |
| 网络 | 内网可达 | 不要求外网 |

### 10.4 性能验收基线与 SLA 签收前提

本节用于把 PRD 的性能验收口径固化到系统设计，避免将部署建议误读为签收 SLA。

#### 10.4.1 性能验收基线

| 项目 | 基线值 | 说明 |
| --- | --- | --- |
| 并发提交任务数 | 10 | 指典型验收批次的同时在途任务数 |
| 每任务制令数 | 20 | 每任务包含 20 个不规则零件制令 |
| `rotationAngleStep` | `1.0°` | 以默认验收精度执行 |
| 默认超时阈值 | `300s` | 对应 `defaultTimeoutSeconds` |
| 关键测量指标 | `nestingDuration` | 以单任务套料计算耗时为主指标 |
| 签收口径 | 在上述基线上期望单任务可在 `300s` 默认超时内完成；最终 SLA 数值以冻结环境下的实测报告为准 | 不以开发阶段估算值替代实测值 |

#### 10.4.2 冻结数据集与责任分工

| 冻结项 | 责任方 | 最低要求 |
| --- | --- | --- |
| DXF 样本集 | 甲方 | 明确样本文件清单、版本和访问方式 |
| 每任务制令数与每制令 `quantity` | 甲方 | 固化为验收任务模板，避免临时更改批次规模 |
| 候选板材规格 | 甲方 | 明确 `sheets[]` 规格组合与留边参数 |
| DXF 接入模式 | 甲方 | 明确本次验收使用 URL、本地路径或双模式混合 |
| CPU / 内存配置 | 甲方 | 固定宿主机资源规格，写入验收环境清单 |
| 操作系统版本 | 甲方 | 固定 Ubuntu 24.04 LTS x64 或 Windows 10/11 x64 的具体版本 |
| 算法服务配置快照 | 实施方 | 固定 `config.json` 并纳入验收报告附件 |

#### 10.4.3 SLA 签收前提

1. 未冻结标准验收数据集和执行环境清单前，不进行最终 SLA 签收。
2. 验收报告必须记录：冻结数据集版本、宿主机 CPU/内存/OS、`config.json` 快照、执行批次结果与 `nestingDuration` 实测值。
3. 资源规划建议、开发阶段压测结果和单次样例跑数仅可作为容量预估依据，不能替代最终 SLA 签收结论。
4. 若甲方在验收过程中变更 DXF 样本、任务规模、板材规格或执行环境，应视为新的验收轮次，需重新冻结基线后再评判 SLA。

---

## 11. 可观测性

### 11.1 日志规范

#### 11.1.1 日志库与初始化（spdlog v1.17.0）

所有进程（HTTP 主控、轮廓提取、套料算法、结果投射）均采用 **spdlog v1.17.0** 进行日志输出，各进程独立初始化，logger 命名约定：`http` / `contour` / `nesting` / `projection`。

```cpp
// 示例：HTTP 主控进程初始化（contour / nesting 进程替换 name 与 log_path）
#include <spdlog/spdlog.h>
#include <spdlog/async.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/rotating_file_sink.h>

void init_logger(const std::string& name, const std::string& log_path,
                 spdlog::level::level_enum level = spdlog::level::info) {
    spdlog::init_thread_pool(8192, 1);   // 异步队列 8192 条，单后台写线程
    auto console = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    auto file    = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                       log_path, 50UL * 1024 * 1024, 5);  // 50 MB × 5 轮转
    auto logger  = std::make_shared<spdlog::async_logger>(
                       name,
                       spdlog::sinks_init_list{console, file},
                       spdlog::thread_pool(),
                       spdlog::async_overflow_policy::block);
    logger->set_level(level);
    // 每行一条 JSON，便于日志平台直接索引
    logger->set_pattern(
        R"({"ts":"%Y-%m-%dT%H:%M:%S.%f%z","level":"%l","logger":"%n","msg":%v})");
    spdlog::register_logger(logger);
    spdlog::set_default_logger(logger);
}
```

| 初始化参数 | 默认值 | 说明 |
| --- | --- | --- |
| 异步队列容量 | 8192 条 | 防止主线程被日志写入阻塞 |
| 单文件最大大小 | 50 MB | 超出后轮转，最多保留 5 个历史文件 |
| 溢出策略 | `block` | 队列满时阻塞生产者，避免日志丢失 |
| 生产日志级别 | `info` | 调试构建可通过 `config.json` 的 `logLevel` 字段在启动时切换为 `debug` |

#### 11.1.2 输出格式

日志以每行一条 JSON 输出，业务字段（`taskId`、`morderNo` 等）作为 JSON 键直接携带，**不** 拼接在 `msg` 字符串中：

```json
{"ts":"2026-05-09T10:30:00.123456+08:00","level":"info","logger":"http","taskId":"NEST-001","msg":"task_queued","queuePos":3}
{"ts":"...","level":"info","logger":"contour","taskId":"NEST-001","msg":"contour_extracted","contour_id":"CTR-xxx","dxfHash":"abc123","cache":"hit"}
{"ts":"...","level":"info","logger":"nesting","taskId":"NEST-001","msg":"nesting_complete","duration_ms":6420,"utilization":0.91}
{"ts":"...","level":"info","logger":"projection","taskId":"NEST-001","msg":"projection_complete","duration_ms":320,"sheetCount":3,"fileCount":12}
{"ts":"...","level":"warn","logger":"http","msg":"worker_restarted","workerType":"contour","workerId":2,"reason":"ping_timeout","exit_code":-1}
{"ts":"...","level":"error","logger":"http","taskId":"NEST-001","msg":"task_timeout","elapsed_s":305,"stage":"nesting"}
```

日志级别：`debug` / `info` / `warn` / `error`

#### 11.1.3 关键风险点日志

以下事件代表系统关键风险路径，必须在对应代码位置输出，级别不得低于 `warn`：

| 日志事件名 | 级别 | 风险点说明 | 必含字段 |
| --- | --- | --- | --- |
| `contour_cache_missing` | error | `.ctr` 文件缺失（清理器误删或写入失败），套料阶段读取失败 | `taskId`、`contour_id`、`ctr_path` |
| `worker_oom_risk` | warn | 套料进程预估内存超阈值，存在 OOM 风险，将降级旋转步长 | `taskId`、`estimated_mb`、`threshold_mb` |
| `worker_restarted` | warn | worker 因 ping 超时或异常退出被强制重启 | `workerType`、`workerId`、`reason`、`exit_code` |
| `projection_failed` | error | 结果投射失败（SVG/DXF 生成异常或自验证不通过） | `taskId`、`reason`、`stage` |
| `worker_crash_loop` | error | worker 重启次数超过 `maxRestartCount`，进入崩溃循环 | `workerType`、`workerId`、`restart_count` |
| `dxf_access_denied` | warn | DXF URL 不在白名单或本地路径穿越被拒绝 | `morderNo`、`sourceType`、`url_or_path`、`reason` |
| `allowed_domains_empty` | warn | `allowedDxfDomains` 配置为空，所有 URL 下载将被拒绝 | — |
| `dxf_size_exceeded` | warn | DXF 文件超过 `maxDxfFileSizeMB`，制令级失败 | `morderNo`、`byteSize`、`limit_bytes` |
| `topology_invalid` | warn | 轮廓拓扑识别失败（开口/自交/多外轮廓） | `morderNo`、`reason`、`entity_count` |
| `task_timeout` | error | 任务超过 `timeoutSeconds` 未完成，强制中止 | `taskId`、`elapsed_s`、`stage` |
| `sheetid_contention` | warn | 并发场景尾板生成时间争用 | `taskId`、`sheetId`、`conflicting_taskId` |
| `nfp_cache_memory_warn` | warn | NFP 缓存条目逼近 `maxNfpCacheEntries` 上限 | `taskId`、`current_entries`、`max_entries` |
| `hole_depth_limit_exceeded` | warn | 孔洞嵌套深度超过 `maxHoleNestingDepth`（一期不激活，保留日志定义） | `taskId`、`morderNo`、`depth` |
| `latest_index_evicted` | warn | `latestTaskIndex` 终态版本被 LRU 淘汰 | `taskId`、`versionId` |
| `snapshot_restore_incomplete` | error | 快照恢复发现未完成版本，已强制置为 `FAILED` | `taskId`、`versionId`、`prior_status` |

#### 11.1.4 业务状态跳转日志

任务状态机每次迁移必须通过 `transitionTaskState()` 输出一条 `info` 日志，携带跳转前后状态与触发事件：

| 跳转事件 | from | to | 日志事件名 | 必含字段 |
| --- | --- | --- | --- | --- |
| 提交且幂等未命中 | — | `QUEUED` | `task_queued` | `taskId`、`versionId`、`requestHash`、`queuePos` |
| 幂等命中 | — | — | `task_deduplicated` | `taskId`、`existingVersionId`、`requestHash` |
| supersede 替换旧版本 | `QUEUED`/`RUNNING` | `SUPERSEDED` | `task_superseded` | `taskId`、`oldVersionId`、`newVersionId` |
| 出队 → 轮廓提取 | `QUEUED` | `RUNNING` | `task_started` | `taskId`、`versionId`、`stage:"contour_extracting"` |
| 轮廓完成 → 套料 | `RUNNING` (contour) | `RUNNING` (nesting) | `task_stage_advanced` | `taskId`、`versionId`、`from_stage`、`to_stage` |
| 套料完成 → 投射 | `RUNNING` (nesting) | `RUNNING` (projecting) | `task_stage_advanced` | `taskId`、`versionId`、`from_stage`、`to_stage` |
| 投射成功 | `RUNNING` | `SUCCESS` | `task_finished` | `taskId`、`versionId`、`duration_ms`、`utilization` |
| 套料业务失败 | `RUNNING` | `FAILED` | `task_finished` | `taskId`、`versionId`、`failure_reason`、`failed_morder_count` |
| 取消请求到达 | `QUEUED`/`RUNNING` | `CANCELLING` | `task_cancel_requested` | `taskId`、`versionId` |
| worker 回报 cancelled | `CANCELLING` | `CANCELLED` | `task_finished` | `taskId`、`versionId` |
| 取消超时强制终止 | `CANCELLING` | `CANCELLED` | `task_cancel_timeout` | `taskId`、`versionId`、`elapsed_s` |
| worker 崩溃导致失败 | `RUNNING` | `FAILED` | `task_finished` | `taskId`、`versionId`、`failure_reason:"worker_crash"` |
| 服务重启恢复置失败 | any | `FAILED` | `snapshot_restore_incomplete` | `taskId`、`versionId`、`prior_status` |

### 11.2 监控指标

| 指标 | 说明 | 采集方式 |
| --- | --- | --- |
| `queue_length` | 当前任务队列长度 | 主控进程内存 |
| `running_tasks` | 当前运行中任务数 | 主控进程内存 |
| `contour_workers_alive` | 轮廓提取进程存活数 | HealthMonitor |
| `nesting_workers_alive` | 套料算法进程存活数 | HealthMonitor |
| `projection_workers_alive` | 结果投射进程存活数 | HealthMonitor |
| `task_success_rate` | 任务成功率 (最近 N 个) | 主控进程统计 |
| `avg_nesting_duration` | 平均套料耗时 | 主控进程统计 |
| `cache_hit_rate` | 轮廓缓存命中率 | 轮廓进程统计 |
| `worker_restart_count` | 工作进程重启总次数 | HealthMonitor |

---

## 12. 技术选型建议

### 12.1 选型原则

1. 一期核心后端统一采用 **C++20** 主栈实现 HTTP 主控、轮廓提取和套料求解，避免多语言混合栈带来的部署、性能分析和进程诊断复杂度。
2. 开源库优先选择满足 PRD 中“跨平台、多进程、精确几何、私有化部署、无外网依赖”约束，且在 CAD/CAM 或高性能服务场景中成熟可用的 **C++ 库**。
3. 浏览器端审核组件继续保持 **HTML5 + 原生 JavaScript**，这是 PRD 明确约束，不纳入 C++ 技术栈收敛范围。

### 12.2 推荐技术栈

| 组件/层 | 推荐技术或库 | 选型理由 |
| --- | --- | --- |
| 语言与工程基线 | **C++20** | 满足高性能计算、多进程、跨平台和现代并发编程要求，适合作为一期统一主语言 |
| HTTP 主控与网络层 | **cpp-httplib** | 轻量、集成成本低、REST 接口开发效率高，适合当前 `/nest`、`/tasks/{taskId}`、`/cancel` 这类任务型 HTTP/JSON 接口；复杂调度、超时、状态机和多进程协同仍由主控业务层负责 |
| 进程管理与 IPC | **Boost.Process** + 匿名管道/命名管道 + JSON 行协议 | 与当前多进程架构一致，兼容 Ubuntu 和 Windows，便于实现子进程拉起、心跳、超时和优雅退出 |
| JSON 序列化与配置 | **nlohmann/json** | 轻量、成熟、易于映射 `config.json`、请求体和结果体结构 |
| DXF 解析 | **libdxfrw** | 原生 C++ 开源库，贴合 DXF 读取、实体遍历和 LibreCAD 生态，适合作为 `LINE/ARC/CIRCLE/LWPOLYLINE/SPLINE` 的一期解析基础 |
| 几何基础运算 | **CGAL** + **Boost.Geometry** | CGAL 适合精确几何、拓扑判断、距离计算与鲁棒布尔运算；Boost.Geometry 适合轻量包围盒、点面关系、坐标变换等基础几何处理 |
| 多边形裁剪与清理 | **Clipper2 C++** | 适合轮廓清理、孔洞边界裁剪、整数化后的多边形布尔运算，可作为 CGAL 之外的高性能工程补充 |
| 套料核心与轮廓预处理 | **libnest2d** + **SVGNest C++ 迁移版** | libnest2d 作为核心排样引擎，SVGNest C++ 迁移版用于轮廓归一化、SVG/路径兼容和参考实现对齐，便于与当前系统的任务级缓存和几何约束层集成 |
| 日志 | **spdlog v1.17.0** | 高性能异步日志、控制台 + 滚动文件双 sink；各进程独立命名 logger（`http` / `contour` / `nesting`），满足 PRD 的任务级链路追踪和工作进程重启日志要求 |
| 单元测试与基准测试 | **GoogleTest** + **Google Benchmark** | 便于覆盖请求归一化、几何约束、结果组装和性能基准验证 |
| 构建与依赖管理 | **CMake** + **CPack** | 适合私有化部署和跨平台构建，便于在 Ubuntu 24.04 与 Windows 10/11 下统一管理依赖版本 |
| 前端可视化 | **HTML5 Canvas 2D + Vanilla JS** | 与 PRD 保持一致，不依赖 Vue/React/Angular 和外部 CDN |

### 12.3 落地说明

1. 原文中的 `ezdxf` 属于 Python 库，不再作为一期主选型写入系统设计。
2. Go 方案不再作为当前推荐技术栈，只保留 C++20 主栈口径，避免架构文档和实施口径不一致。
3. `cpp-httplib` 仅承担 HTTP 接入职责，任务队列、取消控制、超时管理、子进程调度和状态机不依赖其内部线程模型，而由主控模块自行实现。
4. 若后续在轮廓预处理或多边形布尔运算上发现单一库覆盖不足，建议采用 **libnest2d + SVGNest C++ 迁移版 + CGAL + Clipper2** 组合，而不是切换语言栈。

---

## 13. 关键设计决策

| 编号 | 决策 | 理由 |
| --- | --- | --- |
| D-01 | 轮廓提取和套料算法独立为 OS 进程而非线程 | 崩溃隔离、资源独立、可独立扩缩 |
| D-02 | 采用进程级轻量 IPC 契约而非 gRPC/HTTP 内部调用 | 零额外服务依赖、低运维复杂度，并能把 HTTP 与 contour/nesting 实现边界固定在 DTO/worker 级别 |
| D-03 | 主控进程单实例 | 简化队列和缓存一致性，避免分布式协调开销 |
| D-04 | 子进程池大小配置化 | 适应不同硬件规格，运维可调 |
| D-05 | 前端零框架依赖 | 满足私有化部署无 CDN 约束 |
| D-06 | 编辑结果不回写算法服务 | 职责边界清晰，二次校验由业务系统负责 |
| D-07 | 缓存键用文件内容哈希 | 多 URL 指向同一文件时自动去重 |
| D-08 | 保守近似间距替代 Minkowski 膨胀 | 避免计算密集型轮廓膨胀；保守近似既为合规下界，验收可审计 |
| D-09 | 原子生成时间作为尾板唯一标识依据 | 并发场景下尾板识别确定性有保证，无需分布式协调 |
| D-10 | 余料回填迭代终止条件：本轮无新制令成功 | 防止开口无限循环；回填不改变已失败制令的失败语义 |
| D-11 | `requestHash` 规范化六条规则：① 排除 `taskId`；② 过滤 `quantity=0` 的制令；③ `productionOrders` 按 `morderNo` 升序且 `pbToolList` 按 `toolNo` 升序；④ `sheets` 按 `sizeType`、`sheetId` 升序；⑤ `timeoutSeconds` 与 `sheets[].utilization` 缺省回填默认值；⑥ 浮点保留 3 位小数（四舍五入）；最终对规范化 JSON 做 SHA-256 | 确保字段顺序、刀具列表顺序、默认值回填与浮点精度差异均不影响幂等判断；`pbToolList` 排序是防止同一制令不同刀具顺序提交导致 hash 不同进而幂等失效的关键 |
| D-12 | 利用率分母为板材总面积（width×height），不扣留边 | HC-01 确认；口径全局唯一，避免生产和测试的口径差异 |
| D-13 | 一期核心后端统一采用 C++20 主栈 | 降低多语言部署和排障复杂度，保证 HTTP 主控、DXF 解析和几何求解的运行时一致性 |
| D-14 | 几何与 DXF 能力优先采用 libdxfrw + libnest2d + SVGNest C++ 迁移版 + CGAL + Boost.Geometry + Clipper2 的组合 | 更贴合 PRD 对 DXF 解析、轮廓预处理、精确几何、距离约束和跨平台私有化部署的要求 |
| D-15 | HTTP 接入层采用 cpp-httplib，复杂任务调度能力放在主控业务层实现 | 利用其轻量和易集成优势，同时避免把任务状态机、超时和 worker 协同耦合到网络库实现细节 |
| D-16 | 轮廓数据通过缓存文件中转，IPC 管道只传 `contour_id` 引用 | 避免 MB 级几何数据内联于行 JSON 导致管道阻塞和反序列化开销；同时复用轮廓缓存路径，无需额外存储 |
| D-17 | 求解上下文为任务级内存缓存，不跨任务持久化，按需构建 | 不同任务可能使用不同 `rotationAngleStep`、板材组合和余量参数，跨任务复用会导致上下文冲突；按需构建避免全量预处理在大型任务启动阶段的延迟突刺 |
| D-18 | 排样顺序按面积降序排列零件实例 | 大零件优先占据空间，减少边角碎片并提升后续小零件填充成功率，是 libnest2d / Bottom-Left 语义下的标准改进策略 |
| D-19 | 运行中任务引用的 `.ctr` 文件必须 pinned，缓存清理只处理未引用且过期条目 | 避免两阶段流水线中轮廓文件被清理器误删，导致套料阶段读取缺失 |
| D-20 | `taskVersionStore` 的 `QUEUED/RUNNING/CANCELLING` 版本不参与 LRU 淘汰 | 保证运行中版本可查询、可取消、可写回结果，避免 latest 索引与运行态脱节 |
| D-21 | `maxConcurrentTasks` 约束的是内部运行阶段总量，而不是“必须已有空闲 nesting worker 才能开始 contour” | 保留两阶段流水线价值，允许 contour 预取与 nesting 解耦，提高资源利用率 |
| D-22 | 进程模型分“spawn-per-task 当前基线”与“长驻进程池目标架构”两个演进阶段，文档同时描述两个阶段 | 消除文档与实现矛盾；spawn-per-task 基线足以支撑当前功能且实现简单，长驻进程池用于后续性能演进 |
| D-23 | `taskVersionStore` 必须持久化（文件快照 + 增量日志或嵌入式 KV），禁止纯内存存储 | 确保重启恢复和孤儿任务修正有效；纯内存存储导致重启后所有版本丢失，孤儿修正形同虚设 |
| D-24 | `activeTaskTable` 中轮廓阶段使用 `contourWorkerIds[]`（多值）替代单值 `workerId` | 一个任务的多个制令并发由不同 contour worker 处理，取消时需逐一路由；单值 workerId 无法支持此场景 |
| D-25 | 进程重启采用指数退避 + 滚动 60 s 崩溃熔断，达到阈值后停止重启并降级 | 防止进程风暴；崩溃循环比持续重启更难被运维发现，熔断后主动告警 (`worker_crash_loop`) 更利于运维介入 |
| D-26 | `Windows TerminateProcess` 作为 `SIGKILL` 的等价实现，封装在 `ProcessManager` 接口中 | Windows 不支持 POSIX 信号；通过接口抽象保证跨平台行为一致，不得在业务代码中直接判断 OS |
| D-27 | `waiting_nesting` 阶段按 FIFO 调度，`maxConcurrentTasks` 间接限制积压上限 | 保证公平性；积压上限已由 `maxConcurrentTasks` 约束，无需独立的 `waiting_nesting` 上限配置 |
| D-28 | `GET /tasks/{taskId}` 响应中以可选 `debug.stage` 字段透出 `RunStage`，默认不暴露 | 调用方无法区分长时间 `RUNNING` 任务的内部阶段；`debug.stage` 提供诊断支持，通过可选字段不破坏 API 合约 |
| D-29 | 结果投射（组装 + SVG/DXF 生成 + 自验证）独立为 `projection_worker` 进程 | ① 算法与展示完全解耦，nesting 只输出 PlacementPlan 纯坐标；② SVG/DXF 生成为 CPU 密集操作，独立进程不阻塞 http_server 的 I/O 响应；③ 故障隔离：投射崩溃不影响已算好的 PlacementPlan，可重试；④ 可独立扩缩容和测试 |
| D-30 | 文件 Key 模式中文件预览接口完整 URL 由全局配置 `contour.apsFilePreviewUrl` 直接配置（FB-MES V1.2：`POST {apsFilePreviewUrl}`，请求 `application/json`、body 为文件 key 字符串数组，从响应 `data[0].url` 提取下载 URL） | ① 与 `doc/input/FB-MES接口调用_V1.2.md` 接口定义对齐，完整 URL 由部署侧配置，路径部分由 FB-MES 服务端固定不变；② 旧版 `apsGetUrlHost` + 固定路径拼接方案与新接口协议不一致，已移除 |
| D-31 | 文件上传接口完整 URL 由全局配置 `fileUpload.fileCommitHost` + 固定路径 `/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload` 拼接构成（替换原有 `fileUpload.url` 硬编码完整 URL 的主导角色） | ① 将文件上传服务的部署地址与路径解耦，允许不同环境（测试/生产）仅通过修改 `fileCommitHost` 完成切换，路径部分固定不可变；② 与 `doc/input/FB-MES接口调用_V1.2.md` 接口定义对齐，接口路径 `/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload` 为 FB-MES 系统固定路径，不应随部署变化；③ 原有 `fileUpload.url` 保留作为兼容回退（当 `fileCommitHost` 为空时回退使用），但新部署应优先使用 `fileCommitHost` 配置 |

---

## 14. 风险与缓解

| 风险 | 影响 | 缓解措施 |
| --- | --- | --- |
| 套料算法计算超时 | 单任务失败 | `timeoutSeconds` 可配置，超时即中止 |
| 工作进程频繁崩溃 | 任务成功率下降 | 健康监控 + 自动重启 + 崩溃计数告警 |
| DXF 文件过大 | 内存压力 | `maxDxfFileSizeMB` 限制 + 制令级失败隔离 |
| 子进程内存泄漏 | 宿主机 OOM | 周期性 RSS 检查 + 重启阈值 |
| 队列积压 | 延迟增加 | `maxQueueSize` 限流 + 429 反压 |
| Trial-Placement 估算偏差 | `minSheetCount` 偏小，分散约束失效 | 使用精确几何试放（非面积公式估算），覆盖旋转角度组合 |
| 并发场景生成时间争用 | 尾板识别不确定 | 主控进程原子操作保证 `sheetId` 生成时间单调递增；争用时写入 WARN 日志 |
| 孔洞嵌套深度过大导致耗时指数增长 | 单任务超时 | 一期不启用孔洞嵌套（`maxHoleNestingDepth=0`）；未来启用时配置上限；子问题超时即跳过，零件退回外层排布 |
| DXF 图纸质量差（开口/自交轮廓） | 制令级失败率高 | 制令级隔离，失败信息写入 `failureDetails`，不影响其他制令 |
| URL DXF 域名白名单配置为空 | 所有 URL 下载被拒绝 | 启动时检测配置合理性，记录 WARN；仅白名单为空时强制本地路径模式 |
| C++ 跨平台工具链差异 | Linux/Windows 构建行为不一致 | 固化 CMake Presets 与 vcpkg 依赖版本，在 Ubuntu/Windows 双平台持续集成验证 |
| 轮廓预处理耗时超出预期 | 旋转步长 1°（360 档）× 多种零件时，轮廓预处理与试放累计耗时可占套料总耗时 20%–40%，导致临近超时边界的任务失败率升高 | 按需构建 + LRU 缓存复用；优先优化高频碰撞对；提供 `rotationAngleStep` 降档（5°/10°）作为性能降级预案 |
| 套料进程内存 OOM | 大型任务（多制令 × 高密度旋转档数）时，轮廓缓存 + 排样状态同时驻留内存，可能超出进程限制导致 OOM 崩溃 | `nesting.maxNfpCacheEntries` 配置上限限制任务级缓存体积；套料进程启动时预估任务内存需求（轮廓点数 × 旋转档数 × 零件对数），超出阈值时写 WARN 日志并降级旋转步长 |
| 进程频繁崩溃形成进程风暴 | 主控不断重启进程，CPU/内存快速消耗，影响其他正在运行的任务 | 指数退避 + 滚动 60 s 崩溃熳断（`maxRestartCount`=5）；熳断后停止重启，记录 `worker_crash_loop`，对外暴露降级状态 |
| spawn-per-task 基线下无法区分进程崩溃阶段 | 进程异常退出时，主控仅能根据等待的任务状态推断失败阶段 | 主控记录每个进程句柄与对应的 `(taskId, requestHash, morderNo, stage)`；进程退出时按记录准确归因并写入 `failureDetails` |
| `taskVersionStore` 持久化写入失败 | 任务终态结果丢失，调用方重启后查询返回 `TASK_NOT_FOUND` | 终态写入必须 fsync 后才返回响应；写入失败记录 `error` 日志并返回 HTTP 500；不得静默忽略持久化错误 |
| Windows 无 SIGTERM 导致优雅关闭失效 | 工作进程无法接收关闭通知，被强制终止，在途任务状态丢失 | `ProcessManager` 接口封装跨平台关闭：Windows 使用关闭 stdin 管道（长驻池）或 `TerminateProcess`（基线）；运行中任务在关闭前写入系统性 `FAILED` |
| 轮廓缓存清理误删在途 `.ctr` 文件 | 套料阶段按 `contour_id` 读取几何失败，任务系统性失败 | 使用 `activeContourRefs` pin 保护；读取缺失立即记录 `contour_cache_missing` 并按系统性失败处理 |
| 任务缓存 LRU 误淘汰运行中版本 | `GET /tasks/{taskId}`/取消路由失效，结果回写丢失 | 活跃版本不参与 LRU；容量仅对终态条目收敛；`latestTaskIndex` 与淘汰操作原子同步 |

---

## 15. 附录：任务处理时序

```mermaid
sequenceDiagram
    participant Ext as 外部系统
    participant HTTP as HTTP主控
    participant Contour as 轮廓进程
    participant Nesting as 套料进程
    participant Projection as 投射进程

    Ext->>HTTP: POST /nest
    HTTP->>HTTP: 校验 + 幂等判断
    HTTP-->>Ext: 202 Accepted
    Note over HTTP: 入队 (QUEUED)
    Note over HTTP: 出队 (RUNNING.contour_extracting)
    HTTP->>Contour: 分发轮廓任务
    Contour->>Contour: DXF 下载/读取 + 解析
    Contour->>Contour: 写入 contourCacheDir/{contour_id}.ctr
    Contour-->>HTTP: 回传 contour_id
    Note over HTTP: stage → waiting_nesting
    HTTP->>Nesting: 分发套料任务 + contourRefs[]
    Nesting->>Nesting: 按 contour_id 读取 .ctr
    Nesting->>Nesting: 排样优化 + 余料回填
    Nesting-->>HTTP: PlacementPlan（纯算法结果）
    Note over HTTP: stage → waiting_projection
    HTTP->>Projection: 分发投射任务 + PlacementPlan + TaskContext 摘要
    Projection->>Projection: 结果组装 + SVG/DXF 生成 + 自验证
    Projection-->>HTTP: BusinessResult + sheetArtifactManifest[]
    Note over HTTP: 写入缓存 (SUCCESS)
    Ext->>HTTP: GET /tasks/ID
    HTTP-->>Ext: 200 + result
```

---

*本文档为系统概要设计，详细设计（模块接口、数据结构、算法伪代码、测试用例）将在后续详细设计文档中展开。*
