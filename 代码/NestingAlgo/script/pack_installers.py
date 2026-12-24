#!/usr/bin/env python3
"""Configure, build, and package NestingAlgo installers with CPack."""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path


WINDOWS_FORMATS = {
    "msi": "WIX",
    "exe": "NSIS",
}

LINUX_FORMATS = {
    "deb": "DEB",
}

PACKAGE_FILE_NAMES = {
    "NSIS": "NestingAlgo_{version}_win64.exe",
    "WIX": "NestingAlgo_{version}_win64.msi",
    "DEB": "nestingalgo_{version}_amd64.deb",
}

WINDOWS_TOOL_CANDIDATES = {
    "makensis": [
        Path(r"C:\Program Files (x86)\NSIS\makensis.exe"),
        Path(r"C:\Program Files\NSIS\makensis.exe"),
    ],
    "wix": [
        Path(r"C:\Program Files\WiX Toolset v7.0\bin\wix.exe"),
        Path(r"C:\Program Files\WiX Toolset v4\bin\wix.exe"),
    ],
    "candle": [
        Path(r"C:\Program Files (x86)\WiX Toolset v3.14\bin\candle.exe"),
        Path(r"C:\Program Files (x86)\WiX Toolset v3.11\bin\candle.exe"),
    ],
    "light": [
        Path(r"C:\Program Files (x86)\WiX Toolset v3.14\bin\light.exe"),
        Path(r"C:\Program Files (x86)\WiX Toolset v3.11\bin\light.exe"),
    ],
}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Build NestingAlgo installer packages using CPack.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--source-root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--build-dir", type=Path, default=None)
    parser.add_argument("--output-dir", type=Path, default=None)
    parser.add_argument("--version", default="1.0.0")
    parser.add_argument("--config", default="Release")
    parser.add_argument(
        "--formats",
        default=None,
        help="Comma-separated package formats: Windows supports msi,exe; Linux supports deb.",
    )
    parser.add_argument("--skip-configure", action="store_true")
    parser.add_argument("--skip-build", action="store_true")
    parser.add_argument("--exclude-tests", action="store_true")
    parser.add_argument("--clean", action="store_true")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    source_root = args.source_root.resolve()
    build_dir = (args.build_dir or (source_root / "build_installers")).resolve()
    output_dir = (args.output_dir or (source_root / "release_installers")).resolve()

    if not source_root.is_dir():
        raise FileNotFoundError(f"Source root not found: {source_root}")

    if args.clean and build_dir.exists():
        shutil.rmtree(build_dir)
    output_dir.mkdir(parents=True, exist_ok=True)

    if os.name == "nt":
        ensure_windows_tool_paths_visible()

    generator_map = WINDOWS_FORMATS if os.name == "nt" else LINUX_FORMATS
    requested_formats = parse_formats(args.formats, generator_map)
    generators = [generator_map[item] for item in requested_formats]
    ensure_required_tools(generators, source_root=source_root, skip_build=args.skip_build)

    if not args.skip_configure:
        configure_project(source_root, build_dir, args.version, generators, not args.exclude_tests, args.config)

    if not args.skip_build:
        build_targets(build_dir, args.config, include_tests=not args.exclude_tests)

    generated_files = []
    for generator in generators:
        generated_files.extend(run_cpack(build_dir, output_dir, args.config, generator, args.version))

    if not generated_files:
        print("No package files were produced.")
        return 1

    print("Generated packages:")
    for package_path in generated_files:
        print(f"  {package_path}")
    return 0


def parse_formats(raw_formats: str | None, generator_map: dict[str, str]) -> list[str]:
    if raw_formats:
        requested = [item.strip().lower() for item in raw_formats.split(",") if item.strip()]
    else:
        requested = list(generator_map.keys())

    unsupported = [item for item in requested if item not in generator_map]
    if unsupported:
        raise ValueError(f"Unsupported package formats: {', '.join(unsupported)}")
    return requested


def resolve_cargo_path() -> Path | None:
    discovered = shutil.which("cargo")
    if discovered:
        return Path(discovered)
    home_cargo = Path.home() / ".cargo" / "bin" / ("cargo.exe" if os.name == "nt" else "cargo")
    if home_cargo.is_file():
        return home_cargo
    return None


def ensure_required_tools(generators: list[str], *, source_root: Path, skip_build: bool) -> None:
    missing: list[str] = []
    for generator in generators:
        if generator == "NSIS" and resolve_tool_path("makensis") is None:
            missing.append("makensis")
        elif generator == "WIX":
            has_wix_v3 = resolve_tool_path("candle") is not None and resolve_tool_path("light") is not None
            has_wix_v4 = resolve_tool_path("wix") is not None
            if not has_wix_v3 and not has_wix_v4:
                missing.append("WiX (candle+light or wix)")
        elif generator == "DEB" and shutil.which("dpkg-deb") is None:
            missing.append("dpkg-deb")

    jagua_bin_name = "jagua_solver.exe" if os.name == "nt" else "jagua_solver"
    prebuilt_jagua = source_root / "src" / "jagua_solver" / "target" / "release" / jagua_bin_name
    if not skip_build and resolve_cargo_path() is None and not prebuilt_jagua.is_file():
        missing.append("cargo (Rust toolchain for jagua_solver)")

    if missing:
        raise RuntimeError("Missing packaging tools: " + ", ".join(sorted(set(missing))))


def ensure_windows_tool_paths_visible() -> None:
    extra_dirs: list[str] = []
    for tool_name in ("makensis", "wix", "candle", "light"):
        resolved = resolve_tool_path(tool_name)
        if resolved is not None:
            extra_dirs.append(str(resolved.parent))

    if not extra_dirs:
        return

    existing = os.environ.get("PATH", "")
    seen = {segment.lower() for segment in existing.split(os.pathsep) if segment}
    ordered_additions = []
    for directory in extra_dirs:
        key = directory.lower()
        if key not in seen:
            seen.add(key)
            ordered_additions.append(directory)

    if ordered_additions:
        os.environ["PATH"] = os.pathsep.join([*ordered_additions, existing]) if existing else os.pathsep.join(ordered_additions)


def resolve_tool_path(tool_name: str) -> Path | None:
    discovered = shutil.which(tool_name)
    if discovered:
        return Path(discovered)

    for candidate in WINDOWS_TOOL_CANDIDATES.get(tool_name, []):
        if candidate.is_file():
            return candidate

    return None


def configure_project(
    source_root: Path,
    build_dir: Path,
    version: str,
    generators: list[str],
    include_tests: bool,
    config: str = "Release",
) -> None:
    command = [
        "cmake",
        "-S",
        str(source_root),
        "-B",
        str(build_dir),
        f"-DCMAKE_BUILD_TYPE:STRING={config}",
        f"-DNESTINGALGO_ENABLE_PACKAGING=ON",
        f"-DNESTINGALGO_BUILD_TEST_BINARIES={'ON' if include_tests else 'OFF'}",
        f"-DNESTINGALGO_PACKAGE_VERSION:STRING={version}",
        f"-DCPACK_GENERATOR:STRING={';'.join(generators)}",
    ]
    run_command(command, cwd=source_root)


def build_targets(build_dir: Path, config: str, *, include_tests: bool) -> None:
    targets = ["http_server", "contour_worker", "nesting_worker", "projection_worker", "nesting_daemon"]
    if include_tests:
        targets.extend(
            [
                "test_http",
                "test_http_listener",
                "test_http_contour_nesting",
                "test_contour",
                "test_contour_cache_timeout",
                "test_contour_debug_runner",
                "test_nesting",
                "test_result_editor",
            ]
        )

    command = ["cmake", "--build", str(build_dir)]
    if os.name == "nt":
        command.extend(["--config", config])
    command.extend(["--target", *targets])
    run_command(command, cwd=build_dir)


def run_cpack(build_dir: Path, output_dir: Path, config: str, generator: str, version: str) -> list[Path]:
    before = snapshot_output_files(output_dir)
    command = [
        "cpack",
        "--config",
        str(build_dir / "CPackConfig.cmake"),
        "-G",
        generator,
        "-B",
        str(output_dir),
    ]
    command.extend(["-C", config])
    run_command(command, cwd=build_dir)
    after = snapshot_output_files(output_dir)

    expected_package = expected_package_path(output_dir, generator, version)
    if expected_package is not None and expected_package.is_file():
        return [expected_package.resolve()]

    changed_files = sorted(path for path, signature in after.items() if before.get(path) != signature)
    normalized_package = normalize_generated_package(changed_files, expected_package)
    if normalized_package is not None:
        return [normalized_package.resolve()]

    return changed_files


def snapshot_output_files(output_dir: Path) -> dict[Path, tuple[int, int]]:
    if not output_dir.exists():
        return {}

    output_files: dict[Path, tuple[int, int]] = {}
    for path in output_dir.iterdir():
        if not path.is_file():
            continue
        stat = path.stat()
        output_files[path.resolve()] = (stat.st_mtime_ns, stat.st_size)
    return output_files


def expected_package_path(output_dir: Path, generator: str, version: str) -> Path | None:
    package_name = PACKAGE_FILE_NAMES.get(generator)
    if package_name is None:
        return None
    return (output_dir / package_name.format(version=version)).resolve()


def normalize_generated_package(changed_files: list[Path], expected_package: Path | None) -> Path | None:
    if expected_package is None:
        return None

    candidates = [path for path in changed_files if path.suffix.lower() == expected_package.suffix.lower()]
    if len(candidates) != 1:
        return None

    candidate = candidates[0]
    if candidate == expected_package:
        return candidate

    if expected_package.exists():
        expected_package.unlink()
    candidate.replace(expected_package)
    return expected_package


def run_command(command: list[str], *, cwd: Path) -> None:
    print(" ".join(command))
    result = subprocess.run(command, cwd=cwd, check=False)
    if result.returncode != 0:
        raise RuntimeError(f"Command failed with exit code {result.returncode}: {' '.join(command)}")


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:  # noqa: BLE001
        print(f"pack installers failed: {exc}", file=sys.stderr)
        raise SystemExit(1)