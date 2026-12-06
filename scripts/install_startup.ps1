[CmdletBinding()]
param(
    [switch]$DryRun,
    [switch]$LaunchNow
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$trayExe = Join-Path $repoRoot "build\antipop_dac_tray.exe"
$runRegPath = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
$valueName = "AntiPopDacTray"
$legacyValueName = "EchoAUac2Tray"

if (-not (Test-Path $trayExe)) {
    Write-Error "Tray binary not found at: $trayExe`nBuild it first with: powershell -ExecutionPolicy Bypass -File .\build.ps1 -TrayOnly"
    exit 1
}

$resolvedExe = (Resolve-Path $trayExe).Path
$quotedCmd = "`"$resolvedExe`""

Write-Host "============================================================"
Write-Host " Anti-Pop Adaptive DAC Tray - Install Start with Windows"
Write-Host "============================================================"
Write-Host "Target EXE : $resolvedExe"
Write-Host "Registry   : $runRegPath"
Write-Host "Value Name : $valueName"
Write-Host "Value Data : $quotedCmd"
Write-Host ""

$existing = $null
if (Test-Path $runRegPath) {
    $props = Get-ItemProperty -Path $runRegPath -Name $valueName -ErrorAction SilentlyContinue
    if ($props) {
        $existing = $props.$valueName
    }
}

if ($existing) {
    Write-Host "[info] Existing startup entry: $existing"
} else {
    Write-Host "[info] No existing $valueName startup entry."
}

if ($DryRun) {
    Write-Host "[dry-run] Would write $valueName = $quotedCmd under $runRegPath"
    Write-Host "[dry-run] Would remove legacy $legacyValueName entry if present"
    if ($LaunchNow) {
        Write-Host "[dry-run] Would stop running tray instances and launch $resolvedExe"
    }
    exit 0
}

if (-not (Test-Path $runRegPath)) {
    New-Item -Path $runRegPath -Force | Out-Null
}

Set-ItemProperty -Path $runRegPath -Name $valueName -Value $quotedCmd -Type String
Remove-ItemProperty -Path $runRegPath -Name $legacyValueName -ErrorAction SilentlyContinue
$verify = (Get-ItemProperty -Path $runRegPath -Name $valueName).$valueName
Write-Host "[ok] Startup entry installed: $valueName = $verify"

if ($LaunchNow) {
    foreach ($procName in @("echoa_uac2_tray", "antipop_dac_tray")) {
        $running = Get-Process -Name $procName -ErrorAction SilentlyContinue
        if ($running) {
            Write-Host "[launch] Stopping existing $procName ..."
            $running | Stop-Process -Force
            Start-Sleep -Milliseconds 300
        }
    }
    Write-Host "[launch] Starting $resolvedExe ..."
    Start-Process -FilePath $resolvedExe
}
