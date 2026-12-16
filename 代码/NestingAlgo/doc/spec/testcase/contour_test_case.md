# CNC 套料算法系统 — 轮廓提取模块测试用例设计

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 设计轮廓提取模块的授权、解析、缓存、取消与质量校验测试用例 |
| 适用对象 | 测试工程师、算法开发、架构师 |
| 版本 | V1.0 |
| 更新日期 | 2026-05-11 |
| 上游依据 | `system_design.md`、`contour_design.md`、`dto_ipc_cache_design.md` |
| 适用范围 | DXF 授权复核、解析、拓扑识别、离散化、缓存写入与取消协议 |

---

## 2. 测试目标

1. 验证 DXF 访问授权和安全复核能够阻断非法 URL、本地路径穿越、UNC 与 reparse point 风险。
2. 验证不同 DXF 实体、单位、图层和拓扑结构的解析正确性。
3. 验证轮廓缓存命中、损坏恢复、原子写入和取消协议。
4. 验证输出的 `contour_id` 引用可供后续套料模块稳定消费。
5. 验证质量失败均按制令级失败返回，不污染主控任务状态机。

---

## 3. 测试范围映射

| 测试域 | 覆盖点 |
| --- | --- |
| 资源安全 | URL 白名单、本地路径白名单、UNC、路径穿越、文件存在性 |
| 文件校验 | 文件大小上限、读取失败、损坏文件 |
| 几何解析 | LINE、ARC、CIRCLE、LWPOLYLINE、SPLINE |
| 拓扑识别 | 单外轮廓、孔洞、多顶层、开口、自交 |
| 缓存行为 | 命中、miss、重建、过期、原子写入 |
| 缓存超时与 LRU | `lastAccessedAt` 更新、超时淘汰、pin 保护、清理器回滚、文件时间不可替代 |
| 取消协议 | 下载前、下载中、解析中、写缓存前取消 |

---

## 4. 测试用例

### 4.1 访问授权与安全复核

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-contour-001 | URL 白名单允许访问 | `allowedDxfDomains` 包含目标域名或其父域名 | 提交合法 URL DXF | 允许进入下载流程 |
| TEST-contour-002 | URL 白名单拒绝访问 | `allowedDxfDomains=[]`，或不包含域名/父域名，或端口约束不匹配 | 提交 URL DXF | 返回制令级失败 `DXF_PARSE_FAILED` |
| TEST-contour-003 | 本地路径超出允许目录 | 配置 `allowedDxfBaseDirs` | 提交越界路径 | 返回制令级失败 `DXF_PARSE_FAILED` |
| TEST-contour-004 | UNC 路径拒绝 | Windows 环境 | 提交 `\\server\share` 路径 | 返回制令级失败 `DXF_PARSE_FAILED` |
| TEST-contour-005 | 访问描述非法 | `authorizedUrl` 与 `canonicalPath` 同时为空或同时存在 | 提交任务 | 返回制令级失败 `DXF_PARSE_FAILED` |

### 4.2 文件读取与单位换算

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-contour-006 | 文件大小超过上限 | `maxDxfFileSizeMB` 已配置 | 提交超大 DXF | 立即失败，不写缓存 |
| TEST-contour-007 | `$INSUNITS=0` 按 mm 处理 | 准备无单位 DXF | 解析文件 | 按 mm 处理，输出正常 |
| TEST-contour-008 | `$INSUNITS=1` 按英寸换算 | 准备英寸 DXF | 解析文件 | 坐标按 25.4 系数换算为 mm |
| TEST-contour-009 | 不支持单位降级 | 准备未知 `$INSUNITS` | 解析文件 | 记录 WARN 并按 mm 降级处理 |

### 4.3 图层与实体解析

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-contour-010 | 关键字排除模式 | `allowedLayerNames=[]` | 解析含 annotation/dimension 图层 DXF | 排除命中关键字图层，仅保留有效几何 |
| TEST-contour-011 | 白名单模式 | `allowedLayerNames` 非空 | 解析多图层 DXF | 仅白名单图层参与解析 |
| TEST-contour-012 | LINE 实体解析 | 存在 LINE 轮廓 | 解析 DXF | 正确转换为线段 |
| TEST-contour-013 | ARC / CIRCLE 离散化 | 存在圆弧和圆 | 解析 DXF | 按弦高误差离散为折线 |
| TEST-contour-014 | LWPOLYLINE bulge 解析 | 存在 bulge 段 | 解析 DXF | 正确还原圆弧后离散 |
| TEST-contour-015 | SPLINE 解析 | 存在 Spline | 解析 DXF | 采样后按弦高误差离散 |

### 4.4 拓扑识别与方向标准化

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-contour-016 | 单外轮廓无孔洞 | 准备标准样本 | 解析 DXF | 成功输出单外轮廓 |
| TEST-contour-017 | 单外轮廓含孔洞 | 准备带孔样本 | 解析 DXF | 外轮廓 CCW、孔洞 CW |
| TEST-contour-018 | 多顶层外轮廓失败 | 准备非法样本 | 解析 DXF | 返回 `DXF_PARSE_FAILED` |
| TEST-contour-019 | 开口轮廓失败 | 准备开口样本 | 解析 DXF | 返回 `DXF_PARSE_FAILED` |
| TEST-contour-020 | 自交轮廓失败 | 准备自交样本 | 解析 DXF | 返回 `DXF_PARSE_FAILED` |
| TEST-contour-021 | 复杂多类轮廓提取 | 准备多外轮廓、多孔洞且混合图层样本 | 解析 DXF | 成功输出 2 个外轮廓和 2 个孔洞，图层与方向标准化正确 |

### 4.5 缓存、取消与一致性

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-contour-022 | 缓存命中不重算 | 已存在同内容 DXF 缓存 | 再次提交同内容文件 | 直接返回缓存 `contour_id` |
| TEST-contour-023 | 缓存 miss 后写入 | 初次解析 | 提交合法 DXF | 生成 `.ctr` 并写入索引 |
| TEST-contour-024 | 损坏缓存重建 | 准备 CRC 错误 `.ctr` | 读取缓存 | 删除损坏文件并重建 |
| TEST-contour-025 | 取消在下载前生效 | 提交后立即取消 | 触发取消 | 只返回 `cancel_ack`/`cancelled` |
| TEST-contour-026 | 取消在写缓存前生效 | 解析完成前取消 | 触发取消 | 不写入 `.ctr`，最终取消 |
| TEST-contour-027 | URL 下载超时立即失败 | 提交可访问性良好的 URL 但下载超时 | 执行下载流程并等待超时 | 返回制令级失败 `DXF_PARSE_FAILED`，不写缓存，不继续进入后续解析 |

### 4.6 缓存超时与 LRU 淘汰

| 用例ID | 标题 | 前置条件 | 步骤 | 预期结果 |
| --- | --- | --- | --- | --- |
| TEST-contour-028 | 缓存命中更新 `lastAccessedAt` | 已存在缓存条目，`index.json` 中 `lastAccessedAt=T1` | 再次命中同一缓存 | `index.json` 中 `lastAccessedAt` 更新为当前时间 `T2 > T1`，且索引文件已持久化 |
| TEST-contour-029 | 缓存写入初始化 `lastAccessedAt` | 初次解析并写入缓存 | 提交新 DXF | `index.json` 中 `lastAccessedAt` 等于 `updatedAt`（写入时刻） |
| TEST-contour-030 | 超时条目被清理器淘汰 | 构造 `lastAccessedAt` 超过 `cacheExpireHours` 的条目，不在 pin 集合中 | 触发清理器运行 | `.ctr` 文件和索引条目均被删除，日志记录 `contour_cache_cleanup_completed` 含 `expiredCount >= 1` |
| TEST-contour-031 | pinned 条目不被清理器淘汰 | 构造超时条目但 `contour_id` 在 `activeContourRefs` 中 | 触发清理器运行 | 该条目保留，日志 `pinnedCount >= 1` |
| TEST-contour-032 | 清理器文件删除失败回滚索引 | 构造超时条目但 `.ctr` 文件设为不可删除（权限锁定） | 触发清理器运行 | 索引条目保留（回滚），日志记录 `contour_cache_cleanup_file_delete_failed` 告警 |
| TEST-contour-033 | `index.json` 不可写时降级 | 缓存命中但 `index.json` 写入失败（磁盘满/权限） | 命中缓存 | 仍返回 `contour_id`，但记录 `contour_cache_index_update_failed` 告警；该条目超时判定回退到 `updatedAt` |
| TEST-contour-034 | `index.json` 缺失时清理器跳过 | 缓存目录中无 `index.json` | 触发清理器运行 | 清理器跳过本次执行，不删除任何 `.ctr`，记录 `contour_cache_index_missing` 告警 |
| TEST-contour-035 | 频繁命中不被误删 | 同一缓存条目在 `cacheExpireHours` 窗口内被反复命中 | 每次命中后检查 `lastAccessedAt` | `lastAccessedAt` 每次更新为当前时间，条目始终不满足超时条件，不被清理器删除 |
| TEST-contour-036 | 文件时间不可作为超时参考 | `.ctr` 文件 `mtime` 为 72 小时前，但 `lastAccessedAt` 为 1 小时前 | 触发清理器运行 | 条目不被删除（`lastAccessedAt` 未超时），证明超时判定不依赖文件 `mtime/ctime` |

---

## 5. 测试数据建议

1. 单外轮廓样本、单外轮廓带孔样本、多顶层非法样本、自交样本。
2. 复杂多类样本：多外轮廓、多孔洞、混合图层和混合顺序各至少一份。
3. 不同 `$INSUNITS` 的样本文件各至少一份。
4. 小文件与大文件样本各一份，用于边界和上限测试。
5. 本地路径、URL 路径和非法路径样本各一份。

---

## 6. 验收关注点

1. 任何安全校验失败都只影响对应制令，不升级为任务级拒绝。
2. 缓存命中与缓存重建结果应保持幂等一致。
3. 取消协议不能产出部分结果或半写缓存。
4. 对外只回传 `contour_id` 引用，几何数据留在缓存文件内中转。
5. 缓存超时判定必须以 `lastAccessedAt` 为唯一参考时间源，不得依赖文件系统 `mtime/ctime/birthtime`。
6. 缓存命中后 `lastAccessedAt` 必须更新并持久化到 `index.json`，确保频繁使用的条目不会被误淘汰。
7. 清理器必须尊重 pin 集合保护，文件删除失败时必须回滚索引。

---

## 7. 追踪建议

- 设计引用：`contour_design.md`
- 相关共享格式：`dto_ipc_cache_design.md`
- 建议测试对象：`DxfAccessDescriptor`、`CompactContourRecord`、`ContourCacheStore`
