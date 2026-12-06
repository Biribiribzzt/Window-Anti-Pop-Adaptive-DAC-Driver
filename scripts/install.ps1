[CmdletBinding()]
param(
    [string]$InstallDir = (Join-Path $env:LOCALAPPDATA "Programs\AntiPopDac"),
    [switch]$NoStartMenu,
    [switch]$NoAutoStart,
    [switch]$LaunchConfigurator
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $repoRoot "build"

$requiredBins = @(
    "antipop_dac_configurator.exe",
    "antipop_dac_tray.exe",
    "antipop_dac_cli.exe"
)

foreach ($bin in $requiredBins) {
    $p = Join-Path $buildDir $bin
    if (-not (Test-Path $p)) {
        Write-Host "[install] Building missing binaries via build.ps1 ..."
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repoRoot "build.ps1")
        if ($LASTEXITCODE -ne 0) {
            throw "build.ps1 failed with exit code $LASTEXITCODE"
        }
        break
    }
}

foreach ($proc in @("antipop_dac_tray", "echoa_uac2_tray", "antipop_dac_configurator")) {
    $running = Get-Process -Name $proc -ErrorAction SilentlyContinue
    if ($running) {
        Write-Host "[install] Stopping running $proc ..."
        $running | Stop-Process -Force
        Start-Sleep -Milliseconds 300
    }
}

Write-Host "[install] Installing to: $InstallDir"
New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null

foreach ($bin in $requiredBins) {
    Copy-Item (Join-Path $buildDir $bin) (Join-Path $InstallDir $bin) -Force
}

$optWdi = Join-Path $buildDir "wdi-simple.exe"
if (Test-Path $optWdi) {
    Copy-Item $optWdi (Join-Path $InstallDir "wdi-simple.exe") -Force
}

Copy-Item (Join-Path $repoRoot "README.md") (Join-Path $InstallDir "README.md") -Force
Copy-Item (Join-Path $repoRoot "LICENSE") (Join-Path $InstallDir "LICENSE") -Force
Copy-Item (Join-Path $PSScriptRoot "uninstall.ps1") (Join-Path $InstallDir "uninstall.ps1") -Force

if (-not $NoStartMenu) {
    $startMenuDir = Join-Path $env:APPDATA "Microsoft\Windows\Start Menu\Programs\Window Anti-Pop Adaptive DAC"
    New-Item -ItemType Directory -Force -Path $startMenuDir | Out-Null

    $wsh = New-Object -ComObject WScript.Shell

    $sc1 = $wsh.CreateShortcut((Join-Path $startMenuDir "Anti-Pop DAC Configurator.lnk"))
    $sc1.TargetPath = Join-Path $InstallDir "antipop_dac_configurator.exe"
    $sc1.WorkingDirectory = $InstallDir
    $sc1.Save()

    $sc2 = $wsh.CreateShortcut((Join-Path $startMenuDir "Anti-Pop DAC Tray.lnk"))
    $sc2.TargetPath = Join-Path $InstallDir "antipop_dac_tray.exe"
    $sc2.WorkingDirectory = $InstallDir
    $sc2.Save()

    $sc3 = $wsh.CreateShortcut((Join-Path $startMenuDir "Uninstall Anti-Pop Adaptive DAC.lnk"))
    $sc3.TargetPath = "powershell.exe"
    $sc3.Arguments = "-NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $InstallDir 'uninstall.ps1')`""
    $sc3.WorkingDirectory = $InstallDir
    $sc3.Save()

    Write-Host "[install] Created Start Menu shortcuts."
}

$runRegPath = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
if (-not $NoAutoStart) {
    if (-not (Test-Path $runRegPath)) { New-Item -Path $runRegPath -Force | Out-Null }
    $trayCmd = "`"$(Join-Path $InstallDir 'antipop_dac_tray.exe')`""
    Set-ItemProperty -Path $runRegPath -Name "AntiPopDacTray" -Value $trayCmd -Type String
    Remove-ItemProperty -Path $runRegPath -Name "EchoAUac2Tray" -ErrorAction SilentlyContinue
    Write-Host "[install] Registered AntiPopDacTray startup entry."
}

$uninstRegPath = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\AntiPopDac"
New-Item -Path $uninstRegPath -Force | Out-Null
Set-ItemProperty -Path $uninstRegPath -Name "DisplayName" -Value "Window Anti-Pop Adaptive DAC" -Type String
Set-ItemProperty -Path $uninstRegPath -Name "DisplayVersion" -Value "1.0.0" -Type String
Set-ItemProperty -Path $uninstRegPath -Name "Publisher" -Value "Biribiribzzt" -Type String
Set-ItemProperty -Path $uninstRegPath -Name "InstallLocation" -Value $InstallDir -Type String
Set-ItemProperty -Path $uninstRegPath -Name "DisplayIcon" -Value (Join-Path $InstallDir "antipop_dac_configurator.exe") -Type String
Set-ItemProperty -Path $uninstRegPath -Name "UninstallString" -Value "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $InstallDir 'uninstall.ps1')`"" -Type String
Set-ItemProperty -Path $uninstRegPath -Name "NoModify" -Value 1 -Type DWord
Set-ItemProperty -Path $uninstRegPath -Name "NoRepair" -Value 1 -Type DWord

Write-Host "[install] Installation complete!"

if ($LaunchConfigurator) {
    Start-Process -FilePath (Join-Path $InstallDir "antipop_dac_configurator.exe")
}
