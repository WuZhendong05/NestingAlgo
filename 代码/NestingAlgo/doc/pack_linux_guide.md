# NestingAlgo Linux 打包说明手册

## 1. 概述

本文档面向开发/运维工程师，描述在 **Linux 平台**上将 NestingAlgo 源码编译并打包为 DEB 安装包的完整流程。

提供两套打包方式：

| 方式 | 脚本 | 输出 | 适用场景 |
| --- | --- | --- | --- |
| **CPack 打包（推荐）** | `script/pack_installers.py` | DEB 安装包（`nestingalgo_<version>_amd64.deb`） | 正式发布、分发安装 |
| **目录打包** | `script/pack.py` | 解压即用的目录结构（含 zip 压缩包） | 开发调试、快速验证 |

---

## 2. 环境要求

### 2.1 硬件要求

| 项目 | 建议值 |
| --- | --- |
| 操作系统 | Ubuntu 20.04 / 22.04 / 24.04 LTS x64 |
| CPU | 4 核及以上 |
| 内存 | 8 GB 及以上 |
| 磁盘 | 20 GB 及以上可用空间 |

### 2.2 软件依赖

| 软件 | 用途 | 安装命令 |
| --- | --- | --- |
| `cmake` (≥ 3.15) | 构建系统 | `sudo apt install cmake` |
| `g++` | C++ 编译器 | `sudo apt install g++` |
| `make` / `ninja` | 构建工具 | `sudo apt install build-essential` |
| `dpkg-deb` | DEB 打包 | `sudo apt install dpkg-dev` |
| `python3` | 打包脚本运行环境 | `sudo apt install python3` |

---

## 3. 快速打包（一键生成 DEB）

### 3.1 全新构建并打包

从源码完整构建所有目标并生成 DEB 包：

```bash
# 从仓库根目录执行
cd /home/xxx/work/NestingAlgoMain

# 完整打包（配置 → 编译 → CPack 打包）
python3 script/pack_installers.py --version 1.0.0
```

脚本会自动完成：
1. 在 `build_installers/` 目录执行 CMake 配置（Release 模式、启用打包）
2. 编译所有运行时目标（`http_server`、`contour_worker`、`nesting_worker`、`nesting_daemon`）及测试目标
3. 调用 CPack 生成 DEB 安装包
4. 输出到 `release_installers/` 目录

### 3.2 使用已有构建目录打包

如果已通过常规方式完成编译（产物在 `build/` 目录），可跳过配置和编译步骤：

```bash
cd /home/xxx/work/NestingAlgoMain

# 跳过配置和编译，直接打包
python3 script/pack_installers.py \
    --build-dir build \
    --skip-configure \
    --skip-build \
    --version 1.0.0
```

### 3.3 指定版本号

通过 `--version` 参数指定包版本（默认 `1.0.0`）：

```bash
python3 script/pack_installers.py --version 1.2.3
```

版本号会写入：
- DEB 包文件名：`nestingalgo_1.2.3_amd64.deb`
- DEB 包的 `Version` 字段
- 安装后的 `/opt/nestingalgo/meta/VERSION` 文件

---

## 4. 打包脚本详解

### 4.1 `pack_installers.py` — CPack 安装包打包

**用途：** 通过 CMake/CPack 生成系统原生安装包（Linux 下为 DEB）。

**完整参数：**

| 参数 | 说明 | 默认值 |
| --- | --- | --- |
| `--source-root PATH` | 源码根目录 | 脚本所在目录的父目录 |
| `--build-dir PATH` | CMake 构建目录 | `<source-root>/build_installers` |
| `--output-dir PATH` | 输出目录 | `<source-root>/release_installers` |
| `--version VERSION` | 包版本号 | `1.0.0` |
| `--config CONFIG` | 构建配置 | `Release` |
| `--formats FORMATS` | 包格式（Linux 下支持 `deb`） | 自动检测（Linux 为 `deb`） |
| `--skip-configure` | 跳过 CMake 配置步骤 | — |
| `--skip-build` | 跳过编译步骤 | — |
| `--exclude-tests` | 不编译测试目标 | — |
| `--clean` | 清理构建目录后重新配置 | — |

**示例：**

```bash
# 仅生成 DEB，指定输出目录
python3 script/pack_installers.py \
    --output-dir /tmp/release \
    --version 1.0.0

# 清理后全新构建
python3 script/pack_installers.py --clean --version 1.0.0

# 排除测试目标以加快打包速度
python3 script/pack_installers.py \
    --exclude-tests \
    --version 1.0.0
```

### 4.2 `pack.py` — 目录打包

**用途：** 将构建产物、配置文件、文档等组织为解压即用的目录结构，可选生成 zip 压缩包。

**完整参数：**

| 参数 | 说明 | 默认值 |
| --- | --- | --- |
| `--source-root PATH` | 源码根目录 | 脚本所在目录的父目录 |
| `--build-dir PATH` | CMake 构建目录 | `<source-root>/build` |
| `--output-dir PATH` | 输出目录 | `<source-root>/release` |
| `--version VERSION` | 包版本号 | `1.0.0` |
| `--config CONFIG` | 构建配置 | 自动检测（Release/Debug 等） |
| `--force` | 覆盖已存在的包目录/zip | — |
| `--no-zip` | 跳过 zip 压缩包生成 | — |
| `--exclude-result-editor` | 不包含 result_editor | — |

**示例：**

```bash
cd /home/xxx/work/NestingAlgoMain

# 使用已有构建产物生成包目录
python3 script/pack.py

# 指定版本号并强制覆盖
python3 script/pack.py --version 1.2.0 --force

# 仅生成目录，不生成 zip
python3 script/pack.py --no-zip
```

**输出结构示例：**

```
release/NestingAlgo_1.0.0_win64/
├── bin/
│   ├── http_server.exe / http_server
│   ├── contour_worker.exe / contour_worker
│   ├── nesting_worker.exe / nesting_worker
│   ├── nesting_daemon.exe / nesting_daemon
│   ├── config.json
│   ├── logs/
│   └── tools/
│       ├── test_http.exe
│       ├── test_nesting.exe
│       └── ...
├── doc/
│   ├── api_outside.md             # 外部系统对接接口文档
│   └── deploy_linux_guide.md      # Linux 部署运维手册
├── script/
│   ├── install_daemon_service.ps1
│   ├── nesting-algo-daemon.service
│   └── uninstall_daemon_service.ps1
├── test_tool/
│   ├── integrate_test_tool.exe
│   └── integrate_test_tool/
│       ├── integrate_test_tool.html
│       └── result_editor/
├── meta/
│   ├── VERSION
│   ├── BUILD_INFO.txt
│   └── SHA256SUMS.txt
└── NestingAlgo_1.0.0_win64.zip
```

> **注意：** Linux 打包仅包含 `api_outside.md` 和 `deploy_linux_guide.md` 两份文档。
>
> **注意：** `pack.py` 当前按 Windows 命名约定（`.exe` 后缀）查找可执行文件。在 Linux 上运行时需要调整 `RUNTIME_EXECUTABLES` 和 `OPTIONAL_RUNTIME_EXECUTABLES` 元组中的文件名，去除 `.exe` 后缀。

---

## 5. 打包工作流详解

### 5.1 标准工作流

```
源码目录                         构建目录                       输出目录
┌─────────────┐     cmake -B     ┌──────────────┐    cpack      ┌──────────────────┐
│ NestingAlgo/ │ ──────────────→ │ build_installers/ │ ────────→ │ release_installers/│
│  ├── src/    │                 │  ├── src/bin/  │            │  └── nestingalgo_  │
│  ├── CMakeLists.txt           │  │  ├── http_server │          │       1.0.0_amd64 │
│  ├── config.json│             │  │  ├── contour_worker│       │       .deb        │
│  └── script/  │               │  │  └── ...     │            └──────────────────┘
└─────────────┘                 │  └── test/      │
                                └──────────────┘
```

### 5.2 分步执行（手动控制）

如果需要分步执行，可按以下流程手动操作：

```bash
# 1. CMake 配置
cmake -S . -B build_installers \
    -DCMAKE_BUILD_TYPE=Release \
    -DNESTINGALGO_ENABLE_PACKAGING=ON \
    -DNESTINGALGO_BUILD_TEST_BINARIES=ON \
    -DCPACK_GENERATOR="DEB"

# 2. 编译
cmake --build build_installers \
    --target http_server contour_worker nesting_worker nesting_daemon \
    -- -j$(nproc)

# 3. 打包（CPack）
cpack --config build_installers/CPackConfig.cmake \
    -G DEB \
    -B release_installers \
    -C Release
```

---

## 6. CPack 打包配置说明

CPack 配置在 `src/cmake/NestingAlgoPackaging.cmake` 中定义，关键配置项：

| 配置项 | 值 | 说明 |
| --- | --- | --- |
| `CPACK_GENERATOR` | `DEB` | Linux 下默认使用 DEB 格式 |
| `CPACK_PACKAGE_FILE_NAME` | `nestingalgo_<version>_amd64` | DEB 包文件名 |
| `CPACK_PACKAGING_INSTALL_PREFIX` | `/opt/nestingalgo` | 安装前缀路径 |
| `CPACK_DEBIAN_PACKAGE_DEPENDS` | `libstdc++6, zlib1g` | 运行时依赖 |
| `CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA` | `script/postinst`, `script/prerm` | 安装/卸载维护脚本 |

### 6.1 安装内容

CPack 会将以下内容打包进 DEB：

| 源路径 | 目标路径（`/opt/nestingalgo/` 下） |
| --- | --- |
| `build/src/bin/Release/` 下的可执行文件 | `bin/` |
| `config.json` | `bin/config.json` |
| `doc/spec/api_outside.md` | `doc/api_outside.md` |
| `doc/deploy_linux_guide.md` | `doc/deploy_linux_guide.md` |
| `doc/nest_error_list_lite.md` | `doc/nest_error_list_lite.md` |
| `script/` 中的服务管理脚本 | `script/` |
| `script/integrate_test_tool/` 集成调试工具 | `test_tool/` |
| `src/result_editor/` 编辑插件 | `test_tool/integrate_test_tool/result_editor/` |
| `pack_dir/share/` 桌面集成文件 | `/usr/share/`（系统级路径） |

### 6.2 安装/卸载维护脚本

- **`script/postinst`** — 安装后执行：
  - 安装 systemd 服务 `nesting-algo-daemon` 并启用开机自启
  - 注册 `.desktop` 文件和图标
  - 创建 `/opt/nestingalgo/daemon/`、`logs/`、`cache/contour/`、`cache/dxf/` 目录
  - 生成默认守护进程配置 `daemon.json`

- **`script/prerm`** — 卸载前执行：
  - 停止并禁用 systemd 服务
  - 删除 systemd unit 文件
  - 删除桌面快捷方式和图标

---

## 7. 构建类型与配置

### 7.1 CMake 构建选项

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `NESTINGALGO_BUILD_TEST_BINARIES` | `ON` | 是否编译测试可执行文件 |
| `NESTINGALGO_ENABLE_PACKAGING` | `ON` | 是否启用 CPack 打包支持 |
| `NESTINGALGO_PACKAGE_RESULT_EDITOR` | `ON` | 是否在包中包含 result_editor |
| `NESTINGALGO_DEBUG_VIEW` | `OFF` | 是否启用 Boost.Geometry 调试可视化 |

### 7.2 构建配置

支持标准 CMake 构建配置，建议使用 `Release`：

```bash
# Release（默认，优化开）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release

# Debug（调试用）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug

# RelWithDebInfo（带调试信息的优化）
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
```

---

## 8. 输出产物

### 8.1 DEB 包文件

打包完成后输出到 `release_installers/` 目录：

```
release_installers/
└── nestingalgo_1.0.0_amd64.deb    # DEB 安装包
```

### 8.2 DEB 包信息

```bash
# 查看包信息
dpkg-deb --info release_installers/nestingalgo_1.0.0_amd64.deb

# 列出包内文件
dpkg-deb --contents release_installers/nestingalgo_1.0.0_amd64.deb
```

### 8.3 目录打包输出

使用 `pack.py` 打包后输出到 `release/` 目录：

```
release/
└── NestingAlgo_1.0.0_win64/
    ├── bin/
    ├── doc/
    │   ├── api_outside.md
    │   ├── deploy_linux_guide.md
    │   └── nest_error_list_lite.md
    ├── script/
    ├── test_tool/
    │   ├── integrate_test_tool.exe
    │   └── integrate_test_tool/
    │       ├── integrate_test_tool.html
    │       └── result_editor/
    ├── meta/
    │   ├── VERSION              # 版本信息
    │   ├── BUILD_INFO.txt       # 构建信息（编译器、时间戳、Git commit 等）
    │   └── SHA256SUMS.txt       # 所有文件的 SHA-256 校验和
    └── NestingAlgo_1.0.0_win64.zip  # 可选 zip 压缩包
```

---

## 9. 安装与验证

### 9.1 安装 DEB 包

```bash
sudo dpkg -i release_installers/nestingalgo_1.0.0_amd64.deb
```

### 9.2 验证安装

```bash
# 检查服务状态
sudo systemctl status nesting-algo-daemon

# 检查进程
ps aux | grep nesting_daemon
ps aux | grep http_server

# 检查端口
sudo ss -tlnp | grep 8080

# 检查安装目录
ls -la /opt/nestingalgo/bin/
```

> 详细部署运维说明请参见 [`deploy_linux_guide.md`](deploy_linux_guide.md)。

---

## 10. 常见问题

### 10.1 `dpkg-deb` 未找到

```bash
sudo apt install dpkg-dev
```

### 10.2 CMake 版本过低

```bash
# Ubuntu 20.04 安装较新版本 CMake
sudo apt install cmake
# 或从 kitware 获取最新版本
wget -O - https://apt.kitware.com/keys/kitware-archive-latest.asc | sudo apt-key add -
sudo apt-add-repository 'deb https://apt.kitware.com/ubuntu/ $(lsb_release -sc) main'
sudo apt update && sudo apt install cmake
```

### 10.3 构建失败

1. 确认已安装所有依赖：`sudo apt install build-essential cmake libstdc++-11-dev`
2. 清理后重试：`python3 script/pack_installers.py --clean --version 1.0.0`
3. 查看详细错误输出：`cmake --build build_installers --verbose`

### 10.4 打包脚本换行符错误

如果遇到 `$'\r': 未找到命令` 错误，说明脚本包含 Windows 换行符：

```bash
# 转换换行符
sed -i 's/\r$//' script/pack_installers.sh
# 或直接使用 Python 运行
python3 script/pack_installers.py --version 1.0.0
```

---

## 11. 快速参考

| 操作 | 命令 |
| --- | --- |
| 全新构建 + 打包 | `python3 script/pack_installers.py --version 1.0.0` |
| 使用已有构建打包 | `python3 script/pack_installers.py --build-dir build --skip-configure --skip-build --version 1.0.0` |
| 指定版本打包 | `python3 script/pack_installers.py --version 1.2.0` |
| 目录打包 | `python3 script/pack.py --force` |
| 查看 DEB 包信息 | `dpkg-deb --info release_installers/nestingalgo_*.deb` |
| 列出 DEB 包内容 | `dpkg-deb --contents release_installers/nestingalgo_*.deb` |
| 安装 DEB 包 | `sudo dpkg -i release_installers/nestingalgo_*.deb` |
| 卸载 | `sudo dpkg -r nestingalgo` |
