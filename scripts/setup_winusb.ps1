[CmdletBinding()]
param(
    [string]$VendorId = "3302",
    [string]$ProductId = "12C5"
)

$ErrorActionPreference = "Continue"

$vidNorm = ($VendorId -replace '^0[xX]', '').ToUpper()
$pidNorm = ($ProductId -replace '^0[xX]', '').ToUpper()
$hwMatch = "VID_$vidNorm&PID_$pidNorm"
$mi00Match = "$hwMatch&MI_00"

Write-Host "============================================================"
Write-Host " Moondrop Echo-A Driver Setup Check (Vanguard-Safe Path A)"
Write-Host " Target Interface: $mi00Match ONLY (Preferred: libusbK)"
Write-Host "============================================================"
Write-Host ""

$pnpDevices = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
    $_.InstanceId -like "*$hwMatch*"
}

if (-not $pnpDevices) {
    Write-Host "[USB] No present PnP device matching $hwMatch found."
    Write-Host "      Plug in your Moondrop Echo-A and re-run this script."
} else {
    Write-Host "[USB] Detected PnP nodes for ${hwMatch}:"
    foreach ($dev in $pnpDevices) {
        $svc = $null
        $drvVer = $null
        $drvProv = $null
        try {
            $svcProp = Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName "DEVPKEY_Device_Service" -ErrorAction SilentlyContinue
            if ($svcProp) { $svc = $svcProp.Data }
            $verProp = Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName "DEVPKEY_Device_DriverVersion" -ErrorAction SilentlyContinue
            if ($verProp) { $drvVer = $verProp.Data }
            $provProp = Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName "DEVPKEY_Device_DriverProvider" -ErrorAction SilentlyContinue
            if ($provProp) { $drvProv = $provProp.Data }
        } catch {
            # Ignore property lookup errors on restricted nodes
        }

        $roleTag = "[OTHER]"
        if ($dev.InstanceId -like "*$mi00Match*") {
            $roleTag = "[TARGET MI_00 - UAC2 Audio]"
        } elseif ($dev.InstanceId -match "MI_0[1-9]") {
            $roleTag = "[KEEP INTACT - HID/Aux]"
        } elseif ($dev.InstanceId -notmatch "MI_") {
            $roleTag = "[KEEP INTACT - USB Composite Parent]"
        }

        Write-Host "  $roleTag"
        Write-Host "    Name     : $($dev.FriendlyName)"
        Write-Host "    Instance : $($dev.InstanceId)"
        Write-Host "    Status   : $($dev.Status)"
        Write-Host "    Service  : $svc  (Provider: $drvProv, Version: $drvVer)"
    }
}

Write-Host ""
$mi00Dev = $pnpDevices | Where-Object { $_.InstanceId -like "*$mi00Match*" } | Select-Object -First 1
$mi00Service = ""
if ($mi00Dev) {
    $p = Get-PnpDeviceProperty -InstanceId $mi00Dev.InstanceId -KeyName "DEVPKEY_Device_Service" -ErrorAction SilentlyContinue
    if ($p -and $p.Data) { $mi00Service = [string]$p.Data }
}

$showZadigGuide = $false
if ($mi00Service -ieq "libusbK") {
    Write-Host "[READY] $mi00Match is bound to libusbK (preferred WHQL backend for Moondrop Echo-A)."
} elseif ($mi00Service -ieq "WinUSB") {
    Write-Host "[WARN - Switch to libusbK in Zadig for exact 48 kHz microframe pacing]"
    Write-Host "        $mi00Match is currently bound to WinUSB."
    Write-Host "        Echo-A's live descriptors are Adaptive with wMaxPacketSize sized for 384 kHz (248/372/496 B)."
    Write-Host "        WinUSB ISO transfers require full MaxBytesPerInterval pacing, whereas libusbK allows exact"
    Write-Host "        48 kHz per-microframe packet sizing (48 B / 36 B per 125 us microframe)."
    $showZadigGuide = $true
} else {
    Write-Host "[ACTION REQUIRED] Bind libusbK (v3.1.0.0) to $mi00Match ONLY using Zadig:"
    $showZadigGuide = $true
}

if ($showZadigGuide) {
    Write-Host ""
    Write-Host "Zadig Setup Instructions (WHQL-signed, Secure Boot & Riot Vanguard safe):"
    Write-Host "  1. Download/open Zadig (https://zadig.akeo.ie/)."
    Write-Host "  2. Menu -> Options -> check 'List All Devices'."
    Write-Host "  3. Select ONLY: $vidNorm $pidNorm (Interface 0 / MI_00)."
    Write-Host "     CRITICAL: Do NOT select the Composite Parent (no MI_xx) or MI_02 / MI_03 (HID)!"
    Write-Host "     Leaving MI_02 / MI_03 on stock HID drivers keeps button/Vanguard compatibility intact."
    Write-Host "  4. Select Target Driver: libusbK (v3.1.0.0)."
    Write-Host "  5. Click 'Replace Driver'."
}

Write-Host ""
Write-Host "------------------------------------------------------------"
Write-Host " VB-Audio Virtual Cable Check"
Write-Host "------------------------------------------------------------"

$vbSysDrv = Get-CimInstance Win32_SystemDriver -Filter "Name='VBAudioVACMME'" -ErrorAction SilentlyContinue
$vbMediaDev = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object {
    ($_.Class -eq "MEDIA") -and ($_.FriendlyName -like "*VB-Audio Virtual Cable*" -or $_.Service -eq "VBAudioVACMME")
}

$vbRegEndpoints = @()
foreach ($flow in @("Render", "Capture")) {
    $regRoot = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\$flow"
    if (Test-Path $regRoot) {
        Get-ChildItem $regRoot -ErrorAction SilentlyContinue | ForEach-Object {
            $itemProps = Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue
            $devState = if ($itemProps) { $itemProps.DeviceState } else { $null }
            $epProps = Get-ItemProperty "$($_.PSPath)\Properties" -ErrorAction SilentlyContinue
            $devDesc = if ($epProps) { [string]$epProps."{a45c254e-df1c-4efd-8020-67d146a850e0},2" } else { "" }
            $adapterName = if ($epProps) { [string]$epProps."{b3f8fa53-0004-438e-9003-51a46e139bfc},6" } else { "" }
            if ($devDesc -like "*CABLE*" -or $adapterName -like "*VB-Audio*") {
                $vbRegEndpoints += [PSCustomObject]@{
                    Flow    = $flow
                    Name    = $devDesc
                    Adapter = $adapterName
                    State   = $devState
                }
            }
        }
    }
}

$vbPnpEndpoints = Get-PnpDevice -Class AudioEndpoint -ErrorAction SilentlyContinue | Where-Object {
    $_.FriendlyName -like "*CABLE*" -or $_.FriendlyName -like "*VB-Audio*"
}

$driverInstalled = ($null -ne $vbSysDrv) -or ($null -ne $vbMediaDev) -or ($vbRegEndpoints.Count -gt 0) -or ($null -ne $vbPnpEndpoints)

if (-not $driverInstalled) {
    Write-Host "[MISSING] VB-Audio Virtual Cable (VBAudioVACMME) was not detected."
    Write-Host "  1. Install VB-Audio Virtual Cable (https://vb-audio.com/Cable/)."
    Write-Host "  2. Reboot if prompted, then set 'CABLE Input (VB-Audio Virtual Cable)'"
    Write-Host "     as your Windows Default Playback Device (48000 Hz, 24-bit, 2ch)."
} else {
    $hasActiveInput = $false
    $hasActiveOutput = $false

    if ($vbRegEndpoints.Count -gt 0) {
        foreach ($ep in $vbRegEndpoints) {
            $stateText = switch ($ep.State) {
                1 { "Active" }
                2 { "Disabled" }
                4 { "NotPresent" }
                8 { "Unplugged" }
                default { "State=$($ep.State)" }
            }
            Write-Host "  [$($ep.Flow)] $($ep.Name) ($($ep.Adapter)) -> $stateText"
            if ($ep.Flow -eq "Render" -and $ep.Name -like "*CABLE Input*" -and $ep.State -eq 1) {
                $hasActiveInput = $true
            }
            if ($ep.Flow -eq "Capture" -and $ep.Name -like "*CABLE Output*" -and $ep.State -eq 1) {
                $hasActiveOutput = $true
            }
        }
    } elseif ($vbPnpEndpoints) {
        foreach ($ep in $vbPnpEndpoints) {
            Write-Host "  - $($ep.FriendlyName) (Status=$($ep.Status), Present=$($ep.Present))"
            if ($ep.FriendlyName -like "*CABLE Input*" -or $ep.FriendlyName -like "*Speakers (VB-Audio*") {
                if ($ep.Status -eq "OK") { $hasActiveInput = $true }
            }
            if ($ep.FriendlyName -like "*CABLE Output*" -and $ep.Status -eq "OK") {
                $hasActiveOutput = $true
            }
        }
    }

    if ($hasActiveInput -and $hasActiveOutput) {
        Write-Host "[READY] VB-Audio Virtual Cable (VBAudioVACMME) is installed and CABLE Input / CABLE Output are active."
    } else {
        Write-Host ""
        Write-Host "[WARN - DISABLED] VB-Audio Virtual Cable (VBAudioVACMME) is ALREADY installed, but"
        Write-Host "                  CABLE Input and/or CABLE Output endpoints are disabled or inactive."
        Write-Host "                  Do NOT reinstall VB-Cable! Enable them in Windows Sound settings:"
        Write-Host "  1. Open Sound Control Panel: Win+R -> mmsys.cpl"
        Write-Host "  2. Playback tab: right-click empty area -> check 'Show Disabled Devices'."
        Write-Host "     Right-click 'CABLE Input' -> Enable (and Set as Default Device)."
        Write-Host "  3. Recording tab: right-click empty area -> check 'Show Disabled Devices'."
        Write-Host "     Right-click 'CABLE Output' -> Enable."
    }
}

Write-Host ""
Write-Host "Next steps after libusbK + VB-Cable are ready:"
Write-Host "  1. .\build\echoa_uac2.exe --inspect"
Write-Host "  2. .\build\echoa_uac2.exe --test-tone --rate 48000 --buffer-ms 16 --gain-db -12"
Write-Host "  3. .\build\echoa_uac2.exe --run --input `"CABLE Output`" --rate 48000 --buffer-ms 16"
