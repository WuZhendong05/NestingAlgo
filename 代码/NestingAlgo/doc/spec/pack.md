# CNC 套料算法系统打包文档

## 1. 文档目的

本文档从运维工程师视角定义 NestingAlgo 的交付打包方式，目标是让构建产物可重复、可审计、可离线部署，并与 [prd.md](prd.md)、[system_design.md](system_design.md)、[http_design.md](http_design.md)、[deploy.md](deploy.md)、[integrate_test_tool_design.md](integrate_test_tool_design.md) 保持一致。

本文档重点回答三件事：

1. 如何从当前仓库结构构建出可交付安装包。
2. 安装包必须包含哪些运行时二进制、集成调试二进制、静态资源、校验信息和运维附件。
3. 如何分别生成 Windows `msi/exe` 安装包和 Ubuntu `.deb` 安装包。

## 2. 打包范围

### 2.1 当前代码基线

结合当前仓库结构和 CMake 目标，当前可确认的交付物分为三类：

| 类别 | 来源 | 打包位置 | 是否必须 | 说明 |
| --- | --- | --- | --- | --- |
| HTTP 运行模块 | `src/http/CMakeLists.txt`（实现分布于 `src/http/http/` 与 `src/http/schedule/`） | `bin/http_server.exe` | 是 | 对外 HTTP 主服务 |
| contour 运行模块 | `src/contour/CMakeLists.txt` | `bin/contour_worker.exe` | 是 | 轮廓提取工作进程 |
| nesting 运行模块 | `src/nesting/CMakeLists.txt` | `bin/nesting_worker.exe` | 是 | 套料计算工作进程 |
| projection 运行模块 | `src/projection/CMakeLists.txt` | `bin/projection_worker.exe` | 是 | 结果投射工作进程（结果组装 + SVG/DXF 生成 + 自验证） |
| HTTP 集成调试 bin | `test/CMakeLists.txt` | `bin/tools/test_http.exe` | 是 | HTTP 单测/回归工具 |
| 监听器冒烟 bin | `test/CMakeLists.txt` | `bin/tools/test_http_listener.exe` | 是 | 真实 `cpp_httplib` 监听器冒烟工具 |
| HTTP+contour+nesting 联调 bin | `test/CMakeLists.txt` | `bin/tools/test_http_contour_nesting.exe` | 是 | 黑盒联调与集成调试工具 |
| contour 回归 bin | `test/CMakeLists.txt` | `bin/tools/test_contour.exe` | 是 | 轮廓模块回归工具 |
| nesting 回归 bin | `test/CMakeLists.txt` | `bin/tools/test_nesting.exe` | 是 | 套料模块回归工具 |
| result editor 回归 bin | `test/CMakeLists.txt` | `bin/tools/test_result_editor.exe` | 是 | 前端结果编辑器回归工具 |
| Web 集成测试工具 bin | `pack_dir/tool/integrate_test_tool.exe` | `tool/integrate_test_tool.exe` | Windows 必须 | Windows 安装包内置的本地 HTTP 服务入口 |
| Web 集成测试工具脚本 | `script/integrate_test_tool/serve_integrate_test_tool.py` | `tool/integrate_test_tool/serve_integrate_test_tool.py` | Ubuntu 必须 | Ubuntu 环境下的本地 HTTP 服务入口 |
| 集成测试工具页 | `script/integrate_test_tool/` | `tool/integrate_test_tool/` | 是 | 浏览器端联调入口 |
| 结果编辑器静态资源 | `src/result_editor/` | `tool/integrate_test_tool/result_editor/` | 建议 | 本地预览/审核页面 |
| 部署与设计文档 | `doc/spec/` | `doc/` | 是 | 便于实施、验收和现场运维 |
| 运行配置 | 运维配置 | `bin/config.json` | 是 | 当前代码基线的实际生效配置 |
| 运行日志目录 | 运行时目录 | `logs/` | 是 | 默认输出 `http.log`、`contour.log`、`nesting.log`、`projection.log` |
| 缓存目录 | 运行时目录 | `cache/` | 是 | 至少预创建 `cache/contour/`、`cache/dxf/` |
| 校验与版本元数据 | 打包生成 | `meta/` | 是 | `VERSION`、`BUILD_INFO.txt`、`SHA256SUMS.txt` |

### 2.2 设计预期与实际差异

系统设计定义了”HTTP 主控进程 + contour_worker + nesting_worker + projection_worker”的多进程拓扑；当前代码基线中，`http_server` 已能独立完成主流程，工作进程二进制与集成调试二进制应作为标准交付包的一部分一并输出。

因此打包策略采用以下原则：

1. `http_server.exe`、`contour_worker.exe`、`nesting_worker.exe`、`projection_worker.exe` 是最小可运行闭环的运行时必选产物。
2. `test_http.exe`、`test_http_listener.exe`、`test_http_contour_nesting.exe`、`test_contour.exe`、`test_nesting.exe`、`test_result_editor.exe` 是标准交付包必须携带的集成调试 bin。
3. `integrate_test_tool.exe` 必须先由 `script/integrate_test_tool/serve_integrate_test_tool.py` 生成，再和静态页一起随包交付，便于离线联调、验收和现场问题复现。
4. `script/integrate_test_tool/` 的静态页与脚本必须随包交付，便于联调、验收和现场问题复现。
5. 安装包中必须明确“当前已落地能力”和“设计预留能力”，避免现场误判。
6. Windows EXE 安装包安装完成后应自动注册并启动 `NestingAlgoDaemon` 服务；卸载前应先自动停止并删除该服务。

### 2.3 当前构建输出位置

当前根工程使用多配置构建树时，已验证的 runtime 输出位于 `build/src/bin/Debug/`，测试与调试 bin 输出位于 `build/test/Debug/`。对应到 Release 或其他配置时，只需将 `Debug` 替换为实际配置名即可。

如果采用 `src/http`、`src/contour`、`src/nesting` 的单模块构建树，runtime 产物仍应收敛到同名 exe 并归档到最终包的 `bin/` 目录中；最终交付目录不应依赖源码树或临时构建树的原始层级。

## 3. 打包原则

1. 私有化部署优先，不依赖公网拉取运行时依赖。
2. 同一版本安装包必须能在离线环境重复部署。
3. 安装包必须包含版本标识、构建时间、源码提交信息和校验文件。
4. 运行目录必须与源码目录解耦，不能要求现场部署时保留完整源码树。
5. 配置、日志、缓存、程序分层存放，便于升级和回滚。
6. 运行时二进制与调试二进制都必须进入交付包，不能只打 runtime 不打联调 bin。

## 4. 构建前提

### 4.1 构建环境

当前安装包基于 `CPack` 生成。Windows 与 Ubuntu 需分别在对应平台构建，不能在同一台 Windows 主机上直接产出 `.deb`。

| 项目 | 要求 |
| --- | --- |
| Windows 打包环境 | Windows 10 / Windows Server 2019 及以上 |
| Ubuntu 打包环境 | Ubuntu 20.04 / 22.04 x64 |
| Windows 编译器 | Visual Studio 2022 或兼容的 MSVC 工具链 |
| Ubuntu 编译器 | GCC 9+ 或 Clang 10+ |
| CMake | 3.15 及以上 |
| 构建架构 | x64 |
| 网络 | 可离线构建优先 |

### 4.2 安装包生成器要求

| 平台 | 安装包 | 额外工具 | 说明 |
| --- | --- | --- | --- |
| Windows | `.msi` | WiX Toolset（`candle`+`light` 或 `wix`） | 由 `CPack WIX` 生成 |
| Windows | `.exe` | NSIS（`makensis`） | 由 `CPack NSIS` 生成 |
| Ubuntu | `.deb` | `dpkg-deb` | 由 `CPack DEB` 生成 |

### 4.3 依赖要求

| 依赖 | 当前状态 | 说明 |
| --- | --- | --- |
| `cpp-httplib` | 仓库内置 | 使用 `src/3rd/httplib.h` |
| `zlib` | 仓库内置 | 使用 `src/3rd/zlib-1.3.2` 静态链接实现 gzip |
| `nlohmann/json` | 仓库内置 | 使用 `src/3rd/nlohmann/json.hpp` |
| `spdlog` | 仓库内置头文件模式 | 无额外系统安装要求 |
| `libnest2d` | 本地优先 | 推荐提供 `src/3rd/libnest2d` 本地源码树 |

说明：`src/cmake/NestingAlgoShared.cmake` 支持 `FetchContent` 拉取 `libnest2d`，但私有化交付不应依赖该路径；标准打包流程应优先使用本地源码树。

## 5. 标准交付包目录规范

当前安装包通过 `install()` + `CPack` 生成。无论最终产物是 Windows `msi/exe` 还是 Ubuntu `.deb`，其内部安装树统一为以下结构：

```text
NestingAlgo_1.0.0_win64/
  bin/
    http_server.exe
    contour_worker.exe
    nesting_worker.exe
    projection_worker.exe
    nesting_daemon.exe
    config.json
    logs/
    tools/
      test_http.exe
      test_http_listener.exe
      test_http_contour_nesting.exe
      test_contour.exe
      test_nesting.exe
      test_result_editor.exe
  doc/
    pack.md
    deploy.md
    system_design.md
    http_design.md
    contour_design.md
    nesting_design.md
    projection_design.md
    integrate_test_tool_design.md
    result_editor_design.md
    api.md
    prd.md
    api_outside.md
  script/
    install_daemon_service.ps1
    uninstall_daemon_service.ps1
    nesting-algo-daemon.service
  tool/
    integrate_test_tool/
      integrate_test_tool.html
      serve_integrate_test_tool.py
      result_editor/
    integrate_test_tool.exe          # Windows 安装包包含；Ubuntu 包不要求该 exe
  meta/
    VERSION
    BUILD_INFO.txt
    SHA256SUMS.txt
```

说明：

1. `bin/` 存放运行时主程序和实际生效的 `config.json`；日志目录位于 `bin/logs/`。
2. `bin/tools/` 存放测试与联调二进制，当前通过根工程显式构建并安装到统一位置。
3. `script/` 保存运维侧 daemon 安装与卸载脚本，Windows 与 Linux 安装包均会携带。
4. `tool/` 保存浏览器联调入口；Windows 安装包可额外附带 `integrate_test_tool.exe`，Ubuntu 包默认附带 Python 入口脚本。
5. `doc/` 由 `doc/spec/` 与 `pack_dir/doc/` 共同组成，便于交付和现场排障。
6. `meta/` 为 zip 兼容打包保留；若使用 CPack 生成 `msi/exe/deb`，版本与元数据由安装文件名、`CPack` 配置及安装树共同表达。
7. Windows NSIS 安装包在安装阶段调用 `script/install_daemon_service.ps1` 自动补齐 `daemon/daemon.json`、注册服务并启动；卸载阶段调用 `script/uninstall_daemon_service.ps1` 先停服再删服。

## 6. 配置文件打包要求

### 6.1 当前代码已落地配置

结合当前 [src/common/core/server_config.hpp](../../src/common/core/server_config.hpp) 的解析逻辑，当前运行时已确认落地的配置项如下。安装包通过 `install(FILES ...)` 直接复制仓库根目录 `config.json` 到 `bin/config.json` 作为运行时生效文件：

```json
{
  "server": {
    "gzipEnabled": false
  },
  "security": {
    "apiKey": "change-me"
  },
  "workers": {
    "contourWorkerCount": 2,
    "nestingWorkerCount": 2
  },
  "contour": {
    "downloadTimeoutSeconds": 5,
    "downloadHttpsEnabled": false,
    "downloadCaCertPath": "./certs/ca.pem"
  }
}
```

说明：`workers.contourWorkerCount` 与 `workers.nestingWorkerCount` 是全局 `config.json` 中两项独立配置，分别描述轮廓提取进程池和套料进程池规模，不能合并为单一总 worker 数。

### 6.2 设计预留配置

需求和设计文档中还定义了 `task`、`workers`、`cache`、`logging`、`nesting`、`ipc` 等配置组。打包时可以在模板中保留这些字段作为预留项，但必须注明：

1. 当前代码基线并非所有字段都已被运行时解析。
2. 现场启用前应先与当前实现核对，不得仅依据设计文档假定已生效。

## 7. 版本与校验文件要求

### 7.1 VERSION

`meta/VERSION` 建议格式：

```text
version=1.0.0
build_time=2026-05-18T14:00:00+08:00
git_commit=<commit-id>
platform=windows-x64
build_type=Release
```

### 7.2 BUILD_INFO.txt

至少包含：

1. 构建机器名称。
2. 编译器版本。
3. CMake 版本。
4. 源码提交号。
5. 构建命令。
6. 测试命令和结果摘要。
7. 产物路径摘要，至少列出 `build/src/bin/<config>/` 与 `build/test/<config>/`。

### 7.3 SHA256SUMS.txt

兼容 zip 归档流程时，对 `bin/`、`bin/tools/`、`script/`、`tool/`、`doc/` 下所有交付文件生成 SHA-256 清单，供落地验包使用。若单独附带调试符号包，可将 `*.pdb` 置于独立目录并单独生成清单。

## 8. 标准打包流程

### 8.1 构建与安装包命令

Windows `msi/exe`：

```powershell
./script/pack_installers.ps1 -Version 1.0.0 -Config Release -Formats msi,exe -Clean
```

说明：当前 EXE 安装包会在安装结束时自动执行服务注册与启动；若服务安装失败，安装器会终止，避免落下“文件已装但服务未注册”的半成品状态。卸载时会先自动停止并删除 `NestingAlgoDaemon` 服务，若服务删除失败则中止卸载，避免留下失效服务指向已删除文件。

Ubuntu `.deb`：

```bash
./script/pack_installers.sh --version 1.0.0 --config Release --formats deb --clean
```

上述脚本会自动执行以下动作：

1. `cmake -S . -B <build_dir>` 并启用 `NESTINGALGO_ENABLE_PACKAGING=ON`。
2. 构建 `http_server`、`contour_worker`、`nesting_worker`、`projection_worker`、`nesting_daemon` 以及标准测试 bin。
3. 按平台调用 `cpack -G WIX`、`cpack -G NSIS` 或 `cpack -G DEB`。

若仅需 runtime 安装包，可在脚本中追加 `--exclude-tests`，但这不满足标准交付包要求。

### 8.2 预期输出文件

正常完成后，默认输出目录为：

- Windows: `release_installers/NestingAlgo_<version>_win64.msi`、`release_installers/NestingAlgo_<version>_win64.exe`
- Ubuntu: `release_installers/nestingalgo_<version>_amd64.deb`

若目标生成器依赖未安装，脚本会在执行 `cpack` 前直接失败。例如 Windows 环境缺失 WiX/NSIS 时，会提示 `Missing packaging tools: WiX (candle+light or wix), makensis`。

### 8.3 兼容 zip 归档

若现场仍需目录级交付或 zip 归档，可继续使用旧脚本：

```powershell
./script/pack.ps1 -Version 1.0.0 -Config Release -Force
```

该流程输出 `release/NestingAlgo_<version>_win64.zip`，适合内部联调或无安装器场景，但不替代标准的 `msi/exe/deb` 交付。

## 9. 打包验收清单

| 检查项 | 判定标准 |
| --- | --- |
| 安装包文件存在 | Windows 生成 `.msi`/`.exe`，Ubuntu 生成 `.deb` |
| Windows 服务自动注册 | 安装 `NestingAlgo_*.exe` 后可在服务管理器中看到 `NestingAlgoDaemon`，且状态为 Running |
| Windows 服务自动卸载 | 卸载 `NestingAlgo_*.exe` 时先停止并删除 `NestingAlgoDaemon`，完成后服务列表中不再存在 |
| 运行时二进制完整 | 安装后 `bin/http_server.exe`、`bin/contour_worker.exe`、`bin/nesting_worker.exe`、`bin/projection_worker.exe` 存在且可启动 |
| 集成调试 bin 完整 | 若当前构建树包含测试目标，则 `bin/tools/test_http.exe`、`bin/tools/test_http_listener.exe`、`bin/tools/test_http_contour_nesting.exe`、`bin/tools/test_contour.exe`、`bin/tools/test_nesting.exe`、`bin/tools/test_result_editor.exe` 均存在；若未构建，则 `meta/BUILD_INFO.txt` 中需明确为 `none` |
| 集成工具页完整 | `tool/integrate_test_tool/integrate_test_tool.html` 与 `tool/integrate_test_tool/result_editor/` 齐全 |
| 配置完整 | `bin/config.json` 存在且字段齐全 |
| 文档完整 | `pack.md`、`deploy.md`、`system_design.md`、`http_design.md`、`api.md` 等已随包 |
| 运维脚本完整 | `script/install_daemon_service.ps1`、`script/uninstall_daemon_service.ps1`、`script/nesting-algo-daemon.service` 已随包 |
| 日志目录 | `bin/logs/` 已创建 |
| 生成器依赖满足 | Windows 有 WiX 和 NSIS，Ubuntu 有 `dpkg-deb` |
| 校验文件 | 若使用 zip 兼容包，则 `VERSION`、`BUILD_INFO.txt`、`SHA256SUMS.txt` 齐全 |
| gzip 能力 | 版本说明中明确 zlib 静态链接已启用 |
| 离线可部署 | 安装包不依赖现场联网拉取第三方依赖 |

## 10. 风险与控制

| 风险 | 影响 | 控制措施 |
| --- | --- | --- |
| WiX 或 NSIS 未安装 | Windows 无法生成 `.msi` 或 `.exe` | `script/pack_installers.py` 在进入 `cpack` 前先校验 `candle`/`light`/`wix` 与 `makensis`，缺失即失败 |
| `dpkg-deb` 未安装 | Ubuntu 无法生成 `.deb` | Linux 打包前先校验 `dpkg-deb`，缺失即失败 |
| `build/test/` 未生成测试产物 | 标准联调 bin 缺失 | 根工程默认启用 `add_subdirectory(test)` 并在安装阶段统一安装到 `bin/tools/` |
| 现场无外网，`libnest2d` 触发在线拉取 | 构建失败 | 打包前确保本地 `src/3rd/libnest2d` 可用 |
| 程序与配置未分离 | 升级覆盖配置 | 使用 `bin/config.json` 固化当前生效配置，并在 `BUILD_INFO.txt` 中记录打包来源 |
| 未附带日志目录 | 首次启动异常 | 包内预创建 `bin/logs/` |
| 仍沿用 zip 作为主交付 | 缺少安装与卸载体验 | 将 `script/pack.ps1` / `script/pack.py` 降级为兼容流程，标准流程统一切换为 `script/pack_installers.ps1` / `script/pack_installers.sh` |
| 未附带校验文件 | 无法验包追溯 | zip 兼容流程继续强制输出 `SHA256SUMS.txt` 与 `BUILD_INFO.txt` |
| 将设计预留字段误当成已实现 | 现场行为偏差 | 在配置模板和部署文档中明确“当前代码基线” |

## 11. 结论

当前项目已补齐 `install()` 与 `CPack` 安装包流程，标准交付方式调整为“CMake 构建 + `script/pack_installers.py` 调用 `CPack` 生成平台安装包”。其中 Windows 标准产物为 `msi/exe`，Ubuntu 标准产物为 `.deb`；原有 `script/pack.py` / `script/pack.ps1` 保留为 zip 兼容流程，用于非安装器场景的目录归档。
