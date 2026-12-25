# Download & SHA-256-verify prebuilt BJs native libraries (windows-x86_64: boxc_native + bquickjs_shim + Tier 1/2 headers)
# from GitHub Releases into boxc/native/target/release/ and bquickjs/native/out/.
# Usage: .\scripts\fetch-native.ps1 [-Tag v0.2.1]
param(
    [string]$Tag = $(if ($env:BJS_NATIVE_TAG) { $env:BJS_NATIVE_TAG } else { "v0.2.1" }),
    [string]$Repo = $(if ($env:BJS_REPO) { $env:BJS_REPO } else { "six-tech/BJs" })
)
$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $PSScriptRoot
$Archive = "bjs-native-$Tag-windows-x86_64.zip"
$Base = "https://github.com/$Repo/releases/download/$Tag"
$Tmp = Join-Path ([IO.Path]::GetTempPath()) ("bjs-fetch-" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $Tmp | Out-Null

try {
    $ZipPath = Join-Path $Tmp $Archive
    $SumsPath = Join-Path $Tmp "SHA256SUMS.txt"
    Invoke-WebRequest -Uri "$Base/$Archive" -OutFile $ZipPath -UseBasicParsing
    Invoke-WebRequest -Uri "$Base/SHA256SUMS.txt" -OutFile $SumsPath -UseBasicParsing

    $Line = Get-Content $SumsPath | Where-Object { $_ -match ("  " + [Regex]::Escape($Archive) + "$") } | Select-Object -First 1
    if (-not $Line) { throw "Missing checksum entry for $Archive in SHA256SUMS.txt" }
    $Expected = ($Line -split "\s+")[0].ToLowerInvariant()
    $Actual = (Get-FileHash -Path $ZipPath -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($Actual -ne $Expected) {
        throw "SHA-256 mismatch for $Archive (expected $Expected, got $Actual)"
    }

    $Extract = Join-Path $Tmp "extract"
    Expand-Archive -Path $ZipPath -DestinationPath $Extract -Force

    $BoxcDir = Join-Path $Root "boxc\native\target\release"
    $BqsDir = Join-Path $Root "bquickjs\native\out"
    New-Item -ItemType Directory -Force -Path $BoxcDir, $BqsDir | Out-Null
    Copy-Item -Force -Path (Join-Path $Extract "boxc\*") -Destination $BoxcDir
    if (Test-Path (Join-Path $Extract "bquickjs")) {
        Copy-Item -Force -Path (Join-Path $Extract "bquickjs\*") -Destination $BqsDir
    }
    Write-Host "Installed verified BJs native artifacts ($Tag, windows-x86_64)."
} finally {
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $Tmp
}
