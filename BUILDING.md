# Cross-platform builds and GitHub Actions

## Supported CI targets

| Artifact | Runner/toolchain | FFT |
| --- | --- | --- |
| windows-x64 | Windows 2022, MSYS2 UCRT64 GCC | FFTW3f |
| linux-x64 | Ubuntu 24.04, GCC | FFTW3f |
| linux-x64-builtin-fft | Ubuntu 24.04, GCC | Built-in |
| macos-arm64 | macOS 15, Apple Clang, ARM64 | FFTW3f |
| macos-x64 | macOS 15 Intel, Apple Clang, x86-64 | FFTW3f |

These are native builds, not a universal macOS binary or a cross-compiler setup.
Runner availability depends on GitHub repository/plan support. CI currently checks compilation, the SW business-assembler CTest regression, and CLI `--help`; it does not validate radio recordings or interactive GPU rendering. Real-capture fixtures are not committed.

## Windows (MSYS2 UCRT64 shell)

```sh
pacman -S --needed git mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-zstd mingw-w64-ucrt-x86_64-fftw
cmake -S . -B build/native -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON -DLORA_STATIC_RUNTIME=ON -DLORA_USE_VMP=OFF -DLORA_REQUIRE_LICENSE=OFF
cmake --build build/native --parallel 2
ctest --test-dir build/native --output-on-failure
./build/native/lora_baseband.exe --help
```

The existing PowerShell development/debug scripts remain available. MinGW builds retain DWARF symbols, not Microsoft PDB. CI rejects dependencies on MinGW/zstd/FFTW/VMProtect DLLs; Windows system DLLs still remain necessary.

## Linux (Ubuntu 24.04)

```sh
sudo apt-get update
sudo apt-get install -y cmake ninja-build g++ libzstd-dev libfftw3-dev xorg-dev libgl1-mesa-dev
cmake -S . -B build/native -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON -DGLFW_BUILD_WAYLAND=OFF -DGLFW_BUILD_X11=ON -DLORA_USE_VMP=OFF -DLORA_REQUIRE_LICENSE=OFF
cmake --build build/native --parallel 2
ctest --test-dir build/native --output-on-failure
./build/native/lora_baseband --help
```

CI explicitly builds the X11 backend. A desktop session and working OpenGL drivers are needed for GUI use. The CLI does not create a window, but the executable still links the GUI libraries. Binary artifacts are **not** AppImages or fully static portable binaries: use Ubuntu 24.04 or a compatible newer userspace, and install `libzstd1`, `libfftw3-single3`, `libgl1`, and the X11 runtime libraries (including `libx11-6`). Building from source on your target distribution is recommended.

## macOS (Homebrew)

```sh
brew install cmake ninja zstd fftw
cmake -S . -B build/native -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON -DCMAKE_PREFIX_PATH="$(brew --prefix)" -DLORA_USE_VMP=OFF -DLORA_REQUIRE_LICENSE=OFF
cmake --build build/native --parallel 2
ctest --test-dir build/native --output-on-failure
./build/native/lora_baseband --help
```

Use the Homebrew installation matching the target architecture. The macOS GUI requests an OpenGL 3.2 forward-compatible core context and GLSL 150. Archives contain command-line executables, not `.app` bundles; they are not code-signed/notarized. zstd/FFTW dylibs are **not bundled**: install `brew install zstd fftw` on the target machine with the same architecture and standard Homebrew prefix (`/opt/homebrew` for ARM64, `/usr/local` for Intel). macOS CI binaries target the runner OS; compatibility with older macOS releases is not promised.

On Linux/macOS, Windows-native file/folder dialogs are unavailable: type paths into the GUI. Automatic Chinese font loading is currently Windows-only; non-Windows GUI text may lack CJK glyphs. CLI/build support should not be confused with complete desktop integration.

## Common CMake options

- `LORA_USE_FFTW=OFF`: force the built-in FFT path; CI tests this on Linux.
- `LORA_GLFW_SOURCE_DIR` and `LORA_IMGUI_SOURCE_DIR`: use existing dependency sources instead of downloading pinned GLFW 3.4 / ImGui 1.91.9b tags.
- `LORA_STATIC_RUNTIME`: affects MinGW only; it does not make Linux/macOS static.
- On open-source `main`, `LORA_USE_VMP` / `LORA_REQUIRE_LICENSE` are not defined because that branch contains no VMProtect integration; CMake may report these supplied compatibility flags as unused. On `vmp`, CI explicitly disables both.

## CI and release behavior

`.github/workflows/build.yml` runs for pushes/PRs targeting `main` or `vmp`, version tags matching `v*`, and manual dispatch. Every successful matrix job uploads an archive with the executable, matching license/docs, and commit metadata. Archives retain executable debug information. Artifact retention is 14 days; GitHub Release assets are separate and do not share that expiration.

Pushing a version tag triggers all builds and tests. Only if the tagged commit is contained in `origin/main` will a draft GitHub Release be created, containing platform archives, a matching source archive, and SHA-256 checksums. Existing drafts may be updated; published releases are not overwritten. Review and manually publish the draft. No repository secrets are required beyond the automatically scoped `GITHUB_TOKEN` (release job only: `contents: write`). Never publish a VMP/private-source tag through this workflow.

Example, after these changes have been reviewed, committed and pushed to `main`:

```sh
git tag -s v0.1.0 -m "LoRa Baseband v0.1.0"
git push origin v0.1.0
```

Public CI artifacts are **unprotected, license-free open-source/development builds**, not the VMProtected commercial distribution. VMProtect packing stays local and is not automated here. Packaging uses an explicit allowlist; it never uploads the local `release/` folder, keys, `.vmp` projects, issued serials, IQ recordings, or cached private material. Fork PR jobs have read-only permissions and cannot publish releases.
