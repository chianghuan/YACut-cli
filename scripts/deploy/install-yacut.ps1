<#
.SYNOPSIS
    Install YACut.CLI from a release .zip archive on Windows.

.DESCRIPTION
    Optionally verifies SHA256 checksum, extracts the standalone YACut.CLI
    archive into the target installation directory, optionally adds its bin\
    folder to the User PATH, and verifies execution via `yacut --version`.
    Compatible with Windows PowerShell 5.1+.

.PARAMETER Archive
    Path to the yacut-*.zip release archive.

.PARAMETER InstallDir
    Target installation directory. Defaults to "$env:LOCALAPPDATA\YACut".
    Pass "C:\Program Files\YACut" (from an elevated shell) for machine-wide install.

.PARAMETER Sha256
    Optional expected SHA256 hex digest (or path to SHA256SUMS.txt).

.PARAMETER AddToPath
    Add <InstallDir>\bin to the current user's PATH environment variable.

.EXAMPLE
    .\install-yacut.ps1 -Archive .\yacut-0.1.0-windows-x64-agpl.zip -AddToPath
#>

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Archive,

    [string]$InstallDir = (Join-Path $env:LOCALAPPDATA "YACut"),

    [string]$Sha256 = "",

    [switch]$AddToPath
)

$ErrorActionPreference = "Stop"

function Resolve-ExpectedSha256 {
    param(
        [string]$ShaInput,
        [string]$ArchiveName
    )
    if ([string]::IsNullOrWhiteSpace($ShaInput)) {
        return ""
    }
    if (Test-Path -LiteralPath $ShaInput -PathType Leaf) {
        $lines = Get-Content -LiteralPath $ShaInput
        foreach ($line in $lines) {
            $trimmed = $line.Trim()
            if ($trimmed -match '^([0-9a-fA-F]{64})\s+\*?(.+)$') {
                $hashVal = $Matches[1].ToLowerInvariant()
                $fileName = [System.IO.Path]::GetFileName($Matches[2].Trim())
                if ($fileName -ieq $ArchiveName) {
                    return $hashVal
                }
            }
        }
        throw "Archive '$ArchiveName' not found in checksum file '$ShaInput'."
    }
    return $ShaInput.Trim().ToLowerInvariant()
}

$archiveFull = (Resolve-Path -LiteralPath $Archive).Path
$archiveName = [System.IO.Path]::GetFileName($archiveFull)

if (-not [string]::IsNullOrWhiteSpace($Sha256)) {
    Write-Host "[install] Verifying SHA256 checksum..."
    $expected = Resolve-ExpectedSha256 -ShaInput $Sha256 -ArchiveName $archiveName
    $actual = (Get-FileHash -LiteralPath $archiveFull -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actual -ne $expected) {
        throw "SHA256 mismatch for $archiveName.`n  Expected: $expected`n  Actual  : $actual"
    }
    Write-Host "[install] SHA256 verified: $actual"
}

$stagingDir = Join-Path ([System.IO.Path]::GetTempPath()) ("yacut-install-" + [System.Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $stagingDir -Force | Out-Null

try {
    Write-Host "[install] Extracting $archiveName..."
    Expand-Archive -LiteralPath $archiveFull -DestinationPath $stagingDir -Force

    # Unwrap single top-level folder inside archive if present
    $entries = @(Get-ChildItem -LiteralPath $stagingDir)
    if ($entries.Count -eq 1 -and $entries[0].PSIsContainer) {
        $payloadRoot = $entries[0].FullName
    } else {
        $payloadRoot = $stagingDir
    }

    if (Test-Path -LiteralPath $InstallDir) {
        Write-Host "[install] Replacing existing installation at $InstallDir"
        Remove-Item -LiteralPath $InstallDir -Recurse -Force
    }
    New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null

    Get-ChildItem -LiteralPath $payloadRoot | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination $InstallDir -Recurse -Force
    }
}
finally {
    if (Test-Path -LiteralPath $stagingDir) {
        Remove-Item -LiteralPath $stagingDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

$binDir = Join-Path $InstallDir "bin"
$yacutExe = Join-Path $binDir "yacut.exe"
if (-not (Test-Path -LiteralPath $yacutExe -PathType Leaf)) {
    throw "Installation failed: $yacutExe not found after extraction."
}

if ($AddToPath) {
    $currentUserPath = [Environment]::GetEnvironmentVariable("Path", "User")
    if ($null -eq $currentUserPath) {
        $currentUserPath = ""
    }
    $segments = @($currentUserPath -split ';' | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
    $alreadyPresent = $false
    foreach ($seg in $segments) {
        if ($seg.TrimEnd('\') -ieq $binDir.TrimEnd('\')) {
            $alreadyPresent = $true
            break
        }
    }
    if (-not $alreadyPresent) {
        $newPath = if ($segments.Count -gt 0) { ($segments + $binDir) -join ';' } else { $binDir }
        [Environment]::SetEnvironmentVariable("Path", $newPath, "User")
        $env:Path = "$binDir;$env:Path"
        Write-Host "[install] Added $binDir to User PATH (restart terminals to pick up changes)."
    } else {
        Write-Host "[install] $binDir is already in User PATH."
    }
}

Write-Host "[install] Verifying installed binary..."
& $yacutExe --version
if ($LASTEXITCODE -ne 0) {
    throw "yacut --version exited with code $LASTEXITCODE"
}

Write-Host "[install] YACut.CLI installed successfully to $InstallDir"
