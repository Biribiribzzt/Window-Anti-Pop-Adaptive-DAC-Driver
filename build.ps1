[CmdletBinding()]
param(
    [switch]$Test,
    [switch]$Clean,
    [switch]$TrayOnly,
    [string]$Compiler = "C:\Strawberry\c\bin\g++.exe"
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $Compiler)) {
    Write-Error "Compiler not found at: $Compiler"
    exit 1
}

Push-Location $PSScriptRoot
try {
    $buildDir = Join-Path $PSScriptRoot "build"

    if ($Clean -and (Test-Path $buildDir)) {
        Write-Host "[build] Cleaning $buildDir ..."
        Remove-Item -Recurse -Force $buildDir
    }

    if (-not (Test-Path $buildDir)) {
        New-Item -ItemType Directory -Force -Path $buildDir | Out-Null
    }

    $cxxFlags = @("-std=c++20", "-O2", "-Wall", "-Wextra", "-Iinclude")
    $commonLibs = @("-lwinusb", "-lsetupapi", "-lole32", "-lavrt", "-luuid")
    $trayLibs = @("-lshell32", "-luser32", "-lgdi32", "-ladvapi32")

    function Invoke-GxxBuild {
        param(
            [string]$TargetName,
            [string[]]$Sources,
            [string]$OutputExe,
            [string[]]$ExtraFlags = @(),
            [string[]]$ExtraLibs = @(),
            [switch]$AllowFileLock
        )
        Write-Host "[build] Compiling $TargetName -> $OutputExe"
        $argsList = @()
        $argsList += $cxxFlags
        $argsList += $ExtraFlags
        $argsList += $Sources
        $argsList += @("-o", $OutputExe)
        $argsList += $commonLibs
        $argsList += $ExtraLibs

        $prevPref = $ErrorActionPreference
        $ErrorActionPreference = "Continue"
        $outputLines = & $Compiler @argsList 2>&1
        $exitCode = $LASTEXITCODE
        $ErrorActionPreference = $prevPref

        foreach ($line in $outputLines) {
            Write-Host $line
        }

        if ($exitCode -ne 0) {
            $joined = ($outputLines | ForEach-Object { "$_" }) -join "`n"
            if ($AllowFileLock -and ($joined -match "Permission denied" -or $joined -match "cannot open output file")) {
                Write-Warning "[build] Could not overwrite $OutputExe because a running instance currently locks it. Continuing with remaining targets."
                return $false
            }
            throw "Compilation failed for $TargetName with exit code $exitCode"
        }
        return $true
    }

    $mainExe = "build/echoa_uac2.exe"
    $trayExe = "build/echoa_uac2_tray.exe"
    $testUsbExe = "build/test_uac2_descriptors.exe"
    $testDspExe = "build/test_audio_dsp.exe"
    $testTrayExe = "build/test_tray_config.exe"

    if (-not $TrayOnly) {
        $null = Invoke-GxxBuild -TargetName "echoa_uac2" -Sources @(
            "src/main.cpp",
            "src/uac2_descriptors.cpp",
            "src/winusb_uac2.cpp",
            "src/drift_resampler.cpp",
            "src/wasapi_capture.cpp"
        ) -OutputExe $mainExe -AllowFileLock
    }

    $null = Invoke-GxxBuild -TargetName "echoa_uac2_tray" -Sources @(
        "src/tray_main.cpp",
        "src/tray_config.cpp",
        "src/uac2_descriptors.cpp",
        "src/winusb_uac2.cpp",
        "src/drift_resampler.cpp",
        "src/wasapi_capture.cpp"
    ) -OutputExe $trayExe -ExtraFlags @("-mwindows") -ExtraLibs $trayLibs -AllowFileLock

    if (-not $TrayOnly -or $Test) {
        $null = Invoke-GxxBuild -TargetName "test_uac2_descriptors" -Sources @(
            "src/uac2_descriptors.cpp",
            "src/winusb_uac2.cpp",
            "tests/test_uac2_descriptors.cpp"
        ) -OutputExe $testUsbExe

        $null = Invoke-GxxBuild -TargetName "test_audio_dsp" -Sources @(
            "src/drift_resampler.cpp",
            "src/wasapi_capture.cpp",
            "tests/test_audio_dsp.cpp"
        ) -OutputExe $testDspExe

        $null = Invoke-GxxBuild -TargetName "test_tray_config" -Sources @(
            "src/tray_config.cpp",
            "tests/test_tray_config.cpp"
        ) -OutputExe $testTrayExe -ExtraLibs @("-ladvapi32")
    }

    Write-Host "[build] Build steps completed."

    if ($Test) {
        Write-Host ""
        Write-Host "[test] Running $testUsbExe ..."
        & ".\$testUsbExe"
        if ($LASTEXITCODE -ne 0) {
            throw "$testUsbExe failed with exit code $LASTEXITCODE"
        }

        Write-Host ""
        Write-Host "[test] Running $testDspExe ..."
        & ".\$testDspExe"
        if ($LASTEXITCODE -ne 0) {
            throw "$testDspExe failed with exit code $LASTEXITCODE"
        }

        Write-Host ""
        Write-Host "[test] Running $testTrayExe ..."
        & ".\$testTrayExe"
        if ($LASTEXITCODE -ne 0) {
            throw "$testTrayExe failed with exit code $LASTEXITCODE"
        }

        Write-Host ""
        Write-Host "[test] Running $trayExe --self-test ..."
        & ".\$trayExe" --self-test
        if ($LASTEXITCODE -ne 0) {
            throw "$trayExe --self-test failed with exit code $LASTEXITCODE"
        }

        Write-Host ""
        Write-Host "[test] All test suites passed."
    }
}
finally {
    Pop-Location
}
