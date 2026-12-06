[CmdletBinding()]
param(
    [switch]$Test,
    [switch]$Clean,
    [switch]$TrayOnly,
    [string]$Compiler = "C:\Strawberry\c\bin\g++.exe"
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $Compiler)) {
    $cmdFound = Get-Command g++ -ErrorAction SilentlyContinue
    if ($cmdFound) {
        $Compiler = $cmdFound.Source
    } else {
        Write-Error "Compiler not found at: $Compiler"
        exit 1
    }
}

$compilerDir = Split-Path -Parent $Compiler
$windres = Join-Path $compilerDir "windres.exe"
if (-not (Test-Path $windres)) {
    $wrCmd = Get-Command windres -ErrorAction SilentlyContinue
    $windres = if ($wrCmd) { $wrCmd.Source } else { $null }
}
$objdump = Join-Path $compilerDir "objdump.exe"
if (-not (Test-Path $objdump)) {
    $odCmd = Get-Command objdump -ErrorAction SilentlyContinue
    $objdump = if ($odCmd) { $odCmd.Source } else { $null }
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

    $resObj = $null
    $rcPath = Join-Path $PSScriptRoot "resources\app.rc"
    if ($windres -and (Test-Path $rcPath)) {
        $resOut = "build/app_res.o"
        Write-Host "[build] Compiling resource manifest $rcPath -> $resOut"
        & $windres $rcPath -O coff -o $resOut
        if ($LASTEXITCODE -ne 0) {
            throw "windres failed with exit code $LASTEXITCODE"
        }
        $resObj = $resOut
    }

    $cxxFlags = @("-std=c++20", "-O2", "-Wall", "-Wextra", "-Iinclude")
    $linkFlags = @("-static", "-static-libgcc", "-static-libstdc++")
    $commonLibs = @("-lwinusb", "-lsetupapi", "-lole32", "-lavrt", "-luuid")
    $guiLibs = @("-lshell32", "-luser32", "-lgdi32", "-ladvapi32")
    $configuratorLibs = @("-lsetupapi", "-lole32", "-luuid", "-lshell32", "-luser32", "-lgdi32", "-ladvapi32", "-lcomctl32", "-lcomdlg32", "-lwinhttp", "-luxtheme")

    function Invoke-GxxBuild {
        param(
            [string]$TargetName,
            [string[]]$Sources,
            [string]$OutputExe,
            [string[]]$ExtraFlags = @(),
            [string[]]$Libs = $commonLibs,
            [string[]]$ExtraLibs = @(),
            [switch]$AllowFileLock
        )
        Write-Host "[build] Compiling $TargetName -> $OutputExe"
        $argsList = @()
        $argsList += $cxxFlags
        $argsList += $ExtraFlags
        $argsList += $Sources
        $argsList += @("-o", $OutputExe)
        $argsList += $linkFlags
        $argsList += $Libs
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

    $cliExe = "build/antipop_dac_cli.exe"
    $trayExe = "build/antipop_dac_tray.exe"
    $cfgExe = "build/antipop_dac_configurator.exe"
    $testUsbExe = "build/test_uac2_descriptors.exe"
    $testDspExe = "build/test_audio_dsp.exe"
    $testTrayExe = "build/test_tray_config.exe"

    if (-not $TrayOnly) {
        $null = Invoke-GxxBuild -TargetName "antipop_dac_cli" -Sources @(
            "src/main.cpp",
            "src/uac2_descriptors.cpp",
            "src/winusb_uac2.cpp",
            "src/drift_resampler.cpp",
            "src/wasapi_capture.cpp",
            "src/cable_health.cpp",
            "src/tray_config.cpp"
        ) -OutputExe $cliExe -ExtraLibs @("-lshell32", "-ladvapi32") -AllowFileLock
    }

    $traySources = @(
        "src/tray_main.cpp",
        "src/tray_config.cpp",
        "src/uac2_descriptors.cpp",
        "src/winusb_uac2.cpp",
        "src/drift_resampler.cpp",
        "src/wasapi_capture.cpp"
    )
    if ($resObj) { $traySources += $resObj }

    $null = Invoke-GxxBuild -TargetName "antipop_dac_tray" -Sources $traySources `
        -OutputExe $trayExe -ExtraFlags @("-mwindows") -ExtraLibs $guiLibs -AllowFileLock

    if (-not $TrayOnly) {
        $cfgSources = @(
            "src/configurator_main.cpp",
            "src/driver_manager.cpp",
            "src/cable_health.cpp",
            "src/tray_config.cpp",
            "src/uac2_descriptors.cpp"
        )
        if ($resObj) { $cfgSources += $resObj }

        $null = Invoke-GxxBuild -TargetName "antipop_dac_configurator" -Sources $cfgSources `
            -OutputExe $cfgExe -ExtraFlags @("-mwindows") -Libs $configuratorLibs -AllowFileLock
    }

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

    $localWdi = Join-Path $PSScriptRoot "tools\wdi-simple.exe"
    if (Test-Path $localWdi) {
        Copy-Item $localWdi (Join-Path $buildDir "wdi-simple.exe") -Force
        Write-Host "[build] Copied bundled tools/wdi-simple.exe -> build/wdi-simple.exe"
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

        if (Test-Path $cfgExe) {
            Write-Host ""
            Write-Host "[test] Running $cfgExe --self-test ..."
            & ".\$cfgExe" --self-test
            if ($LASTEXITCODE -ne 0) {
                throw "$cfgExe --self-test failed with exit code $LASTEXITCODE"
            }
        }

        if ($objdump) {
            Write-Host ""
            Write-Host "[test] Auditing DLL imports (must have zero MinGW runtime DLL dependencies) ..."
            $auditBins = @($cliExe, $trayExe, $cfgExe, "build/wdi-simple.exe") | Where-Object { Test-Path $_ }
            foreach ($bin in $auditBins) {
                $dllLines = & $objdump -p $bin | Select-String "DLL Name:"
                $bad = $dllLines | Where-Object { $_.Line -match "(?i)(libgcc|libstdc\+\+|libwinpthread|libiconv|libintl|msys-)" }
                if ($bad) {
                    $badText = ($bad | ForEach-Object { $_.Line.Trim() }) -join ", "
                    throw "$bin depends on non-Windows MinGW runtime DLL(s): $badText"
                }
                Write-Host "  [OK] $bin -> pure Windows system DLL imports only"
            }
        }

        Write-Host ""
        Write-Host "[test] All test suites passed."
    }
}
finally {
    Pop-Location
}
