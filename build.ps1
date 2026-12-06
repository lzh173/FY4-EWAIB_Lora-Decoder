<#
.SYNOPSIS
    Configure and build the static UCRT64 release on Windows.
.DESCRIPTION
    Requires MSYS2 with the UCRT64 toolchain (gcc, cmake, ninja, zstd, OpenGL
    headers; FFTW3f optional). The MSYS2 root is taken from -Msys2Root, then
    $env:MSYS2_ROOT, then the usual install locations.

    CMake fetches GLFW and Dear ImGui unless -DepsCache (or $env:LORA_DEPS_CACHE)
    points at a directory containing glfw-src/ and imgui-src/, which allows an
    offline build against an existing checkout.
.EXAMPLE
    .\build.ps1
.EXAMPLE
    .\build.ps1 -Msys2Root C:\msys64 -DepsCache C:\deps
#>
param(
    [string]$Msys2Root = $env:MSYS2_ROOT,
    [string]$DepsCache = $env:LORA_DEPS_CACHE,
    [string]$BuildDir = (Join-Path $PSScriptRoot 'build')
)

$ErrorActionPreference = 'Stop'

if (-not $Msys2Root) {
    $candidates = @(
        'C:\msys64',
        'D:\MSYS2',
        (Join-Path $env:USERPROFILE 'msys64')
    )
    foreach ($candidate in $candidates) {
        if (Test-Path (Join-Path $candidate 'ucrt64\bin\cmake.exe')) { $Msys2Root = $candidate; break }
    }
}
if (-not $Msys2Root) {
    throw "找不到 MSYS2 UCRT64：请用 -Msys2Root 指定，或设置 MSYS2_ROOT 环境变量。"
}

$binDir = Join-Path $Msys2Root 'ucrt64\bin'
$usrBinDir = Join-Path $Msys2Root 'usr\bin'
$cmake = Join-Path $binDir 'cmake.exe'
if (-not (Test-Path $cmake)) { throw "找不到 CMake: $cmake" }
$env:PATH = "$binDir;$usrBinDir;$env:PATH"

$cmakeArgs = @(
    '-S', $PSScriptRoot,
    '-B', $BuildDir,
    '-G', 'Ninja',
    '-DCMAKE_BUILD_TYPE=Release',
    '-DLORA_STATIC_RUNTIME=ON'
)

if ($DepsCache) {
    if (Test-Path (Join-Path $DepsCache 'glfw-src\CMakeLists.txt')) {
        $cmakeArgs += "-DLORA_GLFW_SOURCE_DIR=$DepsCache\glfw-src"
    }
    if (Test-Path (Join-Path $DepsCache 'imgui-src\imgui.cpp')) {
        $cmakeArgs += "-DLORA_IMGUI_SOURCE_DIR=$DepsCache\imgui-src"
    }
}

& $cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) { throw "CMake 配置失败 (exit $LASTEXITCODE)" }

& $cmake --build $BuildDir --parallel
if ($LASTEXITCODE -ne 0) { throw "编译失败 (exit $LASTEXITCODE)" }

Write-Host "Built: $(Join-Path $BuildDir 'lora_baseband.exe')"
