[CmdletBinding()]
param(
    [string]$InstallRoot,
    [string]$ServiceName = "NestingAlgoDaemon",
    [string]$DisplayName = "NestingAlgo Daemon",
    [string]$Description = "NestingAlgo http_server daemon service",
    [int]$HttpServerPort = 8080,
    [switch]$StartService
)

$ErrorActionPreference = 'Stop'

function Test-IsAdministrator {
    $currentIdentity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($currentIdentity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Ensure-Directory {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    if (-not (Test-Path $Path)) {
        New-Item -ItemType Directory -Force -Path $Path | Out-Null
    }
}

function Ensure-DaemonConfig {
    param(
        [Parameter(Mandatory = $true)]
        [string]$InstallRoot,
        [Parameter(Mandatory = $true)]
        [string]$ConfigPath,
        [Parameter(Mandatory = $true)]
        [string]$ServiceName,
        [Parameter(Mandatory = $true)]
        [int]$HttpServerPort
    )

    if (Test-Path $ConfigPath) {
        return
    }

    $binDir = Join-Path $InstallRoot "bin"
    $daemonDir = Join-Path $InstallRoot "daemon"
    $httpServerExe = Join-Path $binDir "http_server.exe"

    $payload = [ordered]@{
        serviceName = $ServiceName
        checkIntervalSeconds = 3
        restartLogRetainCount = 30
        httpServer = [ordered]@{
            executable = $httpServerExe
            workingDirectory = $binDir
            arguments = @([string]$HttpServerPort)
            processName = "http_server.exe"
        }
        daemonDirectory = $daemonDir
    }

    $json = $payload | ConvertTo-Json -Depth 6
    Set-Content -Path $ConfigPath -Value $json -Encoding UTF8
}

if (-not (Test-IsAdministrator)) {
    throw "Administrator privileges are required to install a Windows service."
}

$scriptRoot = $PSScriptRoot
if (-not $InstallRoot) {
    $InstallRoot = (Resolve-Path (Join-Path $scriptRoot "..")).Path
} else {
    $InstallRoot = (Resolve-Path $InstallRoot).Path
}

$daemonExe = Join-Path $InstallRoot "bin\nesting_daemon.exe"
$daemonConfig = Join-Path $InstallRoot "daemon\daemon.json"

Ensure-Directory -Path (Join-Path $InstallRoot "daemon")
Ensure-Directory -Path (Join-Path $InstallRoot "logs")
Ensure-Directory -Path (Join-Path $InstallRoot "cache")
Ensure-Directory -Path (Join-Path $InstallRoot "cache\contour")
Ensure-Directory -Path (Join-Path $InstallRoot "cache\dxf")
Ensure-DaemonConfig -InstallRoot $InstallRoot -ConfigPath $daemonConfig -ServiceName $ServiceName -HttpServerPort $HttpServerPort

if (-not (Test-Path $daemonExe)) {
    throw "Daemon executable not found: $daemonExe"
}

$existingService = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
if ($null -ne $existingService) {
    if ($existingService.Status -ne 'Stopped') {
        Stop-Service -Name $ServiceName -Force
        $existingService.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(30))
    }

    $deleteResult = & sc.exe delete $ServiceName
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to delete existing service '${ServiceName}': $deleteResult"
    }

    Start-Sleep -Milliseconds 500
}

$binaryPath = '"{0}" --service --config "{1}"' -f $daemonExe, $daemonConfig

New-Service -Name $ServiceName -BinaryPathName $binaryPath -DisplayName $DisplayName -StartupType Automatic -Description $Description | Out-Null

$descriptionResult = & sc.exe description $ServiceName $Description
if ($LASTEXITCODE -ne 0) {
    throw "Failed to set service description for ${ServiceName}: $descriptionResult"
}

Write-Host "Installed service '$ServiceName'"
Write-Host "  InstallRoot : $InstallRoot"
Write-Host "  Executable  : $daemonExe"
Write-Host "  Config      : $daemonConfig"

if ($StartService.IsPresent) {
    Start-Service -Name $ServiceName
    Write-Host "Started service '$ServiceName'"
}
