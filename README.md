# MaiRaw

**Lossless compression for camera RAW files.** Photos about half the size, restored bit for bit.

MaiRaw turns a camera RAW file into a `.mair` archive and back. The restored file is byte-identical to
the original (same SHA-256), and every archive is decoded and checked before it is written.

📄 **[Presentation (PDF)](docs/MaiRaw-presentation.pdf)** · ⬇️ **[Download](https://github.com/link13k/mairaw/releases/latest)**

> **Status: 0.2 preview.** The `.mair` format is not frozen yet: files made with a preview may not open
> with version 1.0. Version 1.0 will come with a written specification and reference test files.
> Until then, keep your originals.

## Results

Sony ARW files held out during the whole development (never used for tuning), 4 files, 367.6 MB in total.
Same Windows PC for every tool; time is the average to compress one file.

| Tool | Compressed size | Saving | Time per file |
|---|---:|---:|---:|
| ZIP (Deflate, level 9) | 284.9 MB | −22.5% | 3.1 s |
| zstd −19 (multithreaded) | 262.5 MB | −28.6% | 10.7 s |
| xz −9e (LZMA2) | 226.1 MB | −38.5% | 37.1 s |
| 7-Zip −mx9 (LZMA2) | 225.4 MB | −38.7% | 18.3 s |
| **MaiRaw 0.2** | **163.7 MB** | **−55.5%** | **1.2 s** |

MaiRaw's time includes the full verification. Restoring takes about the same time.

## Download

Get the program for your system from the [latest release](https://github.com/link13k/mairaw/releases/latest):

| System | File |
|---|---|
| Windows (64-bit) | `mairaw-windows-x64.exe` |
| macOS (Apple Silicon) | `mairaw-macos-arm64` |
| macOS (Intel) | `mairaw-macos-x64` |
| Linux (x86-64) | `mairaw-linux-x64` |
| Linux (ARM64) | `mairaw-linux-arm64` |

The programs are not code-signed yet. On Windows, SmartScreen may warn you: click *More info* then
*Run anyway*. On macOS and Linux, run `chmod +x mairaw-*` first; on macOS also
`xattr -d com.apple.quarantine mairaw-macos-*`. Checksums are in `SHA256SUMS.txt`.

## Usage

**Drag and drop** (Windows): drop files or folders onto `mairaw-windows-x64.exe`.

| You drop | You get |
|---|---|
| `photo.ARW` | `photo.ARW.mair` |
| `photo.ARW.mair` | `photo.ARW` (identical to the original) |
| folder `Photos` | folder `Photos_mair` |
| folder `Photos_mair` | folder `Photos_restored` |

Existing files are never overwritten. The same works from a terminal: `mairaw PATH...`

**Command line**:

```
mairaw pack   photo.ARW photo.mair
mairaw unpack photo.mair photo.ARW
mairaw pack-dir   DIR OUT      # every file in DIR
mairaw unpack-dir DIR OUT
```

## Features

- **Lossless, verified**: every archive is decoded and compared to the original before it is kept.
  If a check fails, MaiRaw falls back to a safe mode, so no data is lost.
- **Camera support**: Sony ARW (uncompressed and lossless-compressed), including the embedded JPEG
  previews, which are recompressed losslessly too. Any other file is accepted in a generic mode.
- **One program**: 100% C, a single executable, no dependencies.
- **Every platform**: Windows, Linux and macOS.
- **Deterministic**: the same input gives the same `.mair` file on every machine. An OpenCL GPU is used
  when present, never required, and never changes the output.
- **Written from scratch**: every model is derived mathematically first, see
  [docs/DERIVATIONS.md](docs/DERIVATIONS.md) (in French).

## Build

Any C11 compiler. The reference build uses [zig cc](https://ziglang.org):

```
sh build.sh                                  # native build
sh build.sh x86_64-linux-gnu.2.17 mairaw     # cross builds
sh build.sh aarch64-macos         mairaw
sh build.sh x86_64-windows        mairaw.exe
```

## Roadmap

1. Format 1.0: frozen specification and reference test files
2. C library, to build MaiRaw into other software
3. Tools: a simple graphical interface
4. Integrations: NAS and backup software
5. Public benchmarks on large corpora

## Support the project

MaiRaw is free and will stay free. If it saves you disk space, you can support its development
through **GitHub Sponsors** (the *Sponsor* button at the top of this page).

## License

[Apache License 2.0](LICENSE).
