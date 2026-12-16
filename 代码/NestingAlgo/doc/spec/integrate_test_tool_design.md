# 集成测试工具 HTML 页需求设计文档

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 定义套料算法系统集成测试工具（单页 HTML）的需求、功能设计与交互规范 |
| 适用对象 | 前端开发、测试工程师、系统架构师 |
| 版本 | V2.0 |
| 日期 | 2026-06-06 |
| 关联文档 | `system_design.md`（V2.2）、`prd.md`（V2.7）、`api_outside.md` |

---

## 2. 背景与目标

### 2.1 背景

套料算法服务通过三条 HTTP/JSON 接口（`POST /nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel`）向外暴露能力。在联调阶段和验收阶段，测试人员需要一个**无需安装任何工具、可在私有化部署环境离线运行**的测试页面，能够：

- 构造并发送任意合法/非法请求，直接观察服务响应；
- 持续轮询任务状态直到终态，并将结果结构化展示；
- 对终态结果进行自动校验与可视化预览；
- 覆盖全部验收场景（AC-01 ～ AC-18）。

### 2.2 定位

本工具是**仅供测试与验收使用的内部工具页**，不对最终用户开放，不承载生产审核业务。可视化部分以**验证算法正确性**为首要目标，通过 `postMessage` 桥接生产级结果编辑器实现预览和编辑功能。

### 2.3 核心目标

1. 零依赖：纯 HTML5 + 原生 JavaScript + 内嵌 CSS，**不引用任何外部框架、库或 CDN**，保证私有化环境下可直接用浏览器打开。
2. 单文件：所有功能内聚于一个 `integrate_test_tool.html` 文件，无需 Web Server，直接双击打开即可运行（`file://` 协议）。
3. 可配置服务地址、API Key、轮询间隔、请求超时与主题：测试人员在页面内直接输入，无需修改源码；配置持久化到 `localStorage`。
4. 请求可恢复：请求构造器自动缓存最近一次有效请求；下次打开调试工具时如存在缓存则直接加载，减少重复录入。
5. 覆盖全部验收点：提供 AC-01 ～ AC-18 对应的快捷测试用例入口。
6. 智能存储降级：localStorage 空间不足时自动切换精简模式，优先丢弃大结果和日志记录，保证配置与最近请求不丢失。

---

## 3. 系统上下文约束

本工具调用的接口与约束以 `api_outside.md` 为准，关键点摘录：

### 3.1 接口总览

| 接口 | 方法 | 主要用途 |
| --- | --- | --- |
| `/nest` | `POST` | 提交套料任务；返回 202（入队）、200（幂等命中未终态）或 200（命中终态直接返回 BusinessResult） |
| `/tasks/{taskId}` | `GET` | 查询最新版本任务状态与终态结果 |
| `/tasks/{taskId}/cancel` | `POST` | 取消最新版本任务 |

### 3.2 认证

`X-Api-Key` 请求头（当 `security.apiKey` 非空且不为 `"*"` 时必须携带；为空字符串或 `"*"` 时可不带）。工具侧只在 `apiKey` 非空时才发送该请求头。

### 3.3 坐标系

板材坐标原点为左下角（`bottom-left`），x 轴向右，y 轴向上。单位：长度 mm，角度 °。

### 3.4 任务状态枚举

| 状态 | 含义 | 工具处理方式 |
| --- | --- | --- |
| `QUEUED` | 已受理入队，等待执行 | 继续轮询，显示 `queuePosition` |
| `RUNNING` | 正在执行 | 继续轮询 |
| `CANCELLING` | 已收到取消请求，等待转为 `CANCELLED` | 继续轮询直到终态 |
| `SUCCESS` | 任务成功完成，`result` 可用 | **停止轮询**，注入结果可视化 |
| `FAILED` | 任务失败 | 有 `result` → 业务性失败（可视化成功部分）；无 `result` → 系统性失败（不消费） |
| `CANCELLED` | 任务已成功取消 | **停止轮询**，不读取结果 |
| `SUPERSEDED` | 版本被覆盖（对外不可见） | `GET /tasks/{taskId}` 始终返回最新版本，工具侧无需处理但需在状态映射中识别 |

### 3.5 POST /nest 响应场景

| 场景 | HTTP 状态 | 响应体 | 工具处理 |
| --- | --- | --- | --- |
| 新任务受理 | 202 | 任务快照（含 `taskId`、`requestHash`、`taskStatus`、`queuePosition`、`submittedAt`） | 写入任务监控台，切换到监控 Tab |
| 命中相同版本，未终态 | 200 | 任务快照对象 | 同 202 处理 |
| 命中相同版本，已终态 | 200 | 直接返回 BusinessResult（不含 `requestHash`、`submittedAt` 等元信息） | 直接注入结果可视化，切换到结果 Tab |

### 3.6 错误码

| 错误码 | HTTP 状态 | 含义 |
| --- | --- | --- |
| `UNAUTHORIZED` | 401 | X-Api-Key 缺失或不匹配 |
| `INVALID_REQUEST` | 400 | 请求格式/字段校验失败 |
| `UNSUPPORTED_TRIGGER_TYPE` | 400 | triggerType 不是 "1" 或 "2" |
| `NO_VALID_ORDERS` | 400 | 过滤后无有效制令 |
| `TASK_NOT_FOUND` | 404 | 任务不存在或已被清理 |
| `ROUTE_NOT_FOUND` | 404 | URL 路径或方法与任何已注册路由不匹配 |
| `QUEUE_FULL` | 429 | 任务队列已满（仅 POST /nest 可能出现） |
| `INTERNAL_ERROR` | 500 | 服务端内部异常 |

**业务结果错误码**（`errorId`，出现在 `failureDetails[morderNo].errorId`）：
`INVALID_QUANTITY`、`TOOL_LIMIT_EXCEEDED`、`PART_CANNOT_FIT`、`DXF_PARSE_FAILED`、`DXF_ACCESS_DENIED`、`DXF_SIZE_EXCEEDED`、`CONTOUR_CACHE_MISSING`、`TASK_TIMEOUT`。

**系统性失败标识**（`failureSummary`，对应 `FAILED` 且无 `result`）：
`NESTING_WORKER_INVALID_RESULT`、`NESTING_WORKER_IPC_FAILED`、`CONTOUR_REFERENCE_LOAD_FAILED`、`ORDER_PRECHECK_FAILED`、`NESTING_UNHANDLED_EXCEPTION`。

---

## 4. 架构设计

### 4.1 整体结构

```text
integrate_test_tool.html
├── [头部 Topbar]  页面标题 + 服务配置栏（baseUrl / apiKey / 轮询间隔 / 请求超时 / 主题）
├── [标签页 Tab 导航]
│   ├── Tab-1: 请求构造器 (Request Builder)
│   ├── Tab-2: 任务监控台 (Task Monitor)
│   ├── Tab-3: 结果查看器 (Result Viewer)
│   └── Tab-4: 预设用例 (Test Cases)
└── [底部]  日志面板 (Log Panel，可折叠)
```

### 4.2 模块依赖关系

```text
服务配置栏 ──► 所有 HTTP 请求模块（注入 baseUrl + apiKey + timeout）
             └─► 主题系统（CSS 变量切换）

请求构造器 ──► HTTP Client (fetch + AbortController)
             ├─► cURL 生成器
             └─► 请求历史（sessionStorage）

HTTP Client ──► 响应解析器
             ├─► 任务监控台（写入/更新任务记录）
             ├─► 结果查看器（注入 result JSON）
             └─► 日志面板

任务监控台 ──► 轮询引擎（GET /tasks/{taskId}，上限 20 并发）
             └─► 终态检测 → 结果查看器

结果查看器 ──► 自动校验引擎（V-01 ～ V-11）
             └─► 结果编辑器桥接（iframe 嵌入 / 独立窗口打开）

预设用例   ──► 请求构造器（预填 + 一键发送）
```

### 4.3 客户端数据流

```text
[用户构造请求] → [序列化/规范化] → [POST /nest]
    → [解析响应] → 判定响应类型（任务快照 / 终态结果）
        ├─ 任务快照 → [写入监控台] → [轮询 GET /tasks/{taskId}]
        └─ 终态结果 → [直接注入结果查看器]

[轮询终态] → [提取 result] → [注入结果查看器]
    → [自动校验] → [结果编辑器加载]
```

---

## 5. 服务配置栏 (Topbar)

### 5.1 布局

页面顶部固定显示，所有 Tab 共用，分为品牌区（左侧）和配置区（右侧）。

### 5.2 字段

| 字段 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| 服务根地址 (`baseUrl`) | text input | 自动推断：若页面以 `http://`/`https://` 打开则用 `location.origin`，否则回退 `http://127.0.0.1:8080` | 末尾自动去除斜杠 |
| API Key | password input | （空） | 对应 `X-Api-Key` 请求头；**仅当非空时才携带该请求头**，不作为服务端配置判断依据 |
| 轮询间隔（秒） | number input | `2` | 任务监控台的查询间隔，范围 `[1, 30]` |
| 请求超时（秒） | number input | `30` | fetch 请求超时时间，范围 `[5, 120]` |
| 主题 | select | `dark` | 深色/浅色切换 |

### 5.3 行为

- "保存配置"按钮：将全部配置项写入 `localStorage`，页面刷新后自动还原。
- "恢复默认"按钮：重置所有配置为上述默认值。
- 配置变更实时生效（如修改轮询间隔后自动重启轮询定时器）。
- 配置有效性检查：保存时校验 `baseUrl` 格式（以 `http://` 或 `https://` 开头）；不合法时行内提示，不写入存储。
- 请求超时：每次 fetch 调用前从 `state.config.requestTimeoutSec` 读取，结合 `AbortController` 实现。

---

## 6. Tab-1：请求构造器 (Request Builder)

### 6.1 功能目标

允许测试人员通过**表单**或**原始 JSON 编辑器**两种方式构造 `POST /nest` 请求，并直接发送，查看原始响应；同时自动缓存最近一次有效请求，在下次打开页面时优先恢复。

### 6.2 布局

```text
┌─────────────────────────────────────────────────┐
│  标题 + 模式切换: [表单模式] [JSON 模式]           │
├─────────────────────────────────────────────────┤
│  基础参数 (taskId / triggerType / timeoutSeconds) │
├─────────────────────────────────────────────────┤
│  板材列表 sheets（表格，可增删行）                 │
│  sheetId | sizeType | utilization | partSpacing │
│  | length | width | height | material            │
│  | marginTop/Bottom/Left/Right                   │
├─────────────────────────────────────────────────┤
│  生产订单 productionOrders（表格，可增删行）       │
│  morderNo | materialSpecification               │
│  | planarGraphKey | panelMaterialCode            │
│  | quantity | marginX | marginY | pbToolList     │
├─────────────────────────────────────────────────┤
│  [POST /nest]  [复制 cURL]  [加载示例]  [清空]    │
├─────────────────────────────────────────────────┤
│  响应区域：HTTP 状态码 + 响应头 + 响应体 JSON        │
│  （颜色编码：2xx 绿色，4xx 黄色，5xx 红色）          │
├─────────────────────────────────────────────────┤
│  请求记录（sessionStorage）：                     │
│  序号 | 发送时间 | [复制]                         │
│  [一键清空]                                       │
└─────────────────────────────────────────────────┘
```

### 6.3 表单模式字段

#### 6.3.1 基础字段

| 字段标签 | 对应请求字段 | 类型 | 默认值 | 校验 |
| --- | --- | --- | --- | --- |
| Task ID | `taskId` | text | 自动生成（格式 `NEST-YYYYMMDD-HHmmss-XXX`） | 必填，`[A-Za-z0-9\-_.]`，≤128 字符 |
| 触发类型 | `triggerType` | select | `1`（系统触发） | 必填，选项：`1 - 系统触发 / 2 - 手动触发` |
| 超时（秒） | `timeoutSeconds` | number | （空，使用服务默认值） | 1–3600 或空 |

#### 6.3.2 板材列表（sheets）

- 支持动态添加/删除板材规格行。
- 每行字段：`sheetId`（text，按日期+纳秒时间戳自动生成，只读）、`sizeType`（text）、`utilization`（number，可空，范围 [0,1]）、`partSpacing`（number，≥0）、`length`（number，>0）、`width`（number，>0）、`height`（number，≥0）、`material`（text）、`marginTop`（number，≥0）、`marginBottom`（number，≥0）、`marginLeft`（number，≥0）、`marginRight`（number，≥0）。
- 初始提供 1 条预填示例行：`sizeType=S1`，`utilization=0.85`，`partSpacing=11`，`length=2440`，`width=1220`，`height=18`，`material=Q235`，四边留边均为 10。

#### 6.3.3 制令列表（productionOrders）

- 支持动态添加/删除制令行。
- 每行字段：`morderNo`（text）、`materialSpecification`（text）、`planarGraphKey`（text）、`panelMaterialCode`（text）、`quantity`（number，≥0）、`marginX`（number，≥0）、`marginY`（number，≥0）、`pbToolList`（JSON 文本，格式 `[{"equipmentNo":"CNC-01","toolNo":"T01",...}]`）。
- pbToolList 输入支持两种格式：逗号分隔简写 `"CNC-01:T01:直柄铣刀 6mm,CNC-02:T15"` 或完整 JSON 数组；规范化阶段自动转为 ToolDTO 数组。
- 初始提供 2 条预填示例行：`MO-240601-001` 和 `MO-240601-002`，各附带 pbToolList 示例。

### 6.4 JSON 模式

- 单个大文本框（`textarea`），可直接粘贴和编辑任意 JSON。
- 提供"格式化（Pretty Print）"按钮，重新缩进美化。
- 提供"应用 JSON"按钮，将 JSON 内容解析为规范化请求对象并回填到表单。
- 表单模式与 JSON 模式切换时，**自动将表单当前值序列化/反序列化到 JSON 编辑器**（双向同步）。
- JSON 编辑过程中实时尝试解析，解析成功则自动更新 state.requestForm（不阻塞输入），解析失败时保持上次有效状态不变。
- 最近一次请求缓存以"最后一次有效请求"为准：仅当表单状态可成功序列化，或 JSON 内容可成功解析并规范化后，才覆盖本地缓存；非法 JSON 草稿不得污染缓存中的上一份有效请求。
- 页面初始化时若检测到最近一次请求缓存，则请求构造器优先加载该缓存；只有在缓存不存在或缓存损坏时才回退到内置示例请求。

### 6.5 发送行为

1. 构造请求时从服务配置栏读取 `baseUrl` 和 `apiKey`。
2. 如果 `apiKey` 非空，则加入 `X-Api-Key` 请求头。
3. 请求体发送前进行规范化（排序、补全字段、过滤空值）并去除空字段（`stripEmptyFields`）。
4. 点击发送后，页面弹出 toast 提示；若该请求与当前会话内既有请求记录内容完全一致，则仅提示已发送，不重复新增请求记录。
5. 发送后响应区域显示：
   - HTTP 状态码及状态文字（颜色编码：2xx 绿色，4xx 黄色，5xx/网络错误 红色）。
   - 响应头列表。
   - 响应体 JSON 格式化展示。
6. 若响应包含可识别的任务信息（`taskId` + 有效状态），则在任务监控台自动插入/更新该任务记录。
7. 若响应直接为终态 BusinessResult（命中同版本缓存且已终态），则直接注入结果查看器并切换到 Tab-3。

### 6.6 复制 cURL

点击"复制 cURL"按钮，将当前请求构造为等价 `curl` 命令字符串复制到剪贴板，格式示例：

```bash
curl -X POST "http://127.0.0.1:8080/nest" \
  -H "Content-Type: application/json" \
  -H "X-Api-Key: <key>" \
  -d '<request_body_json>'
```

复制成功后弹出 toast 提示。

### 6.7 请求记录

- 请求构造器下方增加"请求记录"列表，仅保留本页会话内已发送请求的摘要信息。
- 列定义固定为：`序号`、`发送时间`、`操作`（"复制"按钮）。
- 对内容完全相同的请求，不重复加入请求记录列表（按 JSON 规范化后字符串比对）。
- "操作"列提供"复制"按钮，用于复制该条记录对应的完整请求 JSON 到剪贴板。
- 列表右上角提供"一键清空"按钮。
- 请求记录上限 50 条，超出时移除最旧记录。
- 数据存储在 `sessionStorage`（页面关闭即清除）。

---

## 7. Tab-2：任务监控台 (Task Monitor)

### 7.1 功能目标

集中展示本次页面会话内所有已提交任务的状态，支持手动查询、取消和自动轮询。

### 7.2 布局

```text
┌─────────────────────────────────────────────────────┐
│  [Task ID 输入框]  [查询]  [取消该任务]              │
│  [暂停/恢复轮询] [轮询状态指示]    [清空任务]         │
├─────────────────────────────────────────────────────┤
│  任务列表（表格）                                     │
│  Task ID | requestHash(截12字符) | 状态(badge)       │
│  | 队列位置 | 提交时间 | 完成时间                     │
│  | [刷新] [取消] [查看结果(终态激活)]                 │
├─────────────────────────────────────────────────────┤
│  当前任务详情（卡片）：Task ID、requestHash、          │
│  submittedAt、startedAt、finishedAt、failureSummary   │
│  + [刷新] [取消] [查看结果(终态激活)]                  │
├─────────────────────────────────────────────────────┤
│  最新响应（JSON 区域）：GET /tasks/{taskId} 或         │
│  POST /tasks/{taskId}/cancel 的原始响应体              │
└─────────────────────────────────────────────────────┘
```

### 7.3 任务记录列

| 列名 | 说明 |
| --- | --- |
| Task ID | 可点击，点击后在详情面板展示该任务信息 |
| requestHash | 截取前 12 字符显示，hover 显示完整 Hash |
| 状态 | 显示当前 `taskStatus`，颜色编码见 §7.5 |
| 队列位置 | 仅 `QUEUED` 时显示 `queuePosition`，否则 `—` |
| 提交时间 | `submittedAt` |
| 完成时间 | `finishedAt`，未完成显示 `—` |
| 操作 | "刷新"（GET 查询）/ "取消"（POST cancel）/ "查看结果"（终态且有 result 时激活） |

### 7.4 轮询逻辑

- 对处于 `QUEUED`、`RUNNING`、`CANCELLING` 状态的任务，按配置栏"轮询间隔"自动循环调用 `GET /tasks/{taskId}`。
- **最大并发轮询任务数 20 条**：按活跃任务列表排序，只轮询前 20 条。
- 当任务进入 `SUCCESS`、`FAILED`、`CANCELLED` 终态时，停止轮询该任务；状态行更新为终态显示。
- 轮询请求失败（网络错误、非 2xx）时，在日志面板记录错误，不停止轮询，继续按间隔重试。
- 用户可随时通过"暂停轮询"/"恢复轮询"按钮全局控制轮询开关。

### 7.5 状态颜色编码

| 状态 | CSS 类名 | 效果 |
| --- | --- | --- |
| `QUEUED` | `queued` | 灰色（`#9eb4c7`） |
| `RUNNING` | `running` | 蓝色（`#8ecaff`） |
| `CANCELLING` | `cancelling` | 橙色（`#f1cc7f`） |
| `SUCCESS` | `success` | 绿色（`#9cf5bb`） |
| `FAILED` | `failed` | 红色（`#ffb8c2`） |
| `CANCELLED` | `cancelled` | 暗灰（`#d2c39a`） |
| `SUPERSEDED` | `superseded` | 浅灰（`#8f9aa8`） |

### 7.6 手动查询

- 输入任意 `taskId`，点击"查询"或按 Enter 触发 `GET /tasks/{taskId}`，将结果插入（或更新）任务列表，同时在底部响应面板显示原始响应体。
- 若任务已在列表中，刷新该行状态。

### 7.7 取消任务

- 点击操作列"取消"或顶部"取消该任务"按钮，调用 `POST /tasks/{taskId}/cancel`。
- 显示响应体（JSON），并更新该任务行状态为 `CANCELLING` 或 `CANCELLED`。
- 对终态任务重复取消：服务端返回当前终态快照（不报 409 冲突），工具侧正常更新显示。

---

## 8. Tab-3：结果查看器 (Result Viewer)

### 8.1 功能目标

对终态 `SUCCESS` 或业务性 `FAILED` 的任务结果进行**自动校验**和**可视化预览**，帮助测试工程师快速验证：轮廓正确性、坐标换算、利用率数值。

> **范围说明**：本工具的二维板材布局可视化通过**嵌入生产级结果编辑器**（`result_editor/index.html`）实现，通过 `postMessage` 桥接注入 `result` + `sheetTemplates` 数据。本 Tab 同时提供结果摘要、制令标签、失败池列表和自动校验面板。

### 8.2 数据来源

- 从任务监控台点击"查看结果"时，将对应任务的 `result` JSON 注入本 Tab。
- 也可在本 Tab 的"结果 JSON"文本框中直接粘贴 `result` JSON 进行调试。
- 提供"加载实时结果"按钮，根据当前 taskId 重新查询服务端。

### 8.3 布局

```text
┌──────────────────────────────────────────────────────────┐
│  左侧面板（360px）                                        │
│  ┌────────────────────────────────────────────────────┐  │
│  │ 结果摘要（卡片）：任务 ID、状态、利用率、已排/未排等   │  │
│  └────────────────────────────────────────────────────┘  │
│  ┌────────────────────────────────────────────────────┐  │
│  │ 制令标签（卡片）：成功（绿色）/ 失败（红色）标签列表   │  │
│  └────────────────────────────────────────────────────┘  │
│  ┌────────────────────────────────────────────────────┐  │
│  │ 失败池 / 未排零件（卡片）：unplacedParts 列表         │  │
│  └────────────────────────────────────────────────────┘  │
│  ┌────────────────────────────────────────────────────┐  │
│  │ 自动校验（卡片）：V-01 ~ V-11 结果网格              │  │
│  │ 通过/失败计数摘要                                    │  │
│  └────────────────────────────────────────────────────┘  │
├──────────────────────────────────────────────────────────┤
│  右侧面板                                                │
│  ┌────────────────────────────────────────────────────┐  │
│  │ 结果编辑器（iframe 嵌入）        [独立窗口打开]      │  │
│  │ 嵌入式 iframe 加载 result_editor/index.html          │  │
│  │ 通过 postMessage 发送 { type: 'result-editor:load' }  │  │
│  └────────────────────────────────────────────────────┘  │
│  ┌────────────────────────────────────────────────────┐  │
│  │ 结果 JSON（textarea）                               │  │
│  │ [加载 JSON] [加载实时结果]                           │  │
│  └────────────────────────────────────────────────────┘  │
└──────────────────────────────────────────────────────────┘
```

### 8.4 结果摘要卡片

| 字段 | 来源 |
| --- | --- |
| 任务 ID | `result.taskId` |
| 状态 | `taskStatus`（终态判定） |
| 板内利用率 | `result.sheets[0].utilization` 或 `result.utilization`（百分比） |
| 包材利用率 | `result.sheets[0].packageUtilizationRate` 或 `result.packageUtilizationRate`（百分比） |
| 板材数量 | `result.sheets.length` |
| 已排 / 未排 | `placedPartCount / unplacedPartCount` |

### 8.5 制令标签

- 成功制令（绿色标签列表）：显示 `successfulMorders` 每个制令号。
- 失败制令（红色标签列表）：显示 `failedMorders` 每个制令号。

### 8.6 失败池（未排零件列表）

列表展示 `unplacedParts[]`，每行包括：

| 字段 | 说明 |
| --- | --- |
| 制令号 | `morderNo` |
| 物料规格 + contourId + 数量 | 合并显示 |
| 失败原因 | `failureReason`（展示文案）或 `failureDetails[morderNo].errorId` + `message` |

### 8.7 结果编辑器集成

- 工具内置结果编辑器路径推断逻辑：若工具位于 `tool/integrate_test_tool/` 打包路径下，相对路径为 `./result_editor/index.html`；否则为 `../../src/result_editor/index.html`。
- 结果编辑器通过 iframe 嵌入本页右侧，加载后通过 `window.postMessage` 发送 `{ type: 'result-editor:load', payload }`。
- `payload` 结构包含 `taskId`、`taskStatus`、`requestHash`、`sourceRequestHash`、`sheetTemplates[]`、`result`。
- `sheetTemplates` 由请求快照中的 `sheets[]` 映射为编辑器所需格式（含 `sheetId`、`sizeType`、`length`、`width`、`height`、`materialCode`、`utilization`、`packageUtilizationRate`、`partSpacing`、`marginTop/Bottom/Left/Right`、`partCount`、`pbTotalToolList`、`orderResults`、`parts`）。
- 编辑器加载后发送 `result-editor:ready` 消息，工具侧收到后重发 payload。
- 编辑器完成加载发送 `result-editor:loaded` 消息，工具侧记录日志。
- 提供"独立窗口打开"按钮，用 `window.open` 在同一浏览器新窗口打开编辑器并桥接数据。

### 8.8 结果 JSON 文本框

- 大文本框展示当前 `result` 对象的 JSON 格式化文本（含 `taskId` 等外层字段）。
- "加载 JSON"按钮：解析文本框内容，规范化并注入结果查看器。
- "加载实时结果"按钮：根据当前 taskId 重新向服务端查询并加载结果。

---

## 9. Tab-4：预设用例 (Test Cases)

### 9.1 功能目标

提供 18 个覆盖全部验收场景的**快捷测试用例卡片**，测试人员一键点击即可将预设请求体填入请求构造器并发送，无需手动构造参数。

### 9.2 用例列表

#### 分组 A — 提交与状态流转

| AC 编号 | 标题 | 说明 |
| --- | --- | --- |
| AC-01 | 合法请求入队 | 提交合法请求，期望 202 Accepted 并进入 QUEUED |
| AC-02 | 同版本重复提交 | 同一 taskId 再次提交相同请求体，期望命中相同版本快照或缓存结果 |
| AC-03 | 同 taskId 新版本切换 | 同 taskId 轻微调整参数后再次提交，观察服务端生成新 requestHash 并切换最新版本 |
| AC-04 | 状态机流转完整 | 通过轮询观察 QUEUED → RUNNING → SUCCESS/FAILED |

#### 分组 B — 取消与过渡态

| AC 编号 | 标题 | 说明 |
| --- | --- | --- |
| AC-05 | 运行中取消 | 运行中任务发起取消，观察 CANCELLING / CANCELLED |
| AC-06 | CANCELLING 过渡态 | 取消后继续轮询，直到最终 CANCELLED |
| AC-07 | 终态取消返回快照 | 对 SUCCESS / FAILED / CANCELLED 终态任务重复取消，期望返回当前终态快照而非 4xx |

#### 分组 C — 结果结构与引用

| AC 编号 | 标题 | 说明 |
| --- | --- | --- |
| AC-08 | result 必填字段 | 成功结果应包含 sheets、contours、unplacedParts |
| AC-09 | contourId 引用完整 | 校验 contours 与 parts/unplacedParts 引用一致 |
| AC-10 | utilization 取值范围 | 检查板材和整体利用率是否在 [0,1] |
| AC-11 | 坐标轴原点校验 | 验证坐标系是否遵循 bottom-left 原点约定（通过 V-07 校验） |

#### 分组 D — 约束与边界

| AC 编号 | 标题 | 说明 |
| --- | --- | --- |
| AC-12 | grain 约束遵从 | 验证带方向约束的零件放置是否合法 |
| AC-13 | partSpacing 间距 | 调整 partSpacing 参数后观察最小间距是否满足要求 |
| AC-14 | margin 留边 | 检查板材四边留边区域是否未被占用 |
| AC-15 | 孔洞渲染 | 带孔轮廓结果应正确渲染镂空区域（一期不做孔洞内嵌套排样） |
| AC-16 | 超时任务 FAILED | 超过 timeoutSeconds 后任务应进入 FAILED |

#### 分组 E — 性能 / 并发 / 认证

| AC 编号 | 标题 | 说明 |
| --- | --- | --- |
| AC-17 | 并发提交 | 批量提交多个 taskId，观察任务互不干扰 |
| AC-18 | 缺少 X-Api-Key | 临时清空 API Key 后提交，验证认证失败分支（HTTP 401 UNAUTHORIZED） |

### 9.3 用例卡片界面规格

每个用例卡片显示：

- **标题**：用例名称
- **说明**：对应的 AC 编号与预期行为描述（一两行）
- **AC 编号标签**：右上角显示 `AC-XX` pill
- **[加载]** 按钮：将预设请求体填入请求构造器，但不发送
- **[运行]** 按钮：加载预设请求体并自动发送 POST /nest
- **运行状态**：运行后显示"通过"（绿色）或"失败"（红色）

对 AC-18 用例（缺少 API Key），支持 `configOverride`：发送时临时覆盖全局 apiKey 为空，发送完成后恢复原配置。

### 9.4 预设请求体 SAMPLE_REQUEST

定义在 `SAMPLE_REQUEST` 常量中，`taskId` 为 `NEST-20260512-001`，含 1 块板材（`sheetId` 自动生成，`sizeType=S1`，`2440×1220×18`，`Q235`，`partSpacing=11`，`utilization=0.85`，四边留边 10）和 2 个制令（`MO-240601-001`、`MO-240601-002`），其中第一个制令附带完整 `pbToolList` 示例。

---

## 10. 底部日志面板 (Log Panel)

### 10.1 功能目标

记录本次页面会话内所有 HTTP 请求与响应的摘要，便于问题追踪。

### 10.2 布局

- 固定在所有 Tab 下方，可折叠/展开（默认展开），点击标题栏切换。
- 标题栏显示：标题"HTTP 日志"、日志条数 pill、轮询状态 pill、[清空日志] [导出日志] [收起/展开] 按钮。
- 日志按时间降序显示（最新在上），最大保留 200 条。
- 日志区域最大高度 220px，超出可滚动。

### 10.3 日志条目格式

四列布局：
- `[时间戳]`：`HH:mm:ss` 格式
- `[方法]`：GET/POST，颜色编码（GET 绿色 `#9cf5bb`，POST 蓝色 `#8ecaff`）
- `[URL]`：接口路径（等宽字体，溢出省略号）
- `[结果]`：HTTP 状态码 + 状态文字 + 耗时 ms（成功绿色，失败红色）

### 10.4 操作按钮

- "导出日志"：将日志以纯文本下载为 `.txt` 文件（格式 `[时间戳] 方法 URL → 状态码 耗时ms`）。
- "清空日志"：清除当前会话全部日志。
- "收起/展开"：切换日志体的折叠状态（持久化到 `localStorage`）。

---

## 11. 自动校验引擎

### 11.1 目的

在取得终态 `result` 后，工具自动执行以下业务不变量校验，结果在结果查看器左侧面板以网格方式展示，标题显示"通过 N / 11 通过 · M 失败"。

### 11.2 校验项

| 编号 | 校验项 | 断言逻辑 |
| --- | --- | --- |
| V-01 | unplacedPartCount 一致性 | `result.unplacedPartCount === Σ(unplacedParts[].quantity)` |
| V-02 | failedMorders 与 failureDetails 键集合一致 | `Set(failedMorders) == Set(Object.keys(failureDetails))` |
| V-03 | 失败制令不出现在板材 parts 中 | 对每个失败 `morderNo`，确认不存在于任何 `sheets[].parts[].morderNo` |
| V-04 | 成功制令不出现在 unplacedParts 中 | 对每个成功 `morderNo`，确认不存在于 `unplacedParts[].morderNo` |
| V-05 | parts 关键字段齐全 | 每个 part 的 `morderNo`、`sortNumber`、`processingSequence`、`contourId` 均存在 |
| V-06 | contourId 引用完整 | `sheets[].parts[].contourId` 和 `unplacedParts[].contourId` 均能在 `contours[]` 中找到 |
| V-07 | back 坐标公式一致性 | `back.x ≈ front.x + marginX`、`back.y ≈ sheet.width - (front.y + marginY)`、`back.rotation ≈ -front.rotation`（容差 0.001） |
| V-08 | processingSequence 不重复 | 同一板内 `processingSequence` 集合大小 == 数组大小 |
| V-09 | sortNumber 唯一性 | `morderNo:sortNumber` 组合在全结果中唯一 |
| V-10 | 利用率范围合法 | 整体及每块板的 `utilization`、`packageUtilizationRate` 均在 `[0, 1]` |
| V-11 | sheetId 非空 | 每块板 `sheetId` 非空字符串（直接回传请求中的标识） |

### 11.3 校验状态显示

每项校验以图标 + 标题 + 说明的网格布局显示：
- **通过**（绿色 `✓`）：断言为 true
- **失败**（红色 `×`）：断言为 false
- **跳过**（灰色 `—`）：无可校验数据

---

## 12. 页面技术规范

### 12.1 技术栈

| 层次 | 技术 |
| --- | --- |
| 标记 | HTML5 |
| 样式 | 原生 CSS3（含 CSS 变量、Flexbox、Grid），内联于 `<style>` 块 |
| 逻辑 | 原生 JavaScript（ES2020+），内联于 `<script>` 块 |
| HTTP | `fetch` API + `AbortController`（超时控制） |
| 存储 | `localStorage`（配置、任务列表、最近请求、结果缓存、日志）；`sessionStorage`（请求历史） |
| 桥接 | `window.postMessage`（结果编辑器数据注入） |
| 图形渲染 | 结果编辑器内置 Canvas 2D 渲染（工具本身不实现 Canvas 渲染） |

### 12.2 运行环境

| 项目 | 要求 |
| --- | --- |
| 浏览器 | Chrome 90+、Edge 90+、Firefox 88+（含私有化部署环境内嵌浏览器） |
| 网络协议 | 支持 `file://` 直接打开；`fetch` 使用相对 URL 时需在同域 HTTP 服务下 |
| CORS | 若算法服务与本页域不同，需在服务端配置 CORS（当前服务端固定返回 `Access-Control-Allow-Origin: *`） |

> **私有化说明**：当工具以 `file://` 协议打开时，`fetch` 跨源请求受浏览器限制。建议将工具文件放置于算法服务的静态文件目录下，通过 `http://127.0.0.1:8080/integrate_test_tool.html` 访问，此时同域无 CORS 问题。

### 12.3 主题与外观

- **深色主题（Dark）/ 浅色主题（Light）**切换，默认深色。
- 配色方案基于 CSS 变量（`:root` / `html[data-theme="light"]`），支持一键切换。
- 主题配置存入 `localStorage`，刷新后恢复。
- 页面宽度自适应，在小屏（≤1280px）下切换为单列布局。

### 12.4 Toast 通知系统

- 页面中央固定显示 toast 区域（`toast-region`），最多同时显示 4 条。
- toast 类型：`info`（蓝色系）、`success`（绿色系）、`error`（红色系）。
- toast 2.2 秒后自动消失，带淡入淡出动画。
- 用于：发送请求确认、复制成功提示、配置保存确认、测试用例运行反馈等场景。

### 12.5 本地存储压缩策略

由于 `localStorage` 有配额限制（通常 5–10MB），工具采用分级压缩策略：

1. **第一级**（正常）：保留最大 200 条日志、120 条任务记录（含完整结果和响应体）。
2. **第二级**（精简）：降至 80 条日志、48 条任务（结果中截断 `parts[]` 至 120 条、SVG 预览删除）。
3. **第三级**（最小）：降至 40 条日志、20 条任务（进一步截断 `unplacedParts[]` 至 30 条、删除 `contours[]` 和 `requestSnapshot`）。

存储写入失败时自动降级重试，降级后提示"本地缓存已满，已自动精简"或"本地缓存当前不可写"。配置和最近一次有效请求不受精简影响。

### 12.6 可访问性

- 所有交互按钮必须有语义化 `title` 或 `aria-label`。
- 状态颜色区分同时使用文字标注（不能仅靠颜色传达信息）。
- Toast 区域使用 `aria-live="polite"`。
- 支持键盘操作（Tab 导航中的 Enter 键查询任务）。

---

## 13. 非功能需求

### 13.1 性能

- 轮询最大并发任务数不超过 20 条（超出时暂停最早提交的非活跃任务轮询）。
- 页面初始化至首屏渲染完成时间 < 500ms。
- 结果编辑器 iframe 加载延迟不阻塞本页交互。

### 13.2 稳定性

- 所有网络请求使用 `AbortController` + 可配置超时（默认 30 秒），避免请求无限挂起。
- HTTP Client 支持多 baseUrl 候选列表自动回退：优先用配置的 baseUrl → 当前页 origin → 默认 `http://127.0.0.1:8080`。
- JSON 解析错误（服务返回非 JSON 格式）需 graceful 处理，在日志面板显示原始响应文本，不抛出未捕获异常。
- localStorage 写入失败由三级降级策略兜底，不会因存储满导致页面崩溃。
- 全局未捕获错误由浏览器控制台记录，不弹出 alert 打断测试流程。

### 13.3 可维护性

- 预设用例集中配置在 `TEST_CASES` 常量数组，每项含 `ac`、`title`、`description`、`build()` 函数和可选的 `configOverride`。
- 校验项集中定义在 `validateResult()` 中的 `checks` 数组，新增校验只需追加一项。
- 配置默认值集中定义在 `DEFAULT_CONFIG` 对象。
- 样例请求集中定义在 `SAMPLE_REQUEST` 对象。
- 关键模块（HTTP Client、请求规范化、任务管理、校验引擎、存储管理）函数命名语义清晰。

---

## 14. 文件交付规范

| 文件 | 说明 |
| --- | --- |
| `script/integrate_test_tool/integrate_test_tool.html` | 单文件交付，含所有 HTML/CSS/JS |

---

## 15. 验收标准

| 编号 | 验收项 | 判定方式 |
| --- | --- | --- |
| TA-01 | 工具可在无网络的私有化环境中从 HTTP 服务下加载，无外部 CDN 依赖 | 断开外网后正常打开工具页面 |
| TA-02 | 服务配置（baseUrl、apiKey、轮询间隔、请求超时、主题）保存后刷新页面仍有效 | 刷新后配置不丢失 |
| TA-03 | 表单模式与 JSON 模式双向同步正确，切换后数据一致 | 切换后数据一致 |
| TA-03A | 请求构造器最近一次有效请求在页面刷新或重新打开后仍可自动恢复 | 修改请求后刷新页面或重新打开工具，确认请求内容自动回填 |
| TA-04 | 全部 18 个预设用例（AC-01 ～ AC-18）可加载并执行 | 逐一执行对比预期行为 |
| TA-05 | 幂等用例（AC-02）可观察到第二次请求返回 200 且命中缓存 | 观察响应 JSON 的 taskStatus |
| TA-06 | 任务监控台轮询至终态后停止，并在合理时间内完成状态更新 | 观察状态 badge 颜色变化 |
| TA-07 | 结果查看器对有终态结果的任务正确加载结果编辑器，展示板材布局 | 人工目测 |
| TA-08 | 自动校验引擎 V-01 ～ V-11 全部通过（对正常任务结果） | 查看校验摘要 |
| TA-09 | 坐标换算校验（V-07）对正常任务结果不报失败 | 查看校验摘要 |
| TA-10 | 日志面板正确记录所有 HTTP 请求与状态码，可导出为 .txt | 人工核查导出文件 |
| TA-11 | 预设用例覆盖全部验收场景 | 逐条对照 AC 列表 |
| TA-12 | 深色/浅色主题切换正常，主题配置刷新后仍有效 | 人工操作 |
| TA-13 | 存储降级机制在 localStorage 写满时正常工作，不丢失配置 | 模拟大结果注入触发降级 |
| TA-14 | 请求超时配置生效，超时后请求自动终止并显示超时提示 | 设置极短超时（如 1s）后发送请求 |

---

## 16. 设计决策记录

| 编号 | 决策 | 理由 |
| --- | --- | --- |
| DD-01 | 单文件 HTML，不拆分多 js/css 文件 | 私有化环境下 `file://` 打开无 CORS 限制，零配置，不依赖任何 bundler |
| DD-02 | 不自行实现 Canvas 渲染，通过 iframe + postMessage 桥接结果编辑器 | 二维可视化涉及复杂几何投影、缩放、工具提示等，已有生产级编辑器组件可直接复用；测试工具聚焦数据验证和流程编排 |
| DD-03 | 自动校验引擎内置于工具页 | 减少测试人员手动核对工作量；V-01 ～ V-11 均为确定性公式，适合自动化 |
| DD-04 | 预设用例集中配置在 `TEST_CASES` 常量 | 后续增加新验收用例时，测试工程师只需在常量中追加对象，无需改动渲染逻辑 |
| DD-05 | 请求体发送前做规范化处理（排序、去空字段） | 确保与请求记录去重逻辑一致，避免同一请求因字段顺序不同而被判定为不同请求 |
| DD-06 | 轮询失败不停止轮询 | 网络抖动不应中断测试流程；每个任务独立管理 pollingBusy 状态 |
| DD-07 | 最近一次请求仅缓存"最后一次有效请求" | 测试人员经常需要反复刷新页面或重新打开工具继续联调；只持久化有效请求可兼顾恢复效率与避免无效 JSON 草稿污染 |
| DD-08 | baseUrl 自动推断（优先用 location.origin） | 当工具部署在与算法服务同域的 Web Server 时，无需手动填写地址，降低配置成本 |
| DD-09 | 三级存储降级策略 | localStorage 配额有限（5–10MB），任务结果可能包含大量 contours 和 parts 数据；逐级精简可保证核心功能（配置、最近请求）不受影响 |
| DD-10 | pbToolList 输入支持 JSON 和逗号分隔简写两种格式 | 工具场景中测试人员可能只需要快速录入 `equipmentNo:toolNo`，也可能需要完整 toolName 等字段；同时支持两种格式降低录入负担 |
| DD-11 | POST /nest 响应自动识别两种 Payload 类型（任务快照 vs 终态结果） | 外部 API 文档明确 POST /nest 可能返回 202 任务快照或 200 终态 BusinessResult；工具需自动分流处理，避免测试人员手动判定 |
| DD-12 | 请求历史存储在 sessionStorage 而非 localStorage | 请求历史仅属本会话临时数据，不需要跨会话持久化，避免占用 localStorage 配额 |