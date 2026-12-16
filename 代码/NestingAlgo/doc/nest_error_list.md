# 套料失败原因汇总统计表

本文档汇总了 NestingAlgo 系统中所有可能的套料失败错误码，包括任务级错误、订单级错误、轮廓/DXF 错误等。

---

## 1. 任务级错误（taskStatus = "FAILED"）

以下错误会导致整个任务状态变为 FAILED：

| 错误 ID | 输出描述 | 报错场景 | 复现方式 | 代码所在文件 | 行号 |
|---------|---------|---------|---------|-------------|------|
| `NESTING_UNHANDLED_EXCEPTION` | 套料工作进程发生未处理异常 | 套料计算中发生未捕获异常（内存不足、数组越界、数值溢出等） | 触发极端输入使套料进程崩溃 | `src/nesting/nesting_worker_main.cpp` | 87 |
| `CONTOUR_REFERENCE_LOAD_FAILED` | 轮廓引用加载失败 | 轮廓缓存 `.ctr` 文件缺失或损坏，无法读取几何数据 | 删除 `cache/contour/` 下对应 `.ctr` 文件后发起任务 | `src/nesting/nesting_worker_main.cpp` | 195 |
| `ORDER_PRECHECK_FAILED` | 订单预检查失败 | `sheets` 数组为空，或板材宽高 ≤ 0 / 可用区域为负 | `sheets` 设为空数组，或将 `width`/`height` 设为 0 | `src/nesting/nesting_worker_main.cpp` | 291 |
| `PLACEMENT_GEOMETRY_INVALID` | 放置方案几何校验失败 | 最终放置方案未通过几何校验（越界、重叠、间距不足、孔放置异常等） | 构造零件尺寸恰好超出板材边界的极端用例 | `src/nesting/nesting_worker_main.cpp` | 395, 507 |
| `NESTING_PARTIAL_FAILURE` | 部分订单未完全放置 | 算法无法在硬约束下放置所有零件实例，存在未放置订单 | 提交大量零件且板材数量不足 | `src/nesting/nesting_worker_main.cpp` | 511 |
| `RESULT_VALIDATION_FAILED` | 套料结果校验失败 | 投影层对套料结果校验不通过（重叠、越界、坐标不匹配等） | 构造放置结果中存在重叠零件的数据 | `src/projection/projection_worker_main.cpp` | 53 |
| `AUTO_TRIGGER_LOW_UTILIZATION` | 非尾板利用率低于最低要求 | 自动触发模式（`triggerType=1`）下非尾板利用率低于阈值 | 配置 `triggerType=1` 且零件面积远小于板材面积 | `src/projection/result_assembler.cpp` | 223 |
| `AUTO_TRIGGER_TAIL_TYPE_NOT_HIGHEST_UTILIZATION` | 尾板类型不是最高利用率类型 | 尾板板材类型不是所有类型中利用率最高的 | 配置多种板材规格，使尾板面积远大于其他类型 | `src/projection/result_assembler.cpp` | 233 |
| `NESTING_WORKER_IPC_FAILED` | 套料工作进程 IPC 通信失败 | 套料工作进程启动失败、异常退出或管道通信中断 | 手动杀死 `nesting_worker` 进程或删除可执行文件 | `src/http/http/http_server_adapter.cpp` | 2473 |
| `NESTING_WORKER_INVALID_RESULT` | 套料工作进程返回无效结果 | 进程输出无法解析为 JSON，或缺少 `taskStatus`/`placementPlan` 字段 | 替换 `nesting_worker` 输出为非法内容 | `src/http/http/http_server_adapter.cpp` | 2491, 2512, 2530 |
| `PROJECTION_WORKER_IPC_FAILED` | 投影工作进程 IPC 通信失败 | 投影工作进程启动失败、异常退出或管道通信中断 | 手动杀死 `projection_worker` 进程或删除可执行文件 | `src/http/http/http_server_adapter.cpp` | 2574 |
| `PROJECTION_WORKER_INVALID_RESULT` | 投影工作进程返回无效结果 | 投影进程输出无法解析为 JSON，或缺少必要字段 | 替换 `projection_worker` 输出为非法内容 | `src/http/http/http_server_adapter.cpp` | 2592, 2620, 2650 |
| `RESULT_FILE_UPLOAD_FAILED` | 套料结果文件上传失败 | 结果产物（SVG/DXF）上传至远端服务器失败 | 配置错误的 `fileUpload.url` 或目标服务器不可达 | `src/http/http/http_server_adapter.cpp` | 2670 |
| `HTTP_TASK_DISPATCH_FAILED` | 后台任务启动前发生异常 | 后台线程创建失败（系统资源耗尽、线程数限制等） | 系统线程资源耗尽时提交新任务 | `src/http/http/http_server_adapter.cpp` | 2104, 2129 |
| `HTTP_UNHANDLED_EXCEPTION` | HTTP 任务执行阶段未处理异常 | 任务执行管线中发生未捕获异常 | 触发未知系统级异常（如磁盘满、信号中断等） | `src/http/http/http_server_adapter.cpp` | 2748, 2777 |
| `INVALID_REQUEST` | 请求 payload 解析失败 | 请求 JSON 格式错误，或缺少 `sheets`/`productionOrders` 等必填字段 | 发送非法 JSON 或省略 `sheets` 字段 | `src/http/http/http_server_adapter.cpp` | 2187 |

---

## 2. 订单级错误（order.status = "Failed"）

以下错误会导致单个订单状态变为 Failed，但不影响其他订单继续处理：

| 错误 ID | 输出描述 | 报错场景 | 复现方式 | 代码所在文件 | 行号 |
|---------|---------|---------|---------|-------------|------|
| `INVALID_QUANTITY` | 生产订单数量必须为正数 | 订单 `quantity` ≤ 0 | 将 `quantity` 设为 0 或负数 | `src/nesting/business/order_precheck.cpp` | 57 |
| `TOOL_LIMIT_EXCEEDED` | 合并刀具列表超过板材限制 | 前后刀具合并后总数超过 `maxToolMerge`（默认 24 把） | 单订单 `pbToolList` 配置超过 24 把刀具 | `src/nesting/business/order_precheck.cpp` | 68 |
| `PART_CANNOT_FIT` | 零件无法放入最大可用板材 | 零件旋转后最小外接矩形仍超出最大板材可用区域 | 零件宽高设为大于最大板材净区域的值 | `src/nesting/business/order_precheck.cpp` | 84 |
| `PLACEMENT_INCOMPLETE` | 无法在满足硬约束下放置所有零件 | 回填算法穷尽迭代后仍有零件实例未放置 | 提交大面积异形零件且板材数量刚好不足 | `src/nesting/repair/refill_coordinator.cpp` | 381, 436 |

---

## 3. 轮廓/DXF 错误

以下错误在轮廓提取阶段产生，由 HTTP 层根据错误信息分类映射：

| 错误 ID | 输出描述 | 报错场景 | 复现方式 | 代码所在文件 | 行号 |
|---------|---------|---------|---------|-------------|------|
| `DXF_PARSE_FAILED` | DXF 文件解析失败 | DXF 文件格式错误、无有效轮廓几何等 | 提交空 `.dxf` 文件或非 DXF 格式文件 | `src/http/http/http_server_adapter.cpp` | 2214 |
| `CONTOUR_CACHE_MISSING` | 轮廓缓存缺失 | 缓存中找不到对应 `contour_id` 的 `.ctr` 数据 | 删除 `cache/contour/` 下的 `.ctr` 文件 | `src/http/http/http_server_adapter.cpp` | 2215-2217 |
| `TASK_TIMEOUT` | 任务超时 | 轮廓下载或处理耗时超过 `timeoutSeconds` | 配置极小 `timeoutSeconds` 或提交大文件 | `src/http/http/http_server_adapter.cpp` | 2219 |
| `DXF_ACCESS_DENIED` | DXF 文件访问被拒绝 | URL 域名不在白名单、路径被禁止、或 URL 格式非法 | 提交不在白名单中的域名 URL | `src/http/http/http_server_adapter.cpp` | 2222 |
| `DXF_SIZE_EXCEEDED` | DXF 文件大小超过限制 | DXF 文件超过 `maxBytes` 限制（默认 50MB） | 提交超过 50MB 的 DXF 文件 | `src/http/http/http_server_adapter.cpp` | 2225 |

---

## 4. 结果校验失败详细原因

`RESULT_VALIDATION_FAILED` 下包含多种具体校验失败原因，由 `result_validator.cpp` 产生：

| 校验失败原因 | 输出描述 | 报错场景 | 复现方式 | 代码所在文件 | 行号 |
|-------------|---------|---------|---------|-------------|------|
| `unknown sheet id` | 未知的板材 ID | 放置结果引用了请求中未定义的板材 ID | 修改结果 JSON 中的 `sheetId` 为不存在的值 | `src/projection/result_validator.cpp` | 514 |
| `missing contour definition` | 缺少轮廓定义 | 零件引用的 `contour_id` 在 `contours` 数组中找不到 | 删除结果中某个轮廓定义但保留对应零件 | `src/projection/result_validator.cpp` | 535 |
| `origin out of bounds` | 零件原点超出板材边界 | 零件放置坐标落在板材边距之外 | 将零件坐标设为负值或超出板材尺寸 | `src/projection/result_validator.cpp` | 575 |
| `back coordinate formula mismatch` | 正反面坐标公式不匹配 | 正反面坐标不满足 `backY = sheetHeight - frontY` 公式 | 手动修改结果中背面坐标为错误值 | `src/projection/result_validator.cpp` | 594 |
| `extent out of bounds` | 零件范围超出板材边界 | 零件旋转后外接矩形超出板材可用区域 | 构造零件宽高恰好超出板材边距的组合 | `src/projection/result_validator.cpp` | 607 |
| `placement overlap` | 零件放置重叠 | 同一板材上两个零件的几何区域存在重叠 | 手动修改结果使两个零件坐标重叠 | `src/projection/result_validator.cpp` | 650 |
| `placement gap violation` | 零件间距不满足最小间距要求 | 相邻零件间距小于 `partGap` + `blankAllowance` | 将两个零件放置得非常接近 | `src/projection/result_validator.cpp` | 660 |
| `duplicate sortnumber` | 排序编号重复 | 同一订单在同一板材上有两个相同 `sortnumber` | 手动修改结果中两个零件的 `sortnumber` 为相同值 | `src/projection/result_validator.cpp` | 675 |
| `sheet tool limit exceeded` | 板材刀具数量超过限制 | 单板材前后刀具合并后数量超过 `maxToolMerge` | 配置多订单且每订单使用不同刀具 | `src/projection/result_validator.cpp` | 690 |
| `processing sequence is not continuous` | 加工序号不连续 | 同一板材上 `processing_sequence` 存在间隔 | 手动修改结果跳过某个 `processing_sequence` 编号 | `src/projection/result_validator.cpp` | 700 |
| `minSheetCount violation` | 最小板材数量约束违反 | 实际使用板材数少于订单的 `minSheetCount` | 配置较大 `minSheetCount` 但零件不足以填满 | `src/projection/result_validator.cpp` | 720 |
| `non-tail sheet utilization below minimum` | 非尾板利用率低于最低要求 | `triggerType=1` 时非尾板利用率低于 `minUtilizationRate` | 配置 `minUtilizationRate=0.9` 但零件面积不足 | `src/projection/result_validator.cpp` | 735 |
| `tail sheet sizeType is not the highest-utilization sheet type` | 尾板类型不是最高利用率板材类型 | 尾板板材类型不是利用率最高的类型 | 配置多种板材规格使尾板面积偏大 | `src/projection/result_validator.cpp` | 752 |

`PLACEMENT_GEOMETRY_INVALID` 下包含多种具体校验失败原因，由 `placement_engine.cpp` 产生：

| 校验失败原因 | 输出描述 | 报错场景 | 复现方式 | 代码所在文件 | 行号 |
|-------------|---------|---------|---------|-------------|------|
| `placement out of bounds` | 零件放置超出板材可用区域 | 套料结果中零件坐标超出板材边距区域 | 构造零件尺寸恰好超出板材边界的极端组合 | `src/nesting/solver/placement_engine.cpp` | 2235 |
| `hole placement missing valid parent or hole path` | 孔中放置缺少有效的父零件或孔路径 | 孔嵌套零件的 `parentPlacementId` 无效或 `holePath` 格式错误 | 删除父零件但保留子零件引用 | `src/nesting/solver/placement_engine.cpp` | 2245 |
| `hole placement does not fit parent hole` | 孔中放置超出父零件孔几何范围 | 子零件尺寸超出宿主孔的几何边界 | 构造子零件大于宿主孔的用例 | `src/nesting/solver/placement_engine.cpp` | 2251 |
| `placement overlap (i=X j=Y ...)` | 零件放置重叠（含坐标详情） | 两个零件的旋转后几何区域存在重叠 | 触发算法放置精度边界条件 | `src/nesting/solver/placement_engine.cpp` | 2268 |
| `placement gap violation` | 零件间距不满足最小间距要求 | 相邻零件间距小于 `partGap` + `blankAllowance` | 设置较大 `partGap` 值使间距不足 | `src/nesting/solver/placement_engine.cpp` | 2277 |
| `tail sheet sizeType is not the highest-utilization sheet type` | 尾板类型不是最高利用率板材类型 | 套料阶段即检测到尾板类型不是最优 | 配置多种板材规格使尾板面积偏大 | `src/nesting/solver/placement_engine.cpp` | 2161 |

---

## 5. 轮廓提取阶段详细错误

轮廓提取阶段的底层错误（由 `contour_worker` 产生）：

| 错误消息 | 输出描述 | 报错场景 | 复现方式 | 代码所在文件 | 行号 |
|---------|---------|---------|---------|-------------|------|
| `dxf_parse_failed` | DXF 文件解析失败 | DXF 文件格式错误或解析后无有效几何图元 | 提交空 `.dxf` 文件或非 DXF 格式文件 | `src/contour/contour_worker_main.cpp` | 144, 158 |
| `contour_cache_missing` | 轮廓缓存缺失 | `.ctr` 缓存文件不存在或为空 | 删除 `cache/contour/` 下对应文件 | `src/contour/contour_cache_store.cpp` | 257 |
| `dxf_size_exceeded` | DXF 文件大小超限 | 文件字节数超过 `maxBytes` 限制 | 提交超过 50MB 的 DXF 文件 | `src/contour/dxf_source_loader.cpp` | 653, 824 |
| `dxf_access_denied` | DXF 文件访问被拒绝 | URL 域名不在白名单、路径被禁止、URL 格式非法等 | 提交不在白名单中的域名 URL | `src/contour/dxf_source_loader.cpp` | 730, 764, 784, 845, 859 |
| `topology_build_crashed` | 拓扑构建异常 | `build_topology()` 过程中抛出异常（内存不足等） | 提交含大量自交图元的 DXF 文件 | `src/contour/contour_worker_main.cpp` | 180 |
| `dxf_parse_failed` | DXF 文件解析失败（dxf_parser_adapter） | DXF 解析适配层抛出异常 | 提交含非法编码的 DXF 文件 | `src/contour/dxf_parser_adapter.cpp` | 302 |
| `dxf_source_load_failed` | DXF 源文件加载失败（兜底） | `load_dxf_source()` 返回 nullopt | 提交无效 URL 或不可达的本地路径 | `src/contour/contour_worker_main.cpp` | 98 |
| `dxf_download_timeout` | DXF 文件下载超时 | curl/HTTP 下载超过 `download_timeout_seconds` | 提交指向慢速服务器的 URL | `src/contour/dxf_source_loader.cpp` | 386, 485, 675 |
| `dxf_download_failed` | DXF 文件下载失败 | curl/HTTP 下载返回非超时错误（DNS 失败、连接拒绝等） | 提交指向不存在域名的 URL | `src/contour/dxf_source_loader.cpp` | 395, 494, 685 |
| `dxf_unexpected_http_status` | 下载返回非 2xx HTTP 状态码 | 服务器返回 403/404/500 等错误状态 | 提交返回 404 的 URL | `src/contour/dxf_source_loader.cpp` | 703 |
| `dxf_read_failed` | 本地 DXF 文件读取失败 | 本地文件无法打开（权限不足、路径不存在等） | 提交不存在的本地文件路径 | `src/contour/dxf_source_loader.cpp` | 805 |
| `contour_cache_index_load_failed` | 缓存索引文件加载失败 | `index.json` 文件格式错误或无法读取 | 损坏 `cache/contour/index.json` 文件 | `src/contour/contour_cache_store.cpp` | 178 |
| `contour_cache_invalid` | 缓存条目预处理校验失败 | 缓存条目加载后 SVGnest 预处理返回 false | 使缓存文件内容与原始 DXF 不一致 | `src/contour/contour_worker_main.cpp` | 125 |
| `contour_cache_corrupt` | 缓存条目反序列化失败 | `.ctr` 文件无法反序列化为 `ContourDocument` | 用随机内容覆盖 `.ctr` 文件 | `src/contour/contour_worker_main.cpp` | 131 |
| `contour_cache_crc_error` | 缓存文档 CRC/格式校验错误 | 反序列化后文档 CRC 不匹配 | 修改 `.ctr` 文件中的字节 | `src/contour/contour_cache_store.cpp` | 266, 307 |
| `contour_cache_empty` | 缓存文档反序列化后为空 | `.ctr` 文件反序列化成功但文档为空 | 创建空的 `.ctr` 文件 | `src/contour/contour_cache_store.cpp` | 279, 307 |
| `contour_preprocess_failed` | SVGnest 轮廓预处理失败 | `preprocess_contour_with_svgnest()` 返回 false | 提交含无效环结构的 DXF 文件 | `src/contour/contour_worker_main.cpp` | 222 |

---

## 6. HTTP 工作进程层日志错误

HTTP 层调用 worker 进程时产生的底层日志错误（由 `http_server_adapter.cpp` 产生）：

| 错误消息 | 输出描述 | 报错场景 | 复现方式 | 代码所在文件 | 行号 |
|---------|---------|---------|---------|-------------|------|
| `nesting_worker_process_failed` | 套料工作进程启动失败或异常退出 | 进程启动失败（可执行文件不存在）或非零退出码且无标准输出 | 删除 `nesting_worker` 可执行文件后发起任务 | `src/http/http/http_server_adapter.cpp` | 1358 |
| `nesting_worker_invalid_response` | 套料工作进程输出无法解析为 JSON | 进程退出码非零且标准输出不是合法 JSON | 用脚本替换 `nesting_worker` 输出非法内容 | `src/http/http/http_server_adapter.cpp` | 1372 |
| `contour_worker_process_failed` | 轮廓工作进程启动失败或异常退出 | 轮廓进程启动失败或非零退出码 | 删除 `contour_worker` 可执行文件后发起任务 | `src/http/http/http_server_adapter.cpp` | 1692 |
| `contour_worker_empty_response` | 轮廓工作进程返回空响应 | 轮廓进程标准输出为空 | 用脚本替换 `contour_worker` 输出空内容 | `src/http/http/http_server_adapter.cpp` | 1707 |

---

## 7. 预检查阶段底层日志

订单预检查阶段的底层日志错误（触发 `ORDER_PRECHECK_FAILED` 任务级失败前记录）：

| 错误消息 | 输出描述 | 报错场景 | 复现方式 | 代码所在文件 | 行号 |
|---------|---------|---------|---------|-------------|------|
| `sheet_spec_missing` | 上下文中缺少板材规格定义 | 请求中 `sheets` 数组为空 | `sheets` 设为空数组 | `src/nesting/business/order_precheck.cpp` | 32 |
| `sheet_spec_invalid` | 板材尺寸无效 | 板材宽高 ≤ 0 或可用区域（扣除边距后）为负 | `width`/`height` 设为 0，或边距之和超过尺寸 | `src/nesting/business/order_precheck.cpp` | 44 |
| `order_contour_missing` | 订单轮廓尺寸为零 | 订单零件的 `boundingBox` 宽高均为 0（轮廓提取失败） | 提交无法解析出有效几何的 DXF 文件 | `src/nesting/business/order_precheck.cpp` | 74 |

---

## 8. 错误处理流程

```
┌─────────────────────────────────────────────────────────────────┐
│                   HTTP 请求 / 任务调度                          │
│  ├─ INVALID_REQUEST（payload 解析失败）                         │
│  ├─ HTTP_TASK_DISPATCH_FAILED（后台线程启动异常）                │
│  └─ HTTP_UNHANDLED_EXCEPTION（顶层未捕获异常）                  │
└─────────────────────────────────────────────────────────────────┘
                              │
                              ▼
┌─────────────────────────────────────────────────────────────────┐
│  轮廓提取阶段（contour_worker）                                  │
│  ├─ DXF_PARSE_FAILED                                            │
│  ├─ CONTOUR_CACHE_MISSING                                       │
│  ├─ TASK_TIMEOUT                                                │
│  ├─ DXF_ACCESS_DENIED                                           │
│  └─ DXF_SIZE_EXCEEDED                                           │
└─────────────────────────────────────────────────────────────────┘
                              │
                              ▼
┌─────────────────────────────────────────────────────────────────┐
│  订单预检查阶段（order_precheck）                                │
│  ├─ INVALID_QUANTITY                                            │
│  ├─ TOOL_LIMIT_EXCEEDED                                         │
│  └─ PART_CANNOT_FIT                                             │
└─────────────────────────────────────────────────────────────────┘
                              │
                              ▼
┌─────────────────────────────────────────────────────────────────┐
│  套料执行阶段（nesting_worker）                                  │
│  ├─ CONTOUR_REFERENCE_LOAD_FAILED                               │
│  ├─ ORDER_PRECHECK_FAILED                                       │
│  ├─ PLACEMENT_GEOMETRY_INVALID（含孔放置等子原因）              │
│  ├─ PLACEMENT_INCOMPLETE                                        │
│  ├─ NESTING_PARTIAL_FAILURE                                     │
│  └─ NESTING_UNHANDLED_EXCEPTION                                 │
└─────────────────────────────────────────────────────────────────┘
                              │
                              ▼
┌─────────────────────────────────────────────────────────────────┐
│  结果投影阶段（projection_worker）                               │
│  ├─ RESULT_VALIDATION_FAILED（多种子原因，见第 4 节）             │
│  ├─ AUTO_TRIGGER_LOW_UTILIZATION                                │
│  └─ AUTO_TRIGGER_TAIL_TYPE_NOT_HIGHEST_UTILIZATION              │
└─────────────────────────────────────────────────────────────────┘
                              │
                              ▼
┌─────────────────────────────────────────────────────────────────┐
│  HTTP 层错误                                                    │
│  ├─ NESTING_WORKER_IPC_FAILED                                   │
│  ├─ NESTING_WORKER_INVALID_RESULT                               │
│  ├─ PROJECTION_WORKER_IPC_FAILED                                │
│  ├─ PROJECTION_WORKER_INVALID_RESULT                            │
│  └─ RESULT_FILE_UPLOAD_FAILED                                   │
└─────────────────────────────────────────────────────────────────┘
```
