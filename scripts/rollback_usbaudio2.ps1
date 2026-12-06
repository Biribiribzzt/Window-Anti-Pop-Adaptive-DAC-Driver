[CmdletBinding()]
param(
    [string]$VendorId = "3302",
    [string]$ProductId = "12C5",
    [switch]$Apply
)

$ErrorActionPreference = "Continue"

$vidNorm = ($VendorId -replace '^0[xX]', '').ToUpper()
$pidNorm = ($ProductId -replace '^0[xX]', '').ToUpper()
$mi00Match = "VID_$vidNorm&PID_$pidNorm&MI_00"

Write-Host "============================================================"
Write-Host " Moondrop Echo-A Rollback to Stock usbaudio2.sys"
Write-Host " Target Interface: $mi00Match (from libusbK or WinUSB)"
Write-Host "============================================================"
Write-Host ""

$mi00Devices = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
    $_.InstanceId -like "*$mi00Match*"
}

if (-not $mi00Devices) {
    Write-Host "[USB] No present device matching $mi00Match found."
    Write-Host "      Plug in your Moondrop Echo-A and re-run this script."
    exit 0
}

foreach ($dev in $mi00Devices) {
    $svc = ""
    $infName = ""
    $svcProp = Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName "DEVPKEY_Device_Service" -ErrorAction SilentlyContinue
    if ($svcProp -and $svcProp.Data) { $svc = [string]$svcProp.Data }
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
        Write-Host "[INFO] Dry-run mode (pass -Apply from an elevated PowerShell prompt to remove the $svc binding automatically)."
        Write-Host ""
        Write-Host "Manual rollback via Device Manager (works for both libusbK and WinUSB):"
        Write-Host "  1. Open Device Manager (devmgmt.msc)."
        Write-Host "  2. Expand 'libusbK USB Devices' or 'Universal Serial Bus devices' -> right-click Echo-A (MI_00)."
        Write-Host "  3. Click 'Uninstall device', check 'Attempt to remove the driver for this device', and confirm."
        Write-Host "  4. Unplug and replug the Echo-A (or click Action -> Scan for hardware changes)."
        Write-Host "  5. Windows will automatically re-bind inbox usbaudio2.sys."
        if ($infName -and $infName -like "oem*.inf") {
            Write-Host ""
            Write-Host "Equivalent elevated pnputil commands:"
            Write-Host "  pnputil /delete-driver $infName /uninstall /force"
            Write-Host "  pnputil /scan-devices"
        }
        continue
    }

    $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        Write-Error "Administrator privileges are required when using -Apply. Re-run PowerShell as Administrator."
        exit 1
    }

    if ($infName -and $infName -like "oem*.inf") {
        Write-Host "[apply] Uninstalling custom $svc driver package $infName ..."
        & pnputil /delete-driver $infName /uninstall /force
        if ($LASTEXITCODE -ne 0) {
            Write-Warning "pnputil /delete-driver exited with code $LASTEXITCODE; attempting device removal fallback."
        }
    }

    Write-Host "[apply] Removing device node $($dev.InstanceId) ..."
    & pnputil /remove-device "$($dev.InstanceId)"
    Write-Host "[apply] Triggering PnP rescan ..."
    & pnputil /scan-devices

    Start-Sleep -Seconds 2
    $refreshed = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
        $_.InstanceId -eq $dev.InstanceId
    }
    if ($refreshed) {
        $newSvcProp = Get-PnpDeviceProperty -InstanceId $refreshed.InstanceId -KeyName "DEVPKEY_Device_Service" -ErrorAction SilentlyContinue
        $newSvc = if ($newSvcProp) { [string]$newSvcProp.Data } else { "unknown" }
        Write-Host "[result] Current service for $($refreshed.InstanceId): $newSvc"
    } else {
        Write-Host "[result] Device rescan triggered. Unplug and replug Echo-A if it has not re-enumerated yet."
    }
}
