#!/usr/bin/env python3
"""Package NestingAlgo release artifacts using the pack_dir-style layout.

The script stages the current runtime outputs into a versioned release
directory, overlays the repository's pack_dir assets, writes meta files,
computes SHA-256 checksums for deliverables, and optionally creates a zip
archive containing the versioned package root.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import platform
import shutil
import subprocess
import sys
import zipfile
from datetime import datetime
from pathlib import Path


PACKAGE_NAME = "NestingAlgo"
DEFAULT_VERSION = "1.0.0"
DEFAULT_BUILD_DIR = "build"
DEFAULT_OUTPUT_DIR = "release"
DEFAULT_TEMPLATE_DIR = "pack_dir"
PREFERRED_CONFIGS = ("Release", "RelWithDebInfo", "Debug", "MinSizeRel")
INTEGRATE_TEST_TOOL_EXE_NAME = "integrate_test_tool.exe"

RUNTIME_EXECUTABLES = (
    "http_server.exe",
    "contour_worker.exe",
    "nesting_worker.exe",
    "projection_worker.exe",
    "jagua_solver.exe",
)

OPTIONAL_RUNTIME_EXECUTABLES = (
    "nesting_daemon.exe",
)

TEST_EXECUTABLES = (
    "test_http.exe",
    "test_http_listener.exe",
    "test_http_contour_nesting.exe",
    "test_contour.exe",
    "test_contour_cache_timeout.exe",
    "test_contour_debug_runner.exe",
    "test_nesting.exe",
    "test_result_editor.exe",
)

PACK_SCRIPT_FILES = (
    "install_daemon_service.ps1",
    "nesting-algo-daemon.service",
    "uninstall_daemon_service.ps1",
)

MANIFEST_ROOTS = ("bin", "doc", "script", "tool")

def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Stage NestingAlgo release artifacts into a distributable package.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument(
        "--source-root",
        type=Path,
        default=Path(__file__).resolve().parents[1],
        help="Repository root used as the source tree.",
    )
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=None,
        help="CMake build directory. Defaults to <source-root>/build.",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=None,
        help="Directory that will receive the release folder and zip archive.",
    )
    parser.add_argument(
        "--version",
        default=DEFAULT_VERSION,
        help="Package version written into meta/VERSION and the output folder name.",
    )
    parser.add_argument(
        "--config",
        default=None,
        help="Build configuration to package, for example Release or Debug. If omitted, the script auto-detects.",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Overwrite an existing package directory or zip archive.",
    )
    parser.add_argument(
        "--no-zip",
        action="store_true",
        help="Skip zip archive creation and only stage the package directory.",
    )
    parser.add_argument(
        "--include-result-editor",
        action="store_true",
        default=True,
        help="Copy src/result_editor into web/result_editor when available.",
    )
    parser.add_argument(
        "--exclude-result-editor",
        dest="include_result_editor",
        action="store_false",
        help="Do not copy src/result_editor into the package.",
    )
    parser.add_argument(
        "--test-summary",
        default="not executed by pack.py; see external validation logs",
        help="Short test-result summary written to BUILD_INFO.txt.",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    source_root = args.source_root.resolve()
    build_root = (args.build_dir or (source_root / DEFAULT_BUILD_DIR)).resolve()
    output_root = (args.output_dir or (source_root / DEFAULT_OUTPUT_DIR)).resolve()
    template_root = source_root / DEFAULT_TEMPLATE_DIR

    if not source_root.is_dir():
        raise FileNotFoundError(f"Source root not found: {source_root}")
    if not build_root.is_dir():
        raise FileNotFoundError(f"Build directory not found: {build_root}")

    config_name = args.config or detect_build_config(build_root)
    runtime_dir = resolve_output_dir(build_root / "src" / "bin", config_name)
    test_dir = resolve_optional_output_dir(build_root / "test", config_name)

    package_root = output_root / f"{PACKAGE_NAME}_{args.version}_win64"
    zip_path = output_root / f"{package_root.name}.zip"

    prepare_directory(package_root, args.force)
    if args.no_zip is False and zip_path.exists():
        if args.force:
            zip_path.unlink()
        else:
            raise FileExistsError(f"Zip archive already exists: {zip_path}")

    if template_root.is_dir():
        copy_optional_directory(template_root, package_root)

    ensure_required_executables(runtime_dir, RUNTIME_EXECUTABLES)

    copy_runtime_binaries(runtime_dir, package_root / "bin")
    copy_optional_runtime_binaries(runtime_dir, package_root / "bin")
    packaged_test_binaries = copy_optional_test_binaries(test_dir, package_root / "bin" / "tools")
    copy_runtime_config(source_root, package_root / "bin" / "config.json")
    copy_pack_scripts(source_root, package_root / "script")
    copy_integrate_test_tool_package(
        source_root,
        build_root,
        package_root / "test_tool",
        include_result_editor=args.include_result_editor,
    )
    copy_documentation(source_root, package_root / "doc")

    create_directory(package_root / "bin" / "logs")
    create_directory(package_root / "meta")

    write_version_file(
        package_root / "meta" / "VERSION",
        source_root=source_root,
        version=args.version,
        config_name=config_name,
    )
    write_build_info_file(
        package_root / "meta" / "BUILD_INFO.txt",
        source_root=source_root,
        build_root=build_root,
        package_root=package_root,
        config_name=config_name,
        test_summary=args.test_summary,
        packaged_test_binaries=packaged_test_binaries,
    )
    write_sha256_manifest(package_root / "meta" / "SHA256SUMS.txt", package_root)

    if not args.no_zip:
        create_zip_archive(package_root, zip_path)

    print(f"Packaged release directory: {package_root}")
    if not args.no_zip:
        print(f"Packaged zip archive: {zip_path}")
    return 0


def detect_build_config(build_root: Path) -> str:
    runtime_base = build_root / "src" / "bin"

    for config_name in PREFERRED_CONFIGS:
        if (runtime_base / config_name).is_dir():
            return config_name

    if runtime_base.is_dir():
        return ""

    raise FileNotFoundError(
        "Could not detect a build configuration. Expected directories like "
        f"{runtime_base / 'Release'} or base output folders under {runtime_base}."
    )


def resolve_output_dir(base_dir: Path, config_name: str) -> Path:
    if config_name:
        candidate = base_dir / config_name
        if candidate.is_dir():
            return candidate
        raise FileNotFoundError(f"Expected build output directory not found: {candidate}")

    if base_dir.is_dir():
        return base_dir

    raise FileNotFoundError(f"Expected build output directory not found: {base_dir}")


def resolve_optional_output_dir(base_dir: Path, config_name: str) -> Path | None:
    if config_name:
        candidate = base_dir / config_name
        if candidate.is_dir():
            return candidate
        return None

    if base_dir.is_dir():
        return base_dir

    return None


def resolve_integrate_test_tool_executable(source_root: Path, build_root: Path) -> Path:
    template_executable = source_root / DEFAULT_TEMPLATE_DIR / "tool" / INTEGRATE_TEST_TOOL_EXE_NAME
    if template_executable.is_file():
        return template_executable

    staged_executable = build_root / "integrate_test_tool_package" / "tool" / INTEGRATE_TEST_TOOL_EXE_NAME
    if staged_executable.is_file():
        return staged_executable

    return build_integrate_test_tool_executable(source_root, build_root)


def build_integrate_test_tool_executable(source_root: Path, build_root: Path) -> Path:
    source_script = source_root / "script" / "integrate_test_tool" / "serve_integrate_test_tool.py"
    if not source_script.is_file():
        raise FileNotFoundError(f"Integrate test tool server script not found: {source_script}")

    tool_build_root = build_root / "pack" / "integrate_test_tool"
    dist_dir = tool_build_root / "dist"
    work_dir = tool_build_root / "work"
    spec_dir = tool_build_root / "spec"

    if tool_build_root.exists():
        shutil.rmtree(tool_build_root)
    create_directory(dist_dir)
    create_directory(work_dir)
    create_directory(spec_dir)

    command = [
        sys.executable,
        "-m",
        "PyInstaller",
        "--noconfirm",
        "--clean",
        "--onefile",
        "--name",
        Path(INTEGRATE_TEST_TOOL_EXE_NAME).stem,
        "--distpath",
        str(dist_dir),
        "--workpath",
        str(work_dir),
        "--specpath",
        str(spec_dir),
        str(source_script),
    ]

    result = subprocess.run(command, cwd=source_root, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        message_parts = ["Failed to build integrate test tool executable with PyInstaller."]
        if result.stdout:
            message_parts.append(result.stdout.strip())
        if result.stderr:
            message_parts.append(result.stderr.strip())
        raise RuntimeError("\n".join(message_parts))

    built_exe = dist_dir / INTEGRATE_TEST_TOOL_EXE_NAME
    if not built_exe.is_file():
        raise FileNotFoundError(f"PyInstaller completed but did not produce {built_exe}")

    return built_exe


def prepare_directory(path: Path, force: bool) -> None:
    if path.exists():
        if not force:
            raise FileExistsError(f"Package directory already exists: {path}")
        shutil.rmtree(path)
    path.mkdir(parents=True, exist_ok=True)


def create_directory(path: Path) -> None:
    path.mkdir(parents=True, exist_ok=True)


def ensure_required_executables(directory: Path, executable_names: tuple[str, ...]) -> None:
    missing = [name for name in executable_names if not (directory / name).is_file()]
    if missing:
        raise FileNotFoundError(
            f"Missing required executables in {directory}: {', '.join(missing)}"
        )


def copy_runtime_binaries(source_dir: Path, destination_dir: Path) -> None:
    create_directory(destination_dir)
    for executable_name in RUNTIME_EXECUTABLES:
        copy_file(source_dir / executable_name, destination_dir / executable_name)


def copy_optional_runtime_binaries(source_dir: Path, destination_dir: Path) -> None:
    create_directory(destination_dir)
    for executable_name in OPTIONAL_RUNTIME_EXECUTABLES:
        source_file = source_dir / executable_name
        if source_file.is_file():
            copy_file(source_file, destination_dir / executable_name)


def copy_optional_test_binaries(source_dir: Path | None, destination_dir: Path) -> list[str]:
    if source_dir is None:
        return []

    copied_files: list[str] = []
    for executable_name in TEST_EXECUTABLES:
        source_file = source_dir / executable_name
        if source_file.is_file():
            create_directory(destination_dir)
            copy_file(source_file, destination_dir / executable_name)
            copied_files.append(executable_name)
    return copied_files


def copy_runtime_config(source_root: Path, destination_path: Path) -> None:
    source_config = source_root / "config.json"
    if not source_config.is_file():
        raise FileNotFoundError(f"Runtime config not found: {source_config}")
    copy_file(source_config, destination_path)


def copy_pack_scripts(source_root: Path, destination_dir: Path) -> None:
    source_dir = source_root / "script"
    create_directory(destination_dir)
    for file_name in PACK_SCRIPT_FILES:
        copy_file(source_dir / file_name, destination_dir / file_name)


def copy_integrate_test_tool_package(
    source_root: Path,
    build_root: Path,
    destination_dir: Path,
    *,
    include_result_editor: bool,
) -> None:
    create_directory(destination_dir)
    integrate_test_tool_exe = resolve_integrate_test_tool_executable(source_root, build_root)
    copy_file(integrate_test_tool_exe, destination_dir / INTEGRATE_TEST_TOOL_EXE_NAME)

    asset_dir = destination_dir / "integrate_test_tool"
    create_directory(asset_dir)
    copy_file(
        source_root / "script" / "integrate_test_tool" / "integrate_test_tool.html",
        asset_dir / "integrate_test_tool.html",
    )

    if include_result_editor:
        copy_optional_directory(source_root / "src" / "result_editor", asset_dir / "result_editor")


def copy_documentation(source_root: Path, destination_dir: Path) -> None:
    create_directory(destination_dir)

    doc_sources: dict[str, Path] = {
        "api_outside.md": source_root / "doc" / "spec" / "api_outside.md",
        "deploy_linux_guide.md": source_root / "doc" / "deploy_linux_guide.md",
        "nest_error_list_lite.md": source_root / "doc" / "nest_error_list_lite.md",
    }

    copied_any = False
    for doc_name, source_file in doc_sources.items():
        if source_file.is_file():
            copy_file(source_file, destination_dir / doc_name)
            copied_any = True

    if not copied_any:
        raise FileNotFoundError(
            f"No documentation files found for packaging. "
            f"Expected at least one of: {', '.join(str(p) for p in doc_sources.values())}"
        )


def copy_optional_directory(source_dir: Path, destination_dir: Path) -> None:
    if not source_dir.is_dir():
        print(f"Warning: optional directory not found, skipping: {source_dir}", file=sys.stderr)
        return

    create_directory(destination_dir.parent)
    shutil.copytree(source_dir, destination_dir, dirs_exist_ok=True)


def copy_file(source: Path, destination: Path) -> None:
    if not source.is_file():
        raise FileNotFoundError(f"Required file not found: {source}")
    create_directory(destination.parent)
    shutil.copy2(source, destination)


def write_text_file(path: Path, text: str) -> None:
    create_directory(path.parent)
    with path.open("w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
        if not text.endswith("\n"):
            handle.write("\n")


def write_version_file(path: Path, *, source_root: Path, version: str, config_name: str) -> None:
    build_time = datetime.now().astimezone().isoformat(timespec="seconds")
    git_commit = run_git_command(["rev-parse", "HEAD"], cwd=source_root) or "unknown"
    build_type = config_name or "single-config"

    text = "\n".join(
        [
            f"version={version}",
            f"build_time={build_time}",
            f"git_commit={git_commit}",
            "platform=windows-x64",
            f"build_type={build_type}",
        ]
    )
    write_text_file(path, text)


def write_build_info_file(
    path: Path,
    *,
    source_root: Path,
    build_root: Path,
    package_root: Path,
    config_name: str,
    test_summary: str,
    packaged_test_binaries: list[str],
) -> None:
    compiler_version = read_cmake_cache_value(build_root / "CMakeCache.txt", "CMAKE_CXX_COMPILER_VERSION")
    compiler_path = read_cmake_cache_value(build_root / "CMakeCache.txt", "CMAKE_CXX_COMPILER") or "unknown"
    if not compiler_version:
        compiler_version = "unknown"

    cmake_version = run_command(["cmake", "--version"]).splitlines()[0].replace("cmake version ", "")
    git_commit = run_git_command(["rev-parse", "HEAD"], cwd=source_root) or "unknown"

    build_command = build_command_for(config_name, build_root)
    test_command = test_command_for(config_name, build_root)

    lines = [
        f"build_machine={platform.node()}",
        f"platform={platform.platform()}",
        "package_layout=pack_dir-style",
        f"compiler_version={compiler_version}",
        f"compiler_path={compiler_path}",
        f"cmake_version={cmake_version}",
        f"source_commit={git_commit}",
        f"source_root={source_root}",
        f"build_root={build_root}",
        f"package_root={package_root}",
        f"build_type={config_name or 'single-config'}",
        f"integrate_test_tool_exe={package_root / 'tool' / INTEGRATE_TEST_TOOL_EXE_NAME}",
        f"packaged_test_binaries={','.join(packaged_test_binaries) if packaged_test_binaries else 'none'}",
        f"build_command={build_command}",
        f"test_command={test_command}",
        f"test_result={test_summary}",
    ]
    write_text_file(path, "\n".join(lines))


def build_command_for(config_name: str, build_root: Path) -> str:
    target_list = (
        "http_server contour_worker nesting_worker "
        "test_http test_http_listener test_http_contour_nesting "
        "test_contour test_nesting test_result_editor"
    )
    if config_name:
        return f"cmake --build {build_root} --config {config_name} --target {target_list}"
    return f"cmake --build {build_root} --target {target_list}"


def test_command_for(config_name: str, build_root: Path) -> str:
    if config_name:
        return f"ctest --test-dir {build_root} -C {config_name} --output-on-failure"
    return f"ctest --test-dir {build_root} --output-on-failure"


def read_cmake_cache_value(cache_path: Path, key: str) -> str | None:
    if not cache_path.is_file():
        return None

    prefix = f"{key}:"
    with cache_path.open("r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if line.startswith(prefix):
                _, value = line.split("=", 1)
                return value.strip()
    return None


def run_git_command(arguments: list[str], *, cwd: Path) -> str | None:
    result = subprocess.run(
        ["git", *arguments],
        cwd=cwd,
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        return None
    return result.stdout.strip() or None


def run_command(arguments: list[str]) -> str:
    result = subprocess.run(arguments, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        return "unknown"
    output = (result.stdout or result.stderr).strip()
    return output or "unknown"


def write_sha256_manifest(path: Path, package_root: Path) -> None:
    manifest_paths = []
    for relative_root in MANIFEST_ROOTS:
        target_root = package_root / relative_root
        if target_root.exists():
            manifest_paths.extend(sorted(file for file in target_root.rglob("*") if file.is_file()))

    lines = []
    for file_path in sorted(manifest_paths, key=lambda item: item.relative_to(package_root).as_posix()):
        digest = hashlib.sha256(file_path.read_bytes()).hexdigest()
        relative_path = file_path.relative_to(package_root).as_posix()
        lines.append(f"{digest}  {relative_path}")

    write_text_file(path, "\n".join(lines))


def create_zip_archive(package_root: Path, zip_path: Path) -> None:
    create_directory(zip_path.parent)
    with zipfile.ZipFile(zip_path, mode="w", compression=zipfile.ZIP_DEFLATED) as archive:
        add_path_to_zip(archive, package_root.parent, package_root)


def add_path_to_zip(archive: zipfile.ZipFile, package_root: Path, path: Path) -> None:
    relative_path = path.relative_to(package_root).as_posix()
    if path.is_dir():
        directory_name = relative_path.rstrip("/") + "/"
        info = zipfile.ZipInfo(directory_name)
        info.external_attr = 0o40755 << 16
        archive.writestr(info, b"")
        for child in sorted(path.iterdir(), key=lambda item: item.name.lower()):
            add_path_to_zip(archive, package_root, child)
        return

    archive.write(path, arcname=relative_path)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:  # noqa: BLE001 - packaging entry point should report clear failures.
        print(f"pack failed: {exc}", file=sys.stderr)
        raise SystemExit(1)