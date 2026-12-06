[CmdletBinding()]
param(
    [switch]$SkipBuild,
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $repoRoot "build"
$distDir = Join-Path $repoRoot "dist"

Push-Location $repoRoot
try {
    if (-not $SkipBuild) {
        $buildArgs = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", (Join-Path $repoRoot "build.ps1"))
        if (-not $SkipTests) {
            $buildArgs += "-Test"
        }
        & powershell @buildArgs
        if ($LASTEXITCODE -ne 0) {
            throw "Build failed with exit code $LASTEXITCODE"
        }
    }

    if (-not (Test-Path $distDir)) {
        New-Item -ItemType Directory -Force -Path $distDir | Out-Null
    }

    $stageDir = Join-Path $distDir "AntiPopDac-win64-portable"
    if (Test-Path $stageDir) {
        Remove-Item -Recurse -Force $stageDir
    }
    New-Item -ItemType Directory -Force -Path $stageDir | Out-Null
    New-Item -ItemType Directory -Force -Path (Join-Path $stageDir "scripts") | Out-Null

    $bins = @(
        "antipop_dac_configurator.exe",
        "antipop_dac_tray.exe",
        "antipop_dac_cli.exe"
    )
    foreach ($b in $bins) {
        $src = Join-Path $buildDir $b
        if (-not (Test-Path $src)) {
            throw "Expected binary missing: $src"
        }
        Copy-Item $src (Join-Path $stageDir $b) -Force
    }

    $optWdi = Join-Path $buildDir "wdi-simple.exe"
    if (Test-Path $optWdi) {
        Copy-Item $optWdi (Join-Path $stageDir "wdi-simple.exe") -Force
    }

    Copy-Item (Join-Path $repoRoot "README.md") (Join-Path $stageDir "README.md") -Force
    Copy-Item (Join-Path $repoRoot "LICENSE") (Join-Path $stageDir "LICENSE") -Force
    Copy-Item (Join-Path $repoRoot "scripts\rollback_usbaudio2.ps1") (Join-Path $stageDir "scripts\rollback_usbaudio2.ps1") -Force
    Copy-Item (Join-Path $repoRoot "scripts\setup_winusb.ps1") (Join-Path $stageDir "scripts\setup_winusb.ps1") -Force

    $zipPath = Join-Path $distDir "AntiPopDac-win64-portable.zip"
    if (Test-Path $zipPath) {
        Remove-Item -Force $zipPath
    }
    Compress-Archive -Path "$stageDir\*" -DestinationPath $zipPath -CompressionLevel Optimal
    Remove-Item -Recurse -Force $stageDir
    Write-Host "[package] Created $zipPath"

    $isccCandidates = @(
        (Get-Command iscc -ErrorAction SilentlyContinue | ForEach-Object { $_.Source }),
        "C:\Program Files (x86)\Inno Setup 6\ISCC.exe",
        "C:\Program Files\Inno Setup 6\ISCC.exe"
    ) | Where-Object { $_ -and (Test-Path $_) }
    $iscc = $isccCandidates | Select-Object -First 1

    $issPath = Join-Path $repoRoot "installer\AntiPopDacSetup.iss"
    if ($iscc -and (Test-Path $issPath)) {
        Write-Host "[package] Building Windows Setup via Inno Setup ($iscc) ..."
        & $iscc $issPath
        if ($LASTEXITCODE -ne 0) {
            throw "ISCC failed with exit code $LASTEXITCODE"
        }
        Write-Host "[package] Created dist\AntiPopDac-Setup-win64.exe"
    } else {
        Write-Host "[package] Inno Setup (ISCC.exe) not found locally; skipped .exe setup build (GitHub Actions builds it automatically)."
    }
}
finally {
    Pop-Location
}
