# CNC 加工套料算法 PRD（可落地版）

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 将当前套料需求整理为可开发、可测试、可实施、可验收的一期需求基线 |
| 适用对象 | 产品、算法、后端、前端可视化、测试、实施、业务负责人 |
| 当前版本 | V3.2 |
| 更新日期 | 2026-05-30 |
| 修订说明 | 在 V3.1 基础上补充最终板材组合最小废料规则：完整可行套料结果必须在输入的多张、多类型板材组合中选择总板材面积最小的可行组合；废料面积按 `Σ(已生成板材总面积) - Σ(已排零件原始外轮廓面积)` 计算 |
| 关联文档 | `README.md`、`api.md`、`nesting-api.postman_collection.json` |

---

## 2. 背景、目标与非目标

### 2.1 项目背景

甲方排产业务需要从固定规格板材上高效排布多个不规则零件，以提升材料利用率、减少人工排样时间，并将结果用于前端审核和后续下游加工。当前业务已具备订单分流、排产池管理和人工审核能力，缺少一个可异步调用、可并发执行、可回传结构化排样结果的套料算法子系统。

### 2.2 一期业务目标

1. 支持多个不规则零件在多个候选板材规格上的自动套料。
2. 支持异步任务受理、并发运算、任务排队、状态查询和任务取消。
3. 输出可被前端直接渲染的结构化结果，包括轮廓、板材、零件实例、正反面坐标和旋转角度。
4. 在满足几何与工艺硬约束的前提下，优先保证完整制令成板，并保证完整可行结果采用废料面积最少的多张、多类型板材组合。
5. 支持私有化部署，并与外部业务系统完成接口级集成。
6. 套料服务及其详细设计中凡涉及 JSON 解析、序列化与反序列化的环节，统一使用 `nlohmann/json`。

### 2.3 一期成功判定

| 维度 | 成功标准 | 判定方式 |
| --- | --- | --- |
| 任务闭环 | 所有通过接口校验的任务都能进入明确状态并可查询 | `QUEUED/RUNNING/CANCELLING/SUCCESS/FAILED/CANCELLED` 状态可查询 |
| 硬约束执行 | 板材尺寸、边距、零件间距、刀具上限、最小分板数等约束必须 100% 生效 | 以返回结果和测试用例验证 |
| 最小废料组合 | 对所有完整可行结果，最终生成的板材组合必须是输入 `sheets[]` 可形成的多张、多类型组合中总板材面积最小者 | 以组合枚举、总板材面积和回归测试验证 |
| 利用率达标 | 自动触发任务中，除全局唯一尾板外，其余板材利用率必须达到各自板材项阈值 | 以板级 `utilization` 与板材利用率规则验证 |
| 结果可用 | 输出结果可直接驱动前端二维可视化；每块已生成板材需在任务完成前同步生成并上传正/反面 SVG、DXF 文件，查询结果返回四类文件 key，同时保留直接预览 SVG | 以前端联调和文件服务器联调验证 |
| 运行独占性 | HTTP 服务端口必须为单实例独占；端口已被占用时进程不得继续监听或假成功驻留 | 以前后台双启动验证退出码、启动日志和守护重试行为验证 |
| 集成可控 | 私有化部署、配置可管理、异常可定位 | 以部署文档、配置样例、日志和告警验证 |

### 2.4 非目标

以下能力不属于本系统实现范围，由外部业务系统或下游系统负责：

1. 订单接收、订单拆分、排产池建模与触发策略。
2. NC 程序生成、NC 程序修改与下发。
3. 人工审核后编辑结果的自动复核。
4. 订单级工艺编制、夹具策略和机床加工参数生成。
5. 前端对 DXF 的预处理规则定义和图纸质量治理。

---

## 3. 关键术语

| 术语 | 定义 |
| --- | --- |
| 制令 | 以 `morderNo` 标识的一组待生产零件需求 |
| 零件实例 | 某个制令按 `quantity` 展开的单个实际排样对象 |
| 板材 | 输入 `sheets[]` 中定义的某种规格板材，系统可按规格生成多块实际板 |
| 完整成板 | 同一制令的全部零件实例都成功排入结果板材 |
| 失败制令 | 同一制令中存在未排入零件，或因业务规则被整体回退的制令 |
| 业务性失败 | 因利用率不达标、单制令预检失败、局部数据异常等业务原因导致的失败，可返回其他完整成板结果 |
| 系统性失败 | 因超时、服务异常、任务取消等系统原因导致的失败，不返回部分排样结果 |
| 尾板 | 整批任务排样阶段最后完成的一块板材，为全局唯一；尾板最终选用的 `sizeType` 必须是所有兼容板材类型中、对当前尾板布局毛利用率最高的那类，自动触发时仅该唯一尾板可豁免利用率阈值 |
| `minSheetCount` | 同一制令允许的最小分板数量，基于面积最大板材规格估算 |
| 毛利用率 | 按零件外轮廓面积总和计算的利用率 |
| 净利用率 | 按零件外轮廓面积减去孔洞面积后的净面积计算的利用率 |
| 废料面积 | `Σ(已生成板材 width × height) - Σ(已排零件原始外轮廓面积)`；对完整可行结果，零件面积固定，因此最小废料等价于最小总板材面积 |
| 最小废料板材组合 | 在所有满足硬约束并能完整排入目标零件的板材多重集合中，总板材面积最小的组合；组合可包含同一 `sizeType` 多张板，也可混用多个 `sizeType` |

---

## 4. 角色与职责边界

| 角色/系统 | 职责 |
| --- | --- |
| 外部业务系统 | 排产池管理、任务触发、任务查询、人工审核入口、编辑后二次校验、最终结果落库与下游传递 |
| 套料算法服务 | 入参校验、幂等判断、任务排队、轮廓提取、套料计算、结果文件导出、文件上传、结果回传、缓存管理、状态查询、取消控制 |
| 工艺/排产审核员 | 在外部业务系统中查看可视化结果、执行平移/旋转/删除/临时拖入失败零件等人工调整 |
| HTML 可视化组件 | 基于算法返回 JSON 渲染二维布局，并承接人工编辑动作 |
| 下游系统 | 接收业务系统校验通过后的板材坐标与关联信息，进入后续加工环节 |

### 4.1 系统边界原则

1. 本系统提供“算”和“回传”能力，不负责排产池策略、人工编辑复核和下游程序修改。
2. 本系统输出的是结构化排样数据与板材结果文件（SVG/DXF），不输出 NC 程序。
3. 人工编辑只发生在外部业务系统和可视化组件中，本系统不提供编辑后的坐标回写接口。
4. 若人工编辑改变了排样布局，必须由外部业务系统重新执行刀具、间距、可加工性等校验。

---

## 5. 业务范围

### 5.1 In Scope

1. 通过 HTTP/JSON 接收套料任务。
2. 从 DXF 链接或本地绝对路径提取零件轮廓与孔洞。
3. 在多个板材规格上完成自动套料（零件仅排布于板面，不嵌套进其他零件的孔洞）。
4. 返回板材结果、零件坐标、旋转角度、利用率、失败明细，以及每张板正/反面 SVG/DXF 文件 key。
5. 支持任务并发、队列、状态查询、取消、缓存与幂等。
6. 交付可用于 Web 审核的 HTML5 可视化组件源码。

### 5.2 Out of Scope

1. 订单分流、优先级排序和排产池触发阈值。
2. 对图纸进行人工修复或自动补图。
3. 编辑后自动重算、自动重校验或自动修正结果。
4. NC 编程策略输出与机床联机控制。

---

## 6. 业务流程概述

1. 外部业务系统按材质、厚度等加工属性将零件分配到排产池。
2. 业务系统选择一批可共同套料的制令，调用 `POST /nest` 提交任务。
3. 套料算法服务执行入参校验、单制令预检、幂等判断、入队和并发调度。
4. 轮廓提取模块解析 DXF，识别外轮廓、孔洞、包围盒并写入轮廓缓存。
5. 套料模块根据硬约束和优化目标生成板材布局。
6. 套料结果组装后，服务需先为每张板同步落地正/反面 SVG 与 DXF 文件到本地，再调用文件上传接口上传文件服务器并回填 file key。
7. 算法服务将包含结构化结果与各板正/反面 SVG/DXF 文件 key 的终态结果通过查询接口回传给业务系统，业务系统驱动前端可视化。
8. 对未完整成板的制令，业务系统可将其重新放回排产池，等待下次任务。
9. 审核员在外部系统中可对结果做人工调整，但所有编辑后的结果都必须提交业务系统二次校验。
10. 外部系统二次校验通过后，业务系统落库并传递下游系统。

---

## 7. Mermaid 需求用例图

说明：Mermaid 当前没有稳定统一的 UML 用例图语法，本 PRD 使用 `flowchart` 表达“参与者 - 用例 - 结果”关系，便于在 Markdown 中直接渲染。

```mermaid
flowchart LR
  classDef actor fill:#ffffff,stroke:#333333,stroke-width:1px,color:#111111;
  classDef usecase fill:#eef6ff,stroke:#1d70b8,stroke-width:1px,color:#111111;

  BS[外部业务系统]
  Reviewer[工艺/排产审核员]
  Downstream[下游系统]

  UC1(提交套料任务)
  UC2(校验参数与幂等)
  UC3(队列调度与并发执行)
  UC4(DXF轮廓提取)
  UC5(执行套料优化)
  UC6(查询任务状态)
  UC7(取消任务)
  UC8(返回套料结果与失败明细)
  UC9(可视化审核)
  UC10(编辑后二次校验)
  UC11(传递下游加工数据)

  BS --> UC1
  UC1 --> UC2 --> UC3 --> UC4 --> UC5 --> UC8
  BS --> UC6
  BS --> UC7
  UC8 --> UC9
  Reviewer --> UC9 --> UC10 --> UC11 --> Downstream
  BS --> UC10

  class BS,Reviewer,Downstream actor;
  class UC1,UC2,UC3,UC4,UC5,UC6,UC7,UC8,UC9,UC10,UC11 usecase;
```

---

## 8. 核心业务场景

| 编号 | 场景 | 触发方 | 前置条件 | 成功结果 |
| --- | --- | --- | --- | --- |
| UC-01 | 自动触发套料 | 外部业务系统 | 已完成排产池筛选，具备合法板材与制令数据 | 任务进入状态机，输出排样结果或失败明细 |
| UC-02 | 手动加急套料 | 外部业务系统/审核员 | 某些零件交期紧急或多次自动套料失败 | 在豁免利用率目标的前提下返回可加工结果 |
| UC-03 | 任务状态查询 | 外部业务系统 | 已取得 `taskId` | 可查询队列位置、执行状态、终态结果 |
| UC-04 | 任务取消 | 外部业务系统 | 任务处于 `QUEUED`、`RUNNING` 或 `CANCELLING` 的最新版本 | 队列中任务直接 `CANCELLED`；运行中任务经 `CANCELLING` 进入 `CANCELLED`，且不返回部分结果 |
| UC-05 | 业务性失败回传 | 套料算法服务 | 至少存在一个失败制令 | `taskStatus=FAILED`，但返回其他完整成板结果 |
| UC-06 | 人工审核与二次校验 | 审核员/外部业务系统 | 已取得可视化结果 | 编辑后的结果由外部系统复核通过并传递下游 |

---

## 9. 功能需求

### FR-01 任务接入与参数校验（P0）

#### FR-01 需求说明

1. 套料服务提供 `POST /nest` 作为唯一任务提交入口，采用异步受理模式。
2. 请求必须包含 `taskId`、`triggerType`、`sheets[]`、`productionOrders[]` 等关键字段。
3. 以下情况直接拒绝请求并返回 HTTP 400，不进入任务状态机：
   1. `productionOrders` 中存在重复 `morderNo`。
   2. `sheets` 数组为空。
   3. 任一制令的 `marginX` 或 `marginY` 为负数（等于 `0` 视为无余量，合法）。
   4. 必填字段缺失或格式不合法。
   5. 任一板材项 `utilization` 传入值不在 `[0, 1]` 范围内（`0` 合法，表示该板材不限利用率下限）。
   6. 任一板材项 `partSpacing` 传入值为负数（`0` 代表零件轮廓可紧贴，合法）。
   7. `triggerType` 不为 `"1"` 或 `"2"`，返回错误码 `UNSUPPORTED_TRIGGER_TYPE`。
4. `quantity = 0` 的制令跳过，不参与套料；若跳过后无有效制令，则整体返回 HTTP 400，错误码 `NO_VALID_ORDERS`。
5. 若单个制令的 `pbToolList` 按 `toolNo` 去重后的刀具数量超过 24，则该制令在**预检阶段**直接判定为制令级失败，写入 `failedMorders` 和 `failureDetails`，但不触发请求级 HTTP 400。
6. 对外请求字段统一为 `planarGraphKey`，表示平面图形文件标识。服务端按以下三种模式逐级判断获取 DXF 内容：
    1. **URL 模式**：若 `planarGraphKey` 以 `://` 开头（如 `http://`、`https://`、`file://`），则直接通过 URL 下载 DXF 文件。`://` 前缀校验仅允许 `http://`、`https://` 或 `file://` 开头；其他 scheme（如 `ftp://`）返回请求级 HTTP 400。
    2. **本地绝对路径模式**：若 `planarGraphKey` 不以 `://` 开头，且为操作系统可识别的绝对路径，则通过本地文件系统读取 DXF 文件。
    3. **文件 Key 解析模式**：若 `planarGraphKey` 既不包含 `://` 也非本地绝对路径（即为非绝对路径的文件 key），则调用 FB-MES V1.2 文件预览接口获取下载 URL。文件预览接口的完整 URL 由全局配置 `contour.apsFilePreviewUrl` 配置（`POST {apsFilePreviewUrl}`），请求 `application/json`、请求体为 JSON 字符串数组 `["<planarGraphKey>"]`，从响应 `data[0].url` 字段提取文件的下载 URL；再通过该 URL 下载 DXF 文件。文件预览接口的详细定义见 `doc/input/FB-MES接口调用_V1.2.md`。
    若远程不可访问或本地文件不存在，仅该制令失败，任务可继续执行。

#### FR-01 细化规则（实现必须遵守）

| 编号 | 规则 |
| --- | --- |
| FR01-R1 | `marginX`、`marginY` 单边余量为 `0` 合法，表示该方向无余量扩展 |
| FR01-R2 | `sheets[].partSpacing` 为 `0` 合法，表示零件轮廓（含 `marginX` / `marginY` 扩展后）可贴合 |
| FR01-R3 | 单张板材的 `utilization` 有效范围 `[0, 1]`；`0` 表示该板材不限利用率下限；不传则使用 `config.json` 中 `defaultMinUtilizationRate` 作为该板材默认值 |
| FR01-R4 | `timeoutSeconds` 有效范围 `[1, 3600]`；不传则使用 `defaultTimeoutSeconds` |
| FR01-R5 | **FR-01 第5条（单制令刀具预检）** 与 **FR-04 硬约束4（板级总刀具统计）** 是两个独立规则：前者在预检阶段对单制令 `pbToolList` 按 `toolNo` 去重后检查，后者在排样后对单板 `pbTotalToolList` 按 `toolNo` 去重后检查 |
| FR01-R6 | api.md §7.1 中 `TOOL_LIMIT_EXCEEDED` 行已确认删除；`TOOL_LIMIT_EXCEEDED` 仅保留在 §7.2 业务结果错误码中 |

#### FR-01 验收标准

1. 输入包含重复 `morderNo` 时，接口返回 HTTP 400，且任务不入队。
2. 输入仅包含 `quantity=0` 的制令时，接口返回 HTTP 400，错误码 `NO_VALID_ORDERS`。
3. 单制令刀具数超限时，该制令出现在 `failedMorders` 中，其他合法制令仍可正常排样；任务整体**不**返回 HTTP 400。
4. DXF 获取失败时，失败原因以 `failureDetails` 体现，不影响其他制令的处理。
5. 任一 `sheets[].utilization = 1.2` 时返回 HTTP 400，错误码 `INVALID_REQUEST`；`sheets[].utilization = 0` 时合法，自动触发任务对该板材不受利用率阈值约束。
6. 单制令 `pbToolList` 按 `toolNo` 去重后超过 24 时，该制令出现在 `failedMorders` 中，任务整体**不**返回 HTTP 400。

### FR-02 任务状态机、并发与幂等（P0）

#### FR-02 需求说明

1. 任务状态必须支持 `QUEUED`、`RUNNING`、`CANCELLING`、`SUCCESS`、`FAILED`、`CANCELLED`。
2. 服务必须支持任务队列和并发执行；队列容量、并发数通过配置文件控制。
3. 队列满时，服务直接返回 HTTP 429，错误码为 `QUEUE_FULL`。
4. 幂等规则采用 `taskId + requestHash` 联合幂等。
5. `requestHash` 的规范化规则如下：
   1. 计算时排除 `taskId` 字段。
   2. `productionOrders` 按 `morderNo` 升序排序；每个制令的 `pbToolList` 按 `toolNo` 升序排序后参与 hash。
   3. `sheets` 按 `sizeType`、`sheetId` 升序排序。
   4. 浮点数统一保留 3 位小数（四舍五入）。
   5. 采用 SHA-256，输出完整 64 位十六进制字符串。
6. 相同 `taskId` 且 `requestHash` 相同的重复请求，必须直接命中缓存，不重新计算。
7. 相同 `taskId` 但 `requestHash` 不同，视为同一业务任务的新版本；处理规则如下：
   - 旧任务在 `QUEUED`、`RUNNING` 或 `CANCELLING`：先触发取消流程，再受理新版本任务。
   - 旧任务已处于终态（`SUCCESS`/`FAILED`/`CANCELLED`）：直接受理新版本任务；旧结果保留在缓存中，不被覆盖。`GET /tasks/{taskId}` 始终只返回最新版本的结果，外部系统若需关联历史版本应自行保存对应的 `requestHash`。
8. 服务必须提供 `GET /tasks/{taskId}` 用于查询任务状态，提供 `POST /tasks/{taskId}/cancel` 用于取消任务。
9. `taskCacheCapacity` 为任务缓存**终态条目数**的容量基线（按 `taskId + requestHash` 键对计数）；超出后按 LRU 策略淘汰最久未访问的终态条目。活跃版本（`QUEUED/RUNNING/CANCELLING`）不参与 LRU 候选，因此总条目数可短时高于该值。

#### FR-02 细化规则（实现必须遵守）

| 编号 | 规则 |
| --- | --- |
| FR02-R1 | `GET /tasks/{taskId}` 始终返回该 `taskId` 的**最新版本**任务状态与结果 |
| FR02-R2 | `CANCELLING` 状态下，主控进程等待当前工作单元安全停止后方可写入 `CANCELLED`；等待超过 30s 强制终止 |
| FR02-R3 | 缓存条目必须包含：`taskId`、`requestHash`、完整请求体快照、完整结果体、状态、提交/完成时间戳；不缓存 DXF 原始文件 |
| FR02-R4 | `QUEUED` 状态下收到取消请求，任务无需经过 `CANCELLING` 中间状态，**直接写入 `CANCELLED`**（因无运行中工作单元需等待） |
| FR02-R5 | 若某 `taskId` 的最新**终态**版本被 LRU 淘汰，则后续 `GET /tasks/{taskId}` 与 `POST /tasks/{taskId}/cancel` 统一返回 `TASK_NOT_FOUND`；活跃版本不得被 LRU 淘汰 |

#### FR-02 验收标准

1. 重复提交相同请求时，第二次请求直接命中缓存结果。
2. 队列已满时，接口返回 HTTP 429，且不新增任务记录。
3. 新版本任务提交后，旧版本任务（`QUEUED/RUNNING`）可被自动取消并进入终态。
4. `GET /tasks/{taskId}` 可查询到完整状态流转信息与终态结果。
5. 同一 `taskId` + 不同 `requestHash` 重复提交（旧任务已终态）时，新任务正常入队，旧结果不被覆盖。

### FR-03 DXF 轮廓提取与缓存（P0）

#### FR-03 需求说明

1. 轮廓提取模块负责从 DXF 中识别外轮廓、孔洞、包围盒和完整几何 primitive 序列。
2. 支持实体类型至少包括 `LINE`、`ARC`、`CIRCLE`、`LWPOLYLINE`、`SPLINE`。
3. 输入 DXF 统一按 mm 处理；若源图纸单位不是 mm，导入后统一换算为 mm。DXF 单位读取优先级：`$INSUNITS` 变量 → 文件头注释 → 默认 mm。一期必须支持以下 `$INSUNITS` 值及换算系数：`0`（无单位，视为 mm，系数 1）、`1`（英寸，系数 25.4）、`4`（毫米，系数 1）、`5`（厘米，系数 10）、`6`（米，系数 1000）；遇到不在支持列表内的 `$INSUNITS` 值时，**记录 WARN 日志并降级为默认 mm，不因此使该制令失败**（HC-02 已确认：降级 mm + WARN 日志，不扩展支持范围）。
4. 轮廓识别规则如下：
   1. 拓扑上最外层的闭合轮廓为唯一外轮廓。
   2. 被外轮廓完全包含的闭合轮廓识别为孔洞。
   3. 存在多个并列顶层外轮廓时，判定为非法图纸，该制令失败，错误码 `DXF_PARSE_FAILED`。
   4. 开口轮廓、自交轮廓直接报错；上述错误均为**制令级失败**，不触发请求级 HTTP 400。
   5. 图层过滤策略（双层兜底）：
      - **关键字排除**：自动忽略图层名含 `annotation`、`dimension`、`text`、`title`（大小写不敏感）的图层，以及 `DEFPOINTS` 图层。
      - **白名单兜底**：若 `config.json` 中 `allowedLayerNames` 非空，则仅处理白名单内的图层，忽略其他所有图层；白名单为空（默认）时采用关键字排除模式。
5. `LINE`、`POLYLINE`、`LWPOLYLINE`、`ARC`、`CIRCLE`、`SPLINE` 必须以原始 primitive 语义写入轮廓缓存；`curveFlattenTolerance`（mm）若被几何内核使用，只能用于套料 worker 内部的瞬时求解视图构建，不得改变 `.ctr` 主缓存内容。
6. 轮廓缓存键为 DXF 文件**内容的 SHA-256 哈希**（与 URL/路径无关）；相同内容不同 URL 的 DXF 复用同一缓存条目。缓存存储目录由全局 `config.json -> contour.cacheDir` 控制（见 §12.3）。
7. 轮廓缓存条目需包含 `contour_id`、`dxfContentHash`、`boundingBox`、`geometry`（`SemanticContourJson` 极简投影）等结构化信息；其中几何内容以 `geometry.r[]` 形式承载外环和孔洞的语义原语序列，不再要求 `outerContour` / `holes` 作为主契约。
8. DXF 文件大小不得超过 `maxDxfFileSizeMB`（配置项，默认 50 MB）；超出则该制令失败，错误码 `DXF_PARSE_FAILED`。

#### FR-03 细化规则（实现必须遵守）

| 编号 | 规则 |
| --- | --- |
| FR03-R1 | 缓存命中流程：先下载/读取 DXF → 计算内容 SHA-256 → 查询缓存；命中则直接返回缓存，不重新解析 |
| FR03-R2 | 缓存条目过期以 `contour.cacheExpireHours` 从**最后访问时间**计算（LRU 语义），非创建时间 |
| FR03-R3 | 轮廓几何坐标系为 DXF 原始坐标系（未平移/缩放）；写入 `.ctr` 时可做局部原点归一化，但不得改变 primitive 类型与几何语义 |
| FR03-R4 | 轮廓 ring 方向标准化：外轮廓逆时针（CCW），孔洞顺时针（CW），确保 `contains` 拓扑判断一致性 |
| FR03-R5 | 若套料阶段需要离散点列、采样点或 NFP 输入轮廓，只能由套料 worker 基于 `.ctr` 瞬时派生，不得回写缓存或覆盖对外结果语义 |

#### FR-03 验收标准

1. 同一 DXF 内容被多个制令引用时，只解析一次并复用同一轮廓缓存。
2. 非法图纸导致的失败仅影响对应制令，不应导致整个批次请求级拒绝。
3. 返回结果中每个零件实例都能通过 `contourId` 关联到根节点 `contours[]`。
4. 返回结果中的 `geometry` 必须仍然保留 `ARC/CIRCLE/LWPOLYLINE bulge/SPLINE` 等原始 primitive 语义，不得因为套料求解而退化为点列。
5. 超大 DXF 文件（超过 `maxDxfFileSizeMB`）被拒绝，仅影响当前制令，其他制令正常执行。

### FR-04 套料优化引擎（P0）

#### FR-04 硬约束

1. 所有零件允许任意角度旋转，角度步长由 `rotationAngleStep` 控制，可选值为 `1.0`（度）、`0.1`（度）、`0.01`（度）。旋转中心为零件**原始包围盒中心**。
2. 套料结果必须满足板材宽高、四边留边、零件几何边界和最小净间距约束。间距约束以**两零件原始轮廓的最近点欧氏距离**度量，最小阈值由第3条保守近似公式给出；排样引擎**不对零件轮廓执行 Minkowski 几何膨胀**，保守近似阈值即为合规下界。
3. 两个零件之间的**最小安全净间距阈值**（最近点距离下界）采用保守近似规则：

   `minSafeGap(A, B, sheet) = max(marginX_A, marginY_A) + sheet.partSpacing + max(marginX_B, marginY_B)`

   此处 `marginX` / `marginY` 为制令单边余量，`sheet.partSpacing` 为当前板材项的零件最小间距；上述公式给出的是两轮廓最近点允许的最小距离阈值，不是平移量。

4. 每块板上刀具约束以 `pbToolList` 的 `toolNo` **合并去重**为口径：将板上所有零件的 `pbToolList` 取并集并按 `toolNo` 去重后，板级总刀具类型数**不得超过 24**。响应字段统一返回 `pbTotalToolList`，表示该板实际使用的去重后总刀具清单。
5. **不做零件内嵌套套料**：零件仅排布于板面可用区域，不嵌套进其他零件的孔洞内。孔洞仍需正确识别和渲染（用于轮廓净面积计算和可视化镂空表现），但不作为排样子问题空间。一期不实现 `minHoleInscribedCircleDiameter` 和 `maxHoleNestingDepth` 相关的嵌套逻辑。
6. 同一批次可混用多种板材规格，板材视为供应充足；`minSheetCount` 是同一制令必须分散到的**最少板数下界**，算法不得将某制令的全部零件集中到少于 `minSheetCount` 块板上。最终完整可行结果不得只依据单次贪心开板顺序定型，必须对输入 `sheets[]` 可构成的多张、多类型板材组合执行最小废料校验。
7. `minSheetCount` 的计算基准固定为输入 `sheets[]` 中面积最大的板材规格，计算公式为：

   `minSheetCount = ceil(quantity / maxPlacementsOnLargestSheet)`

   其中 `maxPlacementsOnLargestSheet` 使用**精确几何 Trial-Placement 估算**：在最大板材的可用区域（扣除四边留边）内，以实际零件多边形（含 `marginX` / `marginY` 扩展 + 当前板材 `partSpacing` 间距）执行贪心试放，记录能放入的最大数量。若试放阶段发现任何合法摆放方案都无法将制令全部零件分散到 `minSheetCount` 块板以上，该制令判定为失败。

8. 同一制令必须先满足 `minSheetCount` 分散约束，再在该约束下尽量集中到更少的实际板材上。

#### FR-04 优化目标优先级

在满足所有硬约束的前提下，算法按如下优先级比较候选解：

1. 最大化完整成板制令数。
2. 若相同，则最大化完整成板零件总数。
3. 若仍相同，且存在多个完整可行方案，则最小化总板材面积，即最小化废料面积。
4. 若仍相同，则最小化总板数。
5. 若仍相同，则最大化整体毛利用率，并按确定性几何 tie-break 保持结果可复现。

#### FR-04 验收标准

1. 任一返回板材上都不存在轮廓重叠、越界或刀具超限。
2. 同一任务输入不同板材组合时，算法必须先保证完整成板，再选择总板材面积最小的可行板材组合；例如两张小板总面积小于一张大板且均可完整排入时，必须选择两张小板组合。
3. 一期不做孔洞嵌套，所有零件仅排布于板面可用区域。
4. 不允许通过无上限增加板数来规避 `minSheetCount` 规则。

### FR-05 完整成板判定与失败语义（P0）

#### FR-05 需求说明

1. 同一制令必须“整体成功或整体失败”。
2. 若某制令出现部分零件已排、部分零件未排，则该制令整体判定为失败：
   1. 已排入板材的该制令零件必须从 `sheets[].parts` 中移除。
   2. 移除后腾出的空间**允许**被同一任务中其他尚未完整成板的制令继续填充（HC-04 已确认）；跨任务不允许复用余料空间。
   3. 失败制令写入 `failedMorders` 和 `failureDetails`。
3. 余料回填执行规则：首轮排样完成后，若存在失败制令释放了板面空间，算法须对同任务内仍有未排实例的制令发起回填迭代；回填新增的制令若再次部分失败，同样整体回退并释放空间进入下一轮迭代；迭代持续至无更多制令可填入或所有剩余制令均已整体回退。每次回填均须满足全部硬约束。
4. 失败语义分为两类：
   1. 业务性失败：如利用率不达标、单制令预检失败、DXF 不可用等。`taskStatus=FAILED`，但允许返回其他完整成板结果。
   2. 系统性失败：如超时、服务异常、任务取消等。不返回部分结果。
5. 自动触发任务必须校验利用率目标；手动触发任务仅豁免利用率目标，不豁免尺寸、边距、间距、刀具和几何约束。

#### FR-05 验收标准

1. 存在失败制令时，`successfulMorders` 与 `failedMorders` 的归属准确且互斥。
2. 同一制令若未完整成板，其任何零件都不会出现在最终 `sheets[].parts` 中。
3. 系统超时或取消时，接口不返回局部排样结果。
4. 手动触发下，利用率不达标不构成失败，但其他硬约束仍必须生效。
5. 余料回填执行后，若有新制令成功完整排入，该制令出现在 `successfulMorders` 中，不出现在 `failedMorders` 中。

### FR-06 利用率与尾板规则（P0）

#### FR-06 需求说明

1. 服务必须输出每张板的 `utilization` 与 `packageUtilizationRate`，并可按需要保留任务级统计指标。
2. 计算口径如下（HC-01 已确认：分母为板材总面积）：
   1. `utilization = 各零件投影面积之和 / 板材总面积`
   2. `packageUtilizationRate = 各零件包围盒面积之和 / 板材总面积`
   3. 「板材总面积」定义为 `width × height`，**不扣除四边留边**。
3. 自动触发任务的利用率达标规则以板级 `utilization` 为准。
4. 除尾板外，每块板的 `utilization` 都必须大于等于该板对应输入板材项的最低目标利用率 `sheets[].utilization`。
5. 尾板为整批任务中全局唯一且最后完成的一块板。如果整个任务仅排出 1 块板，则该板自动视为尾板。算法必须在所有材料、厚度兼容且能容纳当前尾板布局的板材类型中，选择使尾板毛利用率最高的 `sizeType`；若有并列，则依次按尾板局部毛利用率一致前提下板材面积更小、`sizeType` 字典序更小决策。结果组装器输出 `result.sheets` 时必须保持成板顺序，末尾元素即为尾板，不得再按最低单板利用率重排或将其它板任意视作尾板。

#### FR-06 验收标准

1. 至少返回板级 `utilization` / `packageUtilizationRate`；若保留整体利用率统计，其汇总口径必须与板级结果一致。
2. 自动触发时，只允许末尾唯一尾板豁免板材项 `utilization` 阈值；非尾板低于阈值必须判定失败，不得按“最低利用率板”或其它临时规则改判。
3. 手动触发时，不因利用率不足而判定失败。

### FR-07 结果输出与坐标换算（P0）

#### FR-07 需求说明

1. 结果输出必须包含：任务基本信息、整体统计、成功/失败制令、轮廓数据、板材数据、零件实例数据。
2. 每个零件实例必须同时返回正面和反面的坐标与角度。
3. 坐标原点固定为板材左下角，记为 `bottom-left`。
4. 正面坐标：`front.x/front.y` 表示零件余量矩形左下角参考点 `P` 在板材坐标系中的位置；其中 `P = Q - (marginX, marginY)`，`Q` 为零件未旋转时原始外接矩形左下角。
5. 反面坐标统一按以下规则计算：

   `back.x = Qx`

   `back.y = sheet.width - Qy`

   `back.rotation = -front.rotation`

6. 其中 `front.rotation` / `back.rotation` 的取值范围为 `[-180, 180]`，正值表示逆时针、负值表示顺时针；结果保留 3 位小数。`h_rotated` 仅用于派生旋转后包围盒与越界校验，不参与正式输出坐标公式。
7. `sortNumber` 编号规则：
   - 从 `1` 开始，同一制令下跨所有板材连续累加。
   - 跨板顺序按 `sheetNo` 的生成顺序（即板材被分配零件的先后顺序）递增。
   - `morderNo + sortNumber` 组合必须全局唯一。
8. `processingSequence` 编号规则：
   - 为单块板内的确定性加工顺序，从 `1` 开始，同板内连续不重复。
   - 每张板按正面包围盒自下向上分行、行内从左向右扫描。制令按首次出现的位置分组，组内保持扫描顺序，按组展开后从 1 到 N 连续编号。
   - 此字段仅作为下游可追溯的确定性序号，实际加工顺序由 NC 系统自行决定。
9. 所有轮廓定义通过根节点 `contours[]` 返回，板材中的零件实例通过 `contourId` 引用，避免重复传输几何数据。
10. 为支持前端失败池渲染，终态结果必须返回 `unplacedParts[]`，作为当前任务唯一的未排零件数据源。
11. `unplacedParts[]` 每个元素至少包含 `morderNo`、`materialSpecification`、`contourId`、`quantity`、`pbToolList`、`marginX`、`marginY`、`failureReason`；其中 `failureReason` 需与 `failureDetails[morderNo]` 保持一致。
12. `unplacedPartCount = Σ(unplacedParts[].quantity)`；在一期“失败制令整体回退”规则下，凡出现在 `failedMorders` 的制令，其全部实例都必须出现在 `unplacedParts[]` 中；成功制令不得出现在 `unplacedParts[]` 中。
13. 响应中的 `sheetId` 必须与请求板材项 `sheetId` 保持一致；每块实际生成的板在任务内**首次被分配零件时**生成唯一 `sheetNo`，格式为 `PB{yyMMdd}{ns当日时间戳}`，例如 `PB2605051278728728782`。尾板就是求解阶段最后完成并位于 `result.sheets` 末尾的一块板，不得按最低单板利用率重新选择。`sheetNo` 在单任务内全局唯一，跨并发工作单元需使用锁或原子操作保证同一时刻不重复生成。
14. 查询接口终态结果不再返回 `frontPreviewSvg` / `backPreviewSvg` 字段；结果编辑插件中的正反面预览 SVG 必须基于 `contours[] + sheets[].parts[]` 在本地临时生成。
15. 本地临时预览中的零件序号必须与 `processingSequence` 保持一致，按本板制令组依次连续编号。`result.sheets[].parts[]` 也必须按 `processingSequence` 升序输出。
16. 本地临时预览的每个序号标识样式统一为“圆形底色 + 圆心数字文本”；标识锚点应落在零件**有效区域中部可见位置**，不得落入孔洞、板外或零件外部。若零件几何中心不可用，需回退到该零件有效区域内的最近可用点。
17. 每块已生成板材在任务进入终态前，必须同步生成四个本地结果文件：`front.svg`、`back.svg`、`front.dxf`、`back.dxf`；推荐路径为 `{taskArtifactDir}/{taskId}/{sheetNo}/`。
18. 全局配置顶层 `debugMode` 必须控制上述本地结果文件的保留策略：`true` 时保留 nesting 模块生成的 `svg/dxf` 文件用于排查；`false` 时在任务成功写入终态结果后自动删除这些本地文件。
19. 本地文件生成完成后，服务必须按固定 HTTP 上传接口逐个上传文件，并从上传响应中提取文件服务器 key；该 key 在系统内部统一命名为 `fileKey`。上传接口完整 URL 由全局配置 `fileUpload.fileCommitHost` + 固定路径 `/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload` 拼接构成（即 `POST {fileCommitHost}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload`），请求方式为 `POST`，请求体类型为 `multipart/form-data`，表单字段名为 `multipartFiles`；单文件上传时从响应数组首元素提取当前文件 key（字段 `fileKey`）。文件上传接口的详细定义见 `doc/input/FB-MES接口调用_V1.2.md`。
20. 查询接口终态结果中，每块板必须返回 `panelFrontSvgFileKey`、`panelBackSvgFileKey`、`panelFrontDxfFileKey`、`panelBackDxfFileKey` 四个字段，取值为文件上传接口返回的 key。
21. 文件上传失败、上传响应缺少 key、或任一板材四个文件 key 未齐备时，任务不得进入 `SUCCESS` 或可返回 `result` 的业务性 `FAILED`；该场景按系统性失败处理，不返回部分结果。
22. 当顶层 `debugMode = false` 时，仅允许在任务成功写入终态结果后删除本地 `front.svg`、`back.svg`、`front.dxf`、`back.dxf`；失败、取消、上传异常场景不得通过自动删除本地文件掩盖排障信息。

#### FR-07 细化规则（实现必须遵守）

| 编号 | 规则 |
| --- | --- |
| FR07-R1 | `front.x` / `front.y` 为余量矩形左下角参考点 `P` 的坐标；`P = Q - (marginX, marginY)`，`Q` 为原始零件外接矩形左下角，板材原点固定为左下角 |
| FR07-R1A | `back.x` / `back.y` 与 `back.rotation` 必须按 `Q` 点镜像规则计算；不得混用 `P` 点与旋转后 AABB 左下角两套口径 |
| FR07-R2 | 单板 `utilization` 中"已排零件投影面积"使用**原始 DXF 轮廓面积**（不扩展 `marginX` / `marginY`） |
| FR07-R3 | 若输出整体利用率汇总，则应按所有已生成板材加权平均：`Σ(零件面积) / Σ(板材面积)` |
| FR07-R4 | `unplacedParts[]` 为终态结果标准字段；无失败制令时必须返回空数组 `[]`，不得省略 |
| FR07-R5 | `unplacedParts[]` 按 `morderNo` 升序排序；同一 `morderNo` 下按 `contourId` 升序排序，保证渲染顺序确定 |
| FR07-R6 | 前端失败池渲染仅依赖 `unplacedParts[]` 与 `contours[]`，不要求调用方回看原始请求体重建未排零件 |
| FR07-R7 | 结果编辑插件中的正反面预览 SVG 仅面向板材结果预览，不替代 `contours[]` 与 `sheets[].parts[]` 的结构化契约；前端编辑态仍须以结构化字段为准，SVG 只作为预览表现层 |
| FR07-R8 | 本地临时生成的正面预览 SVG 视图基准与板材坐标一致，展示内容以当前板材正面布局为准；反面预览 SVG 以同一板材的反面坐标规则展示镜像布局，板材原点语义不得与 `front/back` 坐标契约冲突 |
| FR07-R9 | SVG 序号标识使用单板加工号 `1..N`，与制令分组后的清单一致；当板内无零件时，结果编辑插件仍需生成合法 SVG，但不绘制序号标识 |
| FR07-R10 | `panelFrontSvgFileKey` / `panelBackSvgFileKey` / `panelFrontDxfFileKey` / `panelBackDxfFileKey` 为终态结果标准字段；仅当对应文件上传成功并取得 key 后才允许返回终态 `result` |
| FR07-R11 | 文件上传顺序固定为“先本地落盘、后 HTTP 上传、再回填 key、最后写入终态结果”；不得先返回结果再异步补 key |
| FR07-R12 | 文件上传接口完整 URL 由全局配置 `fileUpload.fileCommitHost` + 固定路径 `/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload` 拼接构成（`POST {fileCommitHost}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload`），请求 `multipart/form-data` 且字段名为 `multipartFiles`；算法服务从响应数组提取 `fileKey`，不对外透传上传接口原始响应结构；接口定义见 `doc/input/FB-MES接口调用_V1.2.md` |

#### FR-07 验收标准

1. 返回结果可直接被前端用来渲染二维板材和零件布局。
2. 反面坐标与角度按公式可复算，且与返回值一致。
3. `morderNo + sortNumber` 能唯一标识一个零件实例。
4. 同一板内所有零件的 `processingSequence` 互不重复，从 1 连续编号。
5. `unplacedPartCount` 与 `unplacedParts[]` 中 `quantity` 求和一致，且与 `failedMorders` 归属一致。
6. 前端只读取终态结果中的 `sheets[]`、`contours[]`、`unplacedParts[]` 即可同时渲染主画布和失败池。
7. 结果编辑插件可基于 `sheets[]`、`contours[]` 与当前侧别临时生成可独立展示的正反面预览 SVG，且 SVG 中板材轮廓、零件轮廓、孔洞和序号标识完整可见。
8. 本地临时预览中的零件序号与 `processingSequence` 一致，按本板制令分组后的顺序从 `1` 连续编号；标识样式为圆形底色加圆心数字文本，且标识点位于零件有效区域中部可见位置。
9. 每块已生成板材都返回 `panelFrontSvgFileKey`、`panelBackSvgFileKey`、`panelFrontDxfFileKey`、`panelBackDxfFileKey` 四个文件 key，且对应文件已成功上传文件服务器。
10. 任一板的四个结果文件只要有一个上传失败，查询接口不得返回部分 key；任务应表现为系统性失败且不返回 `result`。

### FR-08 可视化审核协同（P1）

#### FR-08 需求说明

1. 可视化组件基于返回 JSON 渲染套料结果，使用**纯 HTML5+JS 实现，不依赖任何 JS 框架（如 Vue/React/Angular）和外部 CDN**，保证在私有化部署环境中可直接运行。
2. 页面主要分为“信息栏”和“可视化编辑区”两大部分；整体采用响应式布局，宽屏时左右布局，窄屏时上下布局。
3. 信息栏分为以下内容：
   1. 完成套料板材列表：展示板材尺寸（长、宽、高）、板材利用率、零件间距值；支持按板材类型人工新增待编辑板材；选中后刷新可视化编辑区。
   2. 工件列表：展示工件序号、制令号、X 坐标点、Y 坐标点、旋转角度；编辑区内任何操作或数据变动都必须实时同步到该列表，当前操作工件置顶并显示选中标识。
   3. 完成编辑按钮：用于结束当前编辑会话并触发宿主系统后续提交流程。
4. 可视化编辑区主要分为工具栏和编辑区两块，上下布局：
   1. 工具栏提供“添加工件”（从 `unplacedParts[]` 下拉列表中选择工件名和轮廓缩略图，并添加到当前板材）、“移动”（输入 X、Y 偏移量并按当前工件位置执行相对移动）、“旋转”（输入旋转角度）、“测量”（基于两点测量）、“撤销”、“重做”、“应用”、“丢弃”。
   2. 编辑区需支持**预览模式**与**编辑模式**两种显示状态：非编辑模式下基于算法返回的 `contours[] + sheets[].parts[]` 临时生成当前板正面预览 SVG，并支持切换生成反面预览 SVG；进入编辑模式后切换到交互式画布，支持工件轮廓选中后鼠标拖动、键盘方向键按预设微移步长细调、鼠标滚轮以鼠标位置为中心放大缩小画布、鼠标左键在空白处按压拖动画布，以及在测量模式下依次点击两点获取距离。
   3. 编辑区底部信息栏采用自适应布局，统一显示缩放比例、当前板材、当前工件、坐标、测量结果、未排工件数与交互提示。
5. 可视化编辑区中的任何操作或数据变动，都必须同步刷新信息栏中的工件列表，并保持当前操作工件置顶高亮。
6. 结果编辑器在以下场景必须同步更新当前板材的 SVG 预览：
   1. 首次加载终态结果并切换板材时，基于当前板材结构化结果临时生成对应侧别的预览 SVG。
   2. 用户在编辑模式下点击“应用”确认当前布局后，需基于最新本地板材状态重建当前板材的正反面预览 SVG 缓存。
   3. 用户点击“完成编辑”结束会话前，若存在已应用修改，必须先刷新最新本地预览缓存，确保退出编辑模式后展示的预览与当前编辑结果一致。
7. **算法服务不提供任何人工编辑后的复核接口**；套料服务无法接收、校验或存储编辑后的坐标数据。
8. **人工编辑完成后必须提交外部业务系统**，由外部系统执行刀具数量、零件间距、可加工性、夹持安全等全量二次校验；未经外部业务系统校验通过的编辑结果不得流转至下游。
9. 一期**不单独定义** `reviewResult` JSON 契约；前端与外部业务系统之间的人工编辑提交流程由外部业务系统现有页面或接口承接，不纳入套料算法服务接口交付范围。

#### FR-08 验收标准

1. 可视化组件可正确加载 `sheets[]`、`contours[]`，并在需要时接收 `unplacedParts[]` 作为待编辑数据来源；组件在无外网环境中可独立运行，不依赖外部 CDN。
2. 信息栏中的完成套料板材列表可新增待编辑板材，选中后会刷新可视化编辑区。
3. 工件列表可在任意编辑动作后实时刷新，当前操作工件始终置顶并显示选中标识。
4. 工具栏的“添加工件 / 移动 / 旋转 / 测量 / 撤销 / 重做 / 应用 / 丢弃”以及鼠标拖动、键盘微移、滚轮缩放、空白拖动画布、两点测量均可用。
5. 可视化组件不暴露任何调用算法服务的编辑复核接口；编辑完成后数据提交路径**只**指向外部业务系统，本项目交付范围内不新增独立的 `reviewResult` JSON 契约文档或算法服务接口。
6. 编辑区底部信息栏在宽屏和窄屏下都能自适应换行展示，不遮挡画布，也不会与工具栏形成重复信息区。
7. 非编辑模式下，当前板材默认显示本地临时生成的正面预览 SVG，并支持切换生成反面预览 SVG，不要求用户进入编辑模式才能看到板材示意。
8. 编辑模式下完成并应用修改后，返回预览模式时显示的 SVG 必须已同步更新为最新布局，不允许继续展示修改前旧图。

---

## 10. 关键业务规则汇总

| 编号 | 规则 | 落地定义 |
| --- | --- | --- |
| BR-01 | `minSheetCount` 基准 | 一律以面积最大板材规格估算单板最大装载数，再计算最小分板数量 |
| BR-02 | 分散优先于聚集 | 同一制令必须先满足 `minSheetCount`，之后才允许尽量集中排布 |
| BR-03 | 刀具上限 | 每块板 `pbToolList` 按 `toolNo` 合并去重后的 `pbTotalToolList` 总类型数不得超过 24 |
| BR-04 | 失败制令整体回退 | 同一制令只要存在未排实例，则所有已排实例都要从结果中移除 |
| BR-05 | 余料回填规则 | 制令回退后形成的空白区域**允许**被同一任务内尚未完整成板的其他制令回填；回填制令同样遵守整体成板规则且必须满足全部硬约束；跨任务不复用余料空间（HC-04 已确认） |
| BR-16 | 板级 SVG 预览 | 结果编辑插件必须基于 `contours[] + sheets[].parts[]` 本地临时生成板级正反面 SVG 预览；SVG 按板内空间顺序绘制 1 开始的圆形序号标识，供非编辑模式直接预览 |
| BR-06 | 利用率判定口径 | 自动触发时以板级 `utilization` 判定是否达标，`packageUtilizationRate` 供包材利用率分析使用 |
| BR-07 | 全局尾板豁免 | 整批任务中仅允许 1 块全局尾板豁免利用率阈值，不按规格分别豁免 |
| BR-08 | 手动触发豁免边界 | 仅豁免利用率目标，不豁免几何、刀具、边距、间距约束 |
| BR-09 | 坐标换算规则 | 正面坐标以余量矩形参考点 `P` 表达，反面坐标以 `Q` 点镜像规则计算，角度为正负相反值 |
| BR-10 | 轮廓复用 | 若两个制令对应 DXF 内容完全一致，可复用相同轮廓定义，并由零件结果中的 `contourId` 关联 |
| BR-11 | 失败分级 | 请求级拒绝不入队；业务性失败可返回部分结果；系统性失败不返回部分结果 |
| BR-12 | 不做孔洞嵌套 | 一期不做零件内嵌套套料，零件仅排布于板面，孔洞仅用于净面积计算和渲染 |
| BR-13 | 未排工件数据源 | 前端未排工件数据一律以终态结果中的 `unplacedParts[]` 为准，不回溯原始请求体重建，也不单独定义失败池拖入流程 |
| BR-14 | 间距检测实现方式 | 以两零件**原始轮廓**最近点距离为度量，最小阈值为 FR-04 确定的保守近似公式；排样引擎**不**对零件轮廓执行 Minkowski 膨胀，保守近似即为合规下界 |
| BR-15 | 利用率分母口径 | 板材总面积（`width × height`），不扣除留边（HC-01 已确认） |

---

## 11. 接口摘要

完整字段定义、错误码和示例见 `api.md`。本节只保留 PRD 所需的接口视图和核心约束。

### 11.1 接口清单

| 接口 | 方法 | 用途 | 关键返回 |
| --- | --- | --- | --- |
| `/nest` | `POST` | 提交套料任务 | `202 Accepted` 入队，或 `200 OK` 幂等命中（未终态返回当前状态，终态返回业务结果） |
| `/tasks/{taskId}` | `GET` | 查询该 `taskId` 最新版本的任务状态与结果 | 当前状态、终态结果、失败摘要 |
| `/tasks/{taskId}/cancel` | `POST` | 取消该 `taskId` 最新版本的任务 | `CANCELLED` 或取消中状态 |

### 11.2 请求核心字段

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `taskId` | string | 是 | 套料任务唯一标识 |
| `triggerType` | string | 是 | `1`=系统自动触发，`2`=手动触发 |
| `timeoutSeconds` | integer | 是 | 任务超时阈值；未传时回填 `defaultTimeoutSeconds` 后进入标准请求体 |
| `sheets[]` | array | 是 | 候选板材规格列表 |
| `productionOrders[]` | array | 是 | 待套料制令列表 |

#### 11.2.1 板材项（NestingSheetItemDTO）

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `sheets[].sheetId` | string | 是 | 板材唯一标识（业务侧生成），终态结果原样回传 |
| `sheets[].sizeType` | string | 是 | 板材规格描述 |
| `sheets[].utilization` | number | 否 | 该板材的最低目标利用率，范围 `[0, 1]`；未传时使用 `defaultMinUtilizationRate` |
| `sheets[].partSpacing` | number | 是 | 该板材上的零件最小间距，必须 `>= 0`（mm） |
| `sheets[].length` | number | 是 | 板材长度（mm） |
| `sheets[].width` | number | 是 | 板材宽度（mm） |
| `sheets[].height` | number | 是 | 板材厚度（mm） |
| `sheets[].material` | string | 是 | 材质名称 / 材料编号来源字段 |
| `sheets[].marginTop` | number | 是 | 上边缘留边（mm） |
| `sheets[].marginBottom` | number | 是 | 下边缘留边（mm） |
| `sheets[].marginLeft` | number | 是 | 左边缘留边（mm） |
| `sheets[].marginRight` | number | 是 | 右边缘留边（mm） |

#### 11.2.2 制令项（NestingProductionOrderItemDTO）

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `productionOrders[].morderNo` | string | 是 | 制令单号 |
| `productionOrders[].materialSpecification` | string | 是 | 物料规格描述 |
| `productionOrders[].planarGraphKey` | string | 是 | 平面图形文件 key；若部署实现兼容 URL 或本地路径，也统一由该字段承载 |
| `productionOrders[].panelMaterialCode` | string | 是 | 制令材料编号，应与可用板材材质匹配 |
| `productionOrders[].quantity` | integer | 是 | 制令零件总数 |
| `productionOrders[].marginX` | number | 是 | X 方向单边余量（mm），必须 `>= 0` |
| `productionOrders[].marginY` | number | 是 | Y 方向单边余量（mm），必须 `>= 0` |
| `productionOrders[].pbToolList` | array | 否 | 编程刀具清单；按 `toolNo` 去重后超过 24 把时，该制令进入业务性失败 |

#### 11.2.3 刀具信息（ToolDTO）

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `productionOrders[].pbToolList[].toolNo` | string | 是 | 刀号；去重与校验的唯一主键 |
| `productionOrders[].pbToolList[].equipmentNo` | string | 是 | 设备编号 |
| `productionOrders[].pbToolList[].equipmentName` | string | 否 | 设备名称 |
| `productionOrders[].pbToolList[].serial` | integer | 否 | 刀具序号 |
| `productionOrders[].pbToolList[].toolName` | string | **是** | 刀具名称 |
| `productionOrders[].pbToolList[].toolHolderModel` | string | **是** | 刀柄型号 |
| `productionOrders[].pbToolList[].overhangLength` | number | **是** | 悬伸长（mm） |
| `productionOrders[].pbToolList[].effectiveLength` | number | **是** | 有效长（mm） |
| `productionOrders[].pbToolList[].cuttingEdgeLength` | number | **是** | 刃长（mm） |
| `productionOrders[].pbToolList[].overallToolLength` | number | 否 | 总刀长（mm） |
| `productionOrders[].pbToolList[].fixedKnifeFlag` | string | 否 | 是否固定刀：`是` / `否` |
| `productionOrders[].pbToolList[].toolChangePriority` | integer | 否 | 换刀优先级，数值越小优先级越高；传入 `null` 视为未设置 |

### 11.3 响应核心字段

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `taskId` | string | 是 | 当前任务唯一标识 |
| `requestHash` | string | 是 | 请求规范化后的哈希；中间态和终态均可返回 |
| `taskStatus` | string | 是 | 任务终态或中间态 |
| `queuePosition` | integer | 否 | 队列位置，仅 `QUEUED` 时有值 |
| `submittedAt` | string | 是 | 提交时间 |
| `startedAt` | string/null | 否 | 开始执行时间 |
| `finishedAt` | string/null | 否 | 完成时间 |
| `failureSummary` | string | 否 | 失败摘要 |
| `result` | object | 否 | 业务结果对象；仅在允许暴露结果的终态下返回 |

#### 11.3.1 业务结果概要（BusinessResult）

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.taskId` | string | 是 | 与外层 `taskId` 一致 |
| `result.coordinateOrigin` | string | 是 | 固定为 `bottom-left` |
| `result.nestingDuration` | number | 是 | 套料耗时（秒） |
| `result.totalPartsInput` | integer | 是 | 输入零件总数 |
| `result.placedPartCount` | integer | 是 | 已排零件数量 |
| `result.unplacedPartCount` | integer | 是 | 未排零件数量 |
| `result.successfulMorders` | array(string) | 是 | 完整成板制令列表 |
| `result.failedMorders` | array(string) | 是 | 失败制令列表 |
| `result.failureDetails` | object | 是 | 制令级失败明细；成功时返回空对象 `{}` |
| `result.contours[]` | array | 是 | 轮廓定义集合 |
| `result.unplacedParts[]` | array | 是 | 未排零件池，用于失败池渲染 |
| `result.sheets[]` | array | 是 | 板材结果集合 |

#### 11.3.2 拼板结果 `result.sheets[]`（SheetResultDTO）

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.sheets[].sheetId` | string | 是 | 板材规格 id，与请求中的 `sheets[].sheetId` 保持一致 |
| `result.sheets[].sheetNo` | string | 是 | 算法生成的拼板号，格式为 `PB{yyMMdd}{ns当日时间戳}` |
| `result.sheets[].sizeType` | string | 是 | 板材规格类型，与请求中的 `sizeType` 对应 |
| `result.sheets[].materialCode` | string | 是 | 材料编号，直接来源于请求板材定义 |
| `result.sheets[].length` | number | 是 | 板材长度（mm） |
| `result.sheets[].width` | number | 是 | 板材宽度（mm） |
| `result.sheets[].height` | number | 是 | 板材厚度（mm） |
| `result.sheets[].utilization` | number | 是 | 板材投影面积利用率：各零件 `area` 之和 / 板材面积 |
| `result.sheets[].packageUtilizationRate` | number | 是 | 板材包围盒面积利用率：各零件 `projectedArea` 之和 / 板材面积 |
| `result.sheets[].partCount` | integer | 是 | 该板上放置的零件总数量 |
| `result.sheets[].panelFrontDxfFileKey` | string | 是 | 拼板结果正面 DXF 文件 key |
| `result.sheets[].panelBackDxfFileKey` | string | 是 | 拼板结果反面 DXF 文件 key |
| `result.sheets[].panelFrontSvgFileKey` | string | 是 | 拼板结果正面 SVG 文件 key |
| `result.sheets[].panelBackSvgFileKey` | string | 是 | 拼板结果反面 SVG 文件 key |
| `result.sheets[].pbTotalToolList` | array | 是 | 该板实际使用的总刀具清单，按 `toolNo` 去重合并；单项结构同 `ToolDTO` |
| `result.sheets[].orderResults[]` | array | 是 | 按制令汇总的板内结果列表 |
| `result.sheets[].parts[]` | array | 是 | 板上每个零件的详细结果列表 |

#### 11.3.3 制令汇总结果 `result.sheets[].orderResults[]`（SheetOrderResultDTO）

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.sheets[].orderResults[].sheetNo` | string | 是 | 拼板号，关联所属板材 |
| `result.sheets[].orderResults[].morderNo` | string | 是 | 制令单号 |
| `result.sheets[].orderResults[].quantity` | integer | 是 | 该制令在此板上加工的零件数量 |
| `result.sheets[].orderResults[].area` | number | 是 | 该制令所有零件在此板上占用的投影面积总和（mm²） |

#### 11.3.4 零件结果 `result.sheets[].parts[]`（SheetPartResultDTO）

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.sheets[].parts[].sheetNo` | string | 是 | 拼板号 |
| `result.sheets[].parts[].morderNo` | string | 是 | 制令单号 |
| `result.sheets[].parts[].sortNumber` | integer | 是 | 同一制令下跨所有板材连续累加的全局序号，从 `1` 开始 |
| `result.sheets[].parts[].area` | number | 是 | 单个零件投影面积（mm²），即原始 DXF 轮廓面积 |
| `result.sheets[].parts[].projectedArea` | number | 是 | 单个零件包围盒面积（mm²），即原始 DXF 包围盒的长乘宽 |
| `result.sheets[].parts[].processingSequence` | integer | 是 | 单板加工参考顺序，用于 SVG 序号展示 |
| `result.sheets[].parts[].contourId` | string | 是 | 轮廓 ID |
| `result.sheets[].parts[].front` | object | 是 | 正面放置坐标与角度 |
| `result.sheets[].parts[].back` | object | 是 | 反面放置坐标与角度 |

#### 11.3.5 坐标对象 `front/back`（SheetPartCoordinateDTO）

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.sheets[].parts[].front.x` | number | 是 | 正面 `P` 点 X 坐标；`P` 为余量矩形左下角 |
| `result.sheets[].parts[].front.y` | number | 是 | 正面 `P` 点 Y 坐标 |
| `result.sheets[].parts[].front.rotation` | number | 是 | 绕 `P` 点旋转角度，范围 `[-180, 180]` |
| `result.sheets[].parts[].back.x` | number | 是 | 反面 `Q` 点 X 坐标 |
| `result.sheets[].parts[].back.y` | number | 是 | 反面坐标系下的 `Q` 点 Y 坐标，计算口径为 `request.sheets[].width - Qy` |
| `result.sheets[].parts[].back.rotation` | number | 是 | 反面旋转角度，取值为 `-front.rotation` |

#### 11.3.6 未排零件项 `result.unplacedParts[]`（UnplacedPartDTO）

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.unplacedParts[].morderNo` | string | 是 | 制令单号 |
| `result.unplacedParts[].materialSpecification` | string | 是 | 物料规格描述，对应请求中的 `materialSpecification` |
| `result.unplacedParts[].contourId` | string | 是 | 轮廓 ID，用于关联 `result.contours[]` |
| `result.unplacedParts[].quantity` | integer | 是 | 未排数量 |
| `result.unplacedParts[].pbToolList` | array | 否 | 该未排制令对应的总编程刀单，单项结构同 `ToolDTO` |
| `result.unplacedParts[].marginX` | number | 是 | X 方向单边余量（mm） |
| `result.unplacedParts[].marginY` | number | 是 | Y 方向单边余量（mm） |
| `result.unplacedParts[].failureReason` | string | 是 | 失败原因，需与 `result.failureDetails[morderNo]` 保持一致 |

#### 11.3.7 字段映射与转换关系

| 来源 | 目标 | 关系说明 |
| --- | --- | --- |
| `request.sheets[].sheetId` | `result.sheets[].sheetId` | 直接透传 |
| 无 | `result.sheets[].sheetNo` | 算法生成，格式为 `PB{yyMMdd}{ns当日时间戳}` |
| `request.sheets[].sizeType` | `result.sheets[].sizeType` | 直接透传 |
| `request.sheets[].material` | `result.sheets[].materialCode` | 字段重命名后透传 |
| `request.sheets[].length/width/height` | `result.sheets[].length/width/height` | 直接透传 |
| `request.productionOrders[].pbToolList` | `result.sheets[].pbTotalToolList` | 以单板为范围汇总全部零件刀具，并按 `toolNo` 去重 |
| `result.sheets[].parts[]` | `result.sheets[].orderResults[]` | 按 `morderNo` 聚合得到每个制令在该板的 `quantity` 与投影面积 `area` |
| 零件 `area`（原始 DXF 轮廓面积） | `result.sheets[].utilization` | 计算公式为 `Σarea / 板材面积` |
| 零件 `projectedArea`（原始 DXF 包围盒面积） | `result.sheets[].packageUtilizationRate` | 计算公式为 `ΣprojectedArea / 板材面积` |
| `Q - (marginX, marginY)` | `result.sheets[].parts[].front.x/front.y` | 以余量矩形左下角参考点 `P` 作为正面坐标 |
| `Qx` | `result.sheets[].parts[].back.x` | 反面返回 `Q` 点 X 坐标 |
| `request.sheets[].width - Qy` | `result.sheets[].parts[].back.y` | 反面返回 `Q` 点 Y 坐标 |
| `-front.rotation` | `result.sheets[].parts[].back.rotation` | 反面角度取正面角度相反值 |

---

## 12. 非功能需求与实现约束

### 12.1 性能与容量

1. 默认单任务超时为 300 秒，可通过 `timeoutSeconds` 覆盖。
2. 任务最大并发数、最大排队数必须可通过配置文件调整。
3. 超时任务直接进入系统性失败，不返回部分结果。
4. 服务需要支持同一时刻多个排产批次并发提交。
5. **性能基准（验收参考）**：典型批次定义为 10 个并发套料任务，每任务包含 20 个不规则零件制令，旋转步长 `rotationAngleStep=1.0°`；在此基准下单任务套料计算耗时（`nestingDuration`）**期望值**应在 300s 默认超时内完成；具体 SLA 数值需在开发完成后以实测数据为准，纳入验收报告。
6. 正式性能验收前，**由甲方负责冻结**一套标准验收数据集和执行环境清单，至少明确：DXF 样本集、每任务制令数、每制令 `quantity`、候选板材规格、路径模式（URL/本地）、CPU/内存配置和操作系统版本；未冻结前不得进行最终 SLA 签收。

### 12.2 可用性与可靠性

1. HTTP 主控进程需统一管理轮廓提取进程和套料计算进程的生命周期。
2. 工作进程异常退出后，主控进程必须能够自动重启同逻辑工作进程。
3. 每次异常退出、强制终止和自动拉起都必须写入日志。
4. 服务重启后，已存在的缓存可继续复用，但运行中的任务不要求恢复。

### 12.3 配置化要求

服务必须通过本地 `config.json` 管理运行参数，修改后重启生效。至少支持以下配置项：

| 配置组 | 必须支持项 |
| --- | --- |
| `task` | `maxConcurrentTasks`、`maxQueueSize`、`defaultTimeoutSeconds`、`defaultMinUtilizationRate`、`taskCacheCapacity` |
| `nesting` | `rotationAngleStep`、`curveFlattenTolerance`（仅用于套料 worker 内部瞬时求解视图）、`allowedLayerNames`（数组，空则使用关键字排除模式） |
| `workers` | `contourWorkerCount`、`nestingWorkerCount` |
| 顶层 | `debugMode`（全局调试模式；默认 false；控制 contour 调试导出与 nesting 结果文件是否在成功终态后自动删除） |
| `server` | `gzipEnabled`（开启 HTTP 响应 gzip 压缩；默认 false） |
| `contour` | `downloadTimeoutSeconds`（URL DXF 下载超时，默认 5 秒）、`apsFilePreviewUrl`（FB-MES V1.2 文件预览接口完整 URL；接口定义见 `doc/input/FB-MES接口调用_V1.2.md`）、`apsFilePreviewTimeoutSeconds`（文件预览请求超时，默认 10 秒）、`apsFilePreviewApiKey`（文件预览接口认证密钥）、`cacheDir`（轮廓缓存存储目录；支持绝对路径和相对于 `config.json` 所在目录的相对路径；为空或未配置时默认为 `cache/contour/`）、`dxfCacheDir`（DXF 文件缓存目录；支持绝对路径和相对路径）、`cacheExpireHours`（缓存条目过期时间，默认 72 小时）、`cleanupIntervalHours`（缓存清理器运行间隔，默认 6 小时）、`maxDxfFileSizeMB`（DXF 文件大小上限，默认 50 MB） |
| `fileUpload` | `fileCommitHost`（文件上传接口基础地址，拼接 `/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload` 构成完整文件上传 URL；接口定义见 `doc/input/FB-MES接口调用_V1.2.md`）、`fieldName`（表单字段名，固定 `multipartFiles`）、`responseFileKeyField`（响应中 fileKey 提取路径，固定 `0.fileKey`）、`apiKeyHeader` / `apiKey`（可选认证） |
| `security` | `allowedDxfDomains`、`allowedDxfBaseDirs`、`apiKey`（非空且不为 `"*"` 时启用认证；空字符串或 `"*"` 表示禁用认证） |

### 12.4 部署与环境

1. 采用私有化部署，运行环境不保证有外网访问能力。
2. 运行平台至少支持：Ubuntu 24.04 LTS x64、Windows 10/11 x64。
3. 服务对外暴露 HTTP/HTTPS JSON 接口。
4. 前端可视化组件使用**纯 HTML5 + 原生 JavaScript 实现，不依赖任何第三方框架（Vue/React/Angular 等），不依赖外部 CDN**，交付单文件或少量静态资源，可直接在私有化环境浏览器中打开运行。
5. 私有化实施时，DXF 接入采用 **URL + 本地绝对路径双模式并存**；项目可按现场网络、存储和安全条件选择主使用模式，但一期实现必须同时支持两种模式。

### 12.5 可观测性

1. 每个任务必须可按 `taskId` 追踪完整执行链路。
2. 日志至少记录：入参摘要、校验结果、缓存命中、入队、出队、开始执行、DXF 解析结果、套料完成、取消、超时、失败原因。
3. 建议暴露以下监控指标：队列长度、运行中任务数、成功率、失败率、平均耗时、缓存命中率、工作进程重启次数。

### 12.6 安全与数据约束

1. **URL 白名单（必须实现）**：允许通过 URL 拉取 DXF 时，**必须**在 `config.json` 中配置 `allowedDxfDomains`（可信域名白名单数组）；请求 URL 的 host 不在白名单时，拒绝下载并将该制令标记为失败，错误码 `DXF_PARSE_FAILED`。白名单为空数组 `[]` 时禁止所有 URL 下载（仅允许本地路径模式）。
2. **路径穿越防护（必须实现）**：本地路径模式下，服务启动时必须配置 `allowedDxfBaseDirs`（允许访问的根目录列表）；收到请求后对路径进行规范化（如 `path.resolve`），若规范化后路径不以任何允许根目录为前缀，则拒绝访问，将该制令标记为失败，错误码 `DXF_PARSE_FAILED`。
3. 若使用本地绝对路径，不允许 UNC 路径（`\\server\share`）或符号链接跳出允许目录。
4. 接口返回中不得包含服务端内部缓存文件路径、磁盘目录结构或其他系统内部信息。
5. **接口认证 API Key（必须实现）**：当 `config.json` 中 `security.apiKey` 非空且不为 `"*"` 时，所有对外接口（`/nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel`）均需要在请求头中携带 `X-Api-Key` 字段，其值必须与 `security.apiKey` 匹配。缺少字段或密钥错误时返回 HTTP 401，错误码 `UNAUTHORIZED`。`security.apiKey` 为空字符串或 `"*"` 时禁用认证（仅用于内网测试环境，不建议开放部署下使用）。

---

## 13. 交付物清单

1. 套料算法服务可执行程序。
2. 接口文档与 Postman 集合。
3. 前端可视化组件 HTML5 源码。
4. 配置文件样例与参数说明。
5. 部署手册、运维说明和日志说明。
6. 测试用例与验收报告。

---

## 14. 验收清单

| 编号 | 验收点 | 预期结果 |
| --- | --- | --- |
| AC-01 | 重复 `morderNo` 提交 | HTTP 400，不入队 |
| AC-02 | `quantity=0` 制令处理 | 该制令被跳过；若全部被跳过则 HTTP 400，错误码 `NO_VALID_ORDERS` |
| AC-03 | 单制令 `pbToolList` 按 `toolNo` 去重后超过 24 | 该制令直接失败进入 `failedMorders`，其他合法制令可继续执行，不返回 HTTP 400 |
| AC-04 | 相同 `taskId + requestHash` 重复提交 | 命中缓存，不重新计算 |
| AC-05 | 相同 `taskId` 不同 `requestHash`（旧任务运行中） | 旧任务被取消，新任务入队 |
| AC-06 | 自动触发且除全局尾板外存在利用率不达标板材 | `taskStatus=FAILED`，可返回其他完整成板结果 |
| AC-07 | 手动触发且利用率不达标 | 只要其他硬约束满足，则不因利用率失败 |
| AC-08 | 某制令部分成功、部分失败 | 该制令整体回退，不出现在最终 `sheets[].parts` 中 |
| AC-09 | 系统超时或主动取消 | 不返回部分排样结果 |
| AC-10 | 正反面坐标校验 | `back` 坐标和角度可按 `P/Q` 点与镜像公式复算 |
| AC-11 | 孔洞嵌套深度超限（一期不实现） | 一期不做孔洞嵌套，此验收条件保留待未来启用 |
| AC-12 | 板级合并刀具超限 | 排样结果中不存在任何一块板其 `pbTotalToolList` 按 `toolNo` 去重后的刀具数超过 24 |
| AC-13 | `sheets[].utilization=0` 提交 | 参数校验通过，自动触发任务对该板材不因利用率不足而失败 |
| AC-14 | 人工编辑后提交 | 数据提交路径仅指向外部业务系统；算法服务对编辑动作无响应接口 |
| AC-15 | 失败池结果校验 | `unplacedPartCount = Σ(unplacedParts[].quantity)`，且 `unplacedParts[]` 与 `failedMorders`、`failureDetails` 完全一致 |
| AC-16 | 可视化未排工件渲染 | 前端仅基于终态结果即可渲染未排工件列表，不依赖原始请求回放 |
| AC-17 | 孔洞内多零件嵌套（一期不实现） | 一期不做孔洞嵌套，此验收条件保留待未来启用 |
| AC-18 | API Key 认证 | `security.apiKey` 非空且不为 `"*"` 时，缺少或错误 `X-Api-Key` 头时所有接口均返回 HTTP 401，错误码 `UNAUTHORIZED` |
| AC-19 | 板级 SVG 预览输出 | 结果编辑插件可基于终态结果本地临时生成正反面预览 SVG，直接显示板材轮廓、零件轮廓、孔洞及按空间顺序编号的圆形序号标识 |
| AC-20 | 编辑后 SVG 同步 | 结果编辑器在完成并应用编辑后，非编辑模式展示的 SVG 预览与当前编辑结果一致，不残留旧布局 |

---

## 15. 已确认决策清单

以下各项均已由业务负责人确认，结论已写入对应功能章节。

| 编号 | 已确认结论 | 影响章节 |
| --- | --- | --- |
| CR-01 | `sheets[].utilization=0` 合法，表示该板材不限利用率下限；有效范围 `[0, 1]` | FR-01, FR01-R3 |
| CR-02 | `GET /tasks/{taskId}` 只返回最新版本结果；历史版本由外部系统自行保存 `requestHash` 关联 | FR-02-R1 |
| CR-03 | 图层过滤双层兜底：默认关键字排除 + `allowedLayerNames` 白名单可配置 | FR-03 第4.5条, §12.3 nesting |
| CR-04 | `minSheetCount` 使用精确几何 Trial-Placement 估算 `maxPlacementsOnLargestSheet` | FR-04 硬约束7 |
| CR-05 | `processingSequence` 无需符合实际走刀习惯，固定为确定性序号（由本板空间扫描顺序确定制令顺序和组内顺序） | FR-07 第8条 |
| CR-06 | 刀具约束改为 `pbToolList` / `pbTotalToolList` 按 `toolNo` 去重后 ≤ 24；api.md §7.1 中 `TOOL_LIMIT_EXCEEDED` 行已删除 | FR-04 硬约束4, FR-01 第5条, BR-03, api.md §7.1 |
| CR-07 | 尾板为整批任务最后创建计算的板材；并发时以最后完成零件分配的子任务产出的最后一块板为准，须保证确定性 | FR-06 第5条, BR-07 |
| CR-08 | 板材利用率计算仅使用原始 DXF 轮廓面积，不含 `marginX` / `marginY` 扩展 | FR-06, FR07-R2 |
| CR-09 | `PATCH /tasks/{taskId}` 接口不属于一期交付范围，已从 api.md 删除 | api.md §5 |
| CR-10 | 可视化组件使用纯 HTML5+原生 JS，无框架依赖，无外部 CDN，可在私有化环境中直接运行 | FR-08, §12.4 |
| CR-11 | 性能基准：10 个任务 × 每任务 20 个制令/零件，`rotationAngleStep=1.0°`；期望在默认 300s 内完成；实测数据纳入验收报告 | §12.1 |
| CR-12 | 接受新增 `unplacedParts[]` 字段，并作为前端失败池唯一数据源 | FR-07, FR-08, §11.3, api.md |
| CR-13 | 性能验收数据集与硬件环境由甲方冻结 | §12.1 |
| CR-14 | 对外请求字段统一为 `planarGraphKey`；私有化实施时可由该字段承载文件服务器 key、URL 或本地绝对路径 | FR-01 第6条, §11.2.2, §12.4, §12.6 |
| CR-17 | 文件 Key 解析模式中文件预览接口完整 URL 由全局配置 `contour.apsFilePreviewUrl` 配置（FB-MES V1.2：`POST {apsFilePreviewUrl}`，请求 `application/json`、body 为文件 key 字符串数组，从响应 `data[0].url` 提取下载 URL）；接口定义见 `doc/input/FB-MES接口调用_V1.2.md` | FR-01 第6条第3款, §12.3 |
| CR-15 | 人工编辑结果提交给外部业务系统时，不单独定义 `reviewResult` JSON 契约 | FR-08 |
| CR-16 | 查询接口不返回 `frontPreviewSvg` / `backPreviewSvg`；非编辑模式预览由结果编辑插件基于结构化结果本地生成，SVG 序号按板内空间顺序从 1 开始，编辑完成后由编辑器本地同步刷新 | FR-07, FR-08 |
| 补充 | 人工编辑后**必须**提交外部业务系统二次校验；算法服务不提供任何编辑复核接口 | FR-08, §2.4 |
| HC-01 | 利用率分母确认为**板材总面积**（`width × height`），不扣除留边 | FR-06 第2条、BR-15 |
| HC-02 | DXF `$INSUNITS` 不支持值**降级 mm + WARN 日志**，不扩展支持范围，不因此使制令失败 | FR-03 第3条 |
| HC-03 | 混合板材规格不设置规格优先列表；完整可行结果必须由最小废料板材组合规则决定最终 `sizeType` 多重集合 | FR-04 优化目标 |
| HC-04 | 制令回退后腾出的空间**允许被同任务内其他尚未完整成板的制令回填**；回填必须满足全部硬约束 | FR-05 第2-3条、BR-05 |
| HC-05 | 一期不做大孔洞嵌套；孔洞仅用于净面积计算和可视化镂空渲染，不作为排样子问题空间 | FR-04 硬约束5（一期调整为不做嵌套） |
| HC-06 | 服务自身实现 **API Key 认证**：`security.apiKey` 非空且不为 `"*"` 时，全部接口需携带 `X-Api-Key` 请求头，缺少或错误时返回 HTTP 401；密钥配置在 `config.json` `security.apiKey` | §12.3、§12.6、AC-18 |

---

## 16. 待人工确认点

当前版本无待人工确认点。HC-01 ～ HC-06 已全部由业务负责人确认，并已回写至正文和“已确认决策清单”。后续若新增跨系统边界、性能签收口径或接口交付范围变更，再补充到本节。

---

## 17. 结论

后续若接口字段、坐标语义或错误码有变更，以本 PRD 的业务语义和 `api.md` 的接口字段共同构成对外契约，并需同步回写相关设计文档、测试用例与实现说明。
