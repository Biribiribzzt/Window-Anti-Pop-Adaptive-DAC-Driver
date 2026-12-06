[CmdletBinding()]
param(
    [switch]$DryRun,
    [switch]$StopRunning
)

$ErrorActionPreference = "Stop"

$runRegPath = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
$valueName = "EchoAUac2Tray"

Write-Host "============================================================"
Write-Host " Moondrop Echo-A Tray - Remove Start with Windows"
Write-Host "============================================================"
Write-Host "Registry   : $runRegPath"
Write-Host "Value Name : $valueName"
Write-Host ""

$existing = $null
if (Test-Path $runRegPath) {
    $props = Get-ItemProperty -Path $runRegPath -Name $valueName -ErrorAction SilentlyContinue
    if ($props) {
        $existing = $props.$valueName
    }
}

if (-not $existing) {
    Write-Host "[ok] $valueName is not registered in startup."
} else {
    Write-Host "[info] Found startup entry: $existing"
    if ($DryRun) {
        Write-Host "[dry-run] Would remove $valueName from $runRegPath"
    } else {
        Remove-ItemProperty -Path $runRegPath -Name $valueName -ErrorAction Stop
        Write-Host "[ok] Removed $valueName from $runRegPath"
    }
}

if ($StopRunning) {
    $procs = Get-Process -Name "echoa_uac2_tray" -ErrorAction SilentlyContinue
    if ($procs) {
        if ($DryRun) {
            Write-Host "[dry-run] Would stop $($procs.Count) running echoa_uac2_tray process(es)."
        } else {
            $procs | Stop-Process -Force
            Write-Host "[ok] Stopped running echoa_uac2_tray process(es)."
        }
    } else {
        Write-Host "[info] No running echoa_uac2_tray process found."
    }
}
