[CmdletBinding()]
param(
    [string]$LibwdiTag = "v1.5.1",
    [string]$LibusbkTag = "V3.1.0.0",
    [string]$Compiler = "gcc",
    [string]$OutExe = ""
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
if (-not $OutExe) {
    $OutExe = Join-Path $repoRoot "build\wdi-simple.exe"
}

$ccCmd = Get-Command $Compiler -ErrorAction SilentlyContinue
if (-not $ccCmd) {
    $fallbackCc = "C:\Strawberry\c\bin\gcc.exe"
    if (Test-Path $fallbackCc) {
        $ccCmd = Get-Command $fallbackCc
    } else {
        throw "C compiler ($Compiler) not found. Install MinGW-w64 gcc first."
    }
}
$cc = $ccCmd.Source
$ccDir = Split-Path -Parent $cc
$windres = Join-Path $ccDir "windres.exe"
if (-not (Test-Path $windres)) {
    $wr = Get-Command windres -ErrorAction SilentlyContinue
    $windres = if ($wr) { $wr.Source } else { throw "windres.exe not found." }
}

$sevenZip = @(
    (Get-Command 7z -ErrorAction SilentlyContinue | ForEach-Object { $_.Source }),
    "C:\Program Files\7-Zip\7z.exe",
    "C:\Program Files (x86)\7-Zip\7z.exe"
) | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1

$workDir = Join-Path $repoRoot "third_party\wdi_build"
New-Item -ItemType Directory -Force -Path $workDir | Out-Null
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $OutExe) | Out-Null

$libwdiUrl = "https://github.com/pbatard/libwdi/archive/refs/tags/$LibwdiTag.zip"
$libusbkUrl = "https://github.com/mcuee/libusbk/releases/download/$LibusbkTag/libusbK-3.1.0.0-bin.7z"

$libwdiZip = Join-Path $workDir "libwdi.zip"
$libusbk7z = Join-Path $workDir "libusbK-bin.7z"

if (-not (Test-Path $libwdiZip)) {
    Write-Host "[wdi] Downloading libwdi $LibwdiTag ..."
    Invoke-WebRequest -Uri $libwdiUrl -OutFile $libwdiZip -UseBasicParsing
}
if (-not (Test-Path $libusbk7z)) {
    Write-Host "[wdi] Downloading WHQL libusbK $LibusbkTag ..."
    Invoke-WebRequest -Uri $libusbkUrl -OutFile $libusbk7z -UseBasicParsing
}

$wdiSrcRoot = Join-Path $workDir "libwdi_src"
$usbkRoot = Join-Path $workDir "libusbk_bin"
if (Test-Path $wdiSrcRoot) { Remove-Item -Recurse -Force $wdiSrcRoot }
if (Test-Path $usbkRoot) { Remove-Item -Recurse -Force $usbkRoot }
New-Item -ItemType Directory -Force -Path $wdiSrcRoot | Out-Null
New-Item -ItemType Directory -Force -Path $usbkRoot | Out-Null

Expand-Archive -Path $libwdiZip -DestinationPath $wdiSrcRoot -Force
$wdiTop = Get-ChildItem $wdiSrcRoot -Directory | Select-Object -First 1
if (-not $wdiTop) { throw "Unexpected libwdi archive layout." }
$wdiRoot = $wdiTop.FullName

if ($sevenZip) {
    & $sevenZip x $libusbk7z "-o$usbkRoot" -y | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "7z failed extracting libusbK archive." }
} else {
    & tar.exe -xf $libusbk7z -C $usbkRoot
    if ($LASTEXITCODE -ne 0) {
        throw "Could not extract .7z archive. Install 7-Zip (7z.exe) and retry."
    }
}

$usbkSub = Get-ChildItem $usbkRoot -Directory | Where-Object { Test-Path (Join-Path $_.FullName "bin\sys\amd64\libusbK.sys") } | Select-Object -First 1
if ($usbkSub) {
    $usbkBase = Join-Path $usbkSub.FullName "bin"
} elseif (Test-Path (Join-Path $usbkRoot "bin\sys\amd64\libusbK.sys")) {
    $usbkBase = Join-Path $usbkRoot "bin"
} elseif (Test-Path (Join-Path $usbkRoot "sys\amd64\libusbK.sys")) {
    $usbkBase = $usbkRoot
} else {
    throw "Could not locate libusbK sys/dll directories inside $libusbk7z"
}

$libwdiDir = Join-Path $wdiRoot "libwdi"
$exDir = Join-Path $wdiRoot "examples"
$usbkEsc = $usbkBase.Replace('\', '/')

# Detect actual WdfCoInstaller version in libusbK bin\sys\amd64
$wdfDll = Get-ChildItem (Join-Path $usbkBase "sys\amd64") -Filter "WdfCoInstaller*.dll" -ErrorAction SilentlyContinue | Select-Object -First 1
$wdfVer = 1009
if ($wdfDll -and ($wdfDll.Name -match 'WdfCoInstaller0*(\d+)\.dll')) {
    $wdfVer = [int]$Matches[1]
}
Write-Host "[wdi] Detected $($wdfDll.Name) -> WDF_VER=$wdfVer"

# Patch upstream embedder_files.h typo in !defined(WDK_DIR) branch (missing leading '0' before STR(WDF_VER))
$embedFilesPath = Join-Path $libwdiDir "embedder_files.h"
$embedFilesContent = Get-Content -Raw -Path $embedFilesPath
$embedFilesContent = $embedFilesContent.Replace('WdfCoInstaller" STR(WDF_VER) ".dll', 'WdfCoInstaller0" STR(WDF_VER) ".dll')
Set-Content -Path $embedFilesPath -Value $embedFilesContent -Encoding ASCII

# Create config.h matching configure.ac for 64-bit libusbK-only embedding
$configH = @"
#pragma once
#define _GNU_SOURCE 1
#define OPT_M64 1
#define WDF_VER $wdfVer
#define X64_DIR "amd64"
#define LIBUSBK_DIR "$usbkEsc"
#define ENABLE_LOGGING 1
"@
Set-Content -Path (Join-Path $wdiRoot "config.h") -Value $configH -Encoding ASCII

Push-Location $libwdiDir
try {
    Write-Host "[wdi] Compiling installer_x64.exe ..."
    & $cc -O2 -m64 -D_WIN64 -I.. installer.c -o installer_x64.exe -static -lsetupapi -lnewdev -lole32
    if ($LASTEXITCODE -ne 0) { throw "Failed to compile installer_x64.exe" }

    Write-Host "[wdi] Compiling embedder.exe and generating embedded.h ..."
    & $cc -O2 -I.. embedder.c -o embedder.exe
    if ($LASTEXITCODE -ne 0) { throw "Failed to compile embedder.exe" }

    & .\embedder.exe embedded.h
    if ($LASTEXITCODE -ne 0) { throw "embedder.exe failed" }

    Write-Host "[wdi] Compiling libwdi static library objects ..."
    $libSrcs = @("logging.c", "tokenizer.c", "vid_data.c", "pki.c", "libwdi_dlg.c", "libwdi.c")
    foreach ($s in $libSrcs) {
        $obj = $s -replace '\.c$', '.o'
        & $cc -O2 -m64 -I.. -I. -c $s -o $obj
        if ($LASTEXITCODE -ne 0) { throw "Failed to compile $s" }
    }
    & $windres -I.. libwdi.rc -O coff -o libwdi_rc.o
    if ($LASTEXITCODE -ne 0) { throw "windres libwdi.rc failed" }

    Write-Host "[wdi] Compiling wdi-simple.exe -> $OutExe ..."
    & $windres -I.. (Join-Path $exDir "wdi-simple.rc") -O coff -o wdi_simple_rc.o
    if ($LASTEXITCODE -ne 0) { throw "windres wdi-simple.rc failed" }

    $objs = @("logging.o", "tokenizer.o", "vid_data.o", "pki.o", "libwdi_dlg.o", "libwdi.o", "libwdi_rc.o", "wdi_simple_rc.o")
    & $cc -O2 -m64 -I.. -I. (Join-Path $exDir "wdi-simple.c") @objs -o $OutExe -static -lsetupapi -lole32 -lcrypt32 -lntdll
    if ($LASTEXITCODE -ne 0) { throw "Failed to link wdi-simple.exe" }

    Write-Host "[wdi] Built $OutExe successfully!"
}
finally {
    Pop-Location
}
