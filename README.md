# FY4-EWAIB LoRa 解码器

本解码器针对风云四号 EWAIB。由于载荷目前处于实验阶段，解码结果可能与官方格式不一致，甚至无法使用。

**LoRa 基带解码器**

用于录制 LoRa 风格 CSS 基带的独立 Dear ImGui 桌面端及命令行解码器。

## 输入

- 原始有符号交错 8 位 IQ（`.cs8`），采样率由用户提供。
- SatDump `ZIQ_` 容器（`.ziq`）：支持压缩或未压缩的有符号 8/16 位交错 IQ，可解析容器中的采样率与注释信息，并支持流式 zstd 解压。
- 立体声 16 位 PCM IQ WAV（`.wav`），采样率从 WAV 文件头读取。

文件以有界流式块处理，不会将完整录制加载到内存中。

## 解码器

- 可配置 SF7 到 SF12 以及带宽。
- 正常 IQ、共轭/反相 IQ，或两者兼有。
- LDRO 可设为自动、启用、禁用或两者兼有。
- 支持重复线性调频前导搜索、时序优化、成对 bin 补零 FFT 峰值选择、显式报头、对角解交织、汉明解码、去白化以及 CRC-16 校验。
- 仅显式报头且带有发送载荷 CRC 的包会被报告为解码包。仅有报头的候选项及 CRC 失败项会计入候选数量，但不会作为载荷导出。
- 支持后台工作线程、进度显示、包列表、十六进制/ASCII 预览、停止控制，以及二进制/CSV 导出。
- 中文 GUI，带 Windows 中文字体回退，支持文件/文件夹选择、有界扫描时长，并显示选中/全部导出反馈。
- 可选的 FFTW3f 后端可加速重复的 FFT 计算；未安装 FFTW 时使用内置的基-2 变换。

FEC/去白化路径复现了提供的 FY-4A 解码器实现。这是一个**自定义的显式报头 + 载荷 CRC 配置**，并非所有 LoRa PHY 配置的通用实现。隐式报头包、未发送载荷 CRC 的包，以及其他报头/去白化/CRC 约定的包均无法解码。SF7-SF12 控制项已参数化，但仅 SF9/BW500000 和 SF9/BW812500 已通过 CRC 阳性录制的验证。为限制内存，每个包窗口（含扫描步进）需要超过 1200 万 IQ 样本的配置会被拒绝并报错。

## 跨平台 CI/CD

Windows/Linux/macOS 的构建命令、运行时依赖、CI 目标及版本标签草稿发布请参阅 [BUILDING.md](BUILDING.md)。

## Windows 构建

需要带有 UCRT64 工具链的 MSYS2。`build.ps1` 会通过 `-Msys2Root`、`$env:MSYS2_ROOT`，然后依次查找常见安装位置来定位 MSYS2：

```powershell
.\build.ps1
```

有网络时，CMake 会获取 GLFW 3.4 和 Dear ImGui 1.91.9b。离线构建时，将 `-DepsCache`（或 `$env:LORA_DEPS_CACHE`）指向已包含 `glfw-src\` 和 `imgui-src\` 的目录：

```powershell
.\build.ps1 -Msys2Root C:\msys64 -DepsCache C:\deps
```

手动执行相同步骤：

```powershell
$env:PATH = "<msys2>\ucrt64\bin;<msys2>\usr\bin;$env:PATH"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DLORA_GLFW_SOURCE_DIR=<deps>\glfw-src `
  -DLORA_IMGUI_SOURCE_DIR=<deps>\imgui-src
cmake --build build --parallel
```

需要 MSYS2 包 `mingw-w64-ucrt-x86_64-zstd`、CMake、Ninja、GCC 以及 OpenGL 开发支持。`mingw-w64-ucrt-x86_64-fftw` 为可选；CMake 会在可用时自动启用 FFTW3f 加速（设置 `-DLORA_USE_FFTW=OFF` 可使用内置 FFT）。Windows 构建完成后，所需的运行时 DLL 会复制到 EXE 旁边。

## GUI

运行 `lora_baseband.exe`。选择录制文件、格式、原始 CS8 的采样率、带宽、SF、IQ 极性及 LDRO 策略，然后点击 **开始解码**。对于 ZIQ 和 WAV，容器采样率会覆盖 CS8 字段。默认导出目录为当前工作目录下的 `decoded`（GUI 中显示为绝对路径）；你可以编辑该路径或使用 **选择...**。**导出全部** 会为每个包写入一个带索引的 `.bin` 文件，并生成 `packets.csv`；在表格中选择一个包，使用 **导出选中** 可仅导出该包。导出不会删除现有文件夹中先前创建的 `.bin` 文件；`packets.csv` 仅反映最近一次导出到该文件夹的内容。导出后，GUI 会显示成功路径或错误信息。

## 命令行

```powershell
lora_baseband.exe --input recording.cs8 --format cs8 --rate 2880000 `
  --bw 812500 --sf 9 --iq both --ldro both --output decoded

lora_baseband.exe --input recording.ziq --format auto `
  --bw 500000 --sf 9 --iq both --ldro both --output decoded
```

原始 CS8 必须提供 `--rate`，对于 ZIQ/WAV 容器则忽略。添加 `--seconds N` 可执行有界诊断扫描。CLI 在输入无效或读取/解码失败时返回非零状态；仅导出 CRC 有效的载荷。
