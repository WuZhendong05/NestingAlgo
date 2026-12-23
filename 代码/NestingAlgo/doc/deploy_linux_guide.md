# NestingAlgo Linux 部署运维简明引导手册

## 1. 概述

本文档面向运维工程师，描述 NestingAlgo 在 Linux 平台上的**安装、配置、启停、日志查看、升级与回滚**操作流程。

系统采用 **systemd 守护进程** 管理模式：

- `nesting_daemon` — 守护进程，负责监控和重启 `http_server`
- `http_server` — HTTP 服务主进程，提供套料算法 API
- `contour_worker` / `nesting_worker` / `projection_worker` — 算法工作进程，由 `http_server` 按需调度

---

## 2. 环境要求

| 项目 | 建议值 |
| --- | --- |
| 操作系统 | Ubuntu 20.04 / 22.04 / 24.04 LTS x64（或其他 systemd  Linux 发行版） |
| CPU | 4 核及以上 |
| 内存 | 8 GB 及以上 |
| 磁盘 | 20 GB 及以上可用空间 |
| 网络 | 可访问调用方系统；若使用 URL DXF 需访问授权 DXF 源 |
| 运行时依赖 | **curl**（DXF 文件下载必需，DEB 包自动依赖，`postinst` 自动安装） |

---

## 3. 安装

### 3.1 安装 DEB 包

```bash
sudo dpkg -i nestingalgo_1.0.0_amd64.deb
```

安装后自动完成以下操作：

1. 将程序文件部署到 `/opt/nestingalgo/`
2. 安装 systemd 服务 `nesting-algo-daemon` 并**开机自启**
3. **立即启动**守护进程
4. 创建必要目录：`/opt/nestingalgo/daemon/`、`/opt/nestingalgo/logs/`、`/opt/nestingalgo/cache/contour/`、`/opt/nestingalgo/cache/dxf/`
5. 生成默认守护进程配置 `/opt/nestingalgo/daemon/daemon.json`

### 3.2 安装后目录结构

```
/opt/nestingalgo/
├── bin/
│   ├── nesting_daemon          # 守护进程
│   ├── http_server             # HTTP 服务
│   ├── contour_worker          # 轮廓提取工作进程
│   ├── nesting_worker          # 套料工作进程
│   ├── jagua_solver            # Rust 套料求解核心（默认启用，由 nesting_worker 调度）
│   ├── projection_worker       # 投影工作进程
│   └── config.json             # HTTP 服务配置文件
├── daemon/
│   ├── daemon.json             # 守护进程配置文件
│   ├── daemon.log              # 守护进程运行日志
│   ├── http_server_output.log  # HTTP 子进程 + 所有 worker 进程 stdout/stderr 汇总
│   ├── http_server.pid         # HTTP 子进程 PID 文件
│   └── restart.log             # 重启记录
├── logs/
│   └── http.log                # HTTP 服务 + 所有 worker 进程 spdlog 日志（JSON 格式，轮转）
├── cache/
│   ├── contour/                # 轮廓缓存（可通过 config.json contour.cacheDir 自定义）
│   └── dxf/                    # DXF 文件缓存
├── doc/                        # 文档
├── script/                     # 服务管理脚本
└── tool/                       # 集成测试工具
```

---

## 4. 配置

### 4.1 守护进程配置 `/opt/nestingalgo/daemon/daemon.json`

```json
{
    "serviceName": "NestingAlgoDaemon",
    "checkIntervalSeconds": 3,
    "restartLogRetainCount": 30,
    "httpServer": {
        "executable": "/opt/nestingalgo/bin/http_server",
        "workingDirectory": "/opt/nestingalgo/bin",
        "arguments": ["8080"],
        "processName": "http_server"
    },
    "daemonDirectory": "/opt/nestingalgo/daemon"
}
```

| 配置项 | 说明 |
| --- | --- |
| `checkIntervalSeconds` | 监控子进程存活状态的间隔（秒），默认 3 |
| `restartLogRetainCount` | 重启记录保留条数，默认 30 |
| `httpServer.arguments` | 传给 `http_server` 的命令行参数，第一个为端口号 |
| `httpServer.processName` | 用于进程扫描匹配的进程名 |
| `daemonDirectory` | 守护进程工作目录（存放日志、PID 文件） |

### 4.2 HTTP 服务配置 `/opt/nestingalgo/bin/config.json`

```json
{
  "debugMode": false,
  "server": {
    "gzipEnabled": false
  },
  "security": {
    "apiKey": "*"
  },
  "workers": {
    "contourWorkerCount": 2,
    "nestingWorkerCount": 2,
    "projectionWorkerCount": 2
  },
  "fileUpload": {
    "url": "http://127.0.0.1:8000/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload",
    "fieldName": "multipartFiles",
    "responseFileKeyField": "0.fileKey",
    "apiKeyHeader": "",
    "apiKey": ""
  },
  "contour": {
    "downloadTimeoutSeconds": 5,
    "allowedDxfDomains": ["localhost", "127.0.0.1"],
    "downloadHttpsEnabled": false,
    "downloadCaCertPath": "./certs/ca.pem",
    "apsFilePreviewUrl": "http://127.0.0.1:8000/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/filePreview",
    "apsFilePreviewTimeoutSeconds": 10,
    "apsFilePreviewApiKey": "",
    "cacheDir": "../cache/contour",
    "dxfCacheDir": "../cache/dxf",
    "cacheExpireHours": 72,
    "cleanupIntervalHours": 6,
    "maxDxfFileSizeMB": 50
  }
}
```

| 配置项 | 说明 |
| --- | --- |
| `server.gzipEnabled` | 是否启用 HTTP 响应 GZip 压缩，默认 `false` |
| `security.apiKey` | API 认证密钥；设为 `"*"` 表示关闭认证（所有请求放行）；设为具体字符串则启用 Header `X-Api-Key` 校验 |
| `fileUpload.url` | 文件上传回调接口 URL，用于将套料结果文件上传至 MES 系统 |
| `fileUpload.fieldName` | 上传请求中 multipart 表单的字段名 |
| `fileUpload.responseFileKeyField` | 上传响应中提取文件标识的 JSON 路径（如 `"0.fileKey"`） |
| `fileUpload.apiKeyHeader` | 上传请求的 API Key Header 名称（为空则不发送） |
| `fileUpload.apiKey` | 上传请求的 API Key 值 |
| `contour.downloadTimeoutSeconds` | DXF 文件下载超时时间（秒），默认 `5` |
| `contour.allowedDxfDomains` | 允许下载 DXF 文件的域名白名单 |
| `contour.downloadHttpsEnabled` | 是否启用 HTTPS 下载 DXF |
| `contour.downloadCaCertPath` | HTTPS 下载时使用的 CA 证书路径 |
| `contour.apsFilePreviewUrl` | APS 文件预览接口 URL，用于获取 DXF 预览图 |
| `contour.apsFilePreviewTimeoutSeconds` | 文件预览接口超时时间（秒），默认 `10` |
| `contour.apsFilePreviewApiKey` | 文件预览接口的 API Key（为空则不发送） |
| `contour.cacheDir` | 轮廓缓存存储目录；支持绝对路径和相对于工作目录（`bin/`）的相对路径；为空或未配置时默认为 `{可执行目录}/../cache/contour/` |
| `contour.dxfCacheDir` | DXF 文件缓存目录；支持绝对路径和相对于工作目录（`bin/`）的相对路径 |
| `contour.cacheExpireHours` | 缓存条目过期时间（小时），从最后访问时间计算（LRU 语义），默认 `72` |
| `contour.cleanupIntervalHours` | 缓存清理器运行间隔（小时），默认 `6` |
| `contour.maxDxfFileSizeMB` | DXF 文件大小上限（MB），超出则制令级失败 |

> **注意**：修改配置后需重启服务生效（见第 5 节）。

---

## 5. 服务管理

所有操作通过 `systemctl` 管理 `nesting-algo-daemon` 服务：

### 5.1 查看服务状态

```bash
sudo systemctl status nesting-algo-daemon
```

### 5.2 启动服务

```bash
sudo systemctl start nesting-algo-daemon
```

### 5.3 停止服务

```bash
sudo systemctl stop nesting-algo-daemon
```

### 5.4 重启服务

```bash
sudo systemctl restart nesting-algo-daemon
```

### 5.5 查看开机自启状态

```bash
sudo systemctl is-enabled nesting-algo-daemon
```

---

## 6. 日志查看

### 6.1 守护进程日志

```bash
# 守护进程自身运行日志
tail -f /opt/nestingalgo/daemon/daemon.log

# HTTP 子进程 stdout/stderr 输出（进程重启时捕获）
tail -f /opt/nestingalgo/daemon/http_server_output.log

# 重启记录
tail -f /opt/nestingalgo/daemon/restart.log
```

### 6.2 服务日志（HTTP + 所有 Worker 进程汇总）

所有进程的 spdlog 结构化日志汇总到同一文件，通过 JSON 字段 `"logger"` 区分来源：

```bash
tail -f /opt/nestingalgo/logs/http.log
```

日志条目示例：
```
{"Y-m-dTH:M:S.%f%z","level":"info","logger":"http","msg":"..."}
{"Y-m-dTH:M:S.%f%z","level":"info","logger":"contour","msg":"..."}
{"Y-m-dTH:M:S.%f%z","level":"info","logger":"nesting","msg":"..."}
{"Y-m-dTH:M:S.%f%z","level":"info","logger":"projection","msg":"..."}
```

> `http.log` 由 HTTP 服务进程负责轮转（30MB × 6 份），worker 进程以追加方式写入同一文件。

### 6.3 进程 stdout/stderr 日志

HTTP 服务和所有 worker 进程的控制台输出汇总到同一文件（由守护进程捕获）：

```bash
tail -f /opt/nestingalgo/daemon/http_server_output.log
```

### 6.4 systemd journal 日志

```bash
# 查看最近 100 条服务日志
sudo journalctl -u nesting-algo-daemon -n 100 --no-pager

# 实时跟踪服务日志
sudo journalctl -u nesting-algo-daemon -f

# 查看指定时间范围的日志
sudo journalctl -u nesting-algo-daemon --since "2026-06-15 00:00:00" --until "2026-06-15 23:59:59"
```

---

## 7. 启动后验证

### 7.1 检查进程

```bash
# 守护进程
ps aux | grep nesting_daemon

# HTTP 服务（由守护进程启动）
ps aux | grep http_server
```

### 7.2 检查端口

```bash
sudo ss -tlnp | grep 8080
```

### 7.3 接口可用性验证

```bash
# 认证关闭环境（apiKey 为 "*"）
curl -v http://127.0.0.1:8080/tasks/demo

# 认证开启环境（替换为实际 API Key）
curl -v -H "X-Api-Key: your-api-key-here" http://127.0.0.1:8080/tasks/demo
```

### 7.4 日志验证

确认以下日志文件已生成且有内容：

```bash
ls -lh /opt/nestingalgo/daemon/daemon.log
ls -lh /opt/nestingalgo/logs/http.log
```

---

## 8. 卸载

### 8.1 卸载 DEB 包

```bash
sudo dpkg -r nestingalgo
```

卸载前自动完成以下操作：

1. **停止** `nesting-algo-daemon` 服务
2. **禁用**开机自启
3. **删除** systemd unit 文件
4. 删除桌面快捷方式和图标

> **注意**：`dpkg -r` 会保留 `/opt/nestingalgo/` 下的配置文件和数据。如需完全清除，执行：
>
> ```bash
> sudo dpkg --purge nestingalgo
> sudo rm -rf /opt/nestingalgo
> ```

---

## 9. 升级

### 9.1 升级步骤

```bash
# 1. 直接安装新版本 DEB 包（自动停止旧服务、安装新文件、启动新服务）
sudo dpkg -i nestingalgo_1.0.1_amd64.deb

# 2. 验证服务状态
sudo systemctl status nesting-algo-daemon
```

### 9.2 升级注意事项

1. **配置文件保留**：`dpkg -i` 升级时，`/opt/nestingalgo/daemon/daemon.json` 和 `/opt/nestingalgo/bin/config.json` 不会被覆盖（属于 conffile 保护机制）。
2. 如果新版有新增配置项，需手动合并到现有配置文件中。
3. 升级后建议检查日志是否正常输出。

---

## 10. 回滚

### 10.1 回滚到旧版本

```bash
# 1. 卸载当前版本
sudo dpkg -r nestingalgo

# 2. 安装旧版本 DEB 包
sudo dpkg -i nestingalgo_1.0.0_amd64.deb

# 3. 验证服务状态
sudo systemctl status nesting-algo-daemon
```

### 10.2 回滚注意事项

1. 回滚后需确认配置文件与新/旧版本兼容。
2. 建议在 `/opt/nestingalgo/releases/` 目录下保留历史 DEB 包以便回滚。

---

## 11. 常见问题排查

### 11.1 服务启动失败

```bash
# 查看详细错误
sudo journalctl -u nesting-algo-daemon -n 50 --no-pager

# 检查守护进程日志
cat /opt/nestingalgo/daemon/daemon.log
```

### 11.2 HTTP 服务端口被占用

```bash
# 查找占用端口的进程
sudo ss -tlnp | grep 8080

# 修改 daemon.json 中的 arguments 更换端口，然后重启服务
sudo systemctl restart nesting-algo-daemon
```

### 11.3 守护进程日志文件不存在

确认守护进程配置中的 `daemonDirectory` 路径正确，且目录可写：

```bash
ls -ld /opt/nestingalgo/daemon/
cat /opt/nestingalgo/daemon/daemon.json
```

### 11.4 工作进程日志为空

工作进程日志通过 spdlog 追加写入 `/opt/nestingalgo/logs/http.log`，同时控制台输出由守护进程捕获到 `/opt/nestingalgo/daemon/http_server_output.log`。如果日志为空，检查：

1. HTTP 服务是否正常运行
2. 是否有套料请求触发工作进程
3. 日志目录权限

```bash
# 查看工作进程相关日志（按 logger 名称过滤）
grep '"logger":"contour"' /opt/nestingalgo/logs/http.log
grep '"logger":"nesting"' /opt/nestingalgo/logs/http.log
grep '"logger":"projection"' /opt/nestingalgo/logs/http.log
```

---

## 12. 快速参考

| 操作 | 命令 |
| --- | --- |
| 安装 | `sudo dpkg -i nestingalgo_1.0.0_amd64.deb` |
| 卸载 | `sudo dpkg -r nestingalgo` |
| 完全清除 | `sudo dpkg --purge nestingalgo` |
| 升级 | `sudo dpkg -i nestingalgo_1.0.1_amd64.deb` |
| 查看状态 | `sudo systemctl status nesting-algo-daemon` |
| 启动 | `sudo systemctl start nesting-algo-daemon` |
| 停止 | `sudo systemctl stop nesting-algo-daemon` |
| 重启 | `sudo systemctl restart nesting-algo-daemon` |
| 守护进程日志 | `tail -f /opt/nestingalgo/daemon/daemon.log` |
| HTTP 日志 | `tail -f /opt/nestingalgo/logs/http.log` |
| 子进程输出日志 | `tail -f /opt/nestingalgo/daemon/http_server_output.log` |
| systemd 日志 | `sudo journalctl -u nesting-algo-daemon -f` |
| 检查端口 | `sudo ss -tlnp | grep 8080` |
| 接口测试 | `curl -v http://127.0.0.1:8080/tasks/demo` |
