[CmdletBinding()]
param(
    [string]$SourceRoot,
    [string]$BuildDir,
    [string]$OutputDir,
    [string]$Version = "1.0.0",
    [string]$Config,
    [switch]$Force,
    [switch]$NoZip,
    [switch]$IncludeResultEditor,
    [switch]$ExcludeResultEditor,
    [string]$TestSummary = "not executed by pack.ps1; see external validation logs"
)

$ErrorActionPreference = 'Stop'

if ($IncludeResultEditor.IsPresent -and $ExcludeResultEditor.IsPresent) {
    throw "Choose either -IncludeResultEditor or -ExcludeResultEditor, not both."
}

$scriptRoot = $PSScriptRoot
$repoRoot = (Resolve-Path (Join-Path $scriptRoot "..")).Path
$pythonExe = Join-Path $repoRoot ".venv\Scripts\python.exe"
if (-not (Test-Path $pythonExe)) {
    $pythonExe = "python"
}

$packScript = Join-Path $scriptRoot "pack.py"
if (-not (Test-Path $packScript)) {
    throw "pack.py not found: $packScript"
}

$arguments = @($packScript)

if ($SourceRoot) {
    $arguments += @("--source-root", $SourceRoot)
}
if ($BuildDir) {
    $arguments += @("--build-dir", $BuildDir)
}
if ($OutputDir) {
    $arguments += @("--output-dir", $OutputDir)
}

$arguments += @("--version", $Version)

if ($Config) {
    $arguments += @("--config", $Config)
}
if ($Force.IsPresent) {
    $arguments += "--force"
}
if ($NoZip.IsPresent) {
    $arguments += "--no-zip"
}
if ($ExcludeResultEditor.IsPresent) {
    $arguments += "--exclude-result-editor"
}
if ($IncludeResultEditor.IsPresent) {
    $arguments += "--include-result-editor"
}

$arguments += @("--test-summary", $TestSummary)

& $pythonExe @arguments
exit $LASTEXITCODE
