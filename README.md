# Zepra Browser

<div align="center">
  <img src="resources/icons/zepra.svg" alt="Zepra Browser Logo" width="128" />
</div>

ZepraBrowser is a cutting-edge, high-performance web browser designed exclusively for NeolyxOS.

## The KetiveeAI Ecosystem

ZepraBrowser is part of a larger ecosystem of independent tools and technologies developed by KetiveeAI:

- **ZebraScript**: Our custom-built, high-performance JavaScript engine. It powers the core of ZepraBrowser with multi-tier JIT compilation, advanced GC, and a highly parallelized architecture—built entirely without legacy dependencies like V8, SpiderMonkey, WebKit, or Blink.
- **NXRender**: Our proprietary, minimal-overhead graphics rendering pipeline designed specifically for NeolyxOS to construct lightning-fast graphical interfaces.
- **NXSVG**: A specialized vector graphics rasterizer supporting native, hardware-accelerated SVG parsing and rendering.
- **NeolyxOS**: The core operating system architecture these secure, highly-optimized tools are built upon.
- **HiiFie**: Associated KetiveeAI technology.

## Building (Linux)

```bash
git clone --recursive https://github.com/ketiveezepra/Zepra.git
cd Zepra
./build.sh            # Debug build into build_ninja/
./build.sh release    # Release build (use this to try or demo the browser)
./build.sh --test     # build, then run the test suite
./build_ninja/bin/zepra_browser https://en.wikipedia.org
```

Needs CMake, Ninja, a C++20 compiler and pkg-config, plus the development packages the CI workflow installs
(on Ubuntu: `libx11-dev libxrandr-dev libgl-dev libglu1-mesa-dev libfreetype-dev libharfbuzz-dev libwebp-dev
libssl-dev libcurl4-openssl-dev zlib1g-dev`). `./build.sh` fetches the NXNet submodule when the clone was made
without `--recursive`, and works from any folder. `./build.sh rebuild` starts from an empty build folder;
`./build.sh --help` lists every option.

`zepra_browser --recovery` starts the browser for NeolyxOS Rescue: a temporary profile that is deleted on quit,
with no session restore, extensions or updates. See [`docs/neolyxos/recovery-mode.md`](docs/neolyxos/recovery-mode.md).

## Documentation

For architectural details, development guides, and deeper dives into the engine's subsystems, please refer to the files in the [`docs/`](docs/) directory. We highly recommend reviewing the architecture overview for details on the engine's multi-tier JIT, GC, and memory layouts.

## Community & License

ZepraBrowser & ZebraScript are licensed under the KetiveeAI Public License (KPL-2.0).

Please review the following documents before participating:

- [KetiveeAI Public License (KPL 2.0)](LICENSE)
- [Contributing Guidelines & Engineering Manual](CONTRIBUTING.md)
- [Code of Conduct](CODE_OF_CONDUCT.md)

## Contact

**KetiveeAI**
Email: license@ketivee.com
Website: https://about.ketivee.com
GitHub: https://github.com/KetiveeAI

---
