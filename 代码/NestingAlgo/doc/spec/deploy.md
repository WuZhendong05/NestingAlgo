# CNC 套料算法系统部署文档

## 1. 文档目的

本文档从运维工程师视角定义 NestingAlgo 的部署、启动、巡检、升级和回滚流程，适用于测试环境、预生产环境和生产环境。

本文档依据 [doc/spec/prd.md](f:/Project/NestingAlgo/Code/NestingAlgoMain/doc/spec/prd.md)、[doc/spec/system_design.md](f:/Project/NestingAlgo/Code/NestingAlgoMain/doc/spec/system_design.md)、[doc/spec/http_design.md](f:/Project/NestingAlgo/Code/NestingAlgoMain/doc/spec/http_design.md) 以及当前仓库实现编写。对于设计已定义但当前代码尚未完全解析的配置项，本文档会显式标注。

## 2. 部署目标

部署完成后，环境应满足以下目标：

1. HTTP 服务可稳定监听指定端口，对外提供 `POST /nest`、`GET /tasks/{taskId}`、`POST /tasks/{taskId}/cancel`。
2. 认证、gzip 压缩、DXF 下载超时等基础能力可通过 `config.json` 控制。
3. 日志可落盘并支持现场排障。
4. 升级与回滚过程不依赖源码目录。

## 3. 适用部署形态

### 3.1 最小部署形态

适用于当前代码基线的最小可用方案：

```text
NestingAlgo
  ├─ bin/http_server.exe
  ├─ bin/config.json
  ├─ bin/contour_worker.exe
  ├─ bin/nesting_worker.exe
  ├─ bin/projection_worker.exe
  ├─ logs/
  └─ cache/contour/          # 默认轮廓缓存目录；可通过 config.json contour.cacheDir 自定义
```

特点：

1. 至少同时部署 `http_server.exe`、`contour_worker.exe`、`nesting_worker.exe`、`projection_worker.exe`，因为当前 HTTP 服务已通过外部 worker 进程完成 contour/nesting/projection 三阶段链路。
2. 可满足当前对外接口联调和基础业务闭环。
3. 适合测试、演示和单机私有化试运行。

### 3.2 完整部署形态

适用于按设计预留能力交付的方案：

```text
NestingAlgo
  ├─ bin/http_server.exe
  ├─ bin/config.json
  ├─ bin/contour_worker.exe
  ├─ bin/nesting_worker.exe
  ├─ bin/projection_worker.exe
  ├─ bin/tools/integrate_test_tool.exe
  ├─ config/config.prod.json
  ├─ logs/
  ├─ cache/contour/          # 默认轮廓缓存目录；可通过 config.json contour.cacheDir 自定义
  ├─ cache/dxf/
  └─ web/result_editor/
```

特点：

1. 将 HTTP 主控与 contour/nesting/projection worker 作为同一运行单元交付。
2. 便于按 worker 进程数、日志与缓存目录做标准化运维。
3. 更适合标准交付和现场验收。

## 4. 部署前检查

### 4.1 主机要求

| 项目 | 建议值 |
| --- | --- |
| 操作系统 | Windows Server 2019 / 2022，或 Windows 10/11 x64 |
| CPU | 4 核及以上 |
| 内存 | 8 GB 及以上 |
| 磁盘 | 20 GB 及以上可用空间 |
| 网络 | 可访问调用方系统；若使用 URL DXF，需访问授权 DXF 源 |

### 4.2 部署账号要求

部署账号应具备以下权限：

1. 目标部署目录读写权限。
2. 日志目录和缓存目录创建权限。
3. 监听业务端口权限。
4. 若启用 HTTPS DXF 下载，证书文件读取权限。

### 4.3 安装包验收

部署前必须校验：

1. `meta/SHA256SUMS.txt` 与实际文件一致。
2. `meta/VERSION`、`meta/BUILD_INFO.txt` 可读。
3. `bin/http_server.exe` 存在。
4. `bin/contour_worker.exe`、`bin/nesting_worker.exe`、`bin/projection_worker.exe` 存在。
5. `bin/tools/integrate_test_tool.exe` 存在且可启动。
6. `bin/config.json` 已按环境完成调整。

## 5. 推荐部署目录

推荐使用固定目录，例如：

```text
F:\Deploy\NestingAlgo\
  current\
    bin\
    config\
    logs\
    cache\
    doc\
  releases\
    NestingAlgo_1.0.0_win64\
    NestingAlgo_1.0.1_win64\
```

说明：

1. `releases/` 用于保存历史版本，便于回滚。
2. `current/` 指向当前运行版本，可通过复制或目录切换更新。
3. `logs/`、`cache/` 建议独立于版本目录持久保存，避免升级清空运行数据。轮廓缓存目录可通过 `config.json -> contour.cacheDir` 自定义为独立持久路径。

## 6. 配置部署

### 6.1 配置加载规则

当前代码基线中，程序按以下顺序寻找 `config.json`：

1. 以程序启动路径所在目录为基准查找 `config.json`。
2. 若未找到，再尝试当前可执行文件目录下的 `config.json`。
3. 若仍未找到，则使用默认配置启动。

因此生产部署应遵守：

1. 当前生效配置必须位于 `bin/config.json`，与 `http_server.exe` 同目录。
2. `config/` 目录中的文件应视为模板或留档，不会被当前程序自动加载。
3. 不要依赖源码根目录下的 `config.json`。

### 6.2 当前已落地配置项

结合当前 [src/common/core/server_config.hpp](f:/Project/NestingAlgo/Code/NestingAlgoMain/src/common/core/server_config.hpp)，已确认落地的配置项如下。

```json
{
  "server": {
    "gzipEnabled": false
  },
  "security": {
    "apiKey": "change-me"
  },
  "contour": {
    "downloadTimeoutSeconds": 5,
    "allowedDxfDomains": ["localhost", "127.0.0.1"],
    "downloadHttpsEnabled": false,
    "downloadCaCertPath": "./certs/ca.pem",
    "cacheDir": "cache/contour",
    "dxfCacheDir": "cache/dxf",
    "cacheExpireHours": 72,
    "cleanupIntervalHours": 6,
    "maxDxfFileSizeMB": 50
  }
}
```

### 6.3 推荐生产配置样例

```json
{
  "server": {
    "gzipEnabled": true
  },
  "security": {
    "apiKey": "replace-with-strong-api-key"
  },
  "contour": {
    "downloadTimeoutSeconds": 10,
    "allowedDxfDomains": ["dxf-gateway.internal", "files.example.com"],
    "downloadHttpsEnabled": true,
    "downloadCaCertPath": "./certs/internal-ca.pem",
    "cacheDir": "cache/contour",
    "dxfCacheDir": "cache/dxf",
    "cacheExpireHours": 168,
    "cleanupIntervalHours": 12,
    "maxDxfFileSizeMB": 50
  }
}
```

### 6.4 配置使用建议

| 配置项 | 建议 |
| --- | --- |
| `server.gzipEnabled` | 生产建议开启，减少查询与结果响应体带宽占用 |
| `security.apiKey` | 生产必须配置强口令，禁止使用空串或 `*` |
| `workers.contourWorkerCount` | 全局 `config.json` 中的轮廓进程池大小，应与套料进程池大小分开评估 |
| `workers.nestingWorkerCount` | 全局 `config.json` 中的套料进程池大小，应与轮廓进程池大小分开评估 |
| `contour.downloadTimeoutSeconds` | 内网环境可放宽到 10~30 秒 |
| `contour.allowedDxfDomains` | URL DXF 资源 host 白名单；支持 `host` / `host:port`；域名项命中自身及子域名；空数组表示禁止所有 URL 下载 |
| `contour.downloadHttpsEnabled` | 启用 HTTPS 下载时必须同时配置 CA 文件 |
| `contour.downloadCaCertPath` | 使用相对路径时以 `config.json` 所在目录为基准 |
| `contour.cacheDir` | 轮廓缓存存储目录；支持绝对路径和相对于 `config.json` 所在目录的相对路径；为空或未配置时默认为 `cache/contour/` |
| `contour.dxfCacheDir` | DXF 文件缓存目录；支持绝对路径和相对于 `config.json` 所在目录的相对路径 |
| `contour.cacheExpireHours` | 缓存条目过期时间（小时），从 `lastAccessedAt`（最后访问时间）计算（LRU 语义）；不得使用文件系统 `mtime/ctime/birthtime` 替代 |
| `contour.cleanupIntervalHours` | 缓存清理器运行间隔（小时）；清理器由 HTTP 主控进程定时触发，扫描 `contour/index.json` 中超时且不在 pin 集合的条目 |
| `contour.maxDxfFileSizeMB` | DXF 文件大小上限（MB），超出则制令级失败 |

说明：全局 `config.json` 中的 `workers` 配置组应同时包含 `contourWorkerCount` 与 `nestingWorkerCount` 两个独立字段；`contour.allowedDxfDomains` 由 HTTP 主控与 contour worker 共同消费，推荐优先配置域名后缀或带端口的更精确条目；若启用 `contour.downloadHttpsEnabled=true`，部署机还必须提供可调用的 `curl` 命令并确保 `downloadCaCertPath` 指向有效 CA 文件。除已确认被当前运行时代码解析并消费的字段外，其余设计项仍不应在生产变更单中宣称“已生效”而缺乏验证。

## 7. 部署步骤

### 7.1 解包与目录准备

```powershell
$DeployRoot = "F:\Deploy\NestingAlgo"
$ReleaseDir = "$DeployRoot\releases\NestingAlgo_1.0.0_win64"
Expand-Archive -Path "F:\Packages\NestingAlgo_1.0.0_win64.zip" -DestinationPath $ReleaseDir -Force
New-Item -ItemType Directory -Force -Path "$DeployRoot\current\logs","$DeployRoot\current\cache\contour","$DeployRoot\current\cache\dxf" | Out-Null
```

说明：上述 `cache\contour` 为默认轮廓缓存目录。若 `config.json -> contour.cacheDir` 配置了自定义路径，则需确保该自定义路径存在且可写，而非创建默认目录。
```

### 7.2 布置当前版本

可采用“版本目录 + 当前目录”方式：

```powershell
Copy-Item "$ReleaseDir\*" "$DeployRoot\current\" -Recurse -Force
```

如需保护运行日志与缓存，可先仅更新 `bin/`、`config/`、`doc/`，保留已有 `logs/`、`cache/`。

### 7.3 首次启动前检查

1. 确认 `bin/config.json` 已存在且内容正确。
2. 确认业务端口未被占用。
3. 确认 `logs/` 可写。
4. 确认 HTTPS CA 文件存在且路径正确。
5. 确认轮廓缓存目录（`contour.cacheDir` 配置值或默认 `cache/contour/`）存在且可写；若目录不存在，服务启动时会自动创建，但创建失败将阻止启动。

## 8. 启动与停止

### 8.1 前台启动

在部署目录执行：

```powershell
Set-Location F:\Deploy\NestingAlgo\current\bin
.\http_server.exe 8080
```

说明：`http_server` 支持通过命令行参数传入端口，未传时默认使用 `8080`。服务以独占方式绑定该端口；若端口已被其他进程占用，进程必须输出启动失败日志并以非零退出码结束。

### 8.2 推荐后台启动方式

建议使用 PowerShell 启动脚本并显式指定工作目录：

```powershell
$Root = "F:\Deploy\NestingAlgo\current"
Set-Location "$Root\bin"
Start-Process -FilePath ".\http_server.exe" -ArgumentList "8080" -WorkingDirectory "$Root\bin"
```

### 8.3 停止方式

优先使用进程级优雅停止方式，避免直接删除文件或覆盖运行中的程序。若当前未接入服务管理器，可采用：

```powershell
Get-Process http_server -ErrorAction SilentlyContinue | Stop-Process
```

说明：Windows 上若 `http_server.exe` 仍在运行，会导致重新构建或覆盖失败，这是当前仓库已验证过的运维注意事项。

## 9. 启动后验证

### 9.1 日志验证

当前代码会自动创建 `logs/` 并输出以下日志文件：

| 程序 | 日志文件 |
| --- | --- |
| `http_server` | `logs/http.log` |
| `contour_worker` | `logs/contour.log` |
| `nesting_worker` | `logs/nesting.log` |
| `projection_worker` | `logs/projection.log` |

日志格式为 JSON 行文本，可直接用于 grep、采集或后续接入日志平台。

### 9.1.1 集成测试工具启动验证

若需要验证打包后的 Web 集成测试工具，可在部署目录执行：

```powershell
Set-Location F:\Deploy\NestingAlgo\current\bin\tools
.\integrate_test_tool.exe
```

工具启动后会自动打开浏览器页面，默认通过本地 HTTP 访问 `tools/integrate_test_tool/integrate_test_tool.html`。

### 9.2 端口验证

```powershell
Get-NetTCPConnection -LocalPort 8080 -State Listen
```

若需要验证独占端口约束，可在保持一个 `http_server` 实例运行时再次执行同一启动命令；预期第二个实例直接退出，并在终端输出 `http_server_start_failed`，不会继续驻留。

### 9.3 接口可用性验证

#### 认证关闭测试环境

```powershell
Invoke-WebRequest -Uri "http://127.0.0.1:8080/tasks/demo" -Method GET
```

#### 认证开启环境

```powershell
Invoke-WebRequest -Uri "http://127.0.0.1:8080/tasks/demo" -Method GET -Headers @{"X-Api-Key"="replace-with-strong-api-key"}
```

### 9.4 gzip 验证

当 `server.gzipEnabled=true` 时，可使用以下方式验证响应头：

```powershell
$headers = @{
  "X-Api-Key" = "replace-with-strong-api-key"
  "Accept-Encoding" = "gzip"
}
Invoke-WebRequest -Uri "http://127.0.0.1:8080/tasks/demo" -Headers $headers -Method GET
```

预期结果：响应头出现 `Content-Encoding: gzip`。当前仓库的监听器回归测试已覆盖 gzip 开启与关闭两种路径。

#### 9.4.1 使用 curl 验证

在 PowerShell 中建议显式使用 `curl.exe`，避免命中 `curl` 到 `Invoke-WebRequest` 的别名映射。

认证开启环境：

```powershell
curl.exe -sS -o NUL -D - -H "X-Api-Key: replace-with-strong-api-key" -H "Accept-Encoding: gzip" http://127.0.0.1:8080/tasks/demo
```

认证关闭环境：

```powershell
curl.exe -sS -o NUL -D - -H "Accept-Encoding: gzip" http://127.0.0.1:8080/tasks/demo
```

判定规则：

1. 响应头包含 `Content-Encoding: gzip`，说明 gzip 已生效。
2. 若只看到普通 JSON 响应头且没有 `Content-Encoding: gzip`，先检查 `server.gzipEnabled` 是否为 `true`。
3. 建议对返回 JSON 正文的接口验证，不要使用 `OPTIONS` 预检请求或无响应体接口作为 gzip 判定依据。

若只想快速筛出关键响应头，可追加过滤：

```powershell
curl.exe -sS -o NUL -D - -H "Accept-Encoding: gzip" http://127.0.0.1:8080/tasks/demo | findstr /I "Content-Encoding"
```

#### 9.4.2 使用 Postman 验证

操作步骤：

1. 新建一个请求，方法选择 `GET`，URL 填写 `http://127.0.0.1:8080/tasks/demo`。
2. 在 `Headers` 中添加 `Accept-Encoding: gzip`。
3. 若环境启用了 API Key 认证，再添加 `X-Api-Key: replace-with-strong-api-key`。
4. 点击 `Send`。
5. 在响应区域查看 `Headers`，确认是否存在 `Content-Encoding: gzip`。

说明：

1. Postman 可能自动解压响应体，因此即使正文仍然是可读 JSON，也不影响 gzip 已生效的判断。
2. 在 Postman 中应以响应头 `Content-Encoding: gzip` 作为最终判定依据，而不是以响应体是否为二进制内容作为依据。

## 10. 巡检项

建议将以下巡检纳入日常运维：

| 巡检项 | 目标 |
| --- | --- |
| 进程存活 | `http_server` 持续运行 |
| 端口监听 | 业务端口处于 LISTEN 状态 |
| 日志写入 | `logs/http.log` 持续有新日志 |
| 错误日志 | 无持续性 `error` / `failed` 峰值 |
| 配置漂移 | `config.json` 与变更单一致 |
| gzip 生效 | 开启后外部请求返回 `Content-Encoding: gzip` |
| 认证生效 | 未携带或错误 `X-Api-Key` 时返回 401 |

## 11. 升级流程

### 11.1 标准升级步骤

1. 备份当前 `config.json`、日志和必要缓存。
2. 停止现网 `http_server` 进程。
3. 解压新版本到 `releases/新版本目录`。
4. 合并并复核新版本配置。
5. 将新版本复制到 `current/` 或切换运行目录。
6. 启动服务。
7. 执行端口、日志、接口、gzip 验证。

### 11.2 升级注意事项

1. 不要在进程仍运行时覆盖 `http_server.exe`。
2. 配置文件优先保留现场环境参数，不直接覆盖。
3. 若新版本增加配置字段，需在变更单中明确默认行为。

## 12. 回滚流程

当升级失败时，回滚步骤如下：

1. 停止当前失败版本进程。
2. 恢复上一个稳定版本的 `bin/` 与 `config/`。
3. 启动旧版本。
4. 验证端口、日志和接口恢复正常。
5. 保留失败版本日志和安装包以便排障。

建议保留最近 2 到 3 个已验收版本于 `releases/` 目录。

## 13. 常见问题与处理

### 13.1 程序启动后找不到配置

现象：服务未按预期读取配置，gzip 或认证行为不符合预期。

处理：

1. 确认 `config.json` 位于工作目录或可执行文件目录。
2. 确认启动脚本设置了正确的 `WorkingDirectory`。

### 13.2 启用 HTTPS 下载后启动失败或请求异常

现象：配置了 `downloadHttpsEnabled=true`，但请求阶段失败。

处理：

1. 检查 `downloadCaCertPath` 是否存在。
2. 确认路径是相对于 `config.json` 解析，而不是相对于源码目录。
3. 若证书为空，当前代码会返回配置错误。

### 13.3 重新部署时提示文件被占用

现象：覆盖 `http_server.exe` 失败。

处理：

1. 先停止 `http_server` 进程。
2. 再执行文件替换或重新构建。

### 13.4 启动时提示端口占用

现象：`http_server` 启动后立即输出 `http_server_start_failed` 或提示端口绑定失败。

处理：

1. 检查目标端口是否已被其他 `http_server`、旧守护拉起实例或其他程序占用。
2. Windows 可用 `Get-NetTCPConnection -LocalPort 8080 -State Listen`，Linux 可用 `ss -ltnp | grep 8080` 排查。
3. 释放占用进程后重新启动；若必须改端口，确保守护配置与调用方地址同时更新。

### 13.4 请求未压缩

现象：客户端带 `Accept-Encoding: gzip`，响应仍未压缩。

处理：

1. 检查 `server.gzipEnabled` 是否为 `true`。
2. 确认当前版本包含 zlib 静态链接能力。
3. 检查客户端是否实际发送了 `Accept-Encoding: gzip`。

## 14. 生产上线检查表

| 检查项 | 结果 |
| --- | --- |
| 安装包校验通过 | □ |
| `http_server.exe` 启动成功 | □ |
| `config.json` 已按生产环境更新 | □ |
| API Key 已启用且验证通过 | □ |
| gzip 压缩验证通过 | □ |
| 日志文件正常生成 | □ |
| 端口监听正常 | □ |
| 升级与回滚路径已演练 | □ |

## 15. 结论

当前项目最适合采用“单机目录化部署 + 显式配置 + PowerShell 启停脚本 + 版本目录回滚”的运维模式。这样既符合当前代码基线，也为后续扩展到更完整的多进程部署模型保留了空间。
