# dxf_contour_checker (standalone /MT)

独立 CMake 工程，仅构建 `dxf_contour_checker`。MSVC 使用静态 CRT（`/MT`），便于单 exe 分发，不依赖 `VCRUNTIME140*.dll` / `MSVCP140.dll`。主 NestingAlgo 工程不再编译本目标。

源码仍位于 `src/contour/`，本目录只提供独立构建入口。

## Configure & build (MSVC)

在仓库根或本目录执行（按本机 VS 生成器调整）：

```bat
cmake -S tools/dxf_contour_checker -B build/dxf_contour_checker -G "Visual Studio 17 2022" -A x64
cmake --build build/dxf_contour_checker --config Release --target dxf_contour_checker
```

输出：`build/dxf_contour_checker/bin/dxf_contour_checker.exe`

## 使用方法

支持单个 DXF 文件或文件夹路径，路径可包含中文等非 ASCII 字符：

```powershell
# 只检查指定文件（保留 .dxf 后缀）
.\dxf_contour_checker.exe .\F022-CSPTAA04-260715_step.dxf

# 检查当前文件夹内所有 DXF 文件，不扫描子文件夹
.\dxf_contour_checker.exe .

# 路径含空格或括号时使用引号
.\dxf_contour_checker.exe "C:\DXF(1)\part name.dxf"
```

不传参数时扫描 exe 所在文件夹。`.dxf` 后缀不区分大小写。
报告写入输入文件所在文件夹或指定的扫描文件夹，文件名为
`dxf_contour_check_report.html`；再次运行会覆盖该报告。
退出码：`0` 表示全部通过或未找到 DXF，`1` 表示存在检查失败，`2` 表示输入路径无效或报告写入失败。

## 验证无 VCRUNTIME 依赖

```bat
dumpbin /dependents build\dxf_contour_checker\bin\dxf_contour_checker.exe
```

期望：无 `VCRUNTIME140.dll` / `VCRUNTIME140_1.dll` / `MSVCP140.dll`；`KERNEL32.dll`、UCRT 等系统 DLL 可接受。
