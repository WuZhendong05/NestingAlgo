# 套料算法接口对外对接说明

## 1. 文档目的

本文档面向外部业务系统、MES、排产系统、审核系统、集成平台开发人员，给出一份按“外部系统如何接入”组织的说明。

本文档重点回答以下问题：

1. 外部系统先调哪个接口。
2. 提交之后如何判断当前返回值，并决定是否继续轮询。
3. 什么时候算成功，什么时候算失败，失败后哪些结果还能使用。
4. 参数变更、重复提交、取消任务时，服务端会怎样切换版本。

本文档聚焦外部调用流程、状态判断、结果消费和错误处理，只从对外接入视角组织说明。

### 1.1 对齐基线

本文档已按以下上游文档做接口级对齐，评审与验收以这些文档的交集为准：

1. [prd.md](./prd.md)：需求边界、验收规则、状态机和业务失败语义。
2. [http_design.md](./http_design.md)：HTTP 主控处理流程、规范化算法、版本切换和取消协议。
3. [dto_ipc_cache_design.md](./dto_ipc_cache_design.md)：`TaskQueryProjection`、`BusinessResult`、`ContourDefinition` 等共享 DTO 定义。
4. [http_test_case.md](./testcase/http_test_case.md)：接口测试覆盖面、边界场景和回归验收口径。

## 2. 最短接入流程

外部系统按以下顺序调用即可：

1. 调用 `POST /nest` 提交任务。
2. 保存业务侧自己的 `taskId`；如果响应里带 `requestHash`，一并保存。
3. 若 `POST /nest` 返回的是任务快照对象，继续轮询 `GET /tasks/{taskId}`。
4. 当状态进入 `SUCCESS`、`FAILED` 或 `CANCELLED` 时，停止轮询。
5. 若状态为 `SUCCESS`，读取 `result.sheets[]` 作为排样结果。
6. 若状态为业务性 `FAILED` 且带 `result`，读取 `result.failedMorders`、`result.failureDetails`、`result.unplacedParts[]` 处理失败制令，同时可读取 `result.sheets[]` 获取已成功成板部分。
7. 若业务方要求中止当前最新版本任务，可调用 `POST /tasks/{taskId}/cancel`。

补充说明：`POST /nest` 返回 `200` 时，不一定是“新任务刚成功完成”。也可能只是命中了同版本缓存，直接返回当前状态或终态业务结果。

## 3. 基础信息

| 项目 | 说明 |
| --- | --- |
| 协议 | HTTP/HTTPS |
| 数据格式 | `application/json; charset=utf-8` |
| 字符编码 | UTF-8 |
| 坐标原点 | `bottom-left` |
| 单位 | 长度 mm，角度 °，面积 mm²，时间 s |
| 时间格式 | ISO 8601，例如 `2026-04-30T10:25:13+08:00` |

## 4. 调用前必须知道的约定

### 4.1 公共接口是 body 驱动，不传旧版内部头

外部系统只需要按 HTTP Body 传 JSON 请求体，不需要也不应发送内部实现用的旧版头部，例如：

1. `X-Task-Id`
2. `X-Request-Hash`

`requestHash` 由服务端基于规范化后的请求体计算并返回，调用方只负责保存，不负责计算和回传。

### 4.2 API Key 认证

当服务端 `config.json -> security.apiKey` 非空且不为 `"*"` 时，所有接口都必须传 `X-Api-Key`。

请求头示例：

```http
X-Api-Key: replace-with-strong-api-key
```

未传或错误时，服务端返回：

1. HTTP `401`
2. 错误码 `UNAUTHORIZED`

### 4.3 gzip 压缩

若服务端已开启 `config.json -> server.gzipEnabled=true`，外部系统可通过请求头启用 gzip 协商：

```http
Accept-Encoding: gzip
```

判断 gzip 是否生效，以响应头 `Content-Encoding: gzip` 为准。

说明：

1. Postman 可能自动解压响应体，正文仍显示为可读 JSON，这是正常现象。
2. 是否压缩以响应头判断，不以正文是否乱码判断。

### 4.4 错误响应体统一格式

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
2. `FAILED` 终态里的具体失败原因，不看顶层 `code`：制令级原因看 `result.failureDetails[*].errorId`，任务级原因看 `result.taskFailureDetail.errorId`（返回 `result` 时）或任务快照里的 `failureSummary`（系统性失败时）；`result.unplacedParts[].failureReason` 仅作为失败文案展示字段。
3. 上面的 `QUEUE_FULL` 示例，按当前实现只会出现在 `POST /nest` 的响应中，不会出现在 `GET /tasks/{taskId}` 或 `POST /tasks/{taskId}/cancel`。

### 4.5 CORS 预检约定

1. 浏览器场景下，服务端应支持对 `POST /nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel` 的 CORS 预检请求。
2. 对合法预检请求，服务端应返回 HTTP `204 No Content`。
3. 当前实现固定返回以下 CORS 响应头（适用所有响应）：
   - `Access-Control-Allow-Origin: *`
   - `Access-Control-Allow-Methods: GET, POST, OPTIONS`
   - `Access-Control-Allow-Headers: Content-Type, X-Api-Key, Authorization, Accept, Origin, X-Requested-With`
   - `Access-Control-Max-Age: 86400`
4. CORS 预检与公开接口契约不依赖历史自定义头部 `X-Task-Id`、`X-Request-Hash`。

## 5. 接口总览

| 接口 | 方法 | 用途 |
| --- | --- | --- |
| `/nest` | `POST` | 提交新的套料任务 |
| `/tasks/{taskId}` | `GET` | 查询该 `taskId` 当前最新版本任务状态 |
| `/tasks/{taskId}/cancel` | `POST` | 取消该 `taskId` 当前最新版本任务 |

## 6. 任务状态说明

### 6.1 对外状态枚举

| 状态 | 含义 | 外部系统处理方式 |
| --- | --- | --- |
| `QUEUED` | 已受理入队，等待执行。此时 `queuePosition` 有值表示排队位置。 | 继续轮询 `GET /tasks/{taskId}`（建议 2~5s 间隔） |
| `RUNNING` | 正在执行轮廓提取或套料计算。此时 `startedAt` 已填充。 | 继续轮询，等待进入终态 |
| `CANCELLING` | 已收到取消请求，等待当前计算安全停止后转为 `CANCELLED`。仅当取消已进入 `RUNNING` 的任务时出现。 | 继续轮询直到终态；此状态不会持续很久 |
| `SUCCESS` | 任务成功完成，所有板材文件已上传回填 key，`result` 可用。 | **停止轮询**，读取 `result.sheets[]` 消费排样结果 |
| `FAILED` | 任务失败。**先判断 `result` 是否存在**（见下方 6.2）。 | 有 `result` → 业务性失败（分流处理）；无 `result` → 系统性失败（不消费） |
| `CANCELLED` | 任务已成功取消，不返回部分结果。 | **终止轮询**，不读取任何结果 |
| `SUPERSEDED` | 版本被同一 `taskId` 的新版本覆盖。**对外不可见**：`GET /tasks/{taskId}` 始终返回最新版本，旧版本自动跳过。 | 外部系统无需处理 |

### 6.2 `FAILED` 的两种子类型

1. 业务性 `FAILED`：会返回 `result`，表示部分制令失败，但可能仍有成功成板结果。
2. 系统性 `FAILED`：不返回 `result`，表示任务整体失败，不应使用局部结果。

外部系统可以直接按下面规则处理终态：

1. `SUCCESS`：使用 `result`。
2. `FAILED` 且有 `result`：按业务性失败处理，同时使用成功部分和失败部分。
3. `FAILED` 且无 `result`：按系统失败处理，不使用任何局部结果。
4. `CANCELLED`：任务已中止，不读取结果。

## 7. 幂等与版本切换

### 7.1 幂等规则

服务端会对请求体规范化后计算 `requestHash`。

规则如下：

1. `taskId` 只作为业务键，不参与 `requestHash` 计算。
2. 服务端会先过滤 `quantity = 0` 的制令；若过滤后没有有效制令，则返回 `NO_VALID_ORDERS`。
3. 未显式传入的 `timeoutSeconds` 会回填默认值；未传的 `sheets[].utilization` 会回填服务端默认最低利用率；未传的 `trimming`、`trimming_gap`、`trimming_min_width`、`trimming_min_length` 分别回填 `0`、`0.0`、`0.0`、`0.0`；未传的 `sheets[].tailSheetUtilization` 回填 `0.15`。
4. `productionOrders[]` 按 `morderNo` 排序；每个 `pbToolList[]` 按 `toolNo` 排序；`sheets[]` 按 `sizeType`、`sheetId` 排序；浮点字段统一按 3 位小数参与哈希。
5. 相同 `taskId` + 相同 `requestHash`：命中同一版本，不重复计算。
6. 相同 `taskId` + 不同 `requestHash`：视为同一业务任务的新版本。
7. `GET /tasks/{taskId}` 和 `POST /tasks/{taskId}/cancel` 只作用于该 `taskId` 的最新版本。
8. 当同一 `taskId` 提交了新 `requestHash`，若旧最新版本仍处于 `QUEUED`、`RUNNING` 或 `CANCELLING`，服务端会先触发旧版本取消流程，再受理新版本。

### 7.2 外部系统应如何使用 `taskId`

推荐做法：

1. 一个业务任务使用一个稳定的 `taskId`。
2. 若业务参数未变，不要重新生成新的 `taskId`。
3. 若业务参数变更但仍属于同一个业务任务，可继续使用同一个 `taskId` 重新提交，服务端会自动识别为新版本，并自动取消旧的活跃版本。
4. 若希望旧版本继续保留而不被最新版本覆盖，应使用新的 `taskId`。
5. 若业务侧需要保留历史版本独立追踪能力，应自行保存 `taskId + requestHash + 提交时间` 的映射关系。

## 8. 标准调用流程

### 8.1 提交任务

调用：`POST /nest`

### 8.2 解析提交结果

可能出现三种情况：

1. HTTP `202`：新任务受理成功，返回入队或当前最新状态快照，后续继续轮询查询。
2. HTTP `200` + 返回任务快照对象：命中同一版本，且该版本尚未结束。
3. HTTP `200` + 直接返回业务结果对象：命中同一版本，且该版本已经进入 `SUCCESS` 或业务性 `FAILED` 终态。

其中第 3 种场景要注意：此时响应体是 `BusinessResult`，不会额外带 `requestHash`、`submittedAt`、`startedAt`、`finishedAt`。如果调用方还需要这些版本元信息，应再调一次 `GET /tasks/{taskId}`。

提交也可能直接失败，常见情况如下：

1. HTTP `400` 或 `401`：请求参数、请求方式、`Content-Type` 或认证未通过，按返回 `code` 修正后再提交。
2. HTTP `429` + `code=QUEUE_FULL`：本次提交未受理，不会生成新版本，也不需要轮询；应等待一段时间后重新调用 `POST /nest`。
3. HTTP `500` + `code=INTERNAL_ERROR`：服务端异常；建议记录日志。若需要自动恢复，使用相同 `taskId` + 相同请求体做幂等重试。

### 8.3 轮询查询

调用：`GET /tasks/{taskId}`

建议轮询策略：

1. 普通场景每 2 到 5 秒查询一次。
2. 不建议高频轮询，例如每 100ms 查询一次。
3. 当状态进入终态后立即停止轮询。

### 8.4 可选取消

调用：`POST /tasks/{taskId}/cancel`

适合场景：

1. 用户撤销该次套料。
2. 上游业务参数已变更，不再需要当前最新版本。
3. 外部业务系统检测到超时后主动中止任务。

## 9. 接口详细说明

### 9.1 POST /nest

#### 9.1.1 用途

提交新的套料任务。

#### 9.1.2 请求头

| Header | 必填 | 说明 |
| --- | --- | --- |
| `Content-Type: application/json` | 是 | 固定为 JSON |
| `X-Api-Key` | 条件必填 | 启用认证时必须提供 |
| `Accept-Encoding: gzip` | 否 | 需要压缩时建议提供 |

#### 9.1.3 请求字段定义

##### 顶层字段

| 字段 | 必填 | 说明 |
| --- | --- | --- |
| `taskId` | 是 | 业务任务唯一标识；合法字符为 `[A-Za-z0-9\-_.]`，最大 128 字符 |
| `triggerType` | 是 | `"1"` 自动触发，`"2"` 手动触发 |
| `timeoutSeconds` | 是 | 任务超时时间，有效范围 `[1, 3600]` |
| `trimming` | 否 | 是否开启尾料自适应切割；`0` 不切割，`1` 切割。可传整数 `0`/`1` 或字符串 `"0"`/`"1"`。默认 `0` |
| `trimming_gap` | 否 | 上/右空余量阈值（mm），用于触发尾料切割；必须为数字且 `>= 0`。默认 `0` |
| `trimming_min_width` | 否 | 最小尾料板材宽度（mm）；必须为数字且 `>= 0`。默认 `0` |
| `trimming_min_length` | 否 | 最小尾料板材长度（mm）；必须为数字且 `>= 0`。默认 `0` |
| `sheets` | 是 | 可用板材列表（非空数组） |
| `productionOrders` | 是 | 制令列表（非空数组） |

##### sheets[] 字段

| 字段 | 必填 | 说明 |
| --- | --- | --- |
| `sheetId` | 是 | 板材唯一标识，由业务系统生成；结果中原样回传 |
| `sizeType` | 是 | 板材规格类型 |
| `utilization` | 否 | 当前板材最低目标利用率；范围 `[0, 1]`；未传时按默认值回填 |
| `tailSheetUtilization` | 否 | 当前板材作为尾板时的最低目标利用率；范围 `[0, 1]`；未传时回填 `0.15` |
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

#### 9.1.4 外部系统最容易踩坑的校验点

1. `POST /nest` 请求必须携带 `Content-Type: application/json`；缺失或不包含 `application/json` 时返回 HTTP 400 `INVALID_REQUEST`。
2. 请求体不可为空，且必须是合法的 JSON 对象，否则返回 HTTP 400 `INVALID_REQUEST`。
3. `triggerType` 只能传 `"1"` 或 `"2"`，否则返回 `UNSUPPORTED_TRIGGER_TYPE`。
4. `productionOrders` 中若存在重复 `morderNo`，属于请求级错误，返回 `INVALID_REQUEST`。
5. `quantity = 0` 的制令会在规范化阶段被过滤；若过滤后没有有效制令，返回 `NO_VALID_ORDERS`。
6. `sheets[].utilization` 和 `sheets[].tailSheetUtilization` 都必须在 `[0, 1]` 内；`sheets[].partSpacing`、`marginX`、`marginY` 和板材边距都必须 `>= 0`。
7. `sheets[].length/width` 必须 `> 0`；`sheets[].height` 必须 `>= 0`。
8. `pbToolList[]` 中 `toolName`、`toolHolderModel`、`overhangLength`、`effectiveLength`、`cuttingEdgeLength` 为必填字段，缺失任一将返回 `INVALID_REQUEST`；单制令去重后的 `toolNo` 超过 24，不是请求级 `400`，而是该制令进入业务性失败。
9. `planarGraphKey` 中若含有 `://`，则仅允许 `http://`、`https://` 或 `file://` 开头；其他 scheme（如 `ftp://`）返回 `400`。纯文件 key（不含 `://`）和本地绝对路径不受限制。
10. 平面图形文件不可访问、本地文件不存在、解析失败，通常表现为对应制令业务性失败，而不是整个请求直接 `400`。
11. `trimming` 只能传整数 `0`/`1` 或字符串 `"0"`/`"1"`，否则返回 `INVALID_REQUEST`。
12. `trimming_gap`、`trimming_min_width`、`trimming_min_length` 必须是数字且 `>= 0`，否则返回 `INVALID_REQUEST`。

#### 9.1.5 最小请求示例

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

#### 9.1.6 成功响应判断

情况一：新任务受理，返回 HTTP `202`

```json
{
  "taskId": "NEST-20260520-001",
  "requestHash": "9f5e3bc0e42d13f79f5e3bc0e42d13f79f5e3bc0e42d13f79f5e3bc0e42d13f7",
  "taskStatus": "QUEUED",
  "queuePosition": 2,
  "submittedAt": "2026-05-20T10:25:13+08:00"
}
```

情况二：命中相同版本且尚未结束，返回 HTTP `200`

```json
{
  "taskId": "NEST-20260520-001",
  "requestHash": "9f5e3bc0e42d13f79f5e3bc0e42d13f79f5e3bc0e42d13f79f5e3bc0e42d13f7",
  "taskStatus": "RUNNING",
  "queuePosition": null,
  "submittedAt": "2026-05-20T10:25:13+08:00",
  "startedAt": "2026-05-20T10:25:20+08:00",
  "finishedAt": null,
  "failureSummary": null
}
```

情况三：命中相同版本且已终态，返回 HTTP `200`，并直接返回业务结果对象。

```json
{
  "taskId": "NEST-20260520-001",
  "nestingDuration": 6.42,
  "trimmingApplied": 0,
  "coordinateOrigin": "bottom-left",
  "totalPartsInput": 8,
  "placedPartCount": 8,
  "unplacedPartCount": 0,
  "successfulMorders": ["MO-240601-001"],
  "failedMorders": [],
  "failureDetails": {},
  "contours": [],
  "unplacedParts": [],
  "sheets": [
    {
      "sheetId": "ff1a0723c0dfffcd15d4b543417a7944",
      "sheetNo": "PB260601xxxxx1",
      "sizeType": "S1",
      "materialCode": "Q235",
      "length": 2440.0,
      "width": 1220.0,
      "height": 18.0,
      "utilization": 0.873,
      "packageUtilizationRate": 0.920,
      "partCount": 5,
      "panelFrontSvgFileKey": "15d66d28e2334823bef405343d1a3ba6",
      "panelBackSvgFileKey": "8c44a8491acf4b4bb085f4d8336d7c58",
      "panelFrontDxfFileKey": "296a43c9fede4a8badc0f5d4aa51eca8",
      "panelBackDxfFileKey": "6a76c64243714e319068b70d3f63b166",
      "pbTotalToolList": [],
      "orderResults": [],
      "parts": []
    }
  ]
}
```

#### 9.1.7 外部系统处理建议

1. 无论返回 `202` 还是未终态 `200`，都继续轮询 `GET /tasks/{taskId}`。
2. 将 `taskId` 作为业务主查询键保存。
3. 如果响应中带 `requestHash`，一并保存，便于后续排查版本切换问题。
4. 如果 `POST /nest` 已直接返回终态业务结果，而业务侧仍要记录版本元信息，再补调一次 `GET /tasks/{taskId}`。
5. 若返回 HTTP `429` + `QUEUE_FULL`，表示队列容量已满，本次提交未进入队列，也不会生成新的任务版本；当前接口不返回 `Retry-After`，建议调用方按 2 到 5 秒或指数退避方式重试。
6. 因 `QUEUE_FULL` 或 `INTERNAL_ERROR` 需要重试同一业务任务时，建议保持相同 `taskId` 和相同业务参数，利用幂等规则避免重复版本。

### 9.2 GET /tasks/{taskId}

#### 9.2.1 用途

查询该 `taskId` 当前最新版本的状态和结果。

#### 9.2.2 请求头

| Header | 必填 | 说明 |
| --- | --- | --- |
| `X-Api-Key` | 条件必填 | 启用认证时必须提供 |
| `Accept-Encoding: gzip` | 否 | 需要压缩时建议提供 |

#### 9.2.3 路径参数

| 参数 | 必填 | 说明 |
| --- | --- | --- |
| `taskId` | 是 | 任务 ID |

#### 9.2.4 查询响应结构

查询接口返回统一的任务快照对象：

| 字段 | 说明 |
| --- | --- |
| `taskId` | 任务 ID |
| `requestHash` | 当前最新版本的请求哈希 |
| `taskStatus` | 当前状态 |
| `queuePosition` | 队列位置，仅 `QUEUED` 时有值 |
| `submittedAt` | 提交时间 |
| `startedAt` | 开始执行时间 |
| `finishedAt` | 完成时间 |
| `failureSummary` | 失败摘要 |
| `result` | 仅 `SUCCESS` 或业务性 `FAILED` 时返回 |

`result` 的结构与 `POST /nest` 命中终态缓存时直接返回的业务结果对象一致。外部系统通常优先关注：

| 字段 | 说明 |
| --- | --- |
| `result.successfulMorders` / `result.failedMorders` | 成功与失败制令分流 |
| `result.failureDetails` | 失败错误码与失败文案；键为 `morderNo` |
| `result.trimmingApplied` | 尾料切料是否实际执行：`0` 未裁切，`1` 已裁切 |
| `result.sheets[]` | 已生成板材结果 |
| `result.unplacedParts[]` | 未排入任何板材的失败池 |
| `result.contours[]` | 几何轮廓定义，供可视化与失败池引用 |

补充说明：只有当所有已生成板材都已完成“本地导出正/反面 SVG、DXF 文件 -> 上传文件服务器 -> 回填四个文件 key”后，查询接口才会返回终态 `result`。文件上传接口固定为 `POST {baseUrl}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload`，请求 `multipart/form-data` 字段名为 `multipartFiles`，算法服务按响应数组首元素 `0.fileKey` 提取文件 key。

#### 9.2.5 查询成功示例

运行中：

```json
{
  "taskId": "NEST-20260520-001",
  "requestHash": "9f5e3bc0e42d13f79f5e3bc0e42d13f79f5e3bc0e42d13f79f5e3bc0e42d13f7",
  "taskStatus": "RUNNING",
  "queuePosition": null,
  "submittedAt": "2026-05-20T10:25:13+08:00",
  "startedAt": "2026-05-20T10:25:20+08:00",
  "finishedAt": null,
  "failureSummary": null
}
```

成功完成：

```json
{
  "taskId": "NEST-20260520-001",
  "requestHash": "9f5e3bc0e42d13f79f5e3bc0e42d13f79f5e3bc0e42d13f79f5e3bc0e42d13f7",
  "taskStatus": "SUCCESS",
  "queuePosition": null,
  "submittedAt": "2026-05-20T10:25:13+08:00",
  "startedAt": "2026-05-20T10:25:20+08:00",
  "finishedAt": "2026-05-20T10:25:28+08:00",
  "failureSummary": null,
  "result": {
    "taskId": "NEST-20260520-001",
    "nestingDuration": 8.36,
    "trimmingApplied": 0,
    "coordinateOrigin": "bottom-left",
    "totalPartsInput": 8,
    "placedPartCount": 8,
    "unplacedPartCount": 0,
    "successfulMorders": ["MO-240601-001", "MO-240601-002"],
    "failedMorders": [],
    "failureDetails": {},
    "contours": [],
    "unplacedParts": [],
    "sheets": [
      {
        "sheetId": "ff1a0723c0dfffcd15d4b543417a7944",
        "sheetNo": "PB260601xxxxx1",
        "sizeType": "S1",
        "materialCode": "Q235",
        "length": 2440.0,
        "width": 1220.0,
        "height": 18.0,
        "utilization": 0.91,
        "packageUtilizationRate": 0.94,
        "partCount": 8,
        "panelFrontSvgFileKey": "filekey_front_svg",
        "panelBackSvgFileKey": "filekey_back_svg",
        "panelFrontDxfFileKey": "filekey_front_dxf",
        "panelBackDxfFileKey": "filekey_back_dxf",
        "pbTotalToolList": [],
        "orderResults": [],
        "parts": []
      }
    ]
  }
}
```

业务性失败：

```json
{
  "taskId": "NEST-20260520-002",
  "requestHash": "ea5c44e8d71005caea5c44e8d71005caea5c44e8d71005caea5c44e8d71005ca",
  "taskStatus": "FAILED",
  "queuePosition": null,
  "submittedAt": "2026-05-20T10:40:13+08:00",
  "startedAt": "2026-05-20T10:40:15+08:00",
  "finishedAt": "2026-05-20T10:40:23+08:00",
  "failureSummary": "制令 PO-11111、PO-22222 未完整成板",
  "result": {
    "taskId": "NEST-20260520-002",
    "nestingDuration": 8.36,
    "trimmingApplied": 0,
    "coordinateOrigin": "bottom-left",
    "totalPartsInput": 19,
    "placedPartCount": 8,
    "unplacedPartCount": 11,
    "successfulMorders": ["MO-240601-001", "MO-240601-002"],
    "failedMorders": ["MO-240601-003", "MO-240601-004"],
    "failureDetails": {
      "MO-240601-003": { "errorId": "PART_CANNOT_FIT", "message": "零件无法放入任何板材规格" },
      "MO-240601-004": { "errorId": "TOOL_LIMIT_EXCEEDED", "message": "单制令刀具数超过24把上限" }
    },
    "contours": [],
    "unplacedParts": [
      {
        "morderNo": "MO-240601-003",
        "materialSpecification": "Model-C",
        "contourId": "contour_003",
        "quantity": 4,
        "pbToolList": [],
        "marginX": 1.5,
        "marginY": 1.5,
        "failureReason": "零件无法放入任何板材规格"
      }
    ],
    "sheets": []
  }
}
```

#### 9.2.6 外部系统处理建议

1. `SUCCESS`：直接消费 `result.sheets[]`。
2. `FAILED` 且有 `result`：按业务性失败处理，同时读取成功部分和失败部分。
3. `FAILED` 且无 `result`：按系统失败处理，不使用任何局部数据。
4. `CANCELLED`：任务已中止，不再读取结果。

### 9.3 POST /tasks/{taskId}/cancel

#### 9.3.1 用途

取消指定 `taskId` 当前最新版本任务。已完成任务不会再次执行取消，接口只返回当前终态快照。

#### 9.3.2 请求头

| Header | 必填 | 说明 |
| --- | --- | --- |
| `X-Api-Key` | 条件必填 | 启用认证时必须提供 |

#### 9.3.3 成功响应判断

队列中直接取消，返回 HTTP `200`：

```json
{
  "taskId": "NEST-20260520-003",
  "requestHash": "603ff0cb1d4b6549603ff0cb1d4b6549603ff0cb1d4b6549603ff0cb1d4b6549",
  "taskStatus": "CANCELLED",
  "queuePosition": null,
  "submittedAt": "2026-05-20T11:02:13+08:00",
  "startedAt": null,
  "finishedAt": "2026-05-20T11:02:20+08:00"
}
```

运行中进入取消中，返回 HTTP `202`：

```json
{
  "taskId": "NEST-20260520-004",
  "requestHash": "77f411ef3e562e7677f411ef3e562e7677f411ef3e562e7677f411ef3e562e76",
  "taskStatus": "CANCELLING",
  "queuePosition": null,
  "submittedAt": "2026-05-20T11:03:13+08:00",
  "startedAt": "2026-05-20T11:03:18+08:00"
}
```

若任务已经是 `SUCCESS`、业务性 `FAILED` 或 `CANCELLED`，重复调用取消接口不会报 `409`，而是直接返回该最新版本当前快照；终态 `SUCCESS` / 业务性 `FAILED` 的结构与 `GET /tasks/{taskId}` 终态返回一致。

#### 9.3.4 外部系统处理建议

1. 若返回 `CANCELLING`，继续调用查询接口直到进入 `CANCELLED` 或其他终态。
2. 若任务已经终态，取消接口会直接返回当前终态快照，不会报冲突错误。
3. `cancel` 只作用于最新版本，不作用于历史版本。

## 10. 业务结果对象如何使用

### 10.1 外部系统优先关注的字段

| 字段 | 用途 |
| --- | --- |
| `nestingDuration` | 套料计算耗时 |
| `trimmingApplied` | 本次任务尾板是否实际执行了尾料裁切：`0` 否，`1` 是 |
| `successfulMorders` | 成功制令列表 |
| `failedMorders` | 失败制令列表 |
| `failureDetails` | 失败原因映射 |
| `taskFailureDetail` | 任务级失败详情（可选）；仅任务级失败且返回 `result` 时出现 |
| `unplacedParts[]` | 未排入板材的失败零件池 |
| `sheets[]` | 已生成板材结果 |
| `contours[]` | 零件轮廓定义，供前端可视化和失败池引用 |

#### `failureDetails` 与 `taskFailureDetail` 的区别

两者都描述失败，但粒度不同，是互补关系而非重复：

- `failureDetails`：**每制令级**失败映射，键为 `morderNo`，值为 `{errorId, message}`，回答“哪个制令失败”；`failedMorders` 即其键集合。
- `taskFailureDetail`：**整任务级**失败详情，单对象 `{errorId, message, errorDesc}`，回答“整个任务为什么被判失败”；仅在任务级规则拦截（如自动触发利用率/尾板校验、部分成板汇总）且仍返回 `result` 时出现，不参与 `failedMorders` 派生。
- 两者可同时出现，也可只出现其一；`failureDetails` 为空而 `taskFailureDetail` 非空是合法组合。
- 程序判定：制令分流用 `failureDetails[morderNo].errorId`；任务整体失败原因用 `taskFailureDetail.errorId`（对外可见时）或 `failureSummary`（系统性失败时）。
- 中文描述 `errorDesc` 当前仅 `taskFailureDetail` 提供，其值来自服务端 `config.json -> errorDescriptions`，未配置时回退为 `message`；`failureDetails` 仅含 `errorId + message`。
- 自动触发模式（`triggerType = "1"`）下会按板校验最低利用率：多板方案中的尾板使用 `sheets[].tailSheetUtilization`，其余板（含单板方案）使用 `sheets[].utilization`；未达标时进入任务级业务性失败，`taskFailureDetail.errorId` 分别为 `AUTO_TRIGGER_TAIL_SHEET_LOW_UTILIZATION`（尾板）或 `AUTO_TRIGGER_LOW_UTILIZATION`（非尾板）。

### 10.2 `sheets[]` 的理解方式

`result.sheets[]` 表示每一张输出板材。

每个 `sheet` 里重点读取：

| 字段 | 说明 |
| --- | --- |
| `sheetId` | 板材业务标识，直接回传请求中的 `sheets[].sheetId` |
| `sheetNo` | 算法生成的拼板号 |
| `sizeType` | 板材规格 |
| `materialCode` | 材料编号 / 材质代码 |
| `length` / `width` / `height` | 板材长、宽、厚 |
| `utilization` | 单板投影面积利用率；`Σ(板内已排零件 area) / (sheet.length × sheet.width)` |
| `packageUtilizationRate` | 单板包围盒面积利用率；`Σ(板内已排零件 projectedArea) / (sheet.length × sheet.width)` |
| `partCount` | 板上零件数 |
| `panelFrontSvgFileKey` / `panelBackSvgFileKey` | 单板正反面 SVG 结果文件 key |
| `panelFrontDxfFileKey` / `panelBackDxfFileKey` | 单板正反面 DXF 结果文件 key |
| `pbTotalToolList` | 单板去重后的总刀具清单 |
| `orderResults[]` | 当前板材内按制令聚合的数量与面积 |
| `parts[]` | 板上零件实例 |

关于板材预览，外部系统只需记住两点：

1. 查询接口不再返回 `frontPreviewSvg` / `backPreviewSvg`；若需要板材正反面预览，结果编辑插件应基于 `contours[] + sheets[].parts[]` 在本地临时生成。
2. 本地临时预览若显示圆形数字序号，其排序规则与 `processingSequence` 一致：按本板空间扫描中首次出现的制令顺序分组，组内保持原空间顺序。

关于四个文件 key，再补两点：

1. 这是文件上传接口返回的稳定文件标识，外部系统应按自己的文件服务访问规则使用，不需要感知算法服务本地文件路径。若外部系统通过 FB-MES 文件服务访问，获取文件下载 URL 可使用 FB-MES 文件预览接口 `POST {baseUrl}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/filePreview`（请求体为文件 key 字符串数组，响应 `data[].url` 为下载地址；详见 `doc/input/FB-MES接口调用_V1.2.md`）。
2. 若查询终态里没有返回四个文件 key，则说明任务未形成可交付结果；此时应按系统性失败处理，而不是尝试消费部分板材。

关于尾料切料（仅在提交时传 `trimming = 1` 时可能生效），外部系统只需理解以下三点：

1. `result.trimmingApplied = 1` 表示本次任务尾板实际执行了裁切；`0` 表示未裁切。
2. 裁切只作用于尾板（最后一张非空板；若本次只拼成一张板，则该板即尾板），且只收缩上边（`width` 方向）与右边（`length` 方向），左下角与所有零件坐标、旋转角度保持不变。
3. 发生裁切后，尾板的 `sheets[].length` / `sheets[].width` 返回的是裁切后尺寸，而不是请求里的原板尺寸；`sheetId` / `sizeType` / `materialCode` 不变。

### 10.3 `parts[]` 的理解方式

每个 `part` 表示板上一件已放置的零件实例。

#### parts[] 字段

| 字段 | 说明 |
| --- | --- |
| `sheetNo` | 当前零件所在拼板号 |
| `morderNo` | 所属制令号 |
| `sortNumber` | 同一制令的全局序号 |
| `processingSequence` | 单板加工参考顺序 |
| `area` | 零件投影面积（mm²），即原始 DXF 轮廓面积 |
| `projectedArea` | 零件包围盒面积（mm²），即原始 DXF 包围盒的长乘宽 |
| `contourId` | 对应 `contours[]` 的轮廓引用 |
| `front` | 正面布局对象（见下表） |
| `back` | 反面布局对象（见下表） |

#### front / back 字段

| 字段 | 说明 |
| --- | --- |
| `x` | 正面 `P` 点或反面 `Q` 点坐标（mm） |
| `y` | 正面 `P` 点或反面 `Q` 点坐标（mm） |
| `rotation` | 旋转角度（°）；范围 `[-180, 180]` |

说明：`Q` 表示零件未旋转时原始外接矩形左下角；`P = Q - (marginX, marginY)`。结果坐标约定为：`front.x/front.y` 返回 `P` 点坐标，`back.x` 返回 `Qx`，`back.y = sheet.width - Qy`，`back.rotation = -front.rotation`。

其中 `front` / `back` 的理解口径要统一：

1. 板材坐标原点固定为左下角，也就是 `bottom-left`。
2. 原始外接矩形左下角记为 `Q`，加入单边余量后得到余量矩形左下角参考点 `P`。
3. `front.x` / `front.y` 表示 `P` 点在板材坐标系中的位置。
4. `front.rotation` 表示零件绕 `P` 点旋转的角度。
5. `back` 面不是另一套独立坐标，而是由 `front` 面和 `Q` 点按镜像规则推导：`back.x = Qx`，`back.y = sheet.width - Qy`，`back.rotation = -front.rotation`。

小示意图如下：

```text
板材坐标系（bottom-left）

                 y+
                 ^
                 |
                 |
                 |                         零件旋转后轮廓
                 |                        /---------/
                 |                       /   part  /
                 |                      /         /
                 |                     /---------/
                 |                    *
                 |                   / \
                 |                  /   \   rotation = front.rotation
                 |                 /
                 |
                 +----------------------------------------------> x+
                (0,0)

                 * = 余量矩形左下角参考点 P
                 该点在板材坐标系中的坐标为 (front.x, front.y)
```

一句话理解：`front.x/y` 是“加入单边余量后的参考点 P”在板材上的落点。

### 10.4 `unplacedParts[]` 的理解方式

`unplacedParts[]` 是失败池数据源，表示未排入任何板材的零件。

#### unplacedParts[] 字段

| 字段 | 说明 |
| --- | --- |
| `morderNo` | 失败制令号 |
| `materialSpecification` | 物料规格描述 |
| `contourId` | 引用 `contours[]` 的轮廓序号 |
| `quantity` | 未排数量 |
| `pbToolList` | 制令总刀具清单 |
| `marginX` / `marginY` | 单边余量 |
| `failureReason` | 失败原因文案；对应 `failureDetails[morderNo].message` |

如果需要稳定错误码，请读取 `failureDetails[morderNo].errorId`；`unplacedParts[].failureReason` 只保留展示文案。

### 10.5 `contours[]` 的理解方式

`contours[]` 用于几何展示和与 `parts[]`、`unplacedParts[]` 关联。若外部系统只关心调度、状态、成功失败和板材汇总，不一定需要解析 `geometry` 细节。

#### contours[] 字段

| 字段 | 说明 |
| --- | --- |
| `contourId` | 当前响应内的轮廓引用；用于关联 `parts[]`、`unplacedParts[]` |
| `morderNo` | 所属制令号 |
| `materialSpecification` | 物料规格描述 |
| `boundingBox` | 外接包围盒对象（见下表） |
| `geometry` | 极简语义几何对象（见下方说明） |

#### contours[].boundingBox 字段

| 字段 | 说明 |
| --- | --- |
| `width` | 包围盒宽度（mm） |
| `height` | 包围盒高度（mm） |

#### contours[].geometry 字段

| 字段 | 说明 |
| --- | --- |
| `v` | 结构版本，当前固定为 `1` |
| `q` | 长度量化精度，当前固定为 `3`，表示坐标单位为 `mm × 1000` |
| `qa` | 角度量化精度，当前固定为 `3`，表示角度单位为 `deg × 1000` |
| `r` | ring 列表；每项为 `[isHole, primitives[]]`；`r[0]` 为外轮廓，`r[1..]` 为孔洞 |

#### geometry primitive 元组格式

| 元组 | 类型 | 说明 |
| --- | --- | --- |
| `["L", x0, y0, x1, y1]` | `LINE` | 两端点 |
| `["P", closed, [x0, y0, x1, y1, ...]]` | `POLYLINE` | `closed ∈ {0,1}`，点列不重复闭合终点 |
| `["LW", closed, [x0, y0, bulge0, x1, y1, bulge1, ...]]` | `LWPOLYLINE` | bulge 语义原样保留 |
| `["A", cx, cy, r, a0, a1, ccw]` | `ARC` | 角度使用 `qa` 精度 |
| `["C", cx, cy, r]` | `CIRCLE` | 完整闭合圆 |
| `["S", degree, closed, [cp...], [knots...]]` 或 `["S", degree, closed, [cp...], [knots...], [weights...]]` | `SPLINE` | 仅在权重非全 1 时返回 `weights[]` |

说明：

1. `geometry` 直接投影自服务端 canonical 语义几何，保留 `LINE/POLYLINE/LWPOLYLINE/ARC/CIRCLE/SPLINE` 与孔洞语义，不会预先降级为点列。
2. ring 闭合由容器语义保证，不重复写入闭合终点。
3. 坐标值按 `q` 精度量化后为整数（如 `q=3` 时 `12.345 mm` 存为 `12345`）；角度值按 `qa` 精度量化。

## 11. 错误码速查

### 11.1 通用接口错误码（顶层 `code`）

这里的 `code` 指 HTTP 非 `2xx` 错误响应体中的顶层字段。按当前实现，对外固定为下表所列枚举。

**重要**：这些错误码出现在请求**受理阶段**，此时任务尚未入队、不生成版本记录。外部系统不应轮询 `GET /tasks/{taskId}` 来等待这类错误恢复。

| 错误码 | 可能出现接口 | HTTP 状态 | 含义 | 触发条件 | 接入侧处理流程 |
| --- | --- | --- | --- | --- | --- |
| `UNAUTHORIZED` | 全部接口 | 401 | `X-Api-Key` 缺失或与服务端配置不匹配 | 请求未携带 `X-Api-Key` 或值不正确 | 1. 检查 `X-Api-Key` 是否正确配置；2. 修正后重试；3. 修正前不要盲目重试 |
| `INVALID_REQUEST` | 以 `POST /nest` 为主；请求方式、`Content-Type` 不符合要求时也可能出现 | 400 | 请求格式、字段或参数校验失败（通用兜底） | 以下任一条件触发：`Content-Type` 缺失或不含 `application/json`；请求体为空或非合法 JSON；`taskId` 不符合 `[A-Za-z0-9-_.]{1,128}`；`timeoutSeconds` 不在 `[1, 3600]`；`sheets`/`productionOrders` 为空数组；`morderNo` 重复；`planarGraphKey` 使用非法 scheme（非 http/https/file）；`marginX`/`marginY` 为负；`utilization` 不在 `[0, 1]`；`partSpacing` < 0；板材尺寸/边距不合法；`pbToolList` 条目非 object；`toolName`/`toolHolderModel`/`overhangLength`/`effectiveLength`/`cuttingEdgeLength` 缺失；`trimming` 不是 `0`/`1`；`trimming_gap`/`trimming_min_width`/`trimming_min_length` 非数字或为负；`tailSheetUtilization` 不在 `[0, 1]` | 1. 根据 `reason` 和 `details.field` 定位问题字段；2. 修正后重试；3. 不建议对同一错误请求盲目自动重试 |
| `UNSUPPORTED_TRIGGER_TYPE` | `POST /nest` | 400 | `triggerType` 不是 `”1”` 或 `”2”` | `triggerType` 字段值不等于 `”1”` 且不等于 `”2”` | 1. 修正为 `”1”`（自动触发）或 `”2”`（手动触发）；2. 重试 |
| `NO_VALID_ORDERS` | `POST /nest` | 400 | 过滤 `quantity = 0` 的制令后，没有剩余有效制令 | 规范化阶段将所有 `quantity = 0` 的制令过滤后，有效制令列表为空 | 1. 检查 `productionOrders[]` 中是否所有制令 `quantity` 均为 0；2. 确保至少一个制令 `quantity > 0`；3. 修正后重试 |
| `TASK_NOT_FOUND` | `GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel` | 404 | 任务不存在或已被清理 | 服务端未找到该 `taskId` 对应的任务记录 | 1. 立即停止当前查询/取消流程；2. 核对 `taskId` 是否与 `POST /nest` 返回的一致；3. 确认此前 `POST /nest` 是否真的受理成功（是否返回了 202 或 200） |
| `ROUTE_NOT_FOUND` | 错误路径或不支持的路由 | 404 | 请求 URL 路径或方法与任何已注册路由不匹配 | 请求路径不是 `/nest` 也不是 `/tasks/*`，或方法不匹配 | 1. 检查 URL 路径和 HTTP 方法是否正确；2. 确认接口为 `POST /nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel` 之一；3. 不要自动重试同一路径 |
| `QUEUE_FULL` | 仅 `POST /nest` | 429 | 任务队列已满，本次提交**未受理**，不会生成新任务版本 | 服务端任务队列达到最大容量上限 | 1. 本次提交未入队，**不要轮询** `GET /tasks/{taskId}`；2. 读取 `details.maxQueueSize` 和 `details.currentQueueSize` 用于监控/提示；3. 按 2~5 秒或指数退避重新调用 `POST /nest`；4. 重试时保持相同 `taskId` + 相同请求体，利用幂等规则避免重复版本 |
| `INTERNAL_ERROR` | 全部接口 | 500 | 服务端内部未预期异常 | 服务端处理请求时发生未捕获的异常 | 1. 记录原始请求、时间和响应内容；2. 若需自动恢复，使用相同 `taskId` + 相同请求体做幂等重试；3. 若持续出现，联系服务端运维排查 |

补充说明：

1. `QUEUE_FULL` 只会出现在 `POST /nest`，而且只有”新提交需要入队”时才会出现；命中同版本缓存的重复提交不会返回该码。
2. `QUEUE_FULL` 响应中的 `details.maxQueueSize` 和 `details.currentQueueSize` 可直接用于页面提示、监控或限流日志。
3. 若套料已算完，但板材结果文件上传失败、上传响应缺少 key、或任一板材四类文件 key 未齐备，也按系统性失败处理，不会返回部分 `result`。

### 11.1.1 哪些 `code` 需要接入侧特殊处理

| 错误码 | 是否建议自动重试 | 特殊处理要点 |
| --- | --- | --- |
| `QUEUE_FULL` | 是 | 当前接口不返回 `Retry-After`；建议按 2 到 5 秒或指数退避重新调用 `POST /nest`。由于本次未受理，不要继续轮询 `GET /tasks/{taskId}`。 |
| `UNAUTHORIZED` | 否，直到修正认证 | 先修正 `X-Api-Key`；修正前重复请求没有意义。 |
| `TASK_NOT_FOUND` | 否 | 对 `GET /tasks/{taskId}` 或 `cancel` 来说应立即停止当前流程，并先确认此前的 `POST /nest` 是否真的受理成功。 |
| `INTERNAL_ERROR` | 视业务而定 | 属于服务端异常。建议记录原始请求和时间；若需要自动恢复，使用相同 `taskId` + 相同请求体做幂等重试。 |
| `INVALID_REQUEST`、`UNSUPPORTED_TRIGGER_TYPE`、`NO_VALID_ORDERS`、`ROUTE_NOT_FOUND` | 否 | 这些都属于调用侧输入或路由问题，应修正后再发，不建议对同一错误请求做盲目自动重试。 |

### 11.2 业务结果错误码（`errorId`）

下列 `errorId` 出现在 `result.failureDetails[morderNo].errorId` 中，表示任务**已经被受理并执行过**；它们不是顶层错误响应里的 `code`。`unplacedParts[].failureReason` 只保留对应中文展示文案，**外部系统做程序判定时应使用 `errorId` 而非 `failureReason`**。

这些 `errorId` 来源于两个阶段：

1. **制令预检阶段**：在轮廓提取之前，对每个制令做基本校验（如刀具数、零件尺寸）。失败后该制令标记为失败，加入 `failedMorders[]`，其余有效制令继续参与套料。
2. **轮廓提取阶段**：在 DXF 加载/解析过程中失败，服务端根据报错关键词自动分类为不同的 `errorId`。

| `errorId` | 来源阶段 | 含义 | 触发条件 | 接入侧处理流程 |
| --- | --- | --- | --- | --- |
| `INVALID_QUANTITY` | 制令预检 | 制令 `quantity` ≤ 0 | 制令零件数量为非正数 | 注意：通过 HTTP API 提交时此 `errorId` **不会出现**（`quantity < 0` 在规范化阶段返回 `INVALID_REQUEST`，`quantity = 0` 被过滤跳过）。该值仅可能通过内部 IPC 路径触发，外部系统无需处理。 |
| `TOOL_LIMIT_EXCEEDED` | 制令预检 + 轮廓提取 | 单制令去重后刀具总数超过 24 把 | `pbToolList` 中 `toolNo` 去重后刀具数 > 24 | 1. 该制令进入业务性失败；2. **这不是整个请求 400**，只是该制令单独失败；3. 外部系统应在提交前自行校验刀具数；4. 检查 `pbToolList` 中 `toolNo` 去重后是否超过 24 |
| `PART_CANNOT_FIT` | 制令预检 | 零件包围盒（含单边余量）大于所有可用板材的有效区域（板材尺寸 − 边距） | 零件在所有可用板材规格上都无法放入 | 1. 该制令进入业务性失败；2. 检查零件尺寸与板材规格（`sheets[].length/width` 减去 `margin`）是否匹配；3. 考虑使用更大规格的板材或调整边距 |
| `DXF_PARSE_FAILED` | 轮廓提取 | DXF 文件不可访问、下载失败、文件不存在或解析失败 | 轮廓提取报错且不匹配以下任何已知错误模式 | 1. 该制令进入业务性失败；2. 检查 `planarGraphKey` 对应的文件是否可访问、格式是否正确；3. 检查网络连通性（若为 URL 源）；4. 检查 DXF 文件内容是否合法 |
| `DXF_ACCESS_DENIED` | 轮廓提取 | DXF 源无权限访问 | 轮廓提取时报错含 “access denied” 或 “unauthorized” | 1. 该制令进入业务性失败；2. 检查文件系统权限或 HTTP 认证配置；3. 若为 URL 源，检查是否需要额外的 Authorization 头或证书 |
| `DXF_SIZE_EXCEEDED` | 轮廓提取 | DXF 文件超过服务端允许的大小限制 | 轮廓提取时报错中同时含 “size” 和 “exceed” | 1. 该制令进入业务性失败；2. 检查 DXF 文件大小是否在服务端配置的限制内；3. 考虑简化 DXF 文件或调整服务端配置 |
| `CONTOUR_CACHE_MISSING` | 轮廓提取 | 轮廓缓存缺失或无法取得可用轮廓 | 轮廓提取时报错含 “contour_cache_missing”（不区分大小写） | 1. 该制令进入业务性失败；2. 可能是缓存被清理或首次加载失败；3. 尝试重新提交触发轮廓重新加载 |
| `TASK_TIMEOUT` | 轮廓提取 | 轮廓提取或相关工作单元超时 | 轮廓提取时报错含 “timed out” | 1. 该制令进入业务性失败；2. 考虑增加 `timeoutSeconds` 后重试；3. 检查 DXF 文件是否过大导致加载耗时过长 |

### 11.2.1 `errorId` 判定优先级（轮廓提取阶段）

轮廓提取阶段的 `errorId` 由服务端按以下优先级自动判定：

```text
1. CONTOUR_CACHE_MISSING   ← 报错含 “contour_cache_missing”（不区分大小写）
2. TASK_TIMEOUT            ← 报错含 “timed out”
3. DXF_ACCESS_DENIED       ← 报错含 “access denied” 或 “unauthorized”
4. DXF_SIZE_EXCEEDED       ← 报错含 “size” 且含 “exceed”
5. DXF_PARSE_FAILED        ← 以上均不匹配时的兜底值（默认）
```

外部系统在排查轮廓提取失败时，可参考以上优先级定位根因：先看是否是缓存问题，再看是否超时，再看是否权限问题，再看是否文件过大，最后才按通用解析失败处理。

### 11.3 系统性失败标识（`failureSummary`）

下列标识可能出现在 `failureSummary` 字段中，对应 **`FAILED` 且无 `result`** 的场景。这些不是 `errorId`，外部系统应统一按**系统性失败**处理，不消费任何局部结果。

| 标识 | 含义 | 处理流程 |
| --- | --- | --- |
| `NESTING_WORKER_INVALID_RESULT` | 套料计算单元返回了无效结果 | 系统性失败，`FAILED` 无 `result`。联系服务端运维排查。 |
| `NESTING_WORKER_IPC_FAILED` | 套料计算单元进程间通信失败 | 系统性失败，`FAILED` 无 `result`。联系服务端运维排查。 |
| `CONTOUR_REFERENCE_LOAD_FAILED` | 轮廓引用加载失败 | 系统性失败，`FAILED` 无 `result`。检查 DXF 文件服务是否正常。 |
| `ORDER_PRECHECK_FAILED` | 制令预检阶段整体失败（非单个制令失败） | 系统性失败，`FAILED` 无 `result`。检查板材规格配置是否有效。 |
| `NESTING_UNHANDLED_EXCEPTION` | 套料过程未处理的异常 | 系统性失败，`FAILED` 无 `result`。联系服务端运维排查。 |

补充：当任务返回了 `result`（业务性 `FAILED`）时，任务级失败原因以 `result.taskFailureDetail`（`{errorId, message, errorDesc}`）为准；本表 `failureSummary` 标识仅用于**系统性失败**（`FAILED` 无 `result`）。两者不会同时作为对外任务级原因来源：有 `result` 看 `taskFailureDetail`，无 `result` 看 `failureSummary`。

### 11.4 外部系统决策树

以下决策树总结了外部系统从提交到终态的完整判定路径：

```text
POST /nest
├─ 非 2xx → 看顶层 code（11.1）
│   ├─ UNAUTHORIZED → 修正 X-Api-Key 后重试
│   ├─ INVALID_REQUEST / UNSUPPORTED_TRIGGER_TYPE / NO_VALID_ORDERS → 修正请求体后重试
│   ├─ QUEUE_FULL → 等 2~5s 后重试 POST /nest（不轮询 GET）
│   ├─ ROUTE_NOT_FOUND → 检查 URL/方法，不重试
│   └─ INTERNAL_ERROR → 记录日志，幂等重试
│
├─ 200/202 → 保存 taskId + requestHash
│   └─ 轮询 GET /tasks/{taskId}（2~5s 间隔）
│       ├─ QUEUED / RUNNING → 继续轮询
│       ├─ CANCELLING → 继续轮询直到终态
│       ├─ SUCCESS → 消费 result.sheets[]
│       ├─ FAILED + 有 result → 业务性失败
│       │   ├─ 看 failureDetails[morderNo].errorId（11.2）分流处理
│       │   ├─ successfulMorders[] → 消费 result.sheets[] 中对应板材
│       │   └─ failedMorders[] + unplacedParts[] → 处理失败制令
│       ├─ FAILED + 无 result → 系统性失败（11.3），不消费
│       └─ CANCELLED → 终止，不读结果
│
└─ 需中止 → POST /tasks/{taskId}/cancel
    ├─ 返回 CANCELLING → 继续轮询
    └─ 返回 CANCELLED / SUCCESS / FAILED → 已是终态，按终态处理
```

关键记忆点：

1. **顶层 `code` vs `errorId`**：顶层 `code` 表示”请求未被受理”；`errorId` 表示”请求已受理，但部分制令执行失败”。
2. **`FAILED` 先看有没有 `result`**：有 `result` 走业务性失败分流（成功部分可用），无 `result` 走系统性失败（全部不可用）。
3. **程序判定用 `errorId`**：不要依赖 `unplacedParts[].failureReason` 或 `failureDetails[*].message` 做 if-else 分支，这些是展示文案。
4. **同一 `taskId` + 同一请求体**：幂等重试的正确姿势，不会产生重复版本。

## 12. curl 调用示例

### 12.1 提交任务

```powershell
curl.exe -X POST "http://127.0.0.1:8080/nest" `
  -H "Content-Type: application/json" `
  -H "X-Api-Key: replace-with-strong-api-key" `
  -H "Accept-Encoding: gzip" `
  --data-binary "{\"taskId\":\"NEST-20260520-001\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"ff1a0723c0dfffcd15d4b543417a7944\",\"sizeType\":\"S1\",\"utilization\":0.85,\"partSpacing\":11.0,\"length\":2440.0,\"width\":1220.0,\"height\":18.0,\"material\":\"Q235\",\"marginTop\":10.0,\"marginBottom\":10.0,\"marginLeft\":10.0,\"marginRight\":10.0}],\"productionOrders\":[{\"morderNo\":\"MO-240601-001\",\"materialSpecification\":\"24031101X38-260129\",\"planarGraphKey\":\"c1acf9788c08452cbc332a7a902c2e8d\",\"panelMaterialCode\":\"Q235\",\"quantity\":5,\"marginX\":1.5,\"marginY\":1.5,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolNo\":\"T01\"}]}]}"
```

### 12.2 查询任务

```powershell
curl.exe -sS "http://127.0.0.1:8080/tasks/NEST-20260520-001" -H "X-Api-Key: replace-with-strong-api-key" -H "Accept-Encoding: gzip"
```

### 12.3 取消任务

```powershell
curl.exe -X POST "http://127.0.0.1:8080/tasks/NEST-20260520-001/cancel" -H "X-Api-Key: replace-with-strong-api-key"
```

## 13. Postman 调用建议

### 13.1 提交任务

1. 方法选择 `POST`。
2. URL 填写 `{{baseUrl}}/nest`。
3. Header 添加 `Content-Type: application/json`。
4. 若启用认证，再添加 `X-Api-Key`。
5. 如需验证压缩，再添加 `Accept-Encoding: gzip`。
6. Body 选择 `raw` 和 `JSON`，粘贴请求体。

### 13.2 查询任务

1. 方法选择 `GET`。
2. URL 填写 `{{baseUrl}}/tasks/{{taskId}}`。
3. 发送请求后，先看 `taskStatus`。
4. 若进入终态，再读取 `result`。

### 13.3 常见判定方式

1. 看响应头是否有 `Content-Encoding: gzip`。
2. 看响应体 `taskStatus` 是否进入终态。
3. 看 `FAILED` 时是否包含 `result`。
4. 看 `POST /nest` 的 `200` 响应到底是任务快照对象，还是直接的业务结果对象。

## 14. 对接注意事项

1. `POST /nest` 返回 `200` 不一定表示“新任务刚执行完成”，也可能只是命中已有版本。
2. `POST /nest` 命中终态版本时，返回的是直接业务结果对象，不带 `requestHash`、`submittedAt` 等外层元信息。
3. `GET /tasks/{taskId}` 始终只返回该 `taskId` 的最新版本，而不是历史版本。
4. `POST /tasks/{taskId}/cancel` 也只作用于该 `taskId` 的最新版本。
5. 外部系统不要自行计算 `requestHash`，以服务端返回值为准。
6. 外部系统在判断失败时，应优先使用 `errorId`，不要只依赖中文 `message`。
7. `CANCELLED` 和系统性 `FAILED` 不返回部分结果，因此外部系统不应尝试从这两类终态中提取 `sheets[]`。
8. 同一 `taskId` 重新提交且参数已变化时，服务端会识别为新版本，并自动取消旧的活跃版本。
9. `sheetId` 是业务侧板材标识，`sheetNo` 是算法生成的拼板号；消费结果时不要混用这两个字段。
10. 若需要对失败零件做类型分流，错误码来自 `failureDetails[morderNo].errorId`，而不是 `unplacedParts[].failureReason`。

## 15. 推荐落地方式

对于大多数外部系统，推荐采用下面的集成模式：

1. 业务提交时调用 `POST /nest`。
2. 业务库保存 `taskId`、`requestHash`、提交报文、提交时间。
3. 后台任务定时轮询 `GET /tasks/{taskId}`。
4. 终态后将 `SUCCESS`、业务性 `FAILED`、系统性 `FAILED`、`CANCELLED` 分流处理。
5. 如需前端可视化，直接使用 `result.sheets[]`、`result.contours[]`、`result.unplacedParts[]`，以及各板内的 `result.sheets[].parts[]`。

这套方式最接近当前服务的真实语义，改造成本最低，也最容易排查问题。
