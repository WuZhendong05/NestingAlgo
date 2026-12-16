# failureSummary 中文化映射草案

> 状态：业务规则已确认，待实施；本文不改变任何接口字段或运行逻辑。
>
> 范围：外层任务查询响应中的 `failureSummary`。当前该字段为字符串，来自任务记录的 `failure_summary`，不单独携带 `errorId`。

## 目标与边界

- 保持 `failureSummary` 字段名、类型和出现条件不变。
- 最终值直接输出中文摘要；不在该字段中附加英文 message、错误码或新增 JSON 字段。
- 制令级详情继续由 `result.failedMorders` 与 `result.failureDetails` 承担；本文不要求改变它们。
- 对能获得 `errorId` 的失败，使用错误码映射中文；对只能获得动态文本的失败，使用固定中文摘要并将原始细节保留在服务端日志。

## 当前生成链路

1. HTTP 任务执行过程收集 `failure_reason`。
2. 调度器将其保存为 `failure_summary`。
3. 查询接口原样返回为 `failureSummary`。

关键实现：

| 环节 | 位置 | 当前行为 |
| --- | --- | --- |
| 查询输出 | `src/http/http/http_server_adapter.cpp:827` | 原样输出 `record.failure_summary` |
| 任务/制令结果摘要 | `src/http/http/http_server_adapter.cpp:1359` | 从 `taskFailureDetail` 或首条 `failureDetails` 拼接英文 `errorId: message` |
| 任务级中文描述 | `src/http/http/http_server_adapter.cpp:1387` | 仅给 `result.taskFailureDetail.errorDesc` 注入中文，不影响 `failureSummary` |
| 最终持久化 | `src/http/http/http_server_adapter.cpp:3018` | 将 `failure_reason` 保存到任务记录 |

## 建议映射：可取得错误码

下表“内部判定来源”中的 `errorId` 仅存在于生成过程中的 `taskFailureDetail` 或 `failureDetails`，用于服务端查找中文文案；它**不属于** `failureSummary` 字段，也不会输出到该字段。

以下场景建议按内部 `errorId` 查 `config.json -> errorDescriptions`，并将查到的中文值直接写入 `failureSummary`。

| 触发条件 | 内部判定来源 | 当前 `failureSummary` 形态 | 建议 `failureSummary` 中文 |
| --- | --- | --- | --- |
| 自动触发下非尾板利用率低于最低阈值 | `AUTO_TRIGGER_LOW_UTILIZATION` | `AUTO_TRIGGER_LOW_UTILIZATION: Non-tail sheet ... is below ...` | 自动触发套料利用率未达到最低要求 |
| 自动触发下尾板规格不是利用率最高的可用规格 | `AUTO_TRIGGER_TAIL_TYPE_NOT_HIGHEST_UTILIZATION` | `AUTO_TRIGGER_TAIL_TYPE_NOT_HIGHEST_UTILIZATION: Tail sheet ...` | 自动触发尾板规格不符合最高利用率要求 |
| 投影结果校验失败 | `RESULT_VALIDATION_FAILED` | `RESULT_VALIDATION_FAILED: <校验原文>` | 套料结果校验失败 |
| 投影结果缺少业务必填字段 | `RESULT_REQUIRED_FIELD_MISSING` | `<缺失字段英文说明>` | 套料结果缺少必填数据 |
| 单制令刀具去重后超过 24 把 | `TOOL_LIMIT_EXCEEDED` | 首条制令失败的 `TOOL_LIMIT_EXCEEDED: union(...) exceeds 24 tools` | 制令刀具数量超过上限 |
| 图纸路径转换、访问、读取或解析失败 | `DXF_PARSE_FAILED` | 首条制令失败的 `DXF_PARSE_FAILED: <动态英文>` | DXF 图纸解析失败 |
| 订单或板材预检查失败 | `ORDER_PRECHECK_FAILED` | `ORDER_PRECHECK_FAILED: <动态英文>` | 订单预检查失败 |
| 轮廓引用加载失败 | `CONTOUR_REFERENCE_LOAD_FAILED` | `CONTOUR_REFERENCE_LOAD_FAILED: <动态英文>` | 轮廓引用加载失败 |
| 套料工作进程未处理异常 | `NESTING_UNHANDLED_EXCEPTION` | `NESTING_UNHANDLED_EXCEPTION: <动态英文>` | 套料工作进程发生未处理异常 |
| 套料工作进程 IPC/启动/通信失败 | `NESTING_WORKER_IPC_FAILED` | 原始 IPC 错误文本 | 套料工作进程通信失败 |
| 套料工作进程返回不是合法结果对象 | `NESTING_WORKER_INVALID_RESULT` | `invalid nesting worker result` | 套料工作进程返回结果无效 |
| 请求载荷反序列化或执行时再次校验失败 | `INVALID_REQUEST` | 动态请求错误文本 | 套料请求数据无效 |
| HTTP 后台任务派发失败 | `HTTP_TASK_DISPATCH_FAILED` | 原始异常 reason 或 `non-std exception` | 套料任务派发失败 |
| 所有制令均在轮廓提取阶段失败 | 固定流程标识 `all_orders_contour_failed` | `all_orders_contour_failed` | 所有制令的轮廓提取均失败 |
| 所有制令均未完整成板 | 无独立内部错误码 | 首条制令失败英文摘要 | 所有制令均未能完成套料 |
| 零件未全部排入板材 | `PLACEMENT_INCOMPLETE` | 首条制令失败的 `PLACEMENT_INCOMPLETE: not all instances were placed` | 制令零件未能全部排入板材 |

## 建议映射：仅有动态原文的系统分支

这些分支当前没有稳定的业务 `errorId`，建议 `failureSummary` 使用固定中文摘要；动态英文原因仅记录日志，不返回到该字段。

| 触发条件 | 当前英文文本 | 建议 `failureSummary` 中文 |
| --- | --- | --- |
| 套料结果缺少 placement plan | `missing placement plan from nesting worker` | 套料工作进程未返回排样方案 |
| 投影工作进程返回无效 JSON/对象 | `invalid projection worker result` | 投影工作进程返回结果无效 |
| 投影工作进程未返回业务结果 | `missing business result from projection worker` | 投影工作进程未返回业务结果 |
| 上传套料产物失败 | 动态 `upload_error` | 套料结果文件上传失败 |
| 任务执行捕获标准 C++ 异常 | `ex.what()` | 套料任务执行异常 |
| 任务执行捕获非标准异常 | `non-std exception` | 套料任务执行发生未知异常 |
| 工作线程启动前捕获标准异常 | 动态 `reason` | 套料任务启动失败 |
| 工作线程启动前捕获非标准异常 | `non-std exception` | 套料任务启动失败 |

## 已确认规则

1. 当 `taskFailureDetail.errorId` 存在时，优先使用其中文映射。
2. 否则，当 `failureDetails` 非空时，使用按制令号排序后的第一条失败的中文映射。
3. 若所有制令轮廓提取失败，优先显示“所有制令的轮廓提取均失败”，而非任一单制令原因。
4. 若没有可映射错误码，使用上表固定中文系统摘要。
5. 映射不存在且不属于上述系统分支时，回退为“套料任务执行失败”，不透出英文内部异常到 `failureSummary`。
6. `failureSummary` 仅输出中文摘要，不显示 `errorId`、英文 message 或英文异常文本。

## 保留的英文定义

- 表中的“当前英文文本”和“内部判定来源”仅用于代码维护、日志排查与中文映射。
- 不删除既有英文 `errorId` 和 message，也不改变 `failureDetails`、`taskFailureDetail` 等现有业务字段。
- 对外的 `failureSummary` 始终按本文件的建议中文文案返回。
