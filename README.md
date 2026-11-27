# MaiRaw

**Lossless compression for camera RAW files.** Photos about half the size, restored bit for bit.

MaiRaw turns a camera RAW file into a `.mair` archive and back. The restored file is byte-identical to
the original (same SHA-256), and every archive is decoded and checked before it is written.

📄 **[Presentation (PDF)](docs/MaiRaw-presentation.pdf)**

> **Status: 0.1 preview.** The `.mair` format is not frozen yet. Version 1.0 will come with a written
> specification and reference test files. Until then, keep your originals.

## Results

Measured on Sony ARW files that were held out during the whole development (never used for tuning):

| | Size |
|---|---:|
| Original ARW files | 367.6 MB |
| MaiRaw `.mair` | 163.7 MB |
| **Reduction** | **−55%** |

Speed on a desktop PC: about **1 s to compress** and **0.9 s to restore** a 121 MB RAW file,
verification included.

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

## Usage

```
mairaw pack   photo.ARW photo.mair
mairaw unpack photo.mair photo.ARW
mairaw pack-dir   DIR OUT      # every file in DIR
mairaw unpack-dir DIR OUT
```

## Build

Any C11 compiler. The reference build uses [zig cc](https://ziglang.org):

```
sh build.sh                            # native build
sh build.sh x86_64-linux-gnu mairaw    # cross builds
sh build.sh aarch64-macos   mairaw
sh build.sh x86_64-windows  mairaw.exe
```

## Roadmap

1. Format 1.0: frozen specification and reference test files
2. C library, to build MaiRaw into other software
3. Tools: command line and a simple interface
4. Integrations: NAS and backup software
5. Public benchmarks on large corpora

## Support the project

MaiRaw is free and will stay free. If it saves you disk space, you can support its development
through **GitHub Sponsors** (the *Sponsor* button at the top of this page).

## License

[Apache License 2.0](LICENSE).
