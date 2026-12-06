[CmdletBinding()]
param(
    [string]$InstallDir = (Join-Path $env:LOCALAPPDATA "Programs\AntiPopDac"),
    [switch]$RemoveConfig
)

$ErrorActionPreference = "Continue"

foreach ($proc in @("antipop_dac_tray", "echoa_uac2_tray", "antipop_dac_configurator")) {
    $running = Get-Process -Name $proc -ErrorAction SilentlyContinue
    if ($running) {
        Write-Host "[uninstall] Stopping $proc ..."
        $running | Stop-Process -Force
        Start-Sleep -Milliseconds 300
    }
}

$runRegPath = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
Remove-ItemProperty -Path $runRegPath -Name "AntiPopDacTray" -ErrorAction SilentlyContinue
Remove-ItemProperty -Path $runRegPath -Name "EchoAUac2Tray" -ErrorAction SilentlyContinue

$startMenuDir = Join-Path $env:APPDATA "Microsoft\Windows\Start Menu\Programs\Window Anti-Pop Adaptive DAC"
if (Test-Path $startMenuDir) {
    Remove-Item -Recurse -Force $startMenuDir
    Write-Host "[uninstall] Removed Start Menu shortcuts."
}

$uninstRegPath = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\AntiPopDac"
if (Test-Path $uninstRegPath) {
    Remove-Item -Recurse -Force $uninstRegPath
}

if (Test-Path $InstallDir) {
    Remove-Item -Recurse -Force $InstallDir -ErrorAction SilentlyContinue
    Write-Host "[uninstall] Removed $InstallDir"
}

if ($RemoveConfig) {
    $cfgDir = Join-Path $env:LOCALAPPDATA "AntiPopDac"
    if (Test-Path $cfgDir) {
        Remove-Item -Recurse -Force $cfgDir
        Write-Host "[uninstall] Removed config/log folder $cfgDir"
    }
}

Write-Host "[uninstall] Note: Any DAC still bound to libusbK can be restored to stock usbaudio2.sys"
Write-Host "            via Device Manager or scripts\rollback_usbaudio2.ps1 -Apply."
