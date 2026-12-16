# CNC 套料算法系统 — HTTP 业务模块详细设计

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 细化 HTTP 业务模块的内部结构、状态流转、数据模型、接口处理、调度与运维实现方案 |
| 适用对象 | 架构师、后端开发、测试、运维、实施 |
| 版本 | V1.3 |
| 更新日期 | 2026-05-26 |
| 上游依据 | `system_design.md`、`api.md`、`prd.md` |

---

## 2. 模块定位与设计目标

HTTP 业务模块是系统的唯一对外入口，也是任务版本化、状态机、队列调度、工作进程治理和缓存协调的主控模块。本模块使用 `cpp_httplib` 作为 HTTP I/O 层，不承担 DXF 几何解析与套料求解，但必须保证以下目标：
HTTP 响应 gzip 压缩由全局配置 `server.gzipEnabled` 控制，配置来源为全局 `config.json`；服务启动时按该开关调用 `httplib::Server::set_compress(...)`，字段缺省时按关闭处理。
HTTP 监听端口必须使用单实例独占绑定策略；Windows/Linux 均禁止通过 `SO_REUSEADDR` 或 `SO_REUSEPORT` 共享监听端口。若目标端口已被占用，`http_server` 必须在输出 `http_server_start_failed` 后立即以非零退出码退出，且不得打印成功监听日志。

凡涉及 HTTP 请求体、响应体、任务记录与调试上下文的 JSON 解析/序列化，统一使用 `nlohmann/json`。

1. 对外提供稳定、幂等、可查询、可取消的 RESTful API。
2. 对内统一管理轮廓提取、套料与结果投射进程的生命周期、容量和健康状态。
3. 维护 `taskVersionStore`、`latestTaskIndex`、`activeTaskTable` 三类核心状态，保证版本可追踪、最新视图可查询、运行中任务可取消。
4. 在多任务并发、任务 supersede 替换、进程异常退出和服务优雅关闭场景下保持行为一致。
5. 作为安全收口点，在真正 IO 发生前完成 API Key 认证、请求校验和 DXF 访问授权。

非目标：

1. 不负责 DXF 解析算法和几何数据展开；`.ctr` 的语义内容由 contour/nesting/projection worker 持有，HTTP 只消费其引用和最终投射结果。
2. 不负责套料优化求解策略本身。
3. 不负责人工编辑结果回写与二次校验。

### 2.1 模块边界与禁止事项

HTTP 模块的职责被严格限制为请求校验、任务编排、版本索引、队列调度、worker 生命周期治理、IPC 协议适配、结果聚合与 API 投影。HTTP 不得直接拥有 contour 或 nesting 的业务实现、几何实现与 canonical cache 所有权。

| 类别 | 允许依赖 | 禁止依赖 |
| --- | --- | --- |
| HTTP 编译期依赖 | 公共 DTO / 配置 / 日志 / `cpp_httplib` / 通用基础设施 | `src/contour/**`、`src/nesting/**`、`src/projection/**` 中的解析器、拓扑、缓存、预处理、求解、结果组装、结果校验实现 |
| HTTP 运行时依赖 | `contour_worker(.exe)`、`nesting_worker(.exe)`、`projection_worker(.exe)`、worker IPC 通道/输入输出载体、退出码 | 在主控进程内直接调用 contour/nesting/projection 业务主函数或内部算法对象 |
| HTTP 数据可见性 | `DxfAccessDescriptor`、`ContourTaskPayload`、`NestingTaskPayload`、`ProjectionTaskPayload`、`BusinessResult`、轻量摘要/失败对象、`ContourDefinition.geometry` 投影结果 | `TaskContext`、`OrderContext`、`CompactContourRecord` 写入逻辑、worker 内部瞬时离散/采样视图、`validate_result`、轮廓拓扑/缓存修复细节 |

实现基线说明：HTTP 必须在启动阶段按配置拉起常驻 `contour_worker.exe` / `nesting_worker.exe` / `projection_worker.exe` 进程池，并为每类 worker 按 `0..count-1` 分配固定 `workerId` 槽位。任务分配、取消、健康检查、异常归因与重启后重绑都通过 `(workerType, workerId)` 匹配；单个任务完成只释放该槽位，不结束进程。Windows 上具体 IPC 载体可为命名管道、管道桥接或文件桥接，但不改变”HTTP 只依赖公共契约，不直接依赖 contour/nesting/projection 实现库”的架构约束。

---

## 3. 运行时结构设计

### 3.1 进程内组件划分

```mermaid
flowchart TD
    Server[HttpServerAdapter\n路由注册 / 请求解析 / 响应序列化]
    Auth[AuthMiddleware\nX-Api-Key 校验]
    Validator[RequestValidator\n字段/范围/重复校验]
    Normalizer[RequestNormalizer\n规范化 + requestHash]
    VersionRepo[TaskVersionRepository\ntaskVersionStore + latestTaskIndex]
    Queue[TaskQueueManager\nFIFO 队列 + queuePosition]
    Scheduler[TaskScheduler\n三阶段流水线调度]
    WorkerPool[ProcessPoolManager\n轮廓/套料/投射进程池 + IPC]
    Cancel[CancelCoordinator\n取消路由 + 超时升级]
    Recovery[RecoveryManager\n启动恢复 + 关闭持久化]
    GC[CacheJanitor\n终态版本 LRU + 轮廓 pin 协同]
    Metrics[MetricsCollector\n日志 + 指标]

    Server --> Auth --> Validator --> Normalizer --> VersionRepo
    VersionRepo --> Queue --> Scheduler --> WorkerPool
    Scheduler --> Cancel
    Scheduler --> GC
    WorkerPool --> Metrics
    Recovery --> VersionRepo
```

### 3.2 线程模型建议

主控进程采用“单写多读”模型，核心状态更新统一落在调度线程或事件循环线程内，避免多线程并发写同一索引带来的锁竞争。推荐线程分工如下：

| 线程/执行体 | 主要职责 |
| --- | --- |
| `cpp_httplib` 监听线程 / I/O 线程池 | 接收请求、解析 HTTP、构建响应对象 |
| 主调度线程 | 状态机迁移、队列出入队、版本索引原子更新 |
| IPC 事件线程 | 监听 worker 退出、读取 worker 输出文件/轻量消息、归并 `result/error/cancelled/pong` 语义事件 |
| 健康检查定时线程 | 周期性 ping、超时统计、RSS 检查 |
| 缓存清理定时线程 | LRU 收敛、过期条目清理、轮廓 pin 过滤 |

约束：

1. `taskVersionStore`、`latestTaskIndex`、`activeTaskTable` 的写入必须串行化。
2. HTTP 层不得直接修改运行态对象，必须通过主调度线程提交命令。
3. 与 worker 的 IPC 消息消费顺序必须按收到顺序串行处理，避免同一任务出现 `result` 与 `cancelled` 竞争覆盖。

---

## 4. 核心数据模型

### 4.1 内存对象定义

| 对象 | 关键字段 | 说明 |
| --- | --- | --- |
| `TaskSubmitEnvelope` | `rawRequest`、`normalizedRequest`、`requestHash` | HTTP 层内部封装，请求校验后的标准输入 |
| `TaskVersionRecord` | `requestSnapshot`、`taskStatus`、`result`、`failureSummary`、`supersededByRequestHash`、`lastAccessedAt` | 版本主记录，作为幂等与查询事实源；其中 `failureSummary` 为可空摘要字符串，对齐 API 任务查询包装对象 |
| `LatestTaskIndexEntry` | `latestRequestHash`、`latestStatus`、`submittedAt`、`startedAt`、`finishedAt`、`isTerminal` | `GET /tasks/{taskId}` 的唯一解析入口 |
| `ActiveTaskRecord` | `workerType`、`workerId`、`stage`、`cancelRequestedAt`、`heartbeatAt`、`cancelReason` | 仅运行中存在，用于取消和超时治理 |
| `QueueItem` | `taskId`、`requestHash`、`submittedAt`、`prioritySeq` | FIFO 队列元素 |
| `TaskQueryProjection` | `taskId`、`requestHash`、`taskStatus`、`queuePosition`、`submittedAt`、`startedAt`、`finishedAt`、`failureSummary`、`result` | 对外任务查询包装对象；用于 `GET /tasks/{taskId}` 以及 `POST /nest` 的未终态幂等命中响应 |
| `WorkerRuntimeState` | `workerId`、`workerType`、`status`、`currentTaskRef`、`failureCount`、`pid`、`startedAt` | 进程池内部状态；`workerId` 是配置期固定槽位编号，不因进程重启改变 |
| `PendingCancelTimer` | `taskRef`、`deadline`、`reason` | 取消后 30s 强制终止计时器 |
| `ActiveContourRefSet` | `taskRef -> {contour_id...}` | 与轮廓缓存 pin 协同 |

### 4.2 推荐 C++ 结构体

```cpp
struct TaskRef {
    std::string taskId;
    std::string requestHash;
};

enum class TaskStatus {
    QUEUED,
    RUNNING,
    CANCELLING,
    SUCCESS,
    FAILED,
    CANCELLED,
    SUPERSEDED,
};

enum class RunStage {
    contour_extracting,
    waiting_nesting,
    nesting,
    waiting_projection,
    projecting,
    assembling,
};

struct TaskVersionRecord {
    TaskSubmitRequest requestSnapshot;
    TaskStatus taskStatus;
    std::optional<BusinessResult> result;
  std::optional<std::string> failureSummary;
    std::optional<std::string> supersededByRequestHash;
    std::string submittedAt;
    std::optional<std::string> startedAt;
    std::optional<std::string> finishedAt;
    std::string lastAccessedAt;
};

struct TaskQueryProjection {
  std::string taskId;
  std::string requestHash;
  TaskStatus taskStatus;
  std::optional<int> queuePosition;
  std::string submittedAt;
  std::optional<std::string> startedAt;
  std::optional<std::string> finishedAt;
  std::optional<std::string> failureSummary;
  std::optional<BusinessResult> result;
};

struct ActiveTaskRecord {
    WorkerType workerType;
    int workerId;
    RunStage stage;
    std::optional<std::string> cancelRequestedAt;
    std::string heartbeatAt;
    std::optional<CancelReason> cancelReason;
    // projection worker 专用字段
    std::optional<int> projectionWorkerId;
};
```

### 4.3 存储一致性约束

1. `latestTaskIndex[taskId].latestRequestHash` 必须始终指向 `taskVersionStore` 中真实存在的版本。
2. 任一版本一旦进入 `RUNNING/CANCELLING`，必须存在 `activeTaskTable[(taskId, requestHash)]`。
3. 任一版本进入终态后，必须先删除 `activeTaskTable` 项，再将版本纳入终态 LRU 候选。
4. `QUEUED/RUNNING/CANCELLING` 版本永不参与 LRU 淘汰。
5. 若被淘汰的是 latest 终态版本，`latestTaskIndex[taskId]` 必须在同一原子事务中删除。

---

## 5. 接口处理详细设计

### 5.1 POST /nest

#### 5.1.1 处理步骤

```mermaid
sequenceDiagram
    participant Client as 外部系统
    participant HTTP as HttpServerAdapter
    participant Validator as RequestValidator
    participant Normalizer as RequestNormalizer
    participant Repo as TaskVersionRepository
    participant Queue as TaskQueueManager

    Client->>HTTP: POST /nest
    HTTP->>Validator: 校验认证/参数/取值
    Validator-->>HTTP: valid / error
    HTTP->>Normalizer: 规范化请求体
    Normalizer-->>HTTP: normalizedRequest + requestHash
    HTTP->>Repo: 查询 (taskId, requestHash)
    alt 命中同版本
        Repo-->>HTTP: 当前状态/终态结果
        HTTP-->>Client: 200 命中返回
    else 未命中
        HTTP->>Repo: 查询 latestTaskIndex[taskId]
        alt 旧最新版本活跃
            HTTP->>Repo: 旧版本写 supersededByRequestHash
            HTTP->>Queue: 新版本入队
            HTTP->>Repo: 原子切换 latestTaskIndex
        else 无旧活跃版本
            HTTP->>Queue: 新版本入队
            HTTP->>Repo: 写入最新版本索引
        end
        HTTP-->>Client: 202 Accepted
    end
```

#### 5.1.2 请求头

| Header | 必填 | 说明 |
| --- | --- | --- |
| `Content-Type: application/json` | 是 | 固定为 JSON；缺失或不包含 `application/json` 时返回 HTTP 400 `INVALID_REQUEST` |
| `X-Api-Key` | 条件必填 | 启用认证时（`security.apiKey` 非空且不为 `"*"`）必须提供 |
| `Accept-Encoding: gzip` | 否 | 需要压缩时建议提供；以响应头 `Content-Encoding: gzip` 判断是否生效 |

> 说明：`security.apiKey` 为空字符串或 `"*"` 时，认证关闭；`X-Api-Key` 可不传。外部系统不需要也不应发送内部实现用的旧版头部（`X-Task-Id`、`X-Request-Hash`）；`requestHash` 由服务端基于规范化后的请求体计算并返回，调用方只负责保存，不负责计算和回传。

#### 5.1.3 请求字段定义

##### 顶层字段

| 字段 | 必填 | 说明 |
| --- | --- | --- |
| `taskId` | 是 | 业务任务唯一标识；合法字符为 `[A-Za-z0-9\-_.]`，最大 128 字符 |
| `triggerType` | 是 | `"1"` 自动触发，`"2"` 手动触发 |
| `timeoutSeconds` | 是 | 任务超时时间，有效范围 `[1, 3600]` |
| `sheets` | 是 | 可用板材列表（非空数组） |
| `productionOrders` | 是 | 制令列表（非空数组） |

##### sheets[] 字段

| 字段 | 必填 | 说明 |
| --- | --- | --- |
| `sheetId` | 是 | 板材唯一标识，由业务系统生成；结果中原样回传 |
| `sizeType` | 是 | 板材规格类型 |
| `utilization` | 否 | 当前板材最低目标利用率；范围 `[0, 1]`；未传时按默认值回填 |
| `partSpacing` | 是 | 当前板材零件最小间距（mm），必须 `>= 0` |
| `length` | 是 | 板材长度（mm），必须 `> 0` |
| `width` | 是 | 板材宽度（mm），必须 `> 0` |
| `height` | 是 | 板材厚度（mm），必须 `>= 0` |
| `material` | 是 | 板材材质名称 / 材料编号来源字段 |
| `marginTop` | 是 | 上边缘留边（mm），必须 `>= 0` |
| `marginBottom` | 是 | 下边缘留边（mm），必须 `>= 0` |
| `marginLeft` | 是 | 左边缘留边（mm），必须 `>= 0` |
| `marginRight` | 是 | 右边缘留边（mm），必须 `>= 0` |

说明：旧版本根节点的利用率目标与零件间距字段，已迁移到 `sheets[]` 内，每种板材规格可以配置不同的利用率目标与零件间距。

##### productionOrders[] 字段

| 字段 | 必填 | 说明 |
| --- | --- | --- |
| `morderNo` | 是 | 生产制令号；同一请求内不得重复 |
| `materialSpecification` | 是 | 物料规格描述 |
| `planarGraphKey` | 是 | 平面图形文件 key；若部署实现兼容 URL 或本地路径，也统一由该字段承载 |
| `panelMaterialCode` | 是 | 制令材料编号，应与板材材质匹配 |
| `quantity` | 是 | 制令零件总数，必须 `>= 0`；`0` 会被过滤 |
| `marginX` | 是 | X 方向单边余量（mm），必须 `>= 0` |
| `marginY` | 是 | Y 方向单边余量（mm），必须 `>= 0` |
| `pbToolList` | 否 | 编程刀具清单；按 `toolNo` 去重后超过 24 把时，该制令进入业务性失败 |

##### pbToolList[] 字段

| 字段 | 必填 | 说明 |
| --- | --- | --- |
| `toolName` | **是** | 刀具名称 |
| `toolHolderModel` | **是** | 刀柄型号 |
| `overhangLength` | **是** | 悬伸长（mm） |
| `effectiveLength` | **是** | 有效长（mm） |
| `cuttingEdgeLength` | **是** | 刃长（mm） |
| `toolNo` | 否 | 刀号；去重与校验的唯一主键 |
| `equipmentNo` | 否 | 设备编号 |
| `equipmentName` | 否 | 设备名称 |
| `serial` | 否 | 刀具序号 |
| `overallToolLength` | 否 | 总刀长（mm） |
| `fixedKnifeFlag` | 否 | 是否固定刀：`是` / `否` |
| `toolChangePriority` | 否 | 换刀优先级；传入 `null` 视为未设置 |

说明：`pbToolList` 是唯一刀具列表结构，服务端按 `toolNo` 去重。请求只接受最新字段名，不再保留旧版别名或根级回退字段。

#### 5.1.4 校验规则落地

| 校验项 | 实现位置 | 失败动作 |
| --- | --- | --- |
| API Key（`security.apiKey` 非空且不为 `"*"` 时） | `AuthMiddleware` | 401 `UNAUTHORIZED` |
| `Content-Type` 缺失或不含 `application/json` | `HttpServerAdapter` | 400 `INVALID_REQUEST` |
| 请求体为空或非合法 JSON | `HttpServerAdapter` | 400 `INVALID_REQUEST` |
| JSON 语法 | `HttpServerAdapter` | 400 `INVALID_REQUEST` |
| `taskId` 不符合 `[A-Za-z0-9-_.]{1,128}` | `RequestValidator` | 400 `INVALID_REQUEST` |
| `timeoutSeconds` 不在 `[1, 3600]` | `RequestValidator` | 400 `INVALID_REQUEST` |
| `sheets`/`productionOrders` 为空数组 | `RequestValidator` | 400 `INVALID_REQUEST` |
| 必填字段、类型、范围 | `RequestValidator` | 400 `INVALID_REQUEST` |
| `triggerType` 枚举 | `RequestValidator` | 400 `UNSUPPORTED_TRIGGER_TYPE` |
| `morderNo` 重复 | `RequestValidator` | 400 `INVALID_REQUEST` |
| `planarGraphKey` 使用非法 scheme（非 http/https/file） | `RequestValidator` | 400 `INVALID_REQUEST` |
| `marginX`/`marginY` 为负 | `RequestValidator` | 400 `INVALID_REQUEST` |
| `utilization` 不在 `[0, 1]` | `RequestValidator` | 400 `INVALID_REQUEST` |
| `partSpacing` < 0 | `RequestValidator` | 400 `INVALID_REQUEST` |
| `sheets[].length/width` 必须 `> 0`；`sheets[].height` 必须 `>= 0` | `RequestValidator` | 400 `INVALID_REQUEST` |
| 板材边距（`marginTop/Bottom/Left/Right`）非负 | `RequestValidator` | 400 `INVALID_REQUEST` |
| `pbToolList` 条目非 object | `RequestValidator` | 400 `INVALID_REQUEST` |
| `pbToolList[]` 中 `toolName`、`toolHolderModel`、`overhangLength`、`effectiveLength`、`cuttingEdgeLength` 缺失 | `RequestValidator` | 400 `INVALID_REQUEST` |
| 过滤 `quantity=0` | `RequestNormalizer` 前置步骤 | 过滤后为空则 400 `NO_VALID_ORDERS` |
| `timeoutSeconds` 缺省回填 | `RequestNormalizer` | 使用默认值 |
| `sheets[].utilization` 缺省回填 | `RequestNormalizer` | 使用默认值 |

补充说明：

1. `pbToolList[]` 中单制令去重后的 `toolNo` 超过 24，不是请求级 `400`，而是该制令进入业务性失败。
2. `planarGraphKey` 中若含有 `://`，则仅允许 `http://`、`https://` 或 `file://` 开头；其他 scheme（如 `ftp://`）返回 `400`。纯文件 key（不含 `://`）和本地绝对路径不受限制。
3. 平面图形文件不可访问、本地文件不存在、解析失败，通常表现为对应制令业务性失败，而不是整个请求直接 `400`。

#### 5.1.4.1 业务性失败 `errorId` 对齐

请求级校验（`400`）与业务性失败（`FAILED` + `result`）属于两套独立判定。`POST /nest` 一旦通过本节校验并入队，其后续制令级失败不再以请求级错误返回，而是写入 `result.failureDetails[morderNo].errorId`。`errorId` 的取值、来源阶段与优先级与 `api_outside.md §11.2` 保持一致：

| `errorId` | 来源阶段 | 含义 | 触发条件 |
| --- | --- | --- | --- |
| `INVALID_QUANTITY` | 制令预检 | 制令 `quantity` ≤ 0 | 通过 HTTP API 提交时不会出现（`quantity < 0` 在规范化阶段返回 `INVALID_REQUEST`，`quantity = 0` 在规范化阶段被过滤）；该值仅可能由内部 IPC 触发，外部系统无需处理 |
| `TOOL_LIMIT_EXCEEDED` | 制令预检 + 轮廓提取 | 单制令去重后刀具总数超过 24 把 | `pbToolList` 中 `toolNo` 去重后 > 24；该制令进入业务性失败，**不是请求级 `400`** |
| `PART_CANNOT_FIT` | 制令预检 | 零件包围盒（含单边余量）大于所有可用板材的有效区域 | 零件在所有板材规格上都无法放入 |
| `DXF_PARSE_FAILED` | 轮廓提取 | DXF 文件不可访问、下载失败、文件不存在或解析失败 | 轮廓提取报错且不匹配以下任何已知错误模式 |
| `DXF_ACCESS_DENIED` | 轮廓提取 | DXF 源无权限访问 | 报错含 `access denied` 或 `unauthorized` |
| `DXF_SIZE_EXCEEDED` | 轮廓提取 | DXF 文件超过服务端允许的大小限制 | 报错同时含 `size` 与 `exceed` |
| `CONTOUR_CACHE_MISSING` | 轮廓提取 | 轮廓缓存缺失或无法取得可用轮廓 | 报错含 `contour_cache_missing`（不区分大小写） |
| `TASK_TIMEOUT` | 轮廓提取 | 轮廓提取或相关工作单元超时 | 报错含 `timed out` |

判定优先级（轮廓提取阶段，按从高到低）：

```text
1. CONTOUR_CACHE_MISSING   ← 报错含 "contour_cache_missing"（不区分大小写）
2. TASK_TIMEOUT            ← 报错含 "timed out"
3. DXF_ACCESS_DENIED       ← 报错含 "access denied" 或 "unauthorized"
4. DXF_SIZE_EXCEEDED       ← 报错含 "size" 且含 "exceed"
5. DXF_PARSE_FAILED        ← 以上均不匹配时的兜底值
```

系统性失败标识（写入 `failureSummary`，对应 `FAILED` + 无 `result`）也与 `api_outside.md §11.3` 对齐：`NESTING_WORKER_INVALID_RESULT`、`NESTING_WORKER_IPC_FAILED`、`CONTOUR_REFERENCE_LOAD_FAILED`、`ORDER_PRECHECK_FAILED`、`NESTING_UNHANDLED_EXCEPTION` 等。

> 说明：`security.apiKey` 为空字符串或 `"*"` 时，认证关闭；`X-Api-Key` 可不传。

#### 5.1.5 规范化算法

```text
normalize(request):
  1. 深拷贝请求体，删除 taskId 字段参与哈希的副本中的 taskId
  2. 过滤 quantity = 0 的 productionOrders
  3. productionOrders 按 morderNo 升序
  4. 对每个 productionOrder:
       pbToolList 按 toolNo 升序
       marginX/marginY 保留 3 位小数
  5. sheets 按 sizeType、sheetId 升序，并对 utilization/partSpacing/length/width/height/margin* 保留 3 位小数
  6. timeoutSeconds 保留或补齐默认值；未传 sheets[].utilization 时回填默认利用率
  7. 生成稳定 key 顺序 JSON 字符串
  8. 计算 SHA-256 -> requestHash
```

说明：`taskId` 只作为业务键，不参与幂等哈希；这样相同业务参数在不同任务 ID 下不会误命中，但同一任务版本内部可以稳定比较参数差异。旧版根节点的利用率目标与零件间距字段，已迁入 `sheets[]` 内，不再参与单独的顶层归一化步骤。

#### 5.1.6 最小请求示例

```json
{
  "taskId": "NEST-20260520-001",
  "triggerType": "1",
  "timeoutSeconds": 300,
  "sheets": [
    {
      "sheetId": "ff1a0723c0dfffcd15d4b543417a7944",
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
      "marginRight": 10.0
    }
  ],
  "productionOrders": [
    {
      "morderNo": "MO-240601-001",
      "materialSpecification": "24031101X38-260129",
      "planarGraphKey": "c1acf9788c08452cbc332a7a902c2e8d",
      "panelMaterialCode": "Q235",
      "quantity": 5,
      "marginX": 1.5,
      "marginY": 1.5,
      "pbToolList": [
        {
          "equipmentNo": "CNC-01",
          "equipmentName": "五轴加工中心",
          "serial": 1,
          "toolNo": "T01",
          "toolName": "直柄铣刀 6mm",
          "toolHolderModel": "HSK-63F",
          "overhangLength": 35.0,
          "effectiveLength": 30.0,
          "cuttingEdgeLength": 18.0,
          "overallToolLength": 75.0,
          "fixedKnifeFlag": "是",
          "toolChangePriority": 1
        }
      ]
    }
  ]
}
```

#### 5.1.7 响应对象对齐规则

`POST /nest` 的响应必须区分三种形态：

1. **新版本受理**：返回入队响应对象，字段为 `taskId`、`requestHash`、`taskStatus=QUEUED`、`queuePosition`、`submittedAt`。
2. **幂等命中且版本未终态**：返回 `TaskQueryProjection`，字段为 `taskId`、`requestHash`、`taskStatus`、`queuePosition`、`submittedAt`、`startedAt`、`finishedAt`、`failureSummary`、`result?`。
3. **幂等命中且版本已终态**：直接返回 `BusinessResult` 对象，而不是任务查询包装对象；字段形状需与 `api.md` 中 `POST /nest` 的终态命中响应一致。

### 5.2 GET /tasks/{taskId}

处理规则：

1. 先查 `latestTaskIndex[taskId]`；未命中直接返回 `TASK_NOT_FOUND`。
2. 根据 `latestRequestHash` 回查 `taskVersionStore[(taskId, latestRequestHash)]`。
3. 更新 `lastAccessedAt`，作为终态条目 LRU 的访问时间。
4. 对外返回 `TaskQueryProjection`：`taskId`、`requestHash`、`taskStatus`、`queuePosition`、`submittedAt`、`startedAt`、`finishedAt`、`failureSummary`、`result?`；字段顺序与 `api_outside.md §9.2.4` 对外契约保持一致。
5. 当 `taskStatus=QUEUED` 时，`queuePosition` 通过当前 FIFO 队列顺序动态计算；非 `QUEUED` 状态统一返回 `null`。
6. `failureSummary` 为可空字符串摘要：
   - 非失败态（`QUEUED`/`RUNNING`/`CANCELLING`/`SUCCESS`）返回 `null`；
   - 业务性 `FAILED`（带 `result`）：按 `api_outside.md §6.2` 与 §9.2.5 示例要求，可返回摘要文本，与 `result.failureDetails` 互补呈现；
   - 系统性 `FAILED`（无 `result`）：返回摘要文本，对应 `api_outside.md §11.3` 中的系统性失败标识（如 `NESTING_WORKER_INVALID_RESULT` 等）。
7. 若版本为系统性 `FAILED` 或 `CANCELLED`，不得带 `result`。

### 5.3 POST /tasks/{taskId}/cancel

#### 5.3.1 处理规则

1. 仅作用于 `latestTaskIndex[taskId]` 当前指向版本。
2. 若 latest 不存在，返回 `TASK_NOT_FOUND`。
3. 若状态为终态，返回当前终态快照，不重复执行取消。
4. 若状态为 `QUEUED`，主控直接写入 `CANCELLED`，并从队列中移除。
5. 若状态为 `RUNNING`，立即切换到 `CANCELLING`，写入 `activeTaskTable.cancelRequestedAt` 与 `cancelReason=user_cancel`，向目标 worker 发送 `cancel`。
6. 若状态已为 `CANCELLING`，返回当前状态，避免重复发送 cancel。

#### 5.3.2 响应对象

`POST /tasks/{taskId}/cancel` 的响应统一为 `TaskQueryProjection`，字段列表与 `GET /tasks/{taskId}` 完全一致：`taskId`、`requestHash`、`taskStatus`、`queuePosition`、`submittedAt`、`startedAt`、`finishedAt`、`failureSummary`、`result?`；字段顺序与 `api_outside.md §9.3.3` 对外示例保持一致。

典型返回形态（与 `api_outside.md §9.3.3` 对齐）：

1. 队列中直接取消（HTTP 200）：
   ```json
   {
     "taskId": "NEST-20260520-003",
     "requestHash": "603ff0cb1d4b6549603ff0cb1d4b6549603ff0cb1d4b6549603ff0cb1d4b6549",
     "taskStatus": "CANCELLED",
     "queuePosition": null,
     "submittedAt": "2026-05-20T11:02:13+08:00",
     "startedAt": null,
     "finishedAt": "2026-05-20T11:02:20+08:00",
     "failureSummary": null
   }
   ```
2. 运行中进入取消中（HTTP 202）：
   ```json
   {
     "taskId": "NEST-20260520-004",
     "requestHash": "77f411ef3e562e7677f411ef3e562e7677f411ef3e562e7677f411ef3e562e76",
     "taskStatus": "CANCELLING",
     "queuePosition": null,
     "submittedAt": "2026-05-20T11:03:13+08:00",
     "startedAt": "2026-05-20T11:03:18+08:00",
     "finishedAt": null,
     "failureSummary": null
   }
   ```
3. 已为终态（`SUCCESS` / 业务性 `FAILED` / `CANCELLED`）：直接返回该最新版本当前快照，结构与 `GET /tasks/{taskId}` 终态返回一致，不报 `409`。

约束：

1. 终态 `SUCCESS` 的响应必须带 `result`；终态 `CANCELLED`、系统性 `FAILED` 不带 `result`；终态业务性 `FAILED` 按 `result` 是否存在分流，与 §5.2 第 7 条保持一致。
2. 当 `taskStatus` 不为 `QUEUED` 时，`queuePosition` 统一返回 `null`，与 §5.2 第 5 条保持一致。

#### 5.3.3 取消超时升级

```text
on_cancel_sent(taskRef):
  start 30s timer

on_cancelled_received(taskRef):
  cancel timer
  write taskStatus = CANCELLED
  clear activeTaskRecord

on_cancel_timeout(taskRef):
  kill worker process
  restart worker instance
  if cancelReason in {user_cancel, superseded}:
      write taskStatus = CANCELLED
  else:
      write taskStatus = FAILED(system)
```

---

### 5.4 错误响应体统一格式

除成功响应外，错误响应统一采用以下结构：

```json
{
  "code": "QUEUE_FULL",
  "reason": "任务队列已满，请稍后重试",
  "details": {
    "maxQueueSize": 20,
    "currentQueueSize": 20
  }
}
```

外部系统优先按 `code` 做程序判定，`reason` 主要用于展示与排查。

补充说明：

1. 这里的顶层 `code` 只出现在非 `2xx` 的即时错误响应中。
2. `FAILED` 终态里的具体失败原因，不看顶层 `code`，而看 `result.failureDetails[*].errorId` 或任务快照里的 `failureSummary`；`result.unplacedParts[].failureReason` 仅作为失败文案展示字段。
3. 上面的 `QUEUE_FULL` 示例，按当前实现只会出现在 `POST /nest` 的响应中，不会出现在 `GET /tasks/{taskId}` 或 `POST /tasks/{taskId}/cancel`。

### 5.5 CORS 预检约定

1. 浏览器场景下，服务端应支持对 `POST /nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel` 的 CORS 预检请求。
2. 对合法预检请求，服务端应返回 HTTP `204 No Content`。
3. 当前实现固定返回以下 CORS 响应头（适用所有响应）：
   - `Access-Control-Allow-Origin: *`
   - `Access-Control-Allow-Methods: GET, POST, OPTIONS`
   - `Access-Control-Allow-Headers: Content-Type, X-Api-Key, Authorization, Accept, Origin, X-Requested-With`
   - `Access-Control-Max-Age: 86400`
4. CORS 预检与公开接口契约不依赖历史自定义头部 `X-Task-Id`、`X-Request-Hash`。

### 5.6 通用接口错误码

这里的 `code` 指 HTTP 非 `2xx` 错误响应体中的顶层字段。按当前实现，对外固定为下表所列枚举。

**重要**：这些错误码出现在请求**受理阶段**，此时任务尚未入队、不生成版本记录。外部系统不应轮询 `GET /tasks/{taskId}` 来等待这类错误恢复。

| 错误码 | 可能出现接口 | HTTP 状态 | 含义 | 触发条件 | 接入侧处理流程 |
| --- | --- | --- | --- | --- | --- |
| `UNAUTHORIZED` | 全部接口 | 401 | `X-Api-Key` 缺失或与服务端配置不匹配 | 请求未携带 `X-Api-Key` 或值不正确 | 1. 检查 `X-Api-Key` 是否正确配置；2. 修正后重试；3. 修正前不要盲目重试 |
| `INVALID_REQUEST` | 以 `POST /nest` 为主；请求方式、`Content-Type` 不符合要求时也可能出现 | 400 | 请求格式、字段或参数校验失败（通用兜底） | 以下任一条件触发：`Content-Type` 缺失或不含 `application/json`；请求体为空或非合法 JSON；`taskId` 不符合 `[A-Za-z0-9-_.]{1,128}`；`timeoutSeconds` 不在 `[1, 3600]`；`sheets`/`productionOrders` 为空数组；`morderNo` 重复；`planarGraphKey` 使用非法 scheme（非 http/https/file）；`marginX`/`marginY` 为负；`utilization` 不在 `[0, 1]`；`partSpacing` < 0；板材尺寸/边距不合法；`pbToolList` 条目非 object；`toolName`/`toolHolderModel`/`overhangLength`/`effectiveLength`/`cuttingEdgeLength` 缺失 | 1. 根据 `reason` 和 `details.field` 定位问题字段；2. 修正后重试；3. 不建议对同一错误请求盲目自动重试 |
| `UNSUPPORTED_TRIGGER_TYPE` | `POST /nest` | 400 | `triggerType` 不是 `"1"` 或 `"2"` | `triggerType` 字段值不等于 `"1"` 且不等于 `"2"` | 1. 修正为 `"1"`（自动触发）或 `"2"`（手动触发）；2. 重试 |
| `NO_VALID_ORDERS` | `POST /nest` | 400 | 过滤 `quantity = 0` 的制令后，没有剩余有效制令 | 规范化阶段将所有 `quantity = 0` 的制令过滤后，有效制令列表为空 | 1. 检查 `productionOrders[]` 中是否所有制令 `quantity` 均为 0；2. 确保至少一个制令 `quantity > 0`；3. 修正后重试 |
| `TASK_NOT_FOUND` | `GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel` | 404 | 任务不存在或已被清理 | 服务端未找到该 `taskId` 对应的任务记录 | 1. 立即停止当前查询/取消流程；2. 核对 `taskId` 是否与 `POST /nest` 返回的一致；3. 确认此前 `POST /nest` 是否真的受理成功（是否返回了 202 或 200） |
| `ROUTE_NOT_FOUND` | 错误路径或不支持的路由 | 404 | 请求 URL 路径或方法与任何已注册路由不匹配 | 请求路径不是 `/nest` 也不是 `/tasks/*`，或方法不匹配 | 1. 检查 URL 路径和 HTTP 方法是否正确；2. 确认接口为 `POST /nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel` 之一；3. 不要自动重试同一路径 |
| `QUEUE_FULL` | 仅 `POST /nest` | 429 | 任务队列已满，本次提交**未受理**，不会生成新任务版本 | 服务端任务队列达到最大容量上限 | 1. 本次提交未入队，**不要轮询** `GET /tasks/{taskId}`；2. 读取 `details.maxQueueSize` 和 `details.currentQueueSize` 用于监控/提示；3. 按 2~5 秒或指数退避重新调用 `POST /nest`；4. 重试时保持相同 `taskId` + 相同请求体，利用幂等规则避免重复版本 |
| `INTERNAL_ERROR` | 全部接口 | 500 | 服务端内部未预期异常 | 服务端处理请求时发生未捕获的异常 | 1. 记录原始请求、时间和响应内容；2. 若需自动恢复，使用相同 `taskId` + 相同请求体做幂等重试；3. 若持续出现，联系服务端运维排查 |

补充说明：

1. `QUEUE_FULL` 只会出现在 `POST /nest`，而且只有"新提交需要入队"时才会出现；命中同版本缓存的重复提交不会返回该码。
2. `QUEUE_FULL` 响应中的 `details.maxQueueSize` 和 `details.currentQueueSize` 可直接用于页面提示、监控或限流日志。
3. 若套料已算完，但板材结果文件上传失败、上传响应缺少 key、或任一板材四类文件 key 未齐备，也按系统性失败处理，不会返回部分 `result`。

#### 5.6.1 哪些 `code` 需要接入侧特殊处理

| 错误码 | 是否建议自动重试 | 特殊处理要点 |
| --- | --- | --- |
| `QUEUE_FULL` | 是 | 当前接口不返回 `Retry-After`；建议按 2 到 5 秒或指数退避重新调用 `POST /nest`。由于本次未受理，不要继续轮询 `GET /tasks/{taskId}`。 |
| `UNAUTHORIZED` | 否，直到修正认证 | 先修正 `X-Api-Key`；修正前重复请求没有意义。 |
| `TASK_NOT_FOUND` | 否 | 对 `GET /tasks/{taskId}` 或 `cancel` 来说应立即停止当前流程，并先确认此前的 `POST /nest` 是否真的受理成功。 |
| `INTERNAL_ERROR` | 视业务而定 | 属于服务端异常。建议记录原始请求和时间；若需要自动恢复，使用相同 `taskId` + 相同请求体做幂等重试。 |
| `INVALID_REQUEST`、`UNSUPPORTED_TRIGGER_TYPE`、`NO_VALID_ORDERS`、`ROUTE_NOT_FOUND` | 否 | 这些都属于调用侧输入或路由问题，应修正后再发，不建议对同一错误请求做盲目自动重试。 |

---

## 6. 调度与状态机实现

### 6.1 状态迁移实现矩阵

| 当前状态 | 触发事件 | 下一状态 | 写入动作 |
| --- | --- | --- | --- |
| 无 | `POST /nest` 校验通过 | `QUEUED` | 写 `taskVersionStore`、写 `latestTaskIndex`、入队 |
| `QUEUED` | 调度器取出且分配 contour 容量 | `RUNNING` | 写 `startedAt`、建 `activeTaskTable.stage=contour_extracting` |
| `QUEUED` | 用户取消 | `CANCELLED` | 出队、写 `finishedAt` |
| `RUNNING` | 用户取消 | `CANCELLING` | 写取消时间、发 `cancel` |
| `RUNNING` | contour 全部完成 | `RUNNING` | 更新 `stage=waiting_nesting` |
| `RUNNING` | 分配 nesting worker | `RUNNING` | 更新 `stage=nesting` |
| `RUNNING` | nesting 返回 PlacementPlan | `RUNNING` | 更新 `stage=waiting_projection` |
| `RUNNING` | 分配 projection worker | `RUNNING` | 更新 `stage=projecting` |
| `RUNNING` | 投射结果返回成功 | `SUCCESS` | 写 `result`、`finishedAt`、清运行态 |
| `RUNNING` | 业务失败结果返回 | `FAILED` | 写业务 `result`、`finishedAt`、清运行态 |
| `RUNNING/CANCELLING` | worker 异常退出 | `FAILED/CANCELLED` | 按取消上下文判定终态 |
| `CANCELLING` | 收到 `cancelled` | `CANCELLED` | 写 `finishedAt`、清运行态 |

### 6.2 三阶段流水线调度

调度器维护四个逻辑集合：

1. `queuedTasks`：尚未开始的版本。
2. `runningContourTasks`：已进入 `RUNNING.contour_extracting` 或 `RUNNING.waiting_nesting` 的版本。
3. `runningNestingTasks`：已进入 `RUNNING.nesting` 或 `RUNNING.waiting_projection` 的版本。
4. `runningProjectionTasks`：已进入 `RUNNING.projecting` 或 `RUNNING.assembling` 的版本。

调度规则：

```text
schedule_tick():
  while runningTaskCount < maxConcurrentTasks and queuedTasks not empty and contour worker available:
      pop FIFO queue head
      mark RUNNING.contour_extracting
      dispatch contour extraction subtasks

  for task in running tasks where stage == waiting_nesting:
      if nesting worker available:
          dispatch nesting task
          mark stage = nesting

  for task in running tasks where stage == waiting_projection:
      if projection worker available:
          dispatch projection task
          mark stage = projecting
```

关键点：

1. `maxConcurrentTasks` 约束任务级运行总数，而非必须已有空闲 nesting/projection worker 才能启动 contour。
2. **Contour 阶段**：单任务内部多个制令可并行分发到多个 contour worker；只有当该任务全部制令的 contour 结果都成功返回或已被标记为制令失败后，才允许进入 `waiting_nesting`。
3. **Nesting 阶段**：空闲 nesting worker 按 FIFO 从 `waiting_nesting` 集合中取出任务，分发套料计算；完成后返回 `PlacementPlan`，任务进入 `waiting_projection`。
4. **Projection 阶段**：空闲 projection worker 按 FIFO 从 `waiting_projection` 集合中取出任务，分发结果投射（组装、SVG/DXF 生成、自验证）；完成后返回 `BusinessResult` + `sheetArtifactManifest[]`；HTTP 主控随后按 manifest 逐文件调用上传接口回填 file key，上传成功且四个文件 key 齐备后任务进入终态。

### 6.3 队列定位与 supersede

同一 `taskId` 收到新 `requestHash` 时：

1. 若旧最新版本是终态，直接受理新版本。
2. 若旧最新版本是 `QUEUED`，旧版本直接 `CANCELLED`，新版本入队并切 latest。
3. 若旧最新版本是 `RUNNING/CANCELLING`，旧版本写入 `supersededByRequestHash` 并进入取消流程；新版本立即成为 latest 并入队。

---

## 7. DXF 访问授权设计

### 7.1 授权组件职责

`DxfAccessAuthorizer` 负责在主控进程完成资源鉴权并生成 `DxfAccessDescriptor`，轮廓进程只接收授权后的资源描述。

### 7.2 URL 模式

| 规则 | 说明 |
| --- | --- |
| 仅允许 `http`/`https` | 其他 scheme 直接视为不合法 |
| `allowedDxfDomains=[]` | 表示禁止所有 URL 下载；该列表来自全局 `config.json -> contour.allowedDxfDomains` |
| host 白名单匹配 | 当前实现采用标准化小写匹配；域名条目命中自身及其子域名，IP 字面量仍为精确匹配；主控与 worker 都必须基于同一白名单执行防御复核 |
| 禁止原始 URL 下发 worker | 仅下发 `authorizedUrl` |

实现说明：HTTP 主控在构造 `DxfAccessDescriptor` 时，必须把全局 `config.json -> contour.allowedDxfDomains` 一并写入授权描述并下发给 contour worker；worker 侧若未显式收到该字段，才允许回退到本地 `config.json`。白名单项支持 `host` 与 `host:port` 两种格式；若显式带端口，则按 URL 规范化后的有效端口比较（省略端口时使用 `80/443`）；若省略端口，则保持兼容语义，仅对 host 做授权判断。

### 7.3 本地路径模式

| 规则 | 说明 |
| --- | --- |
| 拒绝 UNC 路径 | 形如 `\\server\share` 一律拒绝 |
| 路径规范化 | 使用绝对路径、去除 `..`、解析符号链接与 junction |
| 校验真实路径前缀 | 真实路径必须位于 `allowedDxfBaseDirs` 内 |
| 不允许字符串前缀替代真实路径判断 | 必须以文件系统解析结果为准 |

### 7.4 制令级失败回写

授权失败不会导致整个任务 HTTP 失败，而是在该制令上记录：

```json
{
  "errorId": "DXF_PARSE_FAILED",
  "message": "DXF 资源访问被拒绝或文件不可读取"
}
```

该失败信息在后续套料阶段汇总为 `failedMorders`、`failureDetails`、`unplacedParts`。

---

## 8. IPC 协议与 worker 协调

### 8.1 消息封装

主控对工作进程统一遵循 `task/result/error/cancel/cancel_ack/cancelled/ping/pong/shutdown` 的**逻辑协议**。具体传输可由平台实现选择；Windows 基线要求 worker 在服务启动时即被拉起并常驻，由 HTTP 维护与固定 `workerId` 槽位一一对应的 IPC 通道。若后续切换底层传输实现，只要逻辑字段与槽位绑定语义保持一致即可。

逻辑消息建议定义：

```cpp
struct WorkerEnvelope {
    std::string type;
  std::string workerType;
  int workerId;
    std::string taskId;
    std::string requestHash;
    nlohmann::json payload;
};
```

约束：

1. `workerId` 由 HTTP 在进程池初始化时按 `0..count-1` 分配，并与单个 OS 进程实例绑定。
2. 任务相关消息必须同时满足 `taskId/requestHash` 与 `(workerType, workerId)` 双重匹配，避免旧进程残留回包污染新槽位。
3. `shutdown` 是显式生命周期指令，只用于服务优雅关闭或启动阶段清理旧实例，不得在单个业务任务完成后发送。

### 8.2 contour 任务下发载荷

主控对轮廓提取阶段按“**单制令一条 task 消息**”下发；同一任务中的多个制令由主控拆分后并行分发到多个 contour worker，而不是把多个制令打包到同一条 contour IPC 消息中。

实现要求：HTTP 将上述逻辑载荷发送到已启动的 `contour_worker[workerId]` 槽位；单个 contour 任务完成后仅回收槽位状态为 `idle`，不得销毁该进程，也不得为下一条任务重新分配新的 `workerId`。

```json
{
  "type": "task",
  "taskId": "NEST-001",
  "requestHash": "...",
  "payload": {
    "stage": "contour_extracting",
    "morderNo": "MO-001",
    "dxfAccessDescriptor": {
      "sourceType": "local_path",
      "canonicalPath": "F:/.../partA.dxf",
      "taskId": "NEST-001",
      "requestHash": "...",
      "morderNo": "MO-001"
    }
  }
}
```

### 8.3 nesting 任务下发载荷

实现要求：HTTP 将该逻辑载荷发送到已启动的 `nesting_worker[workerId]` 槽位；单个 nesting 任务完成后仅回收槽位状态为 `idle`，不得结束该进程。若底层采用文件桥接，也必须通过固定 worker 专属输入/输出载体完成，而不是“每任务新建一个 OS 进程”。

```json
{
  "type": "task",
  "taskId": "NEST-001",
  "requestHash": "...",
  "payload": {
    "stage": "nesting",
    "contourRefs": ["CTR-001", "CTR-002"],
    "failedMorders": {
      "MO-009": {"errorId": "DXF_PARSE_FAILED", "message": "..."}
    },
    "request": {"...": "规范化后的业务请求快照"}
  }
}
```

### 8.4 结果归并规则

1. contour worker 的成功消息只回传 `contour_id`、`morderNo`、摘要元数据，不回传几何体。
2. 主控对同一任务汇总多个”单制令 contour 结果”，再以 `morderNo -> contour_id` 的映射构建 nesting 入参。
3. 若 contour worker 返回 `DXF_PARSE_FAILED`（包含 URL 下载超时、资源不可访问、解析失败），主控必须立即写入对应 `failedMorders` / `failureDetails`，不得让该制令长期停留在 `RUNNING`。
4. nesting worker 返回 `PlacementPlan`，主控将其转发给 projection worker 进行结果组装与导出。
5. projection worker 返回 `BusinessResult`（含 sheet 数据 + 轮廓定义 + 失败池；此时四类文件 key 字段未回填，本地文件路径通过 `sheetArtifactManifest[]` 传递）和 `sheetArtifactManifest[]`；主控按 manifest 逐文件调用上传接口（接口定义见 `doc/input/FB-MES接口调用_V1.2.md`），从响应提取 `fileKey` 并回填到 `BusinessResult.sheets[]` 对应字段，回填完整后写入 `taskVersionStore` 终态结果。

### 8.5 projection 任务下发载荷

实现要求：HTTP 将 nesting worker 输出的 `PlacementPlan` 作为 projection 任务载荷，发送到已启动的 `projection_worker[workerId]` 槽位。单个 projection 任务完成后仅回收槽位状态为 `idle`，不得结束该进程。

```json
{
  "type": "task",
  "taskId": "NEST-001",
  "requestHash": "...",
  "payload": {
    "stage": "projecting",
    "placementPlan": {
      "sheets": [
        {
          "spec": {...},
          "seqNo": 0,
          "placements": [
            {
              "placementId": "...",
              "instanceId": "...",
              "morderNo": "MO-001",
              "contourId": "CTR-001",
              "x": 125.0, "y": 85.0, "rotationDeg": 0.0,
              "rotatedWidth": 240.0, "rotatedHeight": 160.0,
              "area": 38400.0
            }
          ]
        }
      ],
      "unplacedInstances": [...]
    },
    "request": {"...": "规范化后的业务请求快照"},
    "contourRecords": {"CTR-001": {...}}
  }
}
```

---

## 9. 持久化、恢复与 LRU 清理

### 9.1 启动恢复

服务启动时读取本地元数据快照文件，恢复：

1. **旧 worker 清理**：在开放监听端口前，先按配置扫描并强制终止同类型旧 `contour_worker` / `nesting_worker` / `projection_worker` 残留实例，避免旧服务代际遗留进程继续占用固定 `workerId` 槽位或回传脏消息。
2. **进程池重建**：按 `contourWorkerCount`、`nestingWorkerCount`、`projectionWorkerCount` 重新拉起常驻 worker 池，并将每个类型的 `workerId` 从 `0` 开始递增绑定到新进程实例。
3. `taskVersionStore` 中的终态与未完成版本快照。
4. `latestTaskIndex` 的 latest 指向关系。
5. **孤儿任务修正**：扫描所有 `taskStatus ∈ {QUEUED, RUNNING, CANCELLING}` 的版本（服务重启后旧执行上下文与旧 worker 实例都被视为失效），统一修正为系统性 `FAILED`，`failureSummary = "服务重启，任务中止（service_restarted）"`，`result = null`，`finishedAt` 置为当前时间；同步更新 `latestTaskIndex` 中对应条目的状态。
6. 清空 `activeTaskTable`（重启后运行态表必须为空）。
7. 持久化修正后的快照，记录 `WARN` 日志 `orphan_tasks_recovered`（含孤儿任务数量）。
8. 以上步骤全部完成后，再以独占方式开放 HTTP 对外端口，确保不存在永久处于 `RUNNING` 的孤儿版本，也不存在占用固定槽位的旧 worker。
9. 若监听端口在 bind 阶段返回已占用或其他 socket 错误，服务必须记录 `http_server_start_failed` 并立即退出；此场景不得进入“已监听”状态，也不得开放任何 API。

### 9.2 持久化建议

建议使用单文件快照 + 追加日志两层机制：

| 层次 | 内容 | 触发时机 |
| --- | --- | --- |
| `task_index.snapshot.json` | 全量终态索引与 latest 关系 | 周期性、优雅关闭前 |
| `task_events.log` | 状态迁移事件、入队/出队、终态写入 | 每次关键状态迁移后追加 |

### 9.3 终态版本 LRU

```text
evict_if_needed():
  if totalEntries <= taskCacheCapacity:
      return
  candidates = terminal entries only
  sort by lastAccessedAt asc
  while totalEntries > taskCacheCapacity and candidates not empty:
      victim = candidates.pop_front()
      remove taskVersionStore[victim]
      if latestTaskIndex[victim.taskId] points to victim.requestHash:
          remove latestTaskIndex[victim.taskId]
```

说明：若活跃版本较多，总条目数允许短时高于容量上限，待存在终态候选时再收敛。

---

## 10. 进程池与健康检查

### 10.1 进程池职责

`ProcessPoolManager` 负责：

1. 按配置拉起 `contourWorkerCount`、`nestingWorkerCount` 和 `projectionWorkerCount`，并保持 contour / nesting / projection 三类容量独立治理。
  上述三个值来源于全局 `config.json -> workers.contourWorkerCount`、`config.json -> workers.nestingWorkerCount` 与 `config.json -> workers.projectionWorkerCount`，必须分开配置，不允许以单一总 worker 数替代。
2. 为每类 worker 从 `0` 开始递增分配固定 `workerId`，维护 `workerId -> process handle / IPC handle / pid / status`。
3. 选择空闲 worker 并发送任务；任务与取消生命周期必须通过 `(workerType, workerId)` 反查到唯一运行槽位。
4. 处理 worker 异常退出、无响应、内存超阈值后的重启；重启后必须复用原 `workerId` 槽位，而不是生成新编号。
5. 服务优雅关闭时向所有空闲或运行中 worker 广播 `shutdown`，等待其退出；超过宽限期再升级为强制终止。

### 10.2 健康检查算法

```text
health_tick():
  for each worker:
      send ping
      if pong not received within pingTimeoutSeconds:
          failureCount++
      else:
          failureCount = 0
      if failureCount >= maxPingFailures or process exited:
          handle_worker_death(worker)
```

### 10.3 worker 死亡影响判定

| 场景 | 任务终态 |
| --- | --- |
| 空闲 worker 死亡 | 无任务影响，直接重启 |
| 正在执行且未处于取消上下文 | 系统性 `FAILED` |
| 正在执行且已有有效取消请求 | `CANCELLED` |

补充约束：

1. 单个任务完成不得触发 worker 退出或重启。
2. worker 退出只允许由三类事件触发：收到主控 `shutdown`、主控启动时清理旧实例、健康检查判定异常后强制回收。
3. 若 worker 重启，`workerId` 保持不变，`pid` 可变化；主控需丢弃任何来自旧 `pid` 的迟到消息。

---

## 11. 日志、指标与告警

### 11.0 spdlog v1.17.0 初始化（HTTP 主控进程）

HTTP 主控进程使用 **spdlog v1.17.0** 异步 logger，命名为 `http`，同时输出到控制台与滚动文件（详见 `system_design.md §11.1.1`）。配置示例：

```cpp
init_logger("http", "logs/http.log", spdlog::level::info);
auto log = spdlog::get("http");

// 业务字段以 JSON 格式内联到 msg，不拼接到固定字符串：
nlohmann::json ctx;
ctx["taskId"] = taskId;
ctx["versionId"] = versionId;
ctx["requestHash"] = requestHash;
ctx["queuePos"] = queuePos;
ctx["msg"] = "task_queued";
log->info("{}", ctx.dump());
```

> **约束**：所有状态迁移日志必须在 `transitionTaskState()` 内部统一输出，禁止在 HTTP handler 层直接记录状态变更。

### 11.1 关键日志点

#### 11.1.1 业务状态跳转日志

每次状态迁移由 `transitionTaskState(taskRef, event)` 触发，输出以下事件（级别均为 `info`，`task_superseded` / `task_cancel_timeout` 为 `warn`）：

| 日志事件名 | 级别 | from | to | 必含字段 |
| --- | --- | --- | --- | --- |
| `task_received` | info | — | — | `taskId`、`requestHash`、`clientIp` |
| `task_deduplicated` | info | — | — | `taskId`、`existingVersionId`、`requestHash` |
| `task_queued` | info | — | `QUEUED` | `taskId`、`versionId`、`requestHash`、`queuePos` |
| `task_superseded` | warn | `QUEUED`/`RUNNING` | `SUPERSEDED` | `taskId`、`oldVersionId`、`newVersionId` |
| `task_started` | info | `QUEUED` | `RUNNING` | `taskId`、`versionId`、`stage:"contour_extracting"` |
| `task_stage_advanced` | info | `RUNNING`(contour/nesting/projection) | `RUNNING`(下一阶段) | `taskId`、`versionId`、`from_stage`、`to_stage` |
| `task_cancel_requested` | info | `QUEUED`/`RUNNING` | `CANCELLING` | `taskId`、`versionId` |
| `task_cancel_timeout` | warn | `CANCELLING` | `CANCELLED` | `taskId`、`versionId`、`elapsed_s` |
| `task_finished` | info | `RUNNING`/`CANCELLING` | 终态 | `taskId`、`versionId`、`terminal_status`、`duration_ms` |
| `latest_index_evicted` | warn | — | — | `taskId`、`versionId` |

#### 11.1.2 关键风险点日志

以下事件必须在对应代码路径输出，级别不得低于 `warn`：

| 日志事件名 | 级别 | 风险点 | 必含字段 |
| --- | --- | --- | --- |
| `allowed_domains_empty` | warn | `allowedDxfDomains=[]`，URL 下载全部拒绝 | — |
| `worker_restarted` | warn | worker ping 超时或退出码异常，被强制重启 | `workerType`、`workerId`、`reason`、`exit_code` |
| `worker_crash_loop` | error | 重启次数超 `maxRestartCount` | `workerType`、`workerId`、`restart_count` |
| `task_timeout` | error | 任务超过 `timeoutSeconds` 强制中止 | `taskId`、`elapsed_s`、`stage` |
| `sheetid_contention` | warn | 尾板生成时间并发争用 | `taskId`、`sheetId`、`conflicting_taskId` |
| `snapshot_restore_incomplete` | error | 快照恢复发现未完成版本，强制置 `FAILED` | `taskId`、`versionId`、`prior_status` |
| `ipc_result_mismatch` | error | nesting/projection 结果版本与当前任务版本不匹配，消息丢弃 | `taskId`、`workerType`、`expected_versionId`、`received_versionId` |
| `contour_cache_missing` | error | 套料阶段按 `contour_id` 读取 `.ctr` 文件失败 | `taskId`、`contour_id`、`ctr_path` |

### 11.2 指标落地

| 指标 | 类型 | 说明 |
| --- | --- | --- |
| `queue_length` | gauge | 当前队列长度 |
| `running_tasks` | gauge | 当前活跃任务数 |
| `task_submit_total` | counter | 受理请求总数 |
| `task_dedup_hit_total` | counter | 幂等命中次数 |
| `task_cancel_total` | counter | 取消请求次数 |
| `worker_restart_total{workerType}` | counter | worker 重启次数 |
| `task_duration_seconds` | histogram | 从 `submittedAt` 到终态的总耗时 |

---

## 12. 异常处理策略

| 异常场景 | 分类 | 处理策略 |
| --- | --- | --- |
| 请求字段非法 | 接入异常 | 400 拒绝，不入队 |
| 队列已满 | 容量异常 | 429 `QUEUE_FULL` |
| latest 索引存在但版本缺失 | 内部一致性异常 | 记录 `error`，删除坏索引，返回 `TASK_NOT_FOUND` |
| contour 回包缺少 `morderNo` | worker 协议异常 | 任务系统性 `FAILED` |
| nesting 返回的 `PlacementPlan` 与请求版本不匹配 | worker 协议异常 | 丢弃消息并记录 `error` |
| projection 返回的 `BusinessResult` 与请求版本不匹配 | worker 协议异常 | 丢弃消息并记录 `error` |
| 服务关闭中收到新请求 | 生命周期异常 | 503 `SERVICE_UNAVAILABLE` |

---

## 13. 测试设计

### 13.1 单元测试

1. 请求规范化顺序稳定性测试。
2. `taskId` 不参与哈希的等价性测试。
3. `latestTaskIndex` 与 `taskVersionStore` 原子一致性测试。
4. LRU 仅淘汰终态版本测试。
5. `QUEUED` 任务取消不发送 worker cancel 测试。
6. supersede 替换时旧版本状态迁移测试。

### 13.2 集成测试

1. 相同 `taskId + requestHash` 重复提交幂等命中。
2. 不同 `requestHash` 覆盖运行中旧版本。
3. contour 阶段完成、nesting 阶段等待 worker 的流水线行为。
4. worker 崩溃后的任务失败归因和进程重启。
5. latest 终态版本被淘汰后，查询返回 `TASK_NOT_FOUND`。

### 13.3 故障注入

1. 模拟 worker 不响应 `ping`。
2. 模拟取消后 worker 不返回 `cancelled`。
3. 模拟快照恢复后存在坏索引。
4. 模拟 `allowedDxfDomains=[]` 且提交 URL 资源。

---

## 14. 实施约束与编码建议

1. 统一使用 C++20，HTTP 接入采用 `cpp_httplib`，状态对象序列化采用 `nlohmann/json`，日志采用 `spdlog v1.17.0`（logger 名称 `http`）。
2. 所有状态迁移必须通过单一入口函数 `transitionTaskState(taskRef, event)` 执行，禁止散落写状态。
3. 所有时间字段统一使用 ISO 8601 字符串，并在内部保留 `std::chrono` 时间点用于排序与超时判断。
4. 进程池与任务调度解耦，避免网络层直接持有 worker 句柄。
5. 针对 `POST /nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel` 三个接口，必须输出结构化请求日志并带 `taskId`、`requestHash`。
6. HTTP 服务入口必须基于 `httplib::Server` 注册路由或前置请求处理器，不得再通过 stdin / 文件模拟请求。

---

## 15. 交付清单

HTTP 业务模块实施阶段至少交付以下代码单元：

当前目录已经按职责拆成两层：`src/http/http/` 负责 HTTP 接入、请求校验、请求规范化、指标与监听入口；`src/http/schedule/` 负责任务版本仓库、调度、进程池、取消、快照以及共享模型 `http_model.h`。`src/http/` 根目录仅保留 `CMakeLists.txt` 作为模块编排入口。

1. `src/http/http/http_server_adapter.*`
2. `src/http/http/request_validator.*`
3. `src/http/http/request_normalizer.*`
4. `src/http/schedule/http_model.h`
5. `src/http/schedule/task_version_repository.*`
6. `src/http/schedule/task_scheduler.*`
7. `src/http/schedule/process_pool_manager.*`
8. `src/http/schedule/cancel_coordinator.*`
9. `src/http/schedule/snapshot_store.*`
10. `src/http/http/metrics_collector.*`
11. `src/http/http/http_server_main.cpp`（基于 `cpp_httplib` 的监听入口）

本文档为 HTTP 业务模块详细设计基线，后续若 `api.md` 或 `system_design.md` 契约升级，应优先回补本模块中的状态机、索引一致性与 IPC 载荷定义。
