[CmdletBinding()]
param(
    [string]$VendorId = "",
    [string]$ProductId = ""
)

$ErrorActionPreference = "Continue"

$repoRoot = Split-Path -Parent $PSScriptRoot
$cliExe = Join-Path $repoRoot "build\antipop_dac_cli.exe"

Write-Host "============================================================"
Write-Host " Window Anti-Pop Adaptive DAC - USB & Cable Setup Check"
Write-Host "============================================================"
Write-Host ""

if (Test-Path $cliExe) {
    if ($VendorId -and $ProductId) {
        $vidNorm = ($VendorId -replace '^0[xX]', '').ToUpper()
        $pidNorm = ($ProductId -replace '^0[xX]', '').ToUpper()
        & $cliExe --inspect --vid $vidNorm --pid $pidNorm
    } else {
        & $cliExe --list-dacs
        Write-Host ""
        & $cliExe --inspect
    }
    exit $LASTEXITCODE
}

Write-Host "[info] CLI binary not built yet; falling back to Windows PnP scan."
Write-Host "       Build or launch antipop_dac_configurator.exe for full one-click GUI setup."
Write-Host ""

if ($VendorId -and $ProductId) {
    $vidNorm = ($VendorId -replace '^0[xX]', '').ToUpper()
    $pidNorm = ($ProductId -replace '^0[xX]', '').ToUpper()
    $hwMatch = "VID_$vidNorm&PID_$pidNorm"
    $devs = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like "*$hwMatch*" }
} else {
    $devs = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
        $_.InstanceId -like "USB\VID_*" -and ($_.Service -ieq "usbaudio2" -or $_.Service -ieq "libusbK" -or $_.Service -ieq "WinUSB")
    }
}

if (-not $devs) {
    Write-Host "[USB] No matching USB audio / libusbK / WinUSB devices found."
} else {
    foreach ($d in $devs) {
        Write-Host "  Name     : $($d.FriendlyName)"
        Write-Host "  Instance : $($d.InstanceId)"
        Write-Host "  Service  : $($d.Service)"
        Write-Host ""
    }
}
