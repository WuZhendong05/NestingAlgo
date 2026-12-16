[CmdletBinding()]
param(
    [string]$SourceRoot,
    [string]$BuildDir,
    [string]$OutputDir,
    [string]$Version = "1.0.0",
    [string]$Config = "Release",
    [string]$Formats,
    [switch]$SkipConfigure,
    [switch]$SkipBuild,
    [switch]$ExcludeTests,
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'

$scriptRoot = $PSScriptRoot
$repoRoot = (Resolve-Path (Join-Path $scriptRoot "..")).Path
$pythonExe = Join-Path $repoRoot ".venv\Scripts\python.exe"
if (-not (Test-Path $pythonExe)) {
    $pythonExe = "python"
}

$packScript = Join-Path $scriptRoot "pack_installers.py"
if (-not (Test-Path $packScript)) {
    throw "pack_installers.py not found: $packScript"
}

$arguments = @($packScript, "--version", $Version, "--config", $Config)

if ($SourceRoot) {
    $arguments += @("--source-root", $SourceRoot)
}
if ($BuildDir) {
    $arguments += @("--build-dir", $BuildDir)
}
if ($OutputDir) {
    $arguments += @("--output-dir", $OutputDir)
}
if ($Formats) {
    $arguments += @("--formats", $Formats)
}
if ($SkipConfigure.IsPresent) {
    $arguments += "--skip-configure"
}
if ($SkipBuild.IsPresent) {
    $arguments += "--skip-build"
}
if ($ExcludeTests.IsPresent) {
    $arguments += "--exclude-tests"
}
if ($Clean.IsPresent) {
    $arguments += "--clean"
}

& $pythonExe @arguments
exit $LASTEXITCODE