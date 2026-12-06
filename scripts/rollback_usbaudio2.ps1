[CmdletBinding()]
param(
    [string]$VendorId = "",
    [string]$ProductId = "",
    [string]$Interface = "",
    [switch]$Apply
)

$ErrorActionPreference = "Continue"

Write-Host "============================================================"
Write-Host " Rollback Custom libusbK/WinUSB Binding to Stock usbaudio2.sys"
Write-Host "============================================================"
Write-Host ""

$pnpDevices = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
    $_.InstanceId -like "USB\VID_*"
}

if ($VendorId -and $ProductId) {
    $vidNorm = ($VendorId -replace '^0[xX]', '').ToUpper()
    $pidNorm = ($ProductId -replace '^0[xX]', '').ToUpper()
    $pattern = "VID_$vidNorm&PID_$pidNorm"
    $pnpDevices = $pnpDevices | Where-Object { $_.InstanceId -like "*$pattern*" }
    if ($Interface) {
        $miNorm = $Interface.ToUpper()
        if ($miNorm -notmatch '^MI_') { $miNorm = "MI_" + $miNorm.PadLeft(2, '0') }
        $pnpDevices = $pnpDevices | Where-Object { $_.InstanceId -like "*&$miNorm*" }
    }
} else {
    $pnpDevices = $pnpDevices | Where-Object { $_.Service -ieq "libusbK" -or $_.Service -ieq "WinUSB" }
}

if (-not $pnpDevices) {
    Write-Host "[USB] No custom libusbK/WinUSB USB audio interfaces found to roll back."
    exit 0
}

foreach ($dev in $pnpDevices) {
    $svc = [string]$dev.Service
    $infName = ""
    $infProp = Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName "DEVPKEY_Device_DriverInfPath" -ErrorAction SilentlyContinue
    if ($infProp -and $infProp.Data) { $infName = [string]$infProp.Data }

    Write-Host "Device   : $($dev.FriendlyName)"
    Write-Host "Instance : $($dev.InstanceId)"
    Write-Host "Service  : $svc"
    Write-Host "INF Path : $infName"
    Write-Host ""

    if ($svc -ieq "usbaudio2") {
        Write-Host "[OK] Already bound to stock usbaudio2.sys."
        continue
    }

    if (-not $Apply) {
        Write-Host "[INFO] Dry-run mode (pass -Apply as Administrator, or use 'Restore Stock usbaudio2' in Anti-Pop DAC Configurator)."
        if ($infName -and $infName -like "oem*.inf") {
            Write-Host "  pnputil /delete-driver $infName /uninstall /force"
        }
        Write-Host "  pnputil /remove-device `"$($dev.InstanceId)`""
        Write-Host "  pnputil /scan-devices"
        Write-Host ""
        continue
    }

    $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        Write-Error "Administrator privileges are required when using -Apply."
        exit 1
    }

    if ($infName -and $infName -like "oem*.inf") {
        Write-Host "[apply] Uninstalling custom driver package $infName ..."
        & pnputil /delete-driver $infName /uninstall /force
    }
    Write-Host "[apply] Removing device node $($dev.InstanceId) ..."
    & pnputil /remove-device "$($dev.InstanceId)"
    Write-Host "[apply] Triggering PnP rescan ..."
    & pnputil /scan-devices
}
