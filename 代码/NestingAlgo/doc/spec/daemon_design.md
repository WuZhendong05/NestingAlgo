# CNC 套料算法系统 — 守护进程设计

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 文档目的 | 定义 `http_server` 的守护进程方案、跨平台服务化方式、3 秒周期监测、异常拉起与日志落盘策略 |
| 适用对象 | 架构师、后端开发、运维、实施、测试 |
| 版本 | V1.0 |
| 更新日期 | 2026-05-27 |
| 关联文档 | `system_design.md`、`http_design.md`、`deploy.md`、`pack.md` |

---

## 2. 设计目标

守护进程用于提升 `http_server` 的运行可用性。部署后应满足以下目标：

1. Windows 环境下，守护程序以系统服务方式运行，由 Windows Service Control Manager 托管。
2. Linux 环境下，守护程序支持 daemon 进程形态运行，并由 systemd 系统服务托管。
3. 守护程序每 3 秒检查一次 `http_server` 进程是否存在。
4. 当检测到 `http_server` 不存在时，守护程序自动拉起 `http_server`。
5. 每次自动拉起都必须写入拉起日志，日志存放在守护进程目录，且只保留最近 30 条拉起记录。
6. 守护程序启动、停止、异常、配置错误和拉起失败等关键事件均应记录日志，便于现场排障。
7. `http_server` 必须以独占端口模式启动；若业务端口已被其他进程占用，守护程序必须将该次尝试记为拉起失败，并在下一监测周期重试，而不是把瞬时退出误判为已启动。

非目标：

1. 守护程序不接管 contour/nesting/projection worker 的生命周期；它们仍由 `http_server` 内部的进程池管理逻辑负责。
2. 守护程序不解析业务请求、不参与任务调度、不修改 `config.json` 中的业务配置。
3. 守护程序不做 HTTP 健康探测。本设计基线只要求检查 `http_server` 进程是否存在。
4. 守护程序不负责系统升级、回滚、安装包解压和配置合并。

---

## 3. 总体架构

### 3.1 进程关系

```mermaid
flowchart TD
    OS[操作系统服务管理器]
    Daemon[守护程序
nesting_daemon]
    Http[HTTP 主服务
http_server]
    Workers[contour_worker / nesting_worker / projection_worker]
    Log[守护进程目录
daemon.log / restart.log]

    OS -->|托管启动/停止| Daemon
    Daemon -->|3s 周期检查| Http
    Daemon -->|不存在时拉起| Http
    Http -->|内部进程池管理| Workers
    Daemon -->|写入| Log
```

### 3.2 平台形态

| 平台 | 守护程序运行形态 | 系统服务托管方式 | 被守护对象 |
| --- | --- | --- | --- |
| Windows | Windows Service 进程 | Service Control Manager | `bin/http_server.exe` |
| Linux | daemon 进程 | systemd service | `bin/http_server` |

说明：守护程序自身必须被系统服务托管，`http_server` 作为守护程序拉起和监测的子进程运行。这样可以把“守护程序是否存活”交给系统服务管理器，把“业务 HTTP 进程是否存活”交给守护程序。

---

## 4. 部署目录

### 4.1 Windows 推荐目录

```text
F:\Deploy\NestingAlgo\current\
  bin\
    nesting_daemon.exe
    http_server.exe
    config.json
    contour_worker.exe
    nesting_worker.exe
    projection_worker.exe
  daemon\
    daemon.json
    daemon.log
    restart.log
    http_server.pid
  logs\
  cache\
```

### 4.2 Linux 推荐目录

```text
/opt/nesting-algo/current/
  bin/
    nesting_daemon
    http_server
    config.json
    contour_worker
    nesting_worker
    projection_worker
  daemon/
    daemon.json
    daemon.log
    restart.log
    http_server.pid
  logs/
  cache/
```

### 4.3 目录约束

1. 守护程序目录固定为部署根目录下的 `daemon/`。
2. 守护程序日志必须写入 `daemon/`，不得混写到 `logs/http.log`。
3. `http_server` 的工作目录必须设置为 `bin/`，确保其按现有规则读取 `bin/config.json`。
4. `daemon/http_server.pid` 只记录守护程序最后一次拉起的 `http_server` 进程 PID，用于精准识别和停止，不作为唯一可信状态源。
5. 升级时应保留 `daemon/` 中的历史日志；其中 `restart.log` 只保留最近 30 条拉起记录。

---

## 5. 守护程序配置

### 5.1 配置文件位置

守护程序配置文件建议放在：

```text
daemon/daemon.json
```

守护程序启动时按以下顺序解析路径：

1. 若命令行显式传入 `--config <path>`，优先读取该路径。
2. 否则读取守护程序目录下的 `daemon.json`。
3. 若配置文件不存在或解析失败，守护程序应记录错误并退出，由系统服务管理器按服务策略处理。

### 5.2 配置样例

Windows：

```json
{
  "serviceName": "NestingAlgoDaemon",
  "checkIntervalSeconds": 3,
  "restartLogRetainCount": 30,
  "httpServer": {
    "executable": "F:\\Deploy\\NestingAlgo\\current\\bin\\http_server.exe",
    "workingDirectory": "F:\\Deploy\\NestingAlgo\\current\\bin",
    "arguments": ["8080"],
    "processName": "http_server.exe"
  },
  "daemonDirectory": "F:\\Deploy\\NestingAlgo\\current\\daemon"
}
```

Linux：

```json
{
  "serviceName": "nesting-algo-daemon",
  "checkIntervalSeconds": 3,
  "restartLogRetainCount": 30,
  "httpServer": {
    "executable": "/opt/nesting-algo/current/bin/http_server",
    "workingDirectory": "/opt/nesting-algo/current/bin",
    "arguments": ["8080"],
    "processName": "http_server"
  },
  "daemonDirectory": "/opt/nesting-algo/current/daemon"
}
```

### 5.3 配置字段

| 字段 | 必填 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `serviceName` | 是 | 无 | 系统服务名称，用于日志标识和安装脚本校验 |
| `checkIntervalSeconds` | 否 | `3` | 进程检查周期；本设计要求生产固定为 3 秒 |
| `restartLogRetainCount` | 否 | `30` | `restart.log` 保留的最近拉起记录数；本设计要求生产固定为 30 条 |
| `httpServer.executable` | 是 | 无 | `http_server` 可执行文件绝对路径 |
| `httpServer.workingDirectory` | 是 | 无 | `http_server` 工作目录，必须指向 `bin/` |
| `httpServer.arguments` | 否 | `[]` | 传给 `http_server` 的命令行参数，例如端口 `8080` |
| `httpServer.processName` | 是 | 无 | 进程名兜底匹配条件 |
| `daemonDirectory` | 是 | 无 | 守护程序目录，日志和 PID 文件写入该目录 |

配置约束：

1. `checkIntervalSeconds` 小于等于 0 时视为非法配置。
2. `httpServer.executable` 不存在时，守护程序启动失败并写入 `daemon.log`。
3. `restartLogRetainCount` 小于等于 0 时视为非法配置；生产配置必须使用 30。
4. `daemonDirectory` 不存在时，守护程序应尝试创建；创建失败则启动失败。
5. 相对路径不得进入生产配置，避免服务启动目录变化导致路径漂移。

---

## 6. 监测与拉起流程

### 6.1 主循环

```mermaid
flowchart TD
    Start[守护程序启动] --> Load[读取 daemon.json]
    Load --> Prepare[校验目录/可执行文件/工作目录]
    Prepare --> Loop[进入 3s 周期循环]
    Loop --> Check{http_server 是否存在?}
    Check -->|存在| Sleep[等待 3s]
    Check -->|不存在| StartHttp[拉起 http_server]
    StartHttp --> WritePid[写入 http_server.pid]
    WritePid --> LogRestart[写入 restart.log]
    LogRestart --> Sleep
    Sleep --> Loop
```

### 6.2 进程存在判定

进程存在判定按以下顺序执行：

1. 读取 `daemon/http_server.pid`，检查该 PID 是否仍存在。
2. 若 PID 存在，进一步校验进程可执行路径是否等于 `httpServer.executable`。
3. 若 PID 文件不存在、PID 已退出或路径不匹配，再按 `httpServer.processName` 兜底扫描。
4. 若兜底扫描命中多个进程，只认定可执行路径与 `httpServer.executable` 完全一致的进程有效。
5. 若没有任何有效进程，判定为 `http_server` 不存在。

该策略避免将同名测试进程、旧版本残留进程或其他目录下的 `http_server` 误判为当前部署实例。

### 6.3 自动拉起规则

当 `http_server` 不存在时，守护程序执行以下动作：

1. 使用 `httpServer.executable`、`httpServer.arguments` 和 `httpServer.workingDirectory` 创建新进程。
2. 创建成功后写入 `daemon/http_server.pid`。
3. 向 `daemon/restart.log` 写入一条拉起日志，并裁剪为最近 30 条记录。
4. 向 `daemon/daemon.log` 追加一条普通事件日志。
5. 下一轮仍按 3 秒周期继续监测。

拉起失败时：

1. 不更新 `http_server.pid`。
2. 向 `daemon/restart.log` 写入失败记录，并裁剪为最近 30 条记录；若失败原因为端口占用，应保留子进程退出码/错误摘要以便区分配置错误与端口冲突。
3. 向 `daemon/daemon.log` 写入错误详情。
4. 等待下一个 3 秒周期后重试。

---

## 7. 日志设计

### 7.1 日志文件

| 文件 | 内容 | 写入者 |
| --- | --- | --- |
| `daemon/daemon.log` | 守护程序启动、停止、配置错误、监测状态、拉起成功/失败摘要 | 守护程序 |
| `daemon/restart.log` | 自动拉起 `http_server` 的专用记录，包括成功和失败；只保留最近 30 条 | 守护程序 |
| `daemon/http_server.pid` | 最近一次由守护程序确认的 `http_server` PID | 守护程序 |

### 7.2 日志格式

日志采用 JSON 行文本，每行一条事件，便于 grep、采集和脚本解析。

拉起成功示例：

```json
{"timestamp":"2026-05-27T10:15:03+08:00","level":"info","event":"http_server_started","reason":"process_not_found","pid":38120,"executable":"F:\\Deploy\\NestingAlgo\\current\\bin\\http_server.exe","workingDirectory":"F:\\Deploy\\NestingAlgo\\current\\bin","arguments":["8080"]}
```

拉起失败示例：

```json
{"timestamp":"2026-05-27T10:15:06+08:00","level":"error","event":"http_server_start_failed","reason":"process_not_found","error":"executable_not_found","executable":"F:\\Deploy\\NestingAlgo\\current\\bin\\http_server.exe"}
```

### 7.3 拉起日志必填字段

| 字段 | 说明 |
| --- | --- |
| `timestamp` | 带时区的本地时间 |
| `level` | `info` / `warn` / `error` |
| `event` | `http_server_started` 或 `http_server_start_failed` |
| `reason` | 触发拉起的原因，基线为 `process_not_found` |
| `pid` | 拉起成功后的进程 PID；失败时可为空 |
| `executable` | 被拉起的 `http_server` 路径 |
| `workingDirectory` | `http_server` 工作目录 |
| `arguments` | `http_server` 启动参数 |
| `error` | 失败原因；成功时可为空 |

### 7.4 拉起日志保留策略

`daemon/restart.log` 是拉起审计日志，必须按记录条数保留，而不是按文件大小长期累积：

1. 每次写入 `http_server_started` 或 `http_server_start_failed` 后，立即裁剪 `restart.log`。
2. `restart.log` 只保留最近 30 条 JSON 行记录。
3. 当记录数超过 30 条时，删除最早的记录，保留最新记录。
4. 裁剪过程应采用临时文件替换或等价原子写策略，避免服务异常退出时产生半行 JSON。
5. 裁剪失败时不应中断守护主循环，但必须向 `daemon.log` 写入 `restart_log_trim_failed`。

### 7.5 普通日志滚动

`daemon.log` 建议按大小滚动：

1. 单个日志文件达到 20 MB 时滚动。
2. 最多保留 10 个历史文件。
3. 滚动命名示例：`daemon.log.1`。
4. 日志滚动失败时不应中断守护主循环，但必须尽量向当前可写日志输出错误。

---

## 8. Windows 系统服务设计

### 8.1 服务模型

Windows 下交付 `nesting_daemon.exe`，并将其注册为系统服务：

| 项目 | 建议值 |
| --- | --- |
| 服务名 | `NestingAlgoDaemon` |
| 显示名 | `NestingAlgo Daemon` |
| 启动类型 | Automatic |
| 运行账号 | 专用本地账号或具备最小权限的服务账号 |
| 工作目录 | `F:\Deploy\NestingAlgo\current\bin` |
| 配置路径 | `F:\Deploy\NestingAlgo\current\daemon\daemon.json` |

### 8.2 服务启动流程

1. SCM 启动 `NestingAlgoDaemon` 服务。
2. `nesting_daemon.exe` 读取 `daemon/daemon.json`。
3. 守护程序检查 `daemon/`、`bin/http_server.exe` 和 `bin/config.json`。
4. 守护程序进入 3 秒周期监测。
5. 若 `http_server.exe` 不存在，立即拉起。

### 8.3 服务停止流程

收到 SCM 停止指令时：

1. 守护程序停止新的监测周期。
2. 守护程序向当前由它拉起的 `http_server.exe` 发送停止请求。
3. 等待 `http_server.exe` 自行退出。
4. 若超过配置的停止等待时间仍未退出，记录 `http_server_stop_timeout`。
5. 守护程序退出，并向 SCM 上报停止完成。

说明：停止守护服务时默认应停止其托管的 `http_server`，避免服务显示已停止但业务进程仍残留。

### 8.4 安装命令示例

可使用服务安装脚本或 `sc.exe` 注册服务。示例：

```powershell
$Root = "F:\Deploy\NestingAlgo\current"
$Daemon = "$Root\bin\nesting_daemon.exe"
$Config = "$Root\daemon\daemon.json"
sc.exe create NestingAlgoDaemon binPath= "\"$Daemon\" --config \"$Config\"" start= auto DisplayName= "NestingAlgo Daemon"
sc.exe description NestingAlgoDaemon "NestingAlgo http_server daemon service"
sc.exe start NestingAlgoDaemon
```

### 8.5 Windows 权限要求

服务账号必须具备以下权限：

1. 读取 `bin/` 下所有运行时文件。
2. 执行 `bin/http_server.exe`。
3. 读取 `bin/config.json`。
4. 写入 `daemon/`、`logs/` 和 `cache/`。
5. 监听业务端口所需的系统权限。

---

## 9. Linux daemon + systemd 设计

### 9.1 运行模型

Linux 下交付 `nesting_daemon`，守护程序支持 daemon 进程形态运行，并由 systemd 托管。推荐 systemd 以 `Type=simple` 托管前台运行的守护程序；守护程序内部仍按 daemon 规则处理信号、PID 文件、日志和子进程。

说明：若采用 `Type=forking`，守护程序可在启动后 fork 到后台，并通过 `PIDFile` 向 systemd 暴露主守护进程 PID。生产优先使用 `Type=simple`，便于 systemd 直接感知进程状态。

### 9.2 systemd unit 示例

```ini
[Unit]
Description=NestingAlgo Daemon
After=network.target

[Service]
Type=simple
User=nesting
Group=nesting
WorkingDirectory=/opt/nesting-algo/current/bin
ExecStart=/opt/nesting-algo/current/bin/nesting_daemon --config /opt/nesting-algo/current/daemon/daemon.json
Restart=always
RestartSec=5
KillSignal=SIGTERM
TimeoutStopSec=30

[Install]
WantedBy=multi-user.target
```

### 9.3 安装命令示例

```bash
sudo cp nesting-algo-daemon.service /etc/systemd/system/nesting-algo-daemon.service
sudo systemctl daemon-reload
sudo systemctl enable nesting-algo-daemon
sudo systemctl start nesting-algo-daemon
```

### 9.4 信号处理

守护程序应处理以下信号：

| 信号 | 行为 |
| --- | --- |
| `SIGTERM` | 停止监测循环，停止托管的 `http_server`，写入退出日志 |
| `SIGINT` | 与 `SIGTERM` 相同，主要用于前台调试 |
| `SIGHUP` | 可选支持重新读取 `daemon.json`；若未实现，应记录并忽略 |

### 9.5 Linux 权限要求

运行账号必须具备以下权限：

1. 读取 `/opt/nesting-algo/current/bin/` 下所有运行时文件。
2. 执行 `/opt/nesting-algo/current/bin/http_server`。
3. 读取 `/opt/nesting-algo/current/bin/config.json`。
4. 写入 `/opt/nesting-algo/current/daemon/`、`logs/` 和 `cache/`。
5. 监听业务端口所需权限；若使用 1024 以下端口，应通过能力授权或反向代理处理。

---

## 10. 异常场景处理

| 场景 | 处理策略 | 日志事件 |
| --- | --- | --- |
| `http_server` 正常存在 | 不拉起，仅继续下一轮检查 | 可按低频写 `http_server_alive` 调试日志，默认不每轮写入 |
| `http_server` 不存在 | 立即拉起并写入拉起日志 | `http_server_started` |
| `http_server` 拉起失败 | 写失败日志，下一轮 3 秒后重试 | `http_server_start_failed` |
| 业务端口已被占用 | 视为 `http_server` 拉起失败；不得更新 PID 文件，不得记录为成功启动 | `http_server_start_failed` |
| `daemon.json` 不存在 | 守护程序启动失败 | `daemon_config_missing` |
| `httpServer.executable` 不存在 | 守护程序启动失败或拉起失败 | `http_server_executable_missing` |
| PID 文件存在但进程不存在 | 删除或覆盖旧 PID 文件，拉起新进程 | `stale_pid_detected`、`http_server_started` |
| PID 对应进程路径不匹配 | 不认定为有效进程，按不存在处理 | `pid_path_mismatch` |
| 同路径 `http_server` 已存在但 PID 文件缺失 | 认定服务存在，补写 PID 文件 | `pid_file_repaired` |
| 守护程序停止 | 停止监测，停止托管的 `http_server` | `daemon_stopping` |

---

## 11. 巡检与验证

### 11.1 Windows 验证

```powershell
Get-Service NestingAlgoDaemon
Get-Process http_server -ErrorAction SilentlyContinue
Get-Content F:\Deploy\NestingAlgo\current\daemon\restart.log -Tail 30
```

验证项：

1. `NestingAlgoDaemon` 服务状态为 `Running`。
2. `http_server.exe` 进程存在。
3. 手动停止 `http_server.exe` 后，3 秒左右可被自动拉起。
4. `daemon/restart.log` 中出现新的 `http_server_started` 记录，且文件只保留最近 30 条拉起记录。

### 11.2 Linux 验证

```bash
systemctl status nesting-algo-daemon
pgrep -af http_server
tail -n 30 /opt/nesting-algo/current/daemon/restart.log
```

验证项：

1. `nesting-algo-daemon` 服务状态为 `active (running)`。
2. `http_server` 进程存在。
3. 手动停止 `http_server` 后，3 秒左右可被自动拉起。
4. `daemon/restart.log` 中出现新的 `http_server_started` 记录，且文件只保留最近 30 条拉起记录。

### 11.3 拉起验证流程

1. 启动守护服务。
2. 确认 `http_server` 已存在并监听业务端口。
3. 手动停止 `http_server` 进程。
4. 等待一个监测周期，最长按 3 秒加进程启动耗时评估。
5. 再次检查 `http_server` 进程和端口监听。
6. 检查 `daemon/restart.log`，确认拉起时间、PID、路径和参数正确，并确认记录数不超过 30 条。
7. 额外占用业务端口后触发一次守护拉起，确认 `restart.log` 记录 `http_server_start_failed`，且守护程序不会把该次尝试写成 `http_server_started`。

---

## 12. 安全与运维约束

1. 守护程序应使用最小权限账号运行，不建议使用管理员或 root 账号长期运行。
2. `daemon/daemon.json` 中不得写入 API Key、数据库密码或其他业务密钥。
3. 守护程序只能拉起配置中的 `httpServer.executable`，不得执行来自请求或环境变量的动态命令。
4. `httpServer.arguments` 应按数组保存，启动时逐项传参，避免拼接命令行导致转义问题。
5. 守护程序不应无限制地产生日志；必须支持大小滚动或由外部日志策略清理。
6. 现场升级前应先停止守护服务，再替换 `http_server` 和相关运行文件，避免守护程序在升级过程中反复拉起旧进程。

---

## 13. 打包要求

标准安装包应新增以下内容：

```text
bin/
  nesting_daemon.exe 或 nesting_daemon
daemon/
  daemon.json
doc/
  daemon_design.md
```

Windows 包应额外提供服务安装/卸载脚本：

```text
script/
  install_daemon_service.ps1
  uninstall_daemon_service.ps1
```

Linux 包应额外提供 systemd unit 模板：

```text
script/
  nesting-algo-daemon.service
```

打包校验项：

1. `bin/nesting_daemon` 或 `bin/nesting_daemon.exe` 存在。
2. `daemon/daemon.json` 中的路径已按目标平台生成。
3. Windows 服务脚本中的服务名与 `daemon.json -> serviceName` 一致。
4. Linux systemd unit 中的 `ExecStart` 与 `daemon.json` 路径一致。
5. 文档包包含本设计文档，便于现场按同一标准验收。

---

## 14. 验收标准

| 编号 | 验收项 | 预期结果 |
| --- | --- | --- |
| DAEMON-001 | Windows 系统服务启动 | `NestingAlgoDaemon` 状态为 `Running` |
| DAEMON-002 | Linux systemd 服务启动 | `nesting-algo-daemon` 状态为 `active (running)` |
| DAEMON-003 | 3 秒周期监测 | 停止 `http_server` 后，约 3 秒进入拉起流程 |
| DAEMON-004 | 自动拉起 | `http_server` 不存在时被自动启动 |
| DAEMON-005 | 拉起日志 | `daemon/restart.log` 写入 `http_server_started` 或 `http_server_start_failed`，且只保留最近 30 条 |
| DAEMON-006 | 工作目录 | `http_server` 从 `bin/` 工作目录启动并读取 `bin/config.json` |
| DAEMON-007 | 服务停止 | 停止守护服务后，守护程序退出且不再自动拉起 `http_server` |
| DAEMON-008 | 路径防误判 | 其他目录同名 `http_server` 不会被误认为当前部署实例 |

---

## 15. 结论

守护进程方案采用“系统服务托管守护程序，守护程序托管 `http_server`”的两层模型。Windows 由系统服务承载守护程序，Linux 由 daemon 进程配合 systemd 承载守护程序。守护程序按 3 秒周期检查 `http_server` 是否存在，进程不存在时自动拉起，并将每次拉起成功或失败记录写入部署根目录下的 `daemon/` 目录；拉起日志只保留最近 30 条。该方案对现有 HTTP、contour、nesting 和 projection 业务逻辑侵入最小，同时能满足现场对进程自恢复和拉起记录可追踪的运维要求。
