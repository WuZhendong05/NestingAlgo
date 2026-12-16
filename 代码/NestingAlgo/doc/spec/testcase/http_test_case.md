# CNC 套料算法系统 — HTTP 业务模块测试用例设计

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 设计 HTTP 业务模块的接口、状态机、调度、恢复与缓存相关测试用例 |
| 适用对象 | 测试工程师、后端开发、架构师 |
| 版本 | V1.2 |
| 更新日期 | 2026-05-20 |
| 上游依据 | `system_design.md`、`http_design.md`、`api.md`、`prd.md` |
| 适用范围 | `POST /nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel`、启动恢复、队列与缓存一致性 |

---

## 2. 测试目标

1. 验证 HTTP 主控对外接口满足认证、参数校验、幂等、状态查询与取消语义。
2. 验证任务状态机在 `QUEUED`、`RUNNING`、`CANCELLING`、`SUCCESS`、`FAILED`、`CANCELLED` 下的流转正确。
3. 验证版本化存储 `taskVersionStore`、`latestTaskIndex`、`activeTaskTable` 的一致性。
4. 验证队列满载、版本 supersede、LRU 终态淘汰和重启恢复的边界行为。
5. 验证工作进程调度与取消协议不会破坏任务版本查询结果。
6. 验证 `POST /nest` 的 `200` 响应会按终态/非终态返回两种不同对象形状，避免客户端误解析。
7. 验证 `POST /nest` 采用 body-driven 契约，由服务端计算 `requestHash`，不依赖历史自定义请求头。
8. 验证业务失败制令在终态结果中仍保留 `contours[]` 与 `unplacedParts[]` 的轮廓引用一致性。

---

## 3. 设计原则

1. 以接口行为为主，覆盖主路径、边界值、异常与并发场景。
2. 所有终态判定均以最新版本为准，不以旧版本结果替代。
3. 测试数据应覆盖自动触发与手动触发两种任务语义。
4. 缓存与恢复相关测试必须验证 `taskId + requestHash` 的版本键语义。
5. Listener/CORS 测试只校验当前公开接口契约，不为已废弃请求头保留兼容断言。

---

## 4. 测试范围映射

| 测试域 | 覆盖点 |
| --- | --- |
| 接入校验 | API Key、JSON 语法、字段类型、枚举、范围、重复制令、空任务、body-driven 提交头部契约 |
| 幂等与版本 | 相同版本命中、终态/非终态双 200 形态、不同版本 supersede、最新版本查询 |
| 状态机 | `QUEUED` / `RUNNING` / `CANCELLING` / `SUCCESS` / `FAILED` / `CANCELLED` |
| 调度与容量 | 队列满、并发限制、任务出队、版本切换 |
| 取消协议 | 队列取消、运行中取消、取消超时、重复取消、终态快照返回 |
| 恢复与缓存 | 启动恢复、终态 LRU、孤儿版本修正、latest 失效 |
| 结果一致性 | 失败制令的 `failureDetails`、`unplacedParts`、`contours` 交叉引用完整 |
| Listener 契约 | CORS 预检、gzip、公开允许头部集合 |

---

## 5. 测试用例

### 5.1 接入与参数校验

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-http-001 | 缺少 API Key 拒绝访问 | `security.apiKey` 非空且不为 `"*"` | 发送 `POST /nest` 且不带 `X-Api-Key` | 返回 `401 UNAUTHORIZED`，任务不入队 |
| TEST-http-002 | 错误 API Key 拒绝访问 | `security.apiKey` 非空且不为 `"*"` | 发送错误 `X-Api-Key` | 返回 `401 UNAUTHORIZED` |
| TEST-http-003 | 必填字段缺失 | 任意 | `POST /nest` 缺少 `taskId` 或 `productionOrders` | 返回 `400 INVALID_REQUEST` |
| TEST-http-004 | 触发类型非法 | 任意 | `triggerType` 传入 `3` 或空串 | 返回 `400 UNSUPPORTED_TRIGGER_TYPE` |
| TEST-http-005 | 无有效制令拒绝 | 请求中所有制令 `quantity=0` | 提交任务 | 返回 `400 NO_VALID_ORDERS` |
| TEST-http-006 | 重复 `morderNo` 拒绝 | 请求中存在重复制令号 | 提交任务 | 返回 `400 INVALID_REQUEST` |
| TEST-http-029 | `POST /nest` 不依赖历史自定义头部 | `security.apiKey` 已开启 | 仅携带 `Content-Type` 与 `X-Api-Key` 提交合法 JSON，请求中不带 `X-Task-Id`、`X-Request-Hash` | 返回 `202 Accepted` 或活动版本 `200`；响应中 `requestHash` 由服务端按规范化请求体生成 |

### 5.2 幂等与版本

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-http-007 | 相同版本命中活动版本返回任务包装对象 | 已存在活动中的 `(taskId, requestHash)` 记录 | 重复提交完全相同请求 | 返回 HTTP 200，且响应形状为 `TaskQueryProjection`，不重复入队 |
| TEST-http-008 | 相同版本命中终态版本返回业务结果对象 | 已存在终态 `SUCCESS` 或业务性 `FAILED` 的 `(taskId, requestHash)` 记录 | 重复提交完全相同请求 | 返回 HTTP 200，且响应形状为 `BusinessResult`，不重复入队 |
| TEST-http-009 | 不同版本受理新任务并切换 latest | 同一 `taskId` 但请求参数有变化 | 提交新版本请求 | 新版本入队，`latestTaskIndex` 切换到新 `requestHash` |
| TEST-http-010 | 活跃旧版本被新版本 supersede | 旧 latest 版本处于 `QUEUED`、`RUNNING` 或 `CANCELLING` | 提交同 `taskId` 且不同 `requestHash` 的请求 | 服务端自动取消旧 latest 版本并受理新版本，查询接口只返回新 latest 版本 |
| TEST-http-011 | 旧版本为终态时正常受理新版本 | 旧版本已 `SUCCESS` 或业务性 `FAILED` | 提交同 `taskId` 新请求 | 新版本正常入队，旧结果保留 |
| TEST-http-012 | `GET /tasks/{taskId}` 始终返回最新版本 | 同一 `taskId` 存在多个版本 | 查询任务状态 | 返回 `latestTaskIndex` 指向的版本 |

> 说明：当 `security.apiKey` 为空字符串或 `"*"` 时，认证关闭；此时缺少 `X-Api-Key` 不应触发 401。

### 5.3 状态机与队列

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-http-013 | 新任务入队成功 | 队列未满 | 提交合法任务 | 返回 `202 Accepted`，状态为 `QUEUED` |
| TEST-http-014 | 队列已满拒绝新任务 | 队列达到上限 | 提交合法任务 | 返回 `429 QUEUE_FULL` |
| TEST-http-015 | `QUEUED -> RUNNING` | 存在已入队任务与可用 worker | 调度器出队 | 任务进入 `RUNNING`，写入 `startedAt` |
| TEST-http-016 | `RUNNING -> SUCCESS` | 运行中任务完成 | 接收 worker 成功结果 | 写入结果并进入 `SUCCESS` |
| TEST-http-017 | 业务性失败返回结果 | worker 返回业务失败结果 | 接收失败结果 | 任务进入 `FAILED` 且保留 `result` |
| TEST-http-018 | 系统性失败不返回结果 | worker 超时或异常退出 | 触发系统性失败 | 任务进入 `FAILED`，不返回 `result` |

### 5.4 取消协议

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-http-019 | 队列中任务直接取消 | 任务处于 `QUEUED` | 调用取消接口 | 直接进入 `CANCELLED`，不发送 worker `cancel` |
| TEST-http-020 | 运行中任务进入取消中 | 任务处于 `RUNNING` | 调用取消接口 | 进入 `CANCELLING` 并向对应 worker 发送 `cancel` |
| TEST-http-021 | 取消完成写入终态 | 任务已收到 `cancelled` 消息 | 等待主控处理 | 任务进入 `CANCELLED` |
| TEST-http-022 | 对 `CANCELLING` 重复取消返回当前状态 | 任务已处于 `CANCELLING` | 重复调用取消接口 | 返回当前 `CANCELLING` 快照，不重复发送取消指令 |
| TEST-http-023 | 对终态任务重复取消返回终态快照 | 最新版本已处于 `SUCCESS`、业务性 `FAILED` 或 `CANCELLED` | 重复调用取消接口 | 返回 HTTP 200 和当前终态快照，不产生新副作用，不返回 `409` |
| TEST-http-024 | 取消超时强制终止 | worker 未在 30s 内响应 | 触发取消超时 | 主控强制终止 worker 并按取消原因写入终态 |

### 5.5 恢复与缓存

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-http-025 | 启动后孤儿任务修正 | 快照中存在 `QUEUED/RUNNING/CANCELLING` | 重启服务 | 孤儿版本统一修正为系统性 `FAILED` |
| TEST-http-026 | `latestTaskIndex` 缺失版本处理 | `latestTaskIndex` 指向已不存在版本 | 查询任务 | 返回 `TASK_NOT_FOUND` 并清理坏索引 |
| TEST-http-027 | 终态 LRU 淘汰后不可查询 | 最新终态版本已被淘汰 | 查询任务或取消任务 | 返回 `TASK_NOT_FOUND` |
| TEST-http-028 | 活跃版本不参与 LRU 淘汰 | 存在 `RUNNING/CANCELLING` 版本 | 触发缓存收敛 | 活跃版本保留，不被淘汰 |

### 5.6 结果契约与 Listener

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-http-030 | 业务失败制令仍保留 contour 引用 | 任务中同时存在成功制令与业务失败制令（如 `TOOL_LIMIT_EXCEEDED`） | 提交任务并等待终态，读取 `GET /tasks/{taskId}` | `failedMorders`、`failureDetails`、`unplacedParts` 保持一致；每个 `unplacedParts[].contour_id` 都能在 `result.contours[]` 中找到对应定义 |
| TEST-http-031 | Listener CORS 仅暴露公开头部 | HTTP listener 已启动 | 发送 `OPTIONS /nest`，`Access-Control-Request-Headers` 仅含 `content-type,x-api-key` | 返回 `204 No Content`；`Access-Control-Allow-Headers` 满足当前公开接口契约，不依赖已废弃的 `X-Task-Id`、`X-Request-Hash` |

---

## 6. 测试数据建议

1. 标准合法请求：1 个任务、2 个板材、2 到 3 个制令。
2. 幂等请求对：完全相同请求命中活动版本、完全相同请求命中终态版本、以及仅一个业务字段变化的新版本请求。
3. 取消请求样本：`QUEUED`、`RUNNING`、`CANCELLING`、终态 latest 四种状态各一条。
4. 恢复快照样本：包含孤儿版本、坏 latest 索引和终态淘汰样本。

---

## 7. 验收关注点

1. 所有 HTTP 接口只在合法认证下进入业务流程。
2. 最新版本查询语义与旧版本保留语义不冲突。
3. 取消、超时、恢复不会破坏任务终态一致性。
4. 队列压力与 LRU 收敛不会误删运行中任务。
5. 联调方能够根据返回体形状区分 `POST /nest` 的两类 `200`，且不会再把终态重复取消误判成错误路径。
6. Listener 和测试样例不再要求调用方传递历史自定义版本头部，公开接口以请求体和标准头部为准。

---

## 8. 追踪建议

- 设计引用：`http_design.md`
- 关联需求：`prd.md`
- 建议测试接口：`POST /nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel`
