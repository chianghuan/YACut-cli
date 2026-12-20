<#
.SYNOPSIS
    Idempotent Windows development environment setup for YACut (MSYS2 UCRT64).
.DESCRIPTION
    Verifies MSYS2 installation, installs required UCRT64 toolchain and library
    packages, updates the current session PATH, and runs scripts/env/check-env.py.
    Compatible with Windows PowerShell 5.1.
#>
[CmdletBinding()]
param(
    [switch]$DryRun,
    [string]$Msys2Root = "C:\msys64",
    [switch]$SkipUpdate
)

$ErrorActionPreference = "Stop"

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$CheckEnvScript = Join-Path $ScriptDir "check-env.py"
$BashExe = Join-Path $Msys2Root "usr\bin\bash.exe"
$UcrtBin = Join-Path $Msys2Root "ucrt64\bin"

$Packages = @(
    "mingw-w64-ucrt-x86_64-toolchain",
    "mingw-w64-ucrt-x86_64-cmake",
    "mingw-w64-ucrt-x86_64-ninja",
    "mingw-w64-ucrt-x86_64-pkgconf",
    "mingw-w64-ucrt-x86_64-ffmpeg",
    "mingw-w64-ucrt-x86_64-opencolorio",
    "mingw-w64-ucrt-x86_64-vulkan-headers",
    "mingw-w64-ucrt-x86_64-glslang",
    "mingw-w64-ucrt-x86_64-python"
)

function Invoke-Step {
    param(
        [string]$Description,
        [scriptblock]$Action
    )
    if ($DryRun) {
        Write-Host "[dry-run] $Description"
        return
    }
    Write-Host "[setup] $Description"
    & $Action
    if ($LASTEXITCODE -ne 0) {
        throw "Step failed with exit code ${LASTEXITCODE}: $Description"
    }
}

Write-Host "YACut Windows Dev Setup (MSYS2 UCRT64)"

if (-not (Test-Path $BashExe)) {
    $winget = Get-Command winget -ErrorAction SilentlyContinue
    if ($winget) {
        Invoke-Step "Install MSYS2 via winget (MSYS2.MSYS2)" {
            & winget install -e --id MSYS2.MSYS2 --accept-source-agreements --accept-package-agreements
        }
    } else {
        if ($DryRun) {
            Write-Host "[dry-run] MSYS2 not found at $Msys2Root; would prompt to install MSYS2 from https://www.msys2.org/"
        } else {
            throw "MSYS2 not found at $Msys2Root and winget is unavailable. Please install MSYS2 from https://www.msys2.org/ and re-run."
        }
    }
}

if (-not $SkipUpdate) {
    Invoke-Step "Sync MSYS2 package databases (pacman -Sy --noconfirm)" {
        & $BashExe -lc "pacman -Sy --noconfirm"
    }
}

$PkgList = $Packages -join " "
Invoke-Step "Install/verify MSYS2 UCRT64 packages: $PkgList" {
    & $BashExe -lc "pacman -S --needed --noconfirm $PkgList"
}

$PathEntries = $env:PATH -split ";"
if ($PathEntries -notcontains $UcrtBin) {
    if ($DryRun) {
        Write-Host "[dry-run] Prepend $UcrtBin to current session PATH"
    } else {
        $env:PATH = "$UcrtBin;$env:PATH"
        Write-Host "[setup] Added $UcrtBin to current session PATH."
        Write-Host "[hint]  To persist PATH across shells, add '$UcrtBin' to your User PATH environment variable."
    }
}

$PythonCmd = Get-Command python -ErrorAction SilentlyContinue
if (-not $PythonCmd -and (Test-Path (Join-Path $UcrtBin "python.exe"))) {
    $PythonExe = Join-Path $UcrtBin "python.exe"
} elseif ($PythonCmd) {
    $PythonExe = $PythonCmd.Source
} else {
    $PythonExe = "python"
}

Invoke-Step "Run preflight check: $PythonExe $CheckEnvScript" {
    & $PythonExe $CheckEnvScript
}

Write-Host "Windows development environment setup complete."
