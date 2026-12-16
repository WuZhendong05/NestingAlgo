# 套料算法接口文档

## 1. 文档说明

### 1.1 适用范围

本文档用于定义套料算法服务的 HTTP 接口契约，供业务系统、前端可视化组件和测试验收使用。接口规则以 [prd.md](./prd.md) 为准，本文档侧重接口组织、请求响应示例和错误码约定。

### 1.2 设计原则

1. 任务模型采用异步受理模式，以适配任务队列、状态查询、任务取消和任务变更。
2. 幂等规则采用 `taskId + requestHash` 联合幂等。
3. 人工审核位于外部业务系统，人工移动、旋转、删除、临时增加后的结果必须由外部业务系统执行二次校验；本服务不提供编辑后自动复核能力。
4. 自动触发任务遵守利用率目标；手动触发任务仅豁免利用率目标，不豁免几何与工艺约束。
5. 公开提交契约采用 body-driven 模式：调用方仅需提交 JSON 请求体与标准请求头，`requestHash` 由服务端按规范化请求体计算；不要求也不接受调用方通过历史自定义头部传入版本键。

### 1.3 基础信息

| 项目 | 说明 |
| --- | --- |
| 协议 | HTTP/HTTPS |
| 数据格式 | `application/json; charset=utf-8` |
| 字符编码 | UTF-8 |
| 坐标原点 | 板材左下角，`bottom-left` |
| 单位 | 长度 mm，角度 °，面积 mm²，时间 s |
| 时间格式 | ISO 8601，示例：`2026-04-30T10:25:13+08:00` |

### 1.4 对齐基线

本文档已按以下上游文档做接口级对齐，评审与验收以这些文档的交集为准：

1. [prd.md](./prd.md)：需求边界、验收规则、状态机和业务失败语义。
2. [http_design.md](./http_design.md)：HTTP 主控处理流程、规范化算法、版本切换和取消协议。
3. [dto_ipc_cache_design.md](./dto_ipc_cache_design.md)：`TaskQueryProjection`、`BusinessResult`、`ContourDefinition` 等共享 DTO 定义。
4. [http_test_case.md](./testcase/http_test_case.md)：接口测试覆盖面、边界场景和回归验收口径。

## 2. 通用约定

### 2.1 任务状态

| 状态 | 说明 |
| --- | --- |
| `QUEUED` | 已通过参数校验，等待执行 |
| `RUNNING` | 正在执行轮廓提取、套料计算或结果投射 |
| `CANCELLING` | 已收到取消请求，等待当前工作单元安全停止 |
| `SUCCESS` | 任务成功完成 |
| `FAILED` | 任务失败；业务性失败可返回已完成板材结果，系统性失败/超时不返回部分结果 |
| `CANCELLED` | 任务已取消，不返回部分结果 |

补充说明：`SUPERSEDED` 为内部状态，表示版本被同一 `taskId` 的新版本覆盖；该状态**对外不可见**：`GET /tasks/{taskId}` 始终返回最新版本，旧版本自动跳过。外部系统无需处理该状态。

### 2.2 幂等规则

1. 服务端对请求体进行规范化后计算 `requestHash`。
2. 相同 `taskId` 且 `requestHash` 相同：直接命中缓存，不重新计算。
3. 相同 `taskId` 但 `requestHash` 不同：视为新版本任务，不复用旧结果。
4. `GET /tasks/{taskId}` 与 `POST /tasks/{taskId}/cancel` 均只作用于该 `taskId` 的**最新版本**；历史版本若需关联，调用方应自行保存对应 `requestHash`。

补充规则：

1. `taskId` 只作为业务键，不参与 `requestHash` 计算。
2. 参与哈希前，服务端会先过滤 `quantity = 0` 的制令；若过滤后无有效制令，则返回 HTTP 400 `NO_VALID_ORDERS`。
3. `productionOrders` 按 `morderNo` 升序排序；每个制令内的 `pbToolList` 按 `toolNo` 升序排序。
4. `sheets` 按 `sizeType`、`sheetId` 升序排序；参与哈希的浮点字段统一按 3 位小数四舍五入。
5. `requestHash` 采用 SHA-256，输出 64 位十六进制字符串。
6. 同一 `taskId` 收到新 `requestHash` 时，若旧最新版本处于 `QUEUED`、`RUNNING` 或 `CANCELLING`，服务端会先触发旧版本取消流程，再受理新版本；若旧版本已终态，则直接受理新版本。

### 2.3 认证规则

1. 当 `config.json` 中 `security.apiKey` 非空且不为 `"*"` 时，所有对外接口都必须在请求头中携带 `X-Api-Key`。
2. `X-Api-Key` 缺失或不匹配时，返回 HTTP 401，错误码 `UNAUTHORIZED`。
3. 当 `security.apiKey` 为空字符串或 `"*"` 时，可禁用认证，该模式仅建议用于内网测试环境。
4. 当前实现的 `UNAUTHORIZED.reason` 文本直接返回校验器原文：缺少 API Key 时为 `missing api key`，不匹配时为 `invalid api key`。

### 2.4 gzip 压缩使用说明

1. HTTP 响应 gzip 压缩是否启用，由服务端全局配置 `config.json -> server.gzipEnabled` 控制。
2. 当服务端已开启 gzip 且客户端请求头携带 `Accept-Encoding: gzip` 时，服务端可返回压缩响应。
3. gzip 生效时，响应头应包含 `Content-Encoding: gzip`；这是调用方判断压缩是否生效的唯一可靠依据。
4. 若客户端未发送 `Accept-Encoding: gzip`，则不应假设服务端一定返回压缩内容。
5. Postman 等客户端可能自动解压响应体，因此即使正文仍显示为可读 JSON，也不影响 gzip 已生效的判断。

推荐用法：

```http
Accept-Encoding: gzip
```

PowerShell `curl.exe` 示例：

```powershell
curl.exe -sS -o NUL -D - -H "Accept-Encoding: gzip" http://127.0.0.1:8080/tasks/demo
```

若服务启用了 API Key 认证：

```powershell
curl.exe -sS -o NUL -D - -H "X-Api-Key: replace-with-strong-api-key" -H "Accept-Encoding: gzip" http://127.0.0.1:8080/tasks/demo
```

预期结果：响应头包含 `Content-Encoding: gzip`。

### 2.5 通用错误响应体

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

字段说明：

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `code` | string | 是 | 错误码，见第 6 章 |
| `reason` | string | 是 | 错误原因文本 |
| `details` | object | 否 | 附加上下文信息 |

### 2.6 CORS 预检约定

1. 浏览器场景下，服务端应支持对 `POST /nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel` 的 CORS 预检请求。
2. 对合法预检请求，服务端应返回 HTTP `204 No Content`。
3. 当前实现固定返回以下 CORS 响应头（适用所有响应）：
   - `Access-Control-Allow-Origin: *`
   - `Access-Control-Allow-Methods: GET, POST, OPTIONS`
   - `Access-Control-Allow-Headers: Content-Type, X-Api-Key, Authorization, Accept, Origin, X-Requested-With`
   - `Access-Control-Max-Age: 86400`
4. CORS 预检与公开接口契约不依赖历史自定义头部 `X-Task-Id`、`X-Request-Hash`。

## 3. POST /nest

### 3.1 用途

提交新的套料任务。提交成功后，任务进入状态机，由调用方通过 `GET /tasks/{taskId}` 查询任务进度与结果。

### 3.2 请求头

| Header | 必填 | 说明 |
| --- | --- | --- |
| `Content-Type: application/json` | 是 | 请求体为 JSON |
| `X-Api-Key` | 条件必填 | `security.apiKey` 非空且不为 `"*"` 时必须提供 |

补充说明：

1. `POST /nest` 的公开提交契约不使用 `X-Task-Id`、`X-Request-Hash` 等历史自定义头部。
2. `taskId` 必须从 JSON 请求体读取，`requestHash` 由服务端按规范化后的请求体计算并在响应中返回。

### 3.3 请求体字段

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `taskId` | string | 是 | 套料任务唯一标识。合法字符：`[A-Za-z0-9\-_.]`，最大长度 128 字符；不符合格式时返回 HTTP 400 `INVALID_REQUEST` |
| `triggerType` | string | 是 | `"1"`=系统触发，`"2"`=手动触发 |
| `timeoutSeconds` | integer | 是 | 当前任务超时阈值；未传时按默认值回填后再进入规范化请求快照 |
| `sheets` | array | 是 | 可用板材列表 |
| `productionOrders` | array | 是 | 制令列表 |

#### 请求体 sheets[] 对象字段

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `sheets[].sheetId` | string | 是 | 板材唯一标识（业务侧生成） |
| `sheets[].sizeType` | string | 是 | 板材规格类型 |
| `sheets[].utilization` | number | 否 | 该板材最低目标利用率，范围 `[0, 1]`；未传时按默认值回填 |
| `sheets[].partSpacing` | number | 是 | 该板材的零件最小间距，必须 `>= 0` |
| `sheets[].length` | number | 是 | 板材长度（mm），必须 `> 0` |
| `sheets[].width` | number | 是 | 板材宽度（mm），必须 `> 0` |
| `sheets[].height` | number | 是 | 板材厚度（mm），必须 `>= 0` |
| `sheets[].material` | string | 是 | 板材材质名称 / 材料编号来源字段 |
| `sheets[].marginTop` | number | 是 | 板材上边缘留边（mm），必须 `>= 0` |
| `sheets[].marginBottom` | number | 是 | 板材下边缘留边（mm），必须 `>= 0` |
| `sheets[].marginLeft` | number | 是 | 板材左边缘留边（mm），必须 `>= 0` |
| `sheets[].marginRight` | number | 是 | 板材右边缘留边（mm），必须 `>= 0` |

说明：`utilization` 与 `partSpacing` 已从旧版本根节点迁移到 `sheets[]` 中；不同板材规格可配置不同的利用率目标和零件间距。

#### productionOrders[] 对象字段

| 路径 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `productionOrders[].morderNo` | string | 是 | 生产制令号；同一请求内不得重复 |
| `productionOrders[].materialSpecification` | string | 是 | 物料规格描述 |
| `productionOrders[].planarGraphKey` | string | 是 | 平面图形文件 key；若部署实现兼容 URL 或本地路径，也统一由该字段承载 |
| `productionOrders[].panelMaterialCode` | string | 是 | 制令材料编号，应与可用板材材质匹配 |
| `productionOrders[].quantity` | integer | 是 | 制令零件总数 |
| `productionOrders[].marginX` | number | 是 | X 方向单边余量（mm），必须 `>= 0` |
| `productionOrders[].marginY` | number | 是 | Y 方向单边余量（mm），必须 `>= 0` |
| `productionOrders[].pbToolList` | array | 否 | 编程刀具清单；按 `toolNo` 去重后超过 24 把时，该制令进入业务性失败 |

##### pbToolList[]（ToolDTO）对象字段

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

说明：`pbToolList` 是唯一刀具列表结构，服务端按 `toolNo` 去重。请求只接受最新字段名，不再保留旧版别名或根级回退字段。

### 3.3.1 校验与规范化补充规则

| 规则项 | 约束 |
| --- | --- |
| `Content-Type` | `POST /nest` 请求必须携带 `Content-Type: application/json`；缺失或不包含 `application/json` 时返回 HTTP 400 `INVALID_REQUEST` |
| 请求体 | `POST /nest` 请求体不可为空，否则返回 HTTP 400 `INVALID_REQUEST` |
| 请求体格式 | 请求体必须是合法的 JSON 对象，否则返回 HTTP 400 `INVALID_REQUEST` |
| `timeoutSeconds` | 有效范围 `[1, 3600]`；未传时回填配置默认值 |
| `sheets[].utilization` | 有效范围 `[0, 1]`；`0` 合法，表示该板材不设利用率下限 |
| `sheets[].partSpacing` | 必须 `>= 0`；`0` 合法 |
| `productionOrders[].marginX/marginY` | 必须 `>= 0`；`0` 合法 |
| `triggerType` | 仅允许 `"1"` 或 `"2"`；非法时返回 `UNSUPPORTED_TRIGGER_TYPE` |
| `sheets` | 必须是非空数组；否则返回 HTTP 400 `INVALID_REQUEST` |
| `sheets[].sheetId` | 不可为空；由业务侧生成并在结果中原样回传 |
| `sheets[].length/width` | 必须 `> 0` |
| `sheets[].height` | 必须 `>= 0` |
| `sheets[].marginTop/Bottom/Left/Right` | 必须 `>= 0` |
| `productionOrders` | 必须是非空数组；否则返回 HTTP 400 `INVALID_REQUEST` |
| 重复 `morderNo` | 请求级错误，返回 HTTP 400 `INVALID_REQUEST` |
| `quantity` | 必须 `>= 0`；负值返回 HTTP 400 `INVALID_REQUEST` |
| `quantity = 0` | 服务端在规范化阶段过滤；若过滤后无有效制令，返回 HTTP 400 `NO_VALID_ORDERS` |
| `planarGraphKey` 来源非法 | 若 `planarGraphKey` 中含有 `://`，则仅允许 `http://`、`https://` 或 `file://` 开头；其他 scheme（如 `ftp://`）返回 HTTP 400 `INVALID_REQUEST`。纯文件 key（不含 `://`）和本地绝对路径不受限制 |
| 单制令刀具数超限 | `pbToolList` 按 `toolNo` 去重后若超过 24，仅该制令写入 `failedMorders`/`failureDetails`，任务整体不返回 HTTP 400 |
| `pbToolList` 条目必填字段缺失 | `pbToolList` 中 `toolNo`、`equipmentNo`、`toolName`、`toolHolderModel`、`overhangLength`、`effectiveLength`、`cuttingEdgeLength` 为必填字段；缺失任一将返回 HTTP 400 `INVALID_REQUEST` |
| DXF 不可访问或本地文件不存在 | 仅对应制令失败，任务其余部分继续执行 |
| DXF URL 不在白名单 / 本地路径越权 / 文件过大 / 解析失败 | 均按对应制令业务失败处理，错误码统一为 `DXF_PARSE_FAILED` |

说明：请求体规范化后的快照会作为版本事实源保存，以保证 `requestHash` 可复算、版本切换可追踪。

补充说明：当前实现的 `400` 类 `reason` 文本直接返回校验器原文，例如：

- `taskId must match [A-Za-z0-9-_.] and be <= 128 chars`
- `sheets[0].utilization must be within [0, 1]`
- `timeoutSeconds must be within [1, 3600]`
- `sheets[0].partSpacing must be >= 0`
- `sheets must be a non-empty array`
- `productionOrders must be a non-empty array`
- `duplicate morderNo detected`
- `quantity must be non-negative`
- `marginX/marginY must be >= 0`
- `planarGraphKey uses an unsupported scheme`
- `nest requires application/json content type`
- `missing request body`
- `request body must be a valid JSON object`
- `no valid orders remain after filtering quantity = 0`（对应错误码 `NO_VALID_ORDERS`）

### 3.4 请求示例

```json
{
  "taskId": "NEST-20260430-001",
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
    },
    {
      "sheetId": "fc94c0c5e779ad2f2e8d1da7caeee5e9",
      "sizeType": "S2",
      "utilization": 0.80,
      "partSpacing": 6.0,
      "length": 3050.0,
      "width": 1525.0,
      "height": 25.0,
      "material": "Q235",
      "marginTop": 15.0,
      "marginBottom": 15.0,
      "marginLeft": 15.0,
      "marginRight": 15.0
    }
  ],
  "productionOrders": [
    {
      "morderNo": "MO-240601-001",
      "materialSpecification": "24031101X38-260129",
      "planarGraphKey": "c1acf9788c08452cbc332a7a902c2e8d",
      "panelMaterialCode": "Q235",
      "quantity": 50,
      "marginX": 2.5,
      "marginY": 2.5,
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
    },
    {
      "morderNo": "MO-240601-002",
      "materialSpecification": "PC0116100025B-251119",
      "planarGraphKey": "f91d39198e05414bb35f37490c92dc6a",
      "panelMaterialCode": "Q235",
      "quantity": 120,
      "marginX": 2.0,
      "marginY": 2.0,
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

### 3.5 成功响应

#### 202 Accepted - 新版本受理成功

字段说明：

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `taskId` | string | 是 | 任务 ID |
| `requestHash` | string | 是 | 规范化请求体哈希（SHA-256，64 位十六进制字符串） |
| `taskStatus` | string | 是 | 当前实现中可能为 `QUEUED` 或 `RUNNING`；服务端会在返回前尝试立即启动下一任务 |
| `queuePosition` | integer | 否 | 队列位置，仅 `QUEUED` 时有值 |
| `submittedAt` | string | 是 | 任务受理时间 |
| `startedAt` | string | 否 | 任务已被立即启动时返回 |
| `finishedAt` | string | 否 | 固定为 `null` |
| `failureSummary` | string | 否 | 固定为 `null` |

```json
{
  "taskId": "NEST-20260430-001",
  "requestHash": "a1b2c3d4e5f6a7b8c9d0e1f2a3b4c5d6e7f8a9b0c1d2e3f4a5b6c7d8e9f0a1b2",
  "taskStatus": "RUNNING",
  "queuePosition": null,
  "submittedAt": "2026-04-30T10:25:13+08:00",
  "startedAt": "2026-04-30T10:25:20+08:00",
  "finishedAt": null,
  "failureSummary": null
}
```

补充说明：若当前没有空闲执行槽位，`202` 响应也可能返回 `taskStatus = QUEUED` 与非空 `queuePosition`。

#### 200 OK - 幂等命中（当前版本未终态）

当相同 `taskId + requestHash` 对应版本仍处于 `QUEUED`、`RUNNING` 或 `CANCELLING` 时，`POST /nest` 直接返回该版本当前状态，不重复入队；返回体结构与 `GET /tasks/{taskId}` 一致。

```json
{
  "taskId": "NEST-20260430-001",
  "requestHash": "a1b2c3d4e5f6a7b8c9d0e1f2a3b4c5d6e7f8a9b0c1d2e3f4a5b6c7d8e9f0a1b2",
  "taskStatus": "RUNNING",
  "queuePosition": null,
  "submittedAt": "2026-04-30T10:25:13+08:00",
  "startedAt": "2026-04-30T10:25:20+08:00",
  "finishedAt": null,
  "failureSummary": null
}
```

#### 200 OK - 幂等命中（当前版本已终态）

当命中版本已处于 `SUCCESS` 或业务性 `FAILED` 终态时，`POST /nest` **直接返回 `BusinessResult` 对象**，不再额外包裹任务查询外层对象。调用方若需要 `requestHash`、`submittedAt`、`startedAt`、`finishedAt` 等版本元信息，应通过 `GET /tasks/{taskId}` 查询最新版本快照。

```json
{
  "taskId": "NEST-20260430-001",
  "coordinateOrigin": "bottom-left",
  "nestingDuration": 18.36,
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
      "utilization": 0.873,
      "packageUtilizationRate": 0.92,
      "partCount": 2,
      "panelFrontDxfFileKey": "296a43c9fede4a8badc0f5d4aa51eca8",
      "panelBackDxfFileKey": "6a76c64243714e319068b70d3f63b166",
      "panelFrontSvgFileKey": "15d66d28e2334823bef405343d1a3ba6",
      "panelBackSvgFileKey": "8c44a8491acf4b4bb085f4d8336d7c58",
      "pbTotalToolList": [],
      "orderResults": [],
      "parts": []
    }
  ]
}
```

### 3.6 失败响应示例

#### 400 Bad Request - 参数不合法

```json
{
  "code": "INVALID_REQUEST",
  "reason": "sheets[0].utilization must be within [0, 1]",
  "details": {
    "field": "sheets[0].utilization",
    "value": 1.2
  }
}
```

#### 429 Too Many Requests - 队列已满

```json
{
  "code": "QUEUE_FULL",
  "reason": "任务队列已满，请稍后重试",
  "details": {
    "maxQueueSize": 16,
    "currentQueueSize": 16
  }
}
```

说明：当前实现中的 HTTP 适配器默认任务队列上限为 `16`；错误响应中的 `maxQueueSize` 与 `currentQueueSize` 为运行时实值。

## 4. GET /tasks/{taskId}

### 4.1 用途

查询指定 `taskId` 的**最新版本**任务状态；当该最新版本进入 `SUCCESS` 或业务性 `FAILED` 终态时，可返回完整结果。

补充约束：终态 `result` 仅在所有已生成板材均已完成“本地导出正/反面 SVG、DXF 文件 -> 调用文件上传接口 -> 回填四个文件 key”后才允许返回。文件上传接口固定为 `POST {baseUrl}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload`，请求 `multipart/form-data` 且字段名为 `multipartFiles`，算法服务按响应数组首元素 `0.fileKey` 提取 key；若任一文件上传失败或未取得 key，则任务按系统性失败处理，不返回 `result`。

补充约束：本地导出的 `front.svg`、`back.svg`、`front.dxf`、`back.dxf` 文件保留策略由顶层全局配置 `debugMode` 控制；`debugMode = true` 时必须保留本地文件供排障，`debugMode = false` 时仅允许在任务成功写入终态结果后再清理本地文件。该保留策略不改变对外响应结构，对外仍只返回四类文件 key，不返回 `frontPreviewSvg` / `backPreviewSvg`。

### 4.2 请求头与路径参数

请求头：

| Header | 必填 | 说明 |
| --- | --- | --- |
| `X-Api-Key` | 条件必填 | `security.apiKey` 非空且不为 `"*"` 时必须提供 |

路径参数：

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `taskId` | string | 是 | 任务 ID |

### 4.3 响应体结构

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `taskId` | string | 是 | 任务 ID |
| `requestHash` | string | 是 | 规范化请求体哈希（SHA-256，64 位十六进制字符串） |
| `taskStatus` | string | 是 | 任务状态 |
| `queuePosition` | integer | 否 | 队列位置；非 `QUEUED` 状态可为空 |
| `submittedAt` | string | 是 | 提交时间 |
| `startedAt` | string | 否 | 开始执行时间 |
| `finishedAt` | string | 否 | 完成时间 |
| `failureSummary` | string | 否 | 失败摘要 |
| `result` | object | 否 | 仅在 `SUCCESS` 或业务性 `FAILED` 终态时返回；非终态、`CANCELLED` 与系统性 `FAILED` 不返回 |

#### result 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.taskId` | string | 是 | 任务 ID |
| `result.nestingDuration` | number | 是 | 套料计算 + 结果投射总耗时（秒） |
| `result.coordinateOrigin` | string | 是 | 坐标原点，固定为 `bottom-left` |
| `result.totalPartsInput` | integer | 是 | 输入零件总数 |
| `result.placedPartCount` | integer | 是 | 已排版零件总数 |
| `result.unplacedPartCount` | integer | 是 | 未排版零件总数 |
| `result.successfulMorders` | array(string) | 是 | 完整成板制令列表 |
| `result.failedMorders` | array(string) | 是 | 未完整成板制令列表 |
| `result.failureDetails` | object | 是 | 每制令失败详情映射，键为 `morderNo`；与 `taskFailureDetail` 的区别见下方“failureDetails 与 taskFailureDetail 区别” |
| `result.taskFailureDetail` | object | 否 | 任务级失败详情；仅当整任务被任务级规则判失败且仍返回 `result` 时出现（如自动触发利用率/尾板拦截、部分成板的任务级汇总）；结构见下 |
| `result.contours` | array | 是 | 轮廓定义列表 |
| `result.unplacedParts` | array | 是 | 未排零件池，可直接驱动失败池渲染 |
| `result.sheets` | array | 是 | 板材排样结果列表 |

#### failureDetails[morderNo] 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.failureDetails.<morderNo>.errorId` | string | 是 | 失败错误码 |
| `result.failureDetails.<morderNo>.message` | string | 是 | 失败原因文本 |

#### taskFailureDetail 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.taskFailureDetail.errorId` | string | 是 | 任务级失败错误码（见 §6.3） |
| `result.taskFailureDetail.message` | string | 是 | 任务级失败原因文本 |
| `result.taskFailureDetail.errorDesc` | string | 是 | 任务级失败中文描述；由服务端 `config.json -> errorDescriptions[errorId]` 映射，未配置该 `errorId` 时回退为 `message` 文本 |

##### failureDetails 与 taskFailureDetail 区别

| 维度 | `failureDetails` | `taskFailureDetail` |
| --- | --- | --- |
| 语义粒度 | 每制令级 | 整任务级 |
| 结构 | 对象映射，键为 `morderNo` → `{errorId, message}` | 单个对象 `{errorId, message, errorDesc}` |
| 回答的问题 | “哪个制令失败、为什么失败” | “整个任务为什么被判失败” |
| 出现条件 | 存在制令级失败时（业务性 `FAILED` 分流） | 任务被任务级规则判失败且仍返回 `result` 时 |
| 是否必填 | 业务性 `FAILED` 时必填 | 可选，仅任务级失败时出现 |
| 与 `failedMorders` 关系 | `failedMorders` = `failureDetails` 键集合 | 不参与 `failedMorders` 派生 |
| `errorId` 集合 | 制令预检 / 轮廓提取错误码（§6.2） | 任务级错误码（§6.3） |
| 中文描述 `errorDesc` | 不含（仅 `errorId + message`） | 含 `errorDesc` |

说明：两者是互补关系而非重复关系，可同时出现，也可只出现其一。`failureDetails` 为空但 `taskFailureDetail` 非空是合法组合，表示各制令本身可处理，但整任务因任务级约束（例如自动触发利用率未达标）被判失败。

`taskFailureDetail` 示例：

```json
"taskFailureDetail": {
  "errorId": "AUTO_TRIGGER_TAIL_TYPE_NOT_HIGHEST_UTILIZATION",
  "message": "tail sheet type is not the highest-utilization type",
  "errorDesc": "尾板类型不是最高利用率类型"
}
```

#### unplacedParts[] 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.unplacedParts[].morderNo` | string | 是 | 未排零件所属制令号 |
| `result.unplacedParts[].materialSpecification` | string | 是 | 物料规格描述 |
| `result.unplacedParts[].contourId` | string | 是 | 结果内轮廓引用，对应 `result.contours[].contourId` |
| `result.unplacedParts[].quantity` | integer | 是 | 当前任务中未排入任何板材的实例数量 |
| `result.unplacedParts[].pbToolList` | array | 否 | 总编程刀单，单项结构同 `ToolDTO` |
| `result.unplacedParts[].marginX` | number | 是 | X 方向单边余量（mm） |
| `result.unplacedParts[].marginY` | number | 是 | Y 方向单边余量（mm） |
| `result.unplacedParts[].failureReason` | string | 是 | 失败原因文本，需与 `failureDetails[morderNo].message` 一致 |

#### contours[] 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.contours[].contourId` | string | 是 | 结果内轮廓引用 |
| `result.contours[].morderNo` | string | 是 | 所属制令号 |
| `result.contours[].materialSpecification` | string | 是 | 物料规格描述 |
| `result.contours[].boundingBox` | object | 是 | 外接包围盒对象 |
| `result.contours[].geometry` | object | 是 | 极简语义几何对象，保留 `LINE/POLYLINE/LWPOLYLINE/ARC/CIRCLE/SPLINE` 与孔洞语义 |

#### contours[].boundingBox 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.contours[].boundingBox.width` | number | 是 | 包围盒宽度（mm） |
| `result.contours[].boundingBox.height` | number | 是 | 包围盒高度（mm） |

#### contours[].geometry 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.contours[].geometry.v` | integer | 是 | 语义几何结构版本，当前固定为 `1` |
| `result.contours[].geometry.q` | integer | 是 | 长度量化精度，当前固定为 `3`，表示坐标单位为 `mm * 1000` |
| `result.contours[].geometry.qa` | integer | 是 | 角度量化精度，当前固定为 `3`，表示角度单位为 `deg * 1000` |
| `result.contours[].geometry.r` | array | 是 | ring 列表；每项为 `[isHole, primitives[]]`，`r[0]` 必须是外轮廓，`r[1..]` 为孔洞 |

说明：

1. `contourId` 仅用于当前响应内 `contours[]`、`sheets[].parts[]`、`unplacedParts[]` 之间的关联；不暴露内部缓存/IPC 的 hash 主键语义。
2. `geometry` 采用嵌入式 `SemanticContourJson`，默认省略 `id`，其标识由父对象 `contourId` 提供；该对象直接投影自 `.ctr` 中保存的 canonical 语义几何。
3. 内部算法、缓存与 IPC 仍使用原始 contour 引用主键；HTTP 结果层对外统一使用结果对象中的 `contourId`。
4. ring 闭合由容器语义保证，不重复写入闭合终点。
5. 若原始 DXF 包含曲线/圆弧/bulge/spline 语义，HTTP 结果必须保留这些 primitive，而不是预先降级为点列。

#### contours[].geometry primitive 元组

| 元组 | 含义 | 说明 |
| --- | --- | --- |
| `["L", x0, y0, x1, y1]` | `LINE` | 两端点 |
| `["P", closed, [x0, y0, x1, y1, ...]]` | `POLYLINE` | `closed ∈ {0,1}`，点列不重复闭合终点 |
| `["LW", closed, [x0, y0, bulge0, x1, y1, bulge1, ...]]` | `LWPOLYLINE` | bulge 语义原样保留 |
| `["A", cx, cy, r, a0, a1, ccw]` | `ARC` | 角度使用 `qa` 精度 |
| `["C", cx, cy, r]` | `CIRCLE` | 完整闭合圆 |
| `["S", degree, closed, [cp...], [knots...]]` 或 `["S", degree, closed, [cp...], [knots...], [weights...]]` | `SPLINE` | 仅在权重非全 1 时返回 `weights[]` |

#### sheets[] 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.sheets[].sheetId` | string | 是 | 板材规格 ID，与请求中的 `sheets[].sheetId` 保持一致 |
| `result.sheets[].sheetNo` | string | 是 | 算法生成的拼板号，格式为 `PB{yyMMdd}{ns当日时间戳}` |
| `result.sheets[].sizeType` | string | 是 | 板材规格类型 |
| `result.sheets[].materialCode` | string | 是 | 材料编号，来源于请求板材定义 |
| `result.sheets[].length` | number | 是 | 板材长度（mm） |
| `result.sheets[].width` | number | 是 | 板材宽度（mm） |
| `result.sheets[].height` | number | 是 | 板材厚度（mm） |
| `result.sheets[].utilization` | number | 是 | 单板投影面积利用率（0~1）；计算为 `Σ(板内已排零件 area) / (sheet.length × sheet.width)` |
| `result.sheets[].packageUtilizationRate` | number | 是 | 单板包围盒面积利用率（0~1）；计算为 `Σ(板内已排零件 projectedArea) / (sheet.length × sheet.width)` |
| `result.sheets[].partCount` | integer | 是 | 板上零件数量 |
| `result.sheets[].panelFrontSvgFileKey` | string | 是 | 当前板材正面 SVG 结果文件上传文件服务器后返回的 key |
| `result.sheets[].panelBackSvgFileKey` | string | 是 | 当前板材反面 SVG 结果文件上传文件服务器后返回的 key |
| `result.sheets[].panelFrontDxfFileKey` | string | 是 | 当前板材正面 DXF 结果文件上传文件服务器后返回的 key |
| `result.sheets[].panelBackDxfFileKey` | string | 是 | 当前板材反面 DXF 结果文件上传文件服务器后返回的 key |
| `result.sheets[].pbTotalToolList` | array | 是 | 单板去重后的总刀具清单，单项结构同 `ToolDTO` |
| `result.sheets[].orderResults` | array | 是 | 按制令汇总的板内结果 |
| `result.sheets[].parts` | array | 是 | 板上零件实例列表 |

补充约束：

1. `processingSequence` 是 `result.sheets[].parts[]` 的结构化加工参考序号，并与前端预览标签序号保持一致。
2. 结果编辑插件若需展示正反面预览 SVG，必须基于 `result.contours[] + result.sheets[].parts[]` 在本地临时生成，不得要求接口返回 `frontPreviewSvg` / `backPreviewSvg`。
3. 本地临时预览若展示序号，正反面均采用本板的 `processingSequence`。制令按空间扫描首次出现顺序分组，组内保持从下向上分行、行内从左到右的顺序。
4. `panelFrontSvgFileKey` / `panelBackSvgFileKey` / `panelFrontDxfFileKey` / `panelBackDxfFileKey` 对应“先本地导出、再调用文件上传接口、最后回填”的四类板材结果文件 key；上传接口固定为 `POST {baseUrl}/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload`，使用 `multipart/form-data` 字段 `multipartFiles`，并按响应数组首元素 `0.fileKey` 回填。
5. 仅当四个文件 key 均已回填完成时，当前 `sheet` 才允许出现在终态 `result.sheets[]` 中。
6. 对完整可行结果，`result.sheets[]` 对应的最终板材多重集合必须满足输入 `sheets[]` 范围内的最小废料规则；由于零件总毛面积固定，该规则等价于“总板材面积最小的可行组合”。

#### result.sheets[].orderResults[] 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.sheets[].orderResults[].sheetNo` | string | 是 | 拼板号 |
| `result.sheets[].orderResults[].morderNo` | string | 是 | 制令号 |
| `result.sheets[].orderResults[].quantity` | integer | 是 | 该制令在当前板上的数量 |
| `result.sheets[].orderResults[].area` | number | 是 | 该制令在当前板上的投影面积总和（mm²） |

#### result.sheets[].parts[] 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.sheets[].parts[].sheetNo` | string | 是 | 拼板号 |
| `result.sheets[].parts[].morderNo` | string | 是 | 零件所属制令号 |
| `result.sheets[].parts[].sortNumber` | integer | 是 | 同一制令下的全局序号 |
| `result.sheets[].parts[].processingSequence` | integer | 是 | 单板加工序号 |
| `result.sheets[].parts[].area` | number | 是 | 零件投影面积（mm²），即原始 DXF 轮廓面积 |
| `result.sheets[].parts[].projectedArea` | number | 是 | 零件包围盒面积（mm²），即原始 DXF 包围盒的长乘宽 |
| `result.sheets[].parts[].contourId` | string | 是 | 结果内轮廓引用，对应 `result.contours[].contourId` |
| `result.sheets[].parts[].front` | object | 是 | 正面布局对象 |
| `result.sheets[].parts[].back` | object | 是 | 反面布局对象 |

#### front / back 对象字段

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `result.sheets[].parts[].front.x` | number | 是 | 正面 `P` 点 X 坐标；`P = Q - (marginX, marginY)` |
| `result.sheets[].parts[].front.y` | number | 是 | 正面 `P` 点 Y 坐标 |
| `result.sheets[].parts[].front.rotation` | number | 是 | 正面旋转角度；绕 `P` 点旋转，范围 `[-180, 180]` |
| `result.sheets[].parts[].back.x` | number | 是 | 反面 `Q` 点 X 坐标 |
| `result.sheets[].parts[].back.y` | number | 是 | 反面 `Q` 点 Y 坐标；固定等于请求板材宽度 `sheet.width - Qy` |
| `result.sheets[].parts[].back.rotation` | number | 是 | 反面旋转角度；固定等于 `-front.rotation` |

#### front.x / front.y / rotation 坐标示意

约定：板材坐标原点固定为左下角。零件未旋转时原始外接矩形左下角记为 `Q`，将 `Q` 向左平移 `marginX`、向下平移 `marginY` 后得到余量矩形左下角参考点 `P`。`front.x` / `front.y` 表示 `P` 点在板材坐标系中的落点，`front.rotation` 表示零件绕 `P` 点的旋转角。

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

补充说明：

1. `P` 点不是零件几何中心，也不是板材原点；`Q` 点是原始外接矩形左下角，`P` 点是加入余量后的定位参考点。
2. `front.rotation = 0` 时，零件保持原始姿态，仅将 `P` 点平移到 `(front.x, front.y)`。
3. `back` 面坐标与角度由 `front` 面按镜像公式唯一推导
4. 板材级预览 SVG 属于结果编辑插件的本地派生表现层，不替代 `result.sheets[].parts[]` 的结构化编辑与校验语义。

### 4.4 响应示例

#### 200 OK - 运行中

```json
{
  "taskId": "NEST-20260430-001",
  "requestHash": "a1b2c3d4e5f6a7b8c9d0e1f2a3b4c5d6e7f8a9b0c1d2e3f4a5b6c7d8e9f0a1b2",
  "taskStatus": "RUNNING",
  "queuePosition": null,
  "submittedAt": "2026-04-30T10:25:13+08:00",
  "startedAt": "2026-04-30T10:25:20+08:00",
  "finishedAt": null,
  "failureSummary": null
}
```

#### 200 OK - 成功完成

```json
{
  "taskId": "NEST-20260430-001",
  "requestHash": "a1b2c3d4e5f6a7b8c9d0e1f2a3b4c5d6e7f8a9b0c1d2e3f4a5b6c7d8e9f0a1b2",
  "taskStatus": "SUCCESS",
  "queuePosition": null,
  "submittedAt": "2026-04-30T10:25:13+08:00",
  "startedAt": "2026-04-30T10:25:20+08:00",
  "finishedAt": "2026-04-30T10:25:28+08:00",
  "failureSummary": null,
  "result": {
    "taskId": "NEST-20260430-001",
    "nestingDuration": 8.36,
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
        "utilization": 0.873,
        "packageUtilizationRate": 0.920,
        "partCount": 2,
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
}
```

#### 200 OK - 业务性失败

> **说明**：业务性 `FAILED` 时，`result.sheets[]` 必须包含所有已完整成板制令的零件（本例中 MO-240601-001、MO-240601-002 已成功），`result.contours[]` 必须覆盖成板零件与失败池零件引用的全部轮廓。`sheets: []` 仅在无任何制令成板时出现。

```json
{
  "taskId": "NEST-20260430-002",
  "requestHash": "b2c3d4e5f6a7b8c9d0e1f2a3b4c5d6e7f8a9b0c1d2e3f4a5b6c7d8e9f0a1b2c3",
  "taskStatus": "FAILED",
  "queuePosition": null,
  "submittedAt": "2026-04-30T10:40:13+08:00",
  "startedAt": "2026-04-30T10:40:15+08:00",
  "finishedAt": "2026-04-30T10:40:23+08:00",
  "failureSummary": "制令 MO-240601-003、MO-240601-004、MO-240601-005 未完整成板",
  "result": {
    "taskId": "NEST-20260430-002",
    "nestingDuration": 8.36,
    "coordinateOrigin": "bottom-left",
    "totalPartsInput": 19,
    "placedPartCount": 8,
    "unplacedPartCount": 11,
    "successfulMorders": ["MO-240601-001", "MO-240601-002"],
    "failedMorders": ["MO-240601-003", "MO-240601-004", "MO-240601-005"],
    "failureDetails": {
      "MO-240601-003": { "errorId": "PART_CANNOT_FIT", "message": "零件无法放入任何板材规格" },
      "MO-240601-004": { "errorId": "TOOL_LIMIT_EXCEEDED", "message": "单零件刀具数超过24把上限" },
      "MO-240601-005": { "errorId": "GEOMETRY_CONSTRAINT_NOT_SATISFIED", "message": "板材尺寸、边距或间距约束不满足" }
    },
    "contours": [
      {
        "contourId": "contour_001",
        "morderNo": "MO-240601-001",
        "materialSpecification": "Model-A",
        "boundingBox": { "width": 200.0, "height": 150.0 },
        "geometry": {
          "v": 1,
          "q": 3,
          "qa": 3,
          "r": [[0, [["LW", 1, [0, 0, 0, 200000, 0, 0, 200000, 150000, 0, 0, 150000, 0]]]]]
        }
      },
      {
        "contourId": "contour_002",
        "morderNo": "MO-240601-002",
        "materialSpecification": "Model-B",
        "boundingBox": { "width": 180.0, "height": 120.0 },
        "geometry": {
          "v": 1,
          "q": 3,
          "qa": 3,
          "r": [[0, [["P", 1, [0, 0, 180000, 0, 180000, 120000, 0, 120000]]]]]
        }
      },
      {
        "contourId": "contour_003",
        "morderNo": "MO-240601-003",
        "materialSpecification": "Model-C",
        "boundingBox": { "width": 320.0, "height": 180.0 },
        "geometry": {
          "v": 1,
          "q": 3,
          "qa": 3,
          "r": [[0, [["A", 160000, 90000, 90000, 0, 180000, 1], ["L", 70000, 90000, 250000, 90000]]]]
        }
      },
      {
        "contourId": "contour_004",
        "morderNo": "MO-240601-004",
        "materialSpecification": "Model-D",
        "boundingBox": { "width": 280.0, "height": 160.0 },
        "geometry": {
          "v": 1,
          "q": 3,
          "qa": 3,
          "r": [
            [0, [["P", 1, [0, 0, 280000, 0, 280000, 160000, 0, 160000]]]],
            [1, [["C", 140000, 80000, 25000]]]
          ]
        }
      },
      {
        "contourId": "contour_005",
        "morderNo": "MO-240601-005",
        "materialSpecification": "Model-E",
        "boundingBox": { "width": 260.0, "height": 140.0 },
        "geometry": {
          "v": 1,
          "q": 3,
          "qa": 3,
          "r": [[0, [["S", 3, 1, [0, 0, 80000, 0, 260000, 140000, 120000, 140000], [0, 0, 0, 1, 1, 1]]]]]
        }
      }
    ],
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
      },
      {
        "morderNo": "MO-240601-004",
        "materialSpecification": "Model-D",
        "contourId": "contour_004",
        "quantity": 4,
        "pbToolList": [],
        "marginX": 1.5,
        "marginY": 1.5,
        "failureReason": "单零件刀具数超过24把上限"
      },
      {
        "morderNo": "MO-240601-005",
        "materialSpecification": "Model-E",
        "contourId": "contour_005",
        "quantity": 3,
        "pbToolList": [],
        "marginX": 2.0,
        "marginY": 2.0,
        "failureReason": "板材尺寸、边距或间距约束不满足"
      }
    ],
    "sheets": [
      {
        "sheetId": "ff1a0723c0dfffcd15d4b543417a7944",
        "sheetNo": "PB260601xxxxx1",
        "sizeType": "S1",
        "materialCode": "Q235",
        "length": 2440.0,
        "width": 1220.0,
        "height": 18.0,
        "utilization": 0.82,
        "packageUtilizationRate": 0.88,
        "partCount": 8,
        "panelFrontSvgFileKey": "15d66d28e2334823bef405343d1a3ba6",
        "panelBackSvgFileKey": "8c44a8491acf4b4bb085f4d8336d7c58",
        "panelFrontDxfFileKey": "296a43c9fede4a8badc0f5d4aa51eca8",
        "panelBackDxfFileKey": "6a76c64243714e319068b70d3f63b166",
        "pbTotalToolList": [],
        "orderResults": [
          {
            "sheetNo": "PB260601xxxxx1",
            "morderNo": "MO-240601-001",
            "quantity": 1,
            "area": 28500.0
          }
        ],
        "parts": [
          {
            "sheetNo": "PB260601xxxxx1",
            "morderNo": "MO-240601-001",
            "sortNumber": 1,
            "processingSequence": 1,
            "area": 28500.0,
            "projectedArea": 32000.0,
            "contourId": "contour_001",
            "front": { "x": 15.0, "y": 20.0, "rotation": 0.0 },
            "back":  { "x": 16.5, "y": 1200.0, "rotation": 0.0 }
          }
        ]
      }
    ]
  }
}
```

> **注**：`sheets[].parts[]` 和 `sheets[0].parts` 中为简化示例仅展示 1 条 placement；实际响应包含所有 8 个已排零件实例。

#### 404 Not Found - 最新版本不存在

说明：当 `taskId` 从未存在，或该 `taskId` 的最新版本已被缓存淘汰时，均返回 `TASK_NOT_FOUND`。当前实现的 `reason` 文本为 `任务不存在或已被清理`，且不返回 `details` 字段。

```json
{
  "code": "TASK_NOT_FOUND",
  "reason": "任务不存在或已被清理"
}
```

## 5. POST /tasks/{taskId}/cancel

### 5.1 用途

取消指定 `taskId` 的**最新版本**任务。已完成任务不会再次执行取消，接口仅返回当前终态快照。

请求头：

| Header | 必填 | 说明 |
| --- | --- | --- |
| `X-Api-Key` | 条件必填 | `security.apiKey` 非空且不为 `"*"` 时必须提供 |

路径参数：

| 参数 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `taskId` | string | 是 | 任务 ID |

处理规则：

1. 仅作用于 `latestTaskIndex[taskId]` 当前指向的最新版本。
2. 若最新版本不存在，返回 HTTP 404 `TASK_NOT_FOUND`。
3. 若最新版本处于 `QUEUED`，服务端直接写入 `CANCELLED` 并返回取消完成快照。
4. 若最新版本处于 `RUNNING`，服务端切换到 `CANCELLING` 并返回当前状态快照。
5. 若最新版本已处于 `CANCELLING`，返回当前 `CANCELLING` 快照，不重复发送取消指令。
6. 若最新版本已处于 `SUCCESS`、`FAILED` 或 `CANCELLED` 终态，返回该终态快照，不产生新的副作用。

### 5.2 成功响应示例

#### 200 OK - 队列中任务直接取消

字段说明：

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `taskId` | string | 是 | 任务 ID |
| `requestHash` | string | 是 | 最新版本请求哈希 |
| `taskStatus` | string | 是 | 固定为 `CANCELLED` |
| `queuePosition` | integer | 否 | 固定为 `null` |
| `submittedAt` | string | 是 | 原始提交时间 |
| `startedAt` | string | 否 | 固定为 `null` |
| `finishedAt` | string | 是 | 取消完成时间 |
| `failureSummary` | string | 否 | 固定为 `null` |

```json
{
  "taskId": "NEST-20260430-003",
  "requestHash": "c3d4e5f6a7b8c9d0e1f2a3b4c5d6e7f8a9b0c1d2e3f4a5b6c7d8e9f0a1b2c3d4",
  "taskStatus": "CANCELLED",
  "queuePosition": null,
  "submittedAt": "2026-04-30T11:02:13+08:00",
  "startedAt": null,
  "finishedAt": "2026-04-30T11:02:20+08:00",
  "failureSummary": null
}
```

#### 202 Accepted - 运行中任务进入取消中

字段说明：

| 字段 | 类型 | 必填 | 说明 |
| --- | --- | --- | --- |
| `taskId` | string | 是 | 任务 ID |
| `requestHash` | string | 是 | 最新版本请求哈希 |
| `taskStatus` | string | 是 | 固定为 `CANCELLING` |
| `queuePosition` | integer | 否 | 固定为 `null` |
| `submittedAt` | string | 是 | 原始提交时间 |
| `startedAt` | string | 是 | 实际开始执行时间 |
| `finishedAt` | string | 否 | 固定为 `null` |
| `failureSummary` | string | 否 | 固定为 `null` |

```json
{
  "taskId": "NEST-20260430-004",
  "requestHash": "d4e5f6a7b8c9d0e1f2a3b4c5d6e7f8a9b0c1d2e3f4a5b6c7d8e9f0a1b2c3d4e5",
  "taskStatus": "CANCELLING",
  "queuePosition": null,
  "submittedAt": "2026-04-30T11:03:13+08:00",
  "startedAt": "2026-04-30T11:03:18+08:00",
  "finishedAt": null,
  "failureSummary": null
}
```

#### 200 OK - 已终态任务重复取消

当最新版本已处于 `SUCCESS`、业务性 `FAILED` 或 `CANCELLED` 时，取消接口返回该版本当前快照，不再返回 `409`。

```json
{
  "taskId": "NEST-20260430-001",
  "requestHash": "a1b2c3d4e5f6a7b8c9d0e1f2a3b4c5d6e7f8a9b0c1d2e3f4a5b6c7d8e9f0a1b2",
  "taskStatus": "SUCCESS",
  "queuePosition": null,
  "submittedAt": "2026-04-30T10:25:13+08:00",
  "startedAt": "2026-04-30T10:25:20+08:00",
  "finishedAt": "2026-04-30T10:25:27+08:00",
  "failureSummary": null,
  "result": {
    "taskId": "NEST-20260430-001",
    "nestingDuration": 6.42,
    "coordinateOrigin": "bottom-left",
    "totalPartsInput": 8,
    "placedPartCount": 8,
    "unplacedPartCount": 0,
    "successfulMorders": ["MO-240601-001", "MO-240601-002"],
    "failedMorders": [],
    "failureDetails": {},
    "contours": [],
    "unplacedParts": [],
    "sheets": []
  }
}
```

### 5.3 失败响应示例

#### 404 Not Found - 任务不存在

```json
{
  "code": "TASK_NOT_FOUND",
  "reason": "任务不存在或已被清理"
}
```

## 6. 错误码表

### 6.1 通用接口错误码

| 错误码 | HTTP 状态 | 说明 | 触发场景 |
| --- | --- | --- | --- |
| `UNAUTHORIZED` | 401 | 认证失败 | 缺少 `X-Api-Key` 或密钥不匹配 |
| `INVALID_REQUEST` | 400 | 请求参数不合法 | 必填字段缺失、字段格式错误、数值越界、Content-Type 不合法、请求体为空或非 JSON |
| `NO_VALID_ORDERS` | 400 | 无有效制令 | 过滤 `quantity=0` 后无可执行制令 |
| `UNSUPPORTED_TRIGGER_TYPE` | 400 | 不支持的触发方式 | `triggerType` 非 `1` 或 `2` |
| `TASK_NOT_FOUND` | 404 | 未找到任务 | 查询、取消不存在的任务，或最新版本已被缓存淘汰 |
| `ROUTE_NOT_FOUND` | 404 | 路由不存在 | 调用未注册的路径（非 `/nest`、`/tasks/{taskId}`、`/tasks/{taskId}/cancel`） |
| `QUEUE_FULL` | 429 | 队列已满 | 当前排队任务数达到上限 |
| `INTERNAL_ERROR` | 500 | 服务内部错误 | 未分类服务异常 |

补充说明：

1. 投射模块完成结果组装与 SVG/DXF 生成后的文件上传失败、上传接口返回体缺少文件 key、或终态落盘前四类板材文件 key 未齐备时，统一按系统性失败处理；对外表现为 `500` 类内部异常或终态 `FAILED` 且不返回 `result`，不得返回部分板材 key。
2. `TASK_TIMEOUT` 已从顶层 `code` 中移除，该错误仅作为业务结果错误码出现在 `failureDetails[*].errorId` 中，见 §6.2。

### 6.2 业务结果错误码

以下错误码出现在终态结果的 `failureDetails[*].errorId` 中：

| 错误码 | 来源阶段 | 说明 | 典型文本 |
| --- | --- | --- | --- |
| `TOOL_LIMIT_EXCEEDED` | 制令预检 + 轮廓提取 | 单制令去重后正反面刀具总数超过 24 把 | `单制令刀具数超过24把上限` |
| `PART_CANNOT_FIT` | 制令预检 | 零件包围盒（含单边余量）大于所有可用板材的有效区域 | `零件无法放入任何板材规格` |
| `DXF_PARSE_FAILED` | 轮廓提取 | DXF 文件不可访问、下载失败、文件不存在或解析失败（兜底错误码） | `DXF解析失败` |
| `DXF_ACCESS_DENIED` | 轮廓提取 | DXF 源无权限访问 | `DXF访问被拒绝` |
| `DXF_SIZE_EXCEEDED` | 轮廓提取 | DXF 文件超过服务端允许的大小限制 | `DXF文件大小超限` |
| `CONTOUR_CACHE_MISSING` | 轮廓提取 | 轮廓缓存缺失或无法取得可用轮廓 | `轮廓缓存缺失` |
| `TASK_TIMEOUT` | 轮廓提取 / 套料计算 / 结果投射 | 轮廓提取、套料计算或结果投射超时 | `任务执行超时` |

说明：`unplacedParts[].failureReason` 只保留对应中文展示文案，**外部系统做程序判定时应使用 `errorId` 而非 `failureReason`**。`errorId` 的判定优先级参见 `api_outside.md §11.2.1`。

### 6.3 任务级失败错误码（taskFailureDetail.errorId）

以下错误码出现在 `result.taskFailureDetail.errorId` 中，表示失败作用于整个任务，而非单个制令：

| 错误码 | 含义 |
| --- | --- |
| `NESTING_PARTIAL_FAILURE` | 部分制令未完整成板的任务级汇总 |
| `AUTO_TRIGGER_LOW_UTILIZATION` | 自动触发下非尾板利用率低于最低要求 |
| `AUTO_TRIGGER_TAIL_TYPE_NOT_HIGHEST_UTILIZATION` | 尾板类型不是最高利用率类型 |
| `PLACEMENT_GEOMETRY_INVALID` | 最终放置方案几何校验失败 |
| `ORDER_PRECHECK_FAILED` | 制令预检阶段整体失败 |
| `CONTOUR_REFERENCE_LOAD_FAILED` | 轮廓引用加载失败 |
| `RESULT_VALIDATION_FAILED` | 结果投射校验失败 |
| `NESTING_UNHANDLED_EXCEPTION` | 套料过程未处理异常 |

说明：

1. `taskFailureDetail` 仅在返回了 `result` 的终态（业务性 `FAILED`）里对外可见；系统性 `FAILED` 不返回 `result`，其任务级失败原因以任务快照的 `failureSummary` 为准（标识集合见 `api_outside.md §11.3`）。
2. `taskFailureDetail.errorId` 与 `failureDetails[morderNo].errorId`（§6.2）是两套不同的错误码集合，不要混用同一张表判定。
3. `taskFailureDetail.errorDesc` 的中文来自 `config.json -> errorDescriptions`，未配置该 `errorId` 时回退为 `message` 文本。

## 7. 状态码与返回体矩阵

### 7.1 POST /nest

| HTTP 状态 | 是否适用 | 返回体结构 | 说明 |
| --- | --- | --- | --- |
| `200` | 是 | 业务结果对象 / 任务查询响应对象 | 命中 `taskId + requestHash`：若当前版本未终态则返回当前状态；若已终态则返回业务结果 |
| `202` | 是 | 任务快照对象 | 新任务受理成功；当前实现会在返回前尝试立即启动任务，因此响应体可能为 `QUEUED` 或 `RUNNING` |
| `400` | 是 | 通用错误响应体 | 请求参数不合法、无有效制令 |
| `401` | 是 | 通用错误响应体 | 认证失败 |
| `404` | 否 | 无 | 本接口不涉及资源定位 |
| `409` | 否 | 无 | 本接口不定义冲突场景 |
| `429` | 是 | 通用错误响应体 | 队列已满 |
| `500` | 是 | 通用错误响应体 | 服务内部异常 |

### 7.2 GET /tasks/{taskId}

| HTTP 状态 | 是否适用 | 返回体结构 | 说明 |
| --- | --- | --- | --- |
| `200` | 是 | 任务查询响应对象 | 查询成功；始终返回该 `taskId` 最新版本的状态，`SUCCESS`/业务性 `FAILED` 可附带 `result` |
| `202` | 否 | 无 | 查询接口不使用异步受理状态 |
| `400` | 否 | 无 | 无请求体校验场景，路径参数非法通常由路由层拦截 |
| `401` | 是 | 通用错误响应体 | 认证失败 |
| `404` | 是 | 通用错误响应体 | 任务不存在 |
| `409` | 否 | 无 | 查询接口不定义冲突场景 |
| `429` | 否 | 无 | 查询接口不受任务队列上限约束 |
| `500` | 是 | 通用错误响应体 | 服务内部异常 |

### 7.3 POST /tasks/{taskId}/cancel

| HTTP 状态 | 是否适用 | 返回体结构 | 说明 |
| --- | --- | --- | --- |
| `200` | 是 | 任务快照对象 | 队列中最新版本直接取消成功，或已终态重复取消时返回当前快照 |
| `202` | 是 | 任务快照对象 | 运行中最新版本进入 `CANCELLING`，或重复取消 `CANCELLING` 版本时返回当前状态 |
| `400` | 否 | 无 | 本接口不定义请求体校验场景 |
| `401` | 是 | 通用错误响应体 | 认证失败 |
| `404` | 是 | 通用错误响应体 | 任务不存在 |
| `409` | 否 | 无 | 已终态重复取消返回当前快照，不再定义冲突错误 |
| `429` | 否 | 无 | 取消接口不受队列上限约束 |
| `500` | 是 | 通用错误响应体 | 服务内部异常 |

### 7.4 返回体对象速查

| 对象名称 | 适用接口 | 关键字段 |
| --- | --- | --- |
| 业务结果对象 | `POST /nest` 命中缓存、`GET /tasks/{taskId}` 终态 `result` | `nestingDuration`、`coordinateOrigin`、`unplacedPartCount`、`successfulMorders`、`failedMorders`、`failureDetails`、`taskFailureDetail?`、`contours`、`unplacedParts`、`sheets` |
| 任务快照对象 | `GET /tasks/{taskId}` 的 `200`、`POST /nest` 的 `202`、`POST /nest` 同版本幂等命中且版本未终态、`POST /tasks/{taskId}/cancel` 的 `200/202` | `taskId`、`requestHash`、`taskStatus`、`queuePosition`、`submittedAt`、`startedAt`、`finishedAt`、`failureSummary`、`result?` |
| 通用错误响应体 | 所有错误场景 | `code`、`reason`、`details?` |

## 8. Postman/Apifox 导入说明

### 8.1 交付文件

本目录提供可导入的 Postman Collection 文件：`nesting-api.postman_collection.json`。

该文件采用 Postman Collection v2.1 格式，可直接用于：

1. Postman 导入。
2. Apifox 通过“导入 Postman Collection”导入。

### 8.2 集合内容

集合内已包含以下示例请求：

1. `POST /nest - Submit Task`
2. `GET /tasks/{taskId} - Query Running`
3. `GET /tasks/{taskId} - Query Success`
4. `POST /tasks/{taskId}/cancel - Cancel Running Task`

### 8.3 集合变量

| 变量名 | 默认值 | 说明 |
| --- | --- | --- |
| `baseUrl` | `http://localhost:8080` | 算法服务地址 |
| `taskId` | `NEST-20260430-001` | 示例任务 ID |

### 8.4 导入步骤

#### Postman

1. 打开 Postman。
2. 选择 `Import`。
3. 选择文件 `nesting-api.postman_collection.json`。
4. 导入后修改集合变量 `baseUrl` 和 `taskId`。

#### Apifox

1. 打开 Apifox。
2. 选择导入项目或导入接口。
3. 选择“Postman Collection”。
4. 选择文件 `nesting-api.postman_collection.json`。
5. 导入后根据实际环境调整 `baseUrl`。

### 8.5 使用说明

1. `POST /nest - Submit Task` 使用完整示例请求体，适合初始化联调。
2. 查询类请求中的 `{{taskId}}` 变量默认与提交任务示例一致，可替换为实际返回的任务 ID。
3. 如果服务端地址不同，仅需修改 `{{baseUrl}}`。
4. Apifox 导入后，如需生成调试环境，可直接将 `baseUrl` 映射到环境变量。

## 9. 联调说明

1. 业务系统提交任务后，应保存 `taskId`，并轮询 `GET /tasks/{taskId}` 直到任务进入终态。
2. 若同一业务任务参数发生变化，可直接使用同一 `taskId` 重新提交；服务端会将其识别为新版本，并自动取消旧的活跃版本。若仅需中止任务而不提交新版本，再调用取消接口。
3. 手工触发任务 (`triggerType=2`) 仅豁免各板材项 `utilization` 的达标判定，不豁免板材尺寸、边距、`partSpacing` 和刀具约束。
4. 业务结果中的 `failureDetails` 需按 `errorId + message` 结构处理，不应只依赖中文文本判断业务分支。
5. 客户端解析 `POST /nest` 时应区分两类 `200`：未终态命中返回任务查询包装对象，终态命中返回 `BusinessResult` 对象。
