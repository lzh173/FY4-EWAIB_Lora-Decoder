# FY4-EWAIB LoRa Decoder

对于风云4 EWAIB的解码器，由于载荷当前处于实验阶段，所以可能会与官方格式不一致或无法使用。

LoRa Baseband Decoder

Standalone Dear ImGui desktop and command-line decoder for recorded LoRa-style CSS baseband. The GGAK project was used only as the ImGui/GLFW build reference; this is a separate project and does not modify GNU Radio.

## Inputs

- Raw signed interleaved 8-bit IQ (`.cs8`), with sample rate supplied by the user.
- SatDump `ZIQ_` containers (`.ziq`): compressed or uncompressed signed 8/16-bit interleaved IQ, container sample rate and annotation parsing, streaming zstd decompression.
- Stereo 16-bit PCM IQ WAV (`.wav`), sample rate from the WAV header.

Files are processed in bounded streaming blocks. A complete recording is not loaded into memory.

## Decoder

- Configurable SF7 through SF12 and bandwidth.
- Normal IQ, conjugated/inverted IQ, or both.
- LDRO automatic, enabled, disabled, or both.
- Repeated-chirp preamble search, timing refinement, paired-bin zero-padded FFT peak selection, explicit header, diagonal deinterleaving, Hamming decode, dewhitening, and CRC-16 validation.
- Only explicit-header packets with a transmitted payload CRC are reported as decoded packets. Header-only candidates and CRC failures are counted as candidates but are not exported as payloads.
- Background worker, progress display, packet table, hex/ASCII preview, stop control, and binary/CSV export.
- Chinese GUI with Windows Chinese font fallback, file/folder pickers, bounded scan duration and selected/all export feedback.
- Optional FFTW3f backend accelerates repeated FFTs; without FFTW the built-in radix-2 transform remains available.

The FEC/whitening path reproduces the supplied FY-4A decoder implementation. This is a **custom explicit-header + payload-CRC profile**, not a universal implementation of every LoRa PHY profile. Implicit-header packets, packets without a transmitted payload CRC, and alternate header/whitening/CRC conventions are not decoded. SF7-SF12 controls are parameterized, but only SF9/BW500000 and SF9/BW812500 have been validated against CRC-positive recordings. To bound memory, configurations requiring more than 12 million IQ samples per packet window (including the scan advance) are rejected with an error.

## Cross-platform CI/CD

See [BUILDING.md](BUILDING.md) for Windows/Linux/macOS build commands, runtime dependencies, CI targets, and version-tag draft releases. Public CI builds disable VMProtect and license enforcement; they are not the protected commercial distribution.

## Build on Windows

Requires MSYS2 with the UCRT64 toolchain. `build.ps1` locates MSYS2 through `-Msys2Root`, then `$env:MSYS2_ROOT`, then the usual install locations:

```powershell
.\build.ps1
```

With network access, CMake fetches GLFW 3.4 and Dear ImGui 1.91.9b. For an offline build, point `-DepsCache` (or `$env:LORA_DEPS_CACHE`) at a directory that already contains `glfw-src\` and `imgui-src\`:

```powershell
.\build.ps1 -Msys2Root C:\msys64 -DepsCache C:\deps
```

The same steps by hand:

```powershell
$env:PATH = "<msys2>\ucrt64\bin;<msys2>\usr\bin;$env:PATH"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DLORA_GLFW_SOURCE_DIR=<deps>\glfw-src `
  -DLORA_IMGUI_SOURCE_DIR=<deps>\imgui-src
cmake --build build --parallel
```

The MSYS2 packages `mingw-w64-ucrt-x86_64-zstd`, CMake, Ninja, GCC, and OpenGL development support are required. `mingw-w64-ucrt-x86_64-fftw` is optional; CMake enables the FFTW3f accelerator automatically when available (set `-DLORA_USE_FFTW=OFF` to use the built-in FFT). Required runtime DLLs are copied beside the EXE after a Windows build.

## GUI

Run `lora_baseband.exe`. Choose the recording, format, sample rate for raw CS8, bandwidth, SF, IQ polarity and LDRO policy, then press **开始解码**. For ZIQ and WAV the container sample rate overrides the CS8 field. The default export directory is `decoded` under the current working directory (shown as an absolute path in the GUI); you may edit it or use **选择...**. **导出全部** writes one indexed `.bin` per packet plus `packets.csv`; select a packet in the table and use **导出选中** to export just that packet. Export never deletes previously created `.bin` files in an existing folder; `packets.csv` reflects only the most recent export to that folder. The GUI shows a success path or an error after export.

## Command line

```powershell
lora_baseband.exe --input recording.cs8 --format cs8 --rate 2880000 `
  --bw 812500 --sf 9 --iq both --ldro both --output decoded

lora_baseband.exe --input recording.ziq --format auto `
  --bw 500000 --sf 9 --iq both --ldro both --output decoded
```

`--rate` is required for raw CS8 and ignored for ZIQ/WAV containers. Add `--seconds N` for a bounded diagnostic scan. The CLI returns a nonzero status for invalid inputs or a failed read/decode; only CRC-valid payloads are exported.

## Verified regression recordings

- `2026-12-01_15-06-21_2880000SPS_1697000000Hz.cs8`, SF9/BW812500: the first 3 seconds produce 8 CRC-valid 255-byte packets, SHA-256 `632347b49d0ed0cdd6b059f802100e6d9a992eef25dd4d8ab01b7ab64b6751cf`.
- `2026-10-01_17-09-07_2048000SPS_1697000000Hz.cs8`, SF9/BW500000: the first 4 seconds produce 7 CRC-valid 227-byte packets with bounded candidate scanning (one additional complete packet starts at 3.569 s), SHA-256 `8aa8c11619b7a65516800f6746e17e04fd2e5c36ba957c1862e1f0df6d38e9c4`.
- A compressed SatDump ZIQ was opened, streamed, and scanned without extraction to disk. In addition, a 1-second CRC-positive ZIQ fixture generated from the December CS8 recording yielded two 255-byte packets with the same SHA-256; this verifies container reading, decompression and decoding end to end.
- Truncating the December CS8 input to 0.57 seconds still recovers a complete packet near the end, verifying that short complete packets are not discarded by the maximum-packet window check.

The Windows release is built with `-DLORA_STATIC_RUNTIME=ON` and links MinGW libgcc/libstdc++, FFTW3f, zstd, and winpthread statically where static libraries are available. The executable still imports Windows system DLLs, including the UCRT API-set DLLs supplied by supported Windows installations. To build, run `build.ps1`; set `-DLORA_STATIC_RUNTIME=OFF` only when a dynamic MinGW runtime is specifically required.

## Performance and source control

On this machine, the SF9/BW812500 3-second regression scan took approximately 22.5 s with the built-in FFT and 14.2 s with FFTW3f; SF9/BW500000 4-second scan took 13.2 s and 9.3 s respectively. Header-guided resampling reads only the preamble/header for candidate validation and extends to the payload only after a valid header. Bounded preamble scanning avoids reprocessing the entire overlap at each step.

A later performance pass caches chirp reference vectors by exact `(samples, fs, BW, SF)` per worker thread, reuses the IQ block buffer, appends packet snapshots incrementally, and reuses already resampled header samples when extending to payload. On the dense 2026-12-05 recording at SF9/BW812500, two 5-second runs before this pass took 23.29/22.31 s; three runs afterward took 18.74/18.92/19.10 s (a single final verification run took 17.45 s). The measured repeated-run averages improved about 17.0% (22.80 s to 18.92 s). All runs yielded 21 packets; packet timestamps, CSV, and payload SHA-256 values were identical. A 20-second run yielded 89 packets, exactly matching the first 89 entries of the full-capture manifest; the 90th packet straddles the 20-second cutoff and was excluded. Both FFTW and built-in FFT builds decoded the positive ZIQ fixture into the same two payload hashes. The entire 133.456-second recording yielded 595 CRC-valid packets before this pass. Timings depend on disk and CPU.

Independent candidate decoding is configurable through `--decode-threads N` (and the GUI field); `1` keeps serial behavior, while `0` uses available logical CPUs and merges worker results in candidate order. Worker threads synchronize at an exit barrier before their thread-local FFTW plans are destroyed, preventing plan destruction from overlapping FFTW execution in another worker. On the same 5-second sample, serial mode took 16.94 s and automatic mode 4.87 s; both produced 21 packets with identical timestamps and payload hashes. Recognized grid products create an in-memory RGB preview and, when a business output directory is applied, a companion PNG beside the raw file. Verified layouts are `hmF2_GLB` 73 × 71, `hmF2_CHN` 71 × 61, and `TEC_CHN` 71 × 61. PNG colors are per-file relative pseudocolor only; raw business bytes remain authoritative. OpenGL textures are created and destroyed only on the GUI thread.

## SW business-file assembly

CRC-valid LoRa payloads are also passed to the SW business assembler. Type 1 carries a length-prefixed filename followed by BE32 logical length, BE32 IEEE CRC-32, and BE16 segment count; type 2 carries a BE16 segment index, BE16 data length, and bytes; type 3 closes that frame ID with matching segment count and CRC. A file is published only when every segment is present and CRC-32 over the declared-length bytes matches. Repeated identical broadcasts increment a reception counter.

Some ZIQ captures prepend one framing byte before the `SW` business header. For type-2 packets that byte completes the previous packet's final data byte, so the assembler delays one packet, restores the byte at the packet boundary, and applies the same full CRC-32 validation as CS8. This keeps ZIQ business files visible in the GUI and writes them to the configured output directory.

The GUI's right-hand panel lists completed files and previews metadata. With the output path blank, decoded business files remain in memory. Applying a directory writes completed files already in memory and all future completions there; clearing the path returns to memory-only mode. Filenames are sanitized and existing different files are not overwritten.

Regression on `2026-12-05_13-40-36_2048000SPS_1697000000Hz.cs8`: replaying all 595 CRC-valid frames reconstructed five unique products, each CRC-valid: hmF2_GLB (5203 B, 7 receptions), `test.txt` (576 B, 7), daily_Index (33 B, 7), TEC_CHN (4350 B, 6), and hmF2_CHN (4351 B, 6). The content hashes match across full repetitions. One TEC broadcast missed a segment; it was correctly withheld. Restoring the output path after replay wrote all five existing in-memory products.

The product code precedes the `NCSW` source marker and is variable length. Grid-product timestamps are six-byte packed BCD; daily_Index uses a five-byte BCD timestamp. Grid sample units and geographic dimensions remain unverified against a product specification, so raw 8-bit samples are preserved without rescaling.

The debug build is available on Windows with `debug-build.ps1`; it produces `build\lora_baseband-debug.exe` and `build\lora_baseband-debug.exe.debug`. The executable retains DWARF symbols and the `.debug` file is an optional external symbol copy for GDB/MinGW tooling; MSYS2 GCC does not emit Microsoft PDB files.

This folder is an independent Git repository. The `.gitignore` excludes build/release output, decoder exports and IQ captures; it does not affect the GGAK reference repository or GNU Radio.
