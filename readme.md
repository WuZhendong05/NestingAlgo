# NestingAlgo 套料算法系统 — 交付资料指引

本目录为 CNC 套料算法系统（NestingAlgo）的项目交付资料，包含**对接/部署/设计文档**与**完整 C++ 源代码及构建脚本**。

系统由以下进程协同工作：

- `nesting_daemon`：守护进程，负责监控并自动重启 HTTP 主服务。
- `http_server`：HTTP 服务主进程（默认端口 `8080`），对外提供套料任务 API。
- `contour_worker` / `nesting_worker` / `projection_worker`：由主服务按需调度的算法工作进程，分别负责 DXF 轮廓提取、排样求解和结果投影输出。

---

## 1. 目录结构

```text
交付资料/
├── readme.md                       # 本指引文档
├── 文档/                           # 核心交付文档（对接、部署、算法设计）
│   ├── api_http.md                 # 对外 HTTP 接口对接说明（MES/业务系统接入）
│   ├── deploy_linux_guide.md       # Linux 部署与运维简明手册（DEB 安装、启停、日志）
│   └── nesting_design.md           # 套料算法模块（nesting_worker）详细设计
└── 代码/
    └── NestingAlgo/                # 算法服务完整源码仓库
        ├── CMakeLists.txt          # CMake 构建入口
        ├── config.json             # 运行时全局配置文件
        ├── start_services.bat      # Windows 一键启动脚本（HTTP + 文件服务 + 联调工具）
        ├── src/                    # 核心源码（daemon / http / contour / nesting / projection 等）
        ├── test/                   # 单元测试与集成测试
        ├── script/                 # 打包脚本、Linux systemd 服务脚本、本地联调工具
        ├── tools/                  # 辅助工具（DXF 轮廓检查、DXF 可视化等）
        ├── doc/                    # 内部详细文档（算法策略、错误码列表、Linux 打包指南等）
        └── pack_dir/               # 安装包桌面图标与快捷方式资源
```

> 注：本交付目录仅包含源码与文档，未附带预编译二进制。部署或运行前请按下方指引编译，或使用已打包好的 Linux DEB 安装包。

---

## 2. 文档导航（按角色查阅）

| 角色 / 需求 | 推荐阅读 |
| --- | --- |
| 业务系统 / MES 对接联调 | [文档/api_http.md](文档/api_http.md)：任务提交（`POST /nest`）、状态轮询、取消、失败结果处理及 API Key 鉴权 |
| Linux 服务器部署与运维 | [文档/deploy_linux_guide.md](文档/deploy_linux_guide.md)：DEB 包安装、目录结构、配置、启停、日志与回滚 |
| 算法原理与二次开发 | [文档/nesting_design.md](文档/nesting_design.md)：排样求解流程、硬约束、利用率规则与确定性设计 |
| 错误码与排障 | [代码/NestingAlgo/doc/nest_error_list_lite.md](代码/NestingAlgo/doc/nest_error_list_lite.md)：业务/系统错误码及中文说明 |
| Linux 编译打包 | [代码/NestingAlgo/doc/pack_linux_guide.md](代码/NestingAlgo/doc/pack_linux_guide.md)：一键构建 DEB 安装包或目录压缩包 |

---

## 3. 快速开始

### 3.1 Linux 部署（运维/验收）

在 Ubuntu 20.04 / 22.04 / 24.04 x64 环境下，使用 DEB 安装包部署：

```bash
# 1. 安装（自动注册 systemd 服务并立即启动）
sudo dpkg -i nestingalgo_1.0.0_amd64.deb

# 2. 检查服务状态与端口
sudo systemctl status nesting-algo-daemon
sudo ss -tlnp | grep 8080

# 3. 接口连通性测试
curl -v http://127.0.0.1:8080/tasks/demo
```

安装目录为 `/opt/nestingalgo/`，运行日志位于 `/opt/nestingalgo/logs/http.log`。详细配置与升级回滚步骤见 `文档/deploy_linux_guide.md`。

### 3.2 源码编译与打包（Linux）

依赖：`cmake (>= 3.15)`、`g++`、`build-essential`、`python3`、`dpkg-dev`。第三方库（SVGNest、libnest2d、spdlog、zlib 等）已内置在 `src/3rd/`，默认无需额外安装 Boost。

```bash
cd 代码/NestingAlgo

# 一键编译并生成 DEB 安装包（输出到 release_installers/）
python3 script/pack_installers.py --version 1.0.0

# 或者仅打包为解压即用的目录（输出到 release/）
python3 script/pack.py --build-dir build
```

### 3.3 Windows 本地开发调试

使用 Visual Studio（MSVC）或支持 C++20 的编译器：

```bat
cd 代码\NestingAlgo
cmake -B build
cmake --build build --config RelWithDebInfo
```

编译完成后，双击运行根目录下的 `start_services.bat`，将自动弹出三个窗口：

1. **HTTP Server**：`http_server.exe`（`build\src\bin\RelWithDebInfo\`）
2. **File Server**：本地模拟 DXF 文件上传/预览服务（默认 `8000` 端口）
3. **Integrate Test Tool**：浏览器联调测试页面

---

## 4. 核心配置（`config.json`）

运行时配置文件位于代码根目录 `config.json`（Linux 安装后位于 `/opt/nestingalgo/bin/config.json`）。上线前请重点确认以下项：

| 配置项 | 说明 |
| --- | --- |
| `security.apiKey` | 接口鉴权 Key。当前为 `"*"`（不校验）；生产环境务必修改为强随机字符串，调用方需携带请求头 `X-Api-Key` |
| `server.gzipEnabled` | HTTP 响应是否开启 gzip 压缩，默认 `false` |
| `workers.*WorkerCount` | 轮廓提取、套料、投影工作进程的并发数量，可按服务器 CPU 核数调整 |
| `contour.allowedDxfDomains` | 允许下载 DXF 的域名/IP 白名单，需加入实际业务文件服务器的地址 |
| `fileUpload` | 排样结果文件回传业务系统的上传地址及字段配置 |

---

## 5. 注意事项

1. **端口占用**：HTTP 服务默认使用 `8080` 端口（由 `daemon.json` 启动参数指定），本地文件服务使用 `8000` 端口，启动前请确认端口未被占用。
2. **DXF 下载失败**：若日志出现 `DXF_ACCESS_DENIED`，请检查 DXF 文件 URL 的域名/IP 是否已加入 `contour.allowedDxfDomains`。
3. **文档编码**：所有文档与配置均为 UTF-8 编码，Windows 下请使用 VS Code 等现代编辑器查看。
