# Build prebuilt bquickjs_shim native libraries (windows-x86_64) using Clang -O3.
# Automatically includes bquickjs/c/bquickjs_tier2.c when present on disk.
# Usage: .\scripts\build-bquickjs.ps1
$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $PSScriptRoot
Push-Location $Root
try {
    $ClangCmd = Get-Command clang -ErrorAction SilentlyContinue
    if ($ClangCmd) {
        $Clang = $ClangCmd.Source
    } elseif ($env:BLOOD_CC) {
        $Clang = $env:BLOOD_CC
    } else {
        $Clang = Join-Path $env:ProgramFiles "LLVM\bin\clang.exe"
    }
    if (-not (Test-Path $Clang)) {
        throw "clang not found on PATH or in Program Files\LLVM\bin"
    }

    $ArCmd = Get-Command llvm-ar -ErrorAction SilentlyContinue
    if ($ArCmd) {
        $Ar = $ArCmd.Source
    } else {
        $Ar = Join-Path $env:ProgramFiles "LLVM\bin\llvm-ar.exe"
    }
    if (-not (Test-Path $Ar)) {
        throw "llvm-ar not found on PATH or in Program Files\LLVM\bin"
    }

    $Sources = @(
        "bquickjs/c/bquickjs_shim.c"
    )
    if (Test-Path "bquickjs/c/bquickjs_tier2.c") {
        $Sources += "bquickjs/c/bquickjs_tier2.c"
    }
    if (Test-Path "bquickjs/c/bquickjs_rx.c") {
        $Sources += "bquickjs/c/bquickjs_rx.c"
    }
    if (Test-Path "bquickjs/c/bquickjs_ops.c") {
        $Sources += "bquickjs/c/bquickjs_ops.c"
    }
    $Sources += @(
        "bquickjs/c/vendor/quickjs.c",
        "bquickjs/c/vendor/dtoa.c",
        "bquickjs/c/vendor/libregexp.c",
        "bquickjs/c/vendor/libunicode.c"
    )

    $OutDir = "bquickjs/native/out"
    $ObjDir = "bquickjs/native/out/.obj"
    New-Item -ItemType Directory -Force -Path $OutDir, $ObjDir | Out-Null

    try {
        $DllObjs = @()
        foreach ($Src in $Sources) {
            $Base = [IO.Path]::GetFileNameWithoutExtension($Src)
            $Obj = "$ObjDir/$Base.dll.obj"
            & $Clang -O3 -DNDEBUG -fno-math-errno -DWIN32_LEAN_AND_MEAN -D_CRT_SECURE_NO_WARNINGS -DBQS_BUILD_DLL -Ibquickjs/c -Ibquickjs/c/vendor -c $Src -o $Obj
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
            $DllObjs += $Obj
        }
        & $Clang -shared -o "$OutDir/bquickjs_shim.dll" "-Wl,/implib:$OutDir/bquickjs_shim.dll.lib" @DllObjs
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

        $StaticObjs = @()
        foreach ($Src in $Sources) {
            $Base = [IO.Path]::GetFileNameWithoutExtension($Src)
            $Obj = "$ObjDir/$Base.static.obj"
            & $Clang -O3 -DNDEBUG -fno-math-errno -fms-runtime-lib=dll -DWIN32_LEAN_AND_MEAN -D_CRT_SECURE_NO_WARNINGS -Ibquickjs/c -Ibquickjs/c/vendor -c $Src -o $Obj
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
            $StaticObjs += $Obj
        }
        & $Ar rcs "$OutDir/bquickjs_shim.lib" @StaticObjs
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

        Copy-Item -Force "bquickjs/c/bquickjs_shim.h" "$OutDir/bquickjs_shim.h"
        if (Test-Path "bquickjs/c/bquickjs_tier2.h") {
            Copy-Item -Force "bquickjs/c/bquickjs_tier2.h" "$OutDir/bquickjs_tier2.h"
        }
        Write-Host "Built bquickjs_shim ($($Sources.Count) C units) into bquickjs/native/out/."
    } finally {
        if (Test-Path $ObjDir) {
            Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $ObjDir
        }
    }
} finally {
    Pop-Location
}
