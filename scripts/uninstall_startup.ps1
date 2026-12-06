[CmdletBinding()]
param(
    [switch]$DryRun,
    [switch]$StopRunning
)

$ErrorActionPreference = "Stop"

$runRegPath = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
$valueNames = @("AntiPopDacTray", "EchoAUac2Tray")

Write-Host "============================================================"
Write-Host " Anti-Pop Adaptive DAC Tray - Remove Start with Windows"
Write-Host "============================================================"
Write-Host "Registry   : $runRegPath"
Write-Host ""

foreach ($val in $valueNames) {
    $existing = $null
    if (Test-Path $runRegPath) {
        $props = Get-ItemProperty -Path $runRegPath -Name $val -ErrorAction SilentlyContinue
        if ($props) {
            $existing = $props.$val
        }
    }

    if (-not $existing) {
        Write-Host "[ok] $val is not registered in startup."
    } else {
        Write-Host "[info] Found startup entry ($val): $existing"
        if ($DryRun) {
            Write-Host "[dry-run] Would remove $val from $runRegPath"
        } else {
            Remove-ItemProperty -Path $runRegPath -Name $val -ErrorAction Stop
            Write-Host "[ok] Removed $val from $runRegPath"
        }
    }
}

if ($StopRunning) {
    foreach ($procName in @("antipop_dac_tray", "echoa_uac2_tray")) {
        $procs = Get-Process -Name $procName -ErrorAction SilentlyContinue
        if ($procs) {
            if ($DryRun) {
                Write-Host "[dry-run] Would stop $($procs.Count) running $procName process(es)."
            } else {
                $procs | Stop-Process -Force
                Write-Host "[ok] Stopped running $procName process(es)."
            }
        }
    }
}
