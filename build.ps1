$ErrorActionPreference = "Stop"
$env:PATH = "D:\MSYS2\ucrt64\bin;D:\MSYS2\usr\bin;$env:PATH"
$build = Join-Path $PSScriptRoot "build"
$args = @("-S", $PSScriptRoot, "-B", $build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DLORA_STATIC_RUNTIME=ON")
$reference = "D:\desktop_dp\temp\elektro-ggak-demode\cpp-decode\build-gui-ninja\_deps"
if (Test-Path "$reference\glfw-src\CMakeLists.txt") {
    $args += "-DLORA_GLFW_SOURCE_DIR=$reference\glfw-src"
}
if (Test-Path "$reference\imgui-src\imgui.cpp") {
    $args += "-DLORA_IMGUI_SOURCE_DIR=$reference\imgui-src"
}
& cmake @args
& cmake --build $build --parallel
Write-Host "Built: $build\lora_baseband.exe"
