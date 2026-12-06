[CmdletBinding()]
param(
    [string]$Msys2Root = $env:MSYS2_ROOT,
    [string]$DepsCache = $env:LORA_DEPS_CACHE,
    [string]$BuildDir = (Join-Path $PSScriptRoot 'build\cmake\Debug'),
    [int]$Jobs = 0
)
$ErrorActionPreference = 'Stop'
if (-not $Msys2Root) {
    foreach ($candidate in @('C:\msys64','D:\MSYS2',(Join-Path $env:USERPROFILE 'msys64'))) {
        if (Test-Path (Join-Path $candidate 'ucrt64\bin\cmake.exe')) { $Msys2Root = $candidate; break }
    }
}
if (-not $Msys2Root) { throw '找不到 MSYS2 UCRT64。' }
$bin = Join-Path $Msys2Root 'ucrt64\bin'
$usr = Join-Path $Msys2Root 'usr\bin'
$env:PATH = "$bin;$usr;$env:PATH"
$cmake = Join-Path $bin 'cmake.exe'
$args = @('-S',$PSScriptRoot,'-B',$BuildDir,'-G','Ninja','-DCMAKE_BUILD_TYPE=RelWithDebInfo','-DLORA_STATIC_RUNTIME=ON','-DLORA_USE_VMP=OFF')
if ($DepsCache) {
    if (Test-Path (Join-Path $DepsCache 'glfw-src\CMakeLists.txt')) { $args += "-DLORA_GLFW_SOURCE_DIR=$DepsCache\glfw-src" }
    if (Test-Path (Join-Path $DepsCache 'imgui-src\imgui.cpp')) { $args += "-DLORA_IMGUI_SOURCE_DIR=$DepsCache\imgui-src" }
}
& $cmake @args
if ($LASTEXITCODE) { throw "CMake 配置失败: $LASTEXITCODE" }
$buildArgs = @('--build',$BuildDir)
if ($Jobs -gt 0) { $buildArgs += @('--parallel',$Jobs) }
& $cmake @buildArgs
if ($LASTEXITCODE) { throw "编译失败: $LASTEXITCODE" }
$exe = Join-Path $BuildDir 'lora_baseband.exe'
$out = Join-Path $PSScriptRoot 'build\lora_baseband-debug.exe'
Copy-Item $exe $out -Force
$objcopy = Join-Path $bin 'objcopy.exe'
$debug = "$out.debug"
& $objcopy '--only-keep-debug' $out $debug
if ($LASTEXITCODE) { throw "导出 DWARF 符号失败: $LASTEXITCODE" }
Write-Host "Debug executable: $out"
Write-Host "Debug symbols:    $debug"
