# Zepra on NeolyxOS

Status of the NeolyxOS port, how to build and test it, and what NeolyxOS
still has to provide. The plan this follows has two phases: phase 1 is work
inside Zepra that can be checked on Linux, and phase 2 is work inside
NeolyxOS (a C++ runtime and a few kernel and SDK additions).

## Status (phase 1, first part)

| Part | State | Where |
|---|---|---|
| OS detection (`ZEPRA_OS_NEOLYX`, checked before `__linux__`; unknown OS is an error) | Done | `source/platform/include/zepra/os/os.h`, used by `platform_compat.h`; `zepraScript/config.hpp` has a NeolyxOS branch |
| `zepra::os` layer: files, paths, time, random, memory, threads, log, TCP, DNS | Done for Linux and NeolyxOS; not used by the browser yet | `source/platform/include/zepra/os/`, `source/platform/src/os/` |
| Single-thread mode (`ZEPRA_SINGLE_THREAD`, `ZEPRA_THREAD_LOCAL`, `TaskQueue`) | Done in `zepra/os/thread.h`; call sites not converted | `thread.h` |
| UDP DNS client (packet builder and hostile-input parser) | Done, unit and mutation tested | `zepra/os/dns_message.h`, used by `os_neolyx.cpp` `resolve()` |
| Software renderer `SoftContext` (GpuContext API on the CPU) | Done: rectangles, rounded rectangles, gradients, paths, strokes, circles, clips (rectangle, rotated, rounded), transforms, textures, render targets, blend modes, `readPixels`, damage tracking | `source/nxrender-cpp/nxgfx/soft/` |
| Text without FreeType | Built-in 5x7 bitmap font (ASCII) as a fallback, pluggable `TextRenderer` | `nxgfx/soft/bitmap_font.*` |
| NeolyxOS window backend (`NeolyxPlatform`, libnxwindow) | Done, unit tested on Linux against a fake libnxwindow | `source/nxrender-cpp/platform/neolyx/` |
| Headless backend (PPM frames, scripted events) | Done | `source/nxrender-cpp/platform/headless_soft.*` |
| Smoke program `zepra-soft-smoke` (prints `RESULT: PASS`) | Runs on Linux; compiles for NeolyxOS; links once the C++ runtime exists | `source/neolyx/` |
| Toolchain file, `ZEPRA_TARGET_NEOLYXOS`, feature switches | Done | `cmake/toolchains/neolyxos-x86_64.cmake` (`neolyxos.cmake` includes it), `cmake/neolyx/ZepraFeatures.cmake` |
| Linker script for C++ apps | Done, link-tested with the host toolchain | `cmake/neolyx/zepra_nxapp.ld` |
| ELF checker, app bundle generator | Done, tested | `tools/neolyx/check_elf.sh`, `tools/neolyx/package_app.sh` |
| OS isolation lint | Done (77 files allowlisted, the list only shrinks) | `tools/neolyx/check_os_isolation.sh` |
| The browser itself (HTML, CSS, JS) on NeolyxOS | **Not yet** | see "Next steps in Zepra" |

What runs on NeolyxOS once phase 2 item N1 exists: `zepra-soft-smoke` (installed
as `/apps/Zepra`) opens a window, draws the start-page scene with the software
renderer, checks its pixels, and prints `RESULT: PASS` on the serial log. It
does not load HTML yet: the browser draws pages through `GpuContext` (OpenGL),
which still has to be split into an interface with `SoftContext` behind it.

## Layout

```
cmake/toolchains/neolyxos-x86_64.cmake   toolchain (neolyxos.cmake includes it)
cmake/neolyx/ZepraFeatures.cmake         ZEPRA_RENDER_GL, ZEPRA_ENABLE_* switches
cmake/neolyx/zepra_nxapp.ld              linker script for C++ apps
source/platform/include/zepra/os/        os.h fs.h paths.h time.h random.h memory.h
                                         thread.h log.h net.h dns_message.h
source/platform/src/os/                  os_common.cpp os_posix.cpp os_neolyx.cpp
                                         dns_message.cpp neolyx_cxxabi.cpp
                                         neolyx_c_headers.h
source/nxrender-cpp/nxgfx/soft/          SoftContext, Framebuffer, bitmap font
source/nxrender-cpp/platform/            soft_present.h (SoftwarePresenter),
                                         headless_soft.*, neolyx/ (backend, keymap,
                                         libnxwindow declarations, factory)
source/neolyx/                           CMake targets, start scene, smoke program,
                                         bundle/start.html
tools/neolyx/                            check_elf.sh package_app.sh hello_nx.cpp
                                         nxwindow_abi_check.sh check_os_isolation.sh
                                         and their tests
test/neolyx/                             neolyx_port_tests, fake libnxwindow,
                                         golden image, event script
```

CMake targets: `zepra_os`, `nxsoft` (software renderer and headless platform;
no OpenGL, FreeType or HarfBuzz), `nxsoft_neolyx` (window backend),
`zepra_start_scene`, `zepra-soft-smoke` (named `zepra` in a NeolyxOS build).

## Building

### Linux (unchanged default build, plus the port's tests)

```sh
cmake -G Ninja -B build -DCMAKE_BUILD_TYPE=Release -DUSE_NXRENDER=ON
cmake --build build --parallel 6
ctest --test-dir build/test -R Neolyx --output-on-failure
```

`-DNEOLYXOS_ROOT=/me/dev/NEOLYXOS/neolyx-os` adds `NeolyxNxwindowAbiCheck`,
which compares Zepra's copy of the libnxwindow declarations with the SDK's.

Watch the software renderer and the event loop without a window:

```sh
build/bin/zepra-soft-smoke --backend=headless --frames-dir=/tmp/frames --smoke
build/bin/zepra-soft-smoke --backend=headless --frames-dir=/tmp/frames \
    --events=test/neolyx/resize_close.events
```

`-DZEPRA_SINGLE_THREAD=ON` builds the Linux tree with the single-thread
primitives; `zepra-soft-smoke` then contains no `pthread_create`.

### NeolyxOS: compile check (today)

```sh
cmake -G Ninja -S . -B build-neolyx \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/neolyxos-x86_64.cmake \
  -DNEOLYXOS_ROOT=/me/dev/NEOLYXOS/neolyx-os -DCMAKE_BUILD_TYPE=MinSizeRel
cmake --build build-neolyx --parallel 6
```

Without `NEOLYXOS_CXXRT` the host's C++ standard library headers stand in for
the missing runtime: every library is built with the NeolyxOS flags
(`-U__linux__ -D__neolyx__ -mno-avx -mno-red-zone -fno-pie`), the smoke program
is compiled but not linked. The result references only `nxsys_*`, `nxw_*`, C
functions that nxlibc already exports, and the C++ runtime (`__cxa_*`,
`_Unwind_Resume`, `__gxx_personality_v0`, `std::` symbols). It references no
`pthread_*`, `mmap` or `getaddrinfo`, and contains no AVX instructions.
Two glibc names (`__isoc23_strtol`, `__libc_single_threaded`) come from the
host headers in this mode only and go away with a real runtime.

The root `CMakeLists.txt` stops after `source/neolyx` in a NeolyxOS build:
the rest of the browser does not build for NeolyxOS yet.

### NeolyxOS: full build (after phase 2 item N1)

```sh
cmake -G Ninja -S . -B build-neolyx \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/neolyxos-x86_64.cmake \
  -DNEOLYXOS_ROOT=/me/dev/NEOLYXOS/neolyx-os -DNEOLYXOS_CXXRT=<C++ runtime sysroot> \
  -DCMAKE_BUILD_TYPE=MinSizeRel
cmake --build build-neolyx --parallel 6
tools/neolyx/check_elf.sh build-neolyx/bin/zepra
tools/neolyx/package_app.sh build-neolyx
```

The sysroot must hold `include/c++/v1` and `lib/libc++.a`, `libc++abi.a`,
`libunwind.a`. Link order: nxlibc `crt0.o`, objects, Zepra libraries,
`libnxwindow.a`, the C++ runtime, `libnxc.a`, `libgcc`.

`check_elf.sh` checks: ELF64 x86-64, `ET_EXEC`, no `PT_INTERP`/`PT_DYNAMIC`,
`PT_TLS` absent or empty, every `PT_LOAD` inside `[0x1000000, 0x0FF7F000)`,
at most 64 MB, no AVX/VEX instructions.

`package_app.sh` writes `build-neolyx/package/Zepra.app/` (`bin/zepra` stripped,
`manifest.npa`, `resources/start.html`, the app icon `resources/zepra.nxi`, a
`Makefile` for `build_all.sh`) and
`image-apps.line`, and reports the size against the 64 MB spawn limit and
the 64 MB FAT32 image. `config/image-apps.list` installs one file per line,
so only the program reaches the image (as `/apps/Zepra`); resources must be
built into the program until NeolyxOS installs app folders.

## Build options

Declared in `cmake/neolyx/ZepraFeatures.cmake`. All default to ON (today's
build); a NeolyxOS build turns all of them OFF. An OFF switch reaches the code
as `ZEPRA_<NAME>=0`; ON passes nothing, so the default build is unchanged.

| Option | Honoured by the code yet? |
|---|---|
| `ZEPRA_TARGET_NEOLYXOS` | Yes: only `source/neolyx` is built |
| `ZEPRA_SINGLE_THREAD` | `zepra/os/thread.h` only |
| `ZEPRA_RENDER_GL` | No (the GL renderer is not optional yet) |
| `ZEPRA_ENABLE_JIT` | `config.hpp` already defaults it to 0 |
| `ZEPRA_ENABLE_WASM`, `_CONCURRENT_GC`, `_WORKERS`, `_MEDIA`, `_FFMPEG`, `_WEBGL`, `_WEBGPU`, `_DEVTOOLS`, `_AI_SIDEBAR`, `_PDF`, `_AUTH`, `_UPDATE_CHECKER`, `_HARFBUZZ` | No: declared for the subsystems to gate one at a time |
| `ZEPRA_TLS_BACKEND` (`openssl`, `nxtls`, `none`), `ZEPRA_FONT_BACKEND` (`freetype`, `bitmap`), `ZEPRA_PLATFORM_BACKEND` (`x11`, `headless`, `neolyx`) | Declared, not read yet |

## Design notes

- **One OS layer.** Only `source/platform/src/os/` may include OS headers.
  `os_neolyx.cpp` includes only `<nx/sys.h>` (through `neolyx_c_headers.h`,
  which maps the SDK's C11 `_Noreturn` and `_Static_assert` for C++).
- **Fail closed.** `randomBytes()` returns false on NeolyxOS (no `random.get`
  syscall); `protectExec()` returns false (no NX bit, no `mprotect`). DNS query
  ids fall back to a clock hash until `random.get` exists (a known spoofing
  weakness; HTTPS should wait for N4 anyway).
- **No mmap.** `reservePages()` is `aligned_alloc` on the 64 MB `brk` heap.
- **Sockets.** `recv` never blocks; `waitReadable()` cannot peek and returns 1
  after a 1 ms sleep. `connect` blocks up to 16 s inside the kernel.
- **Paths.** No environment: the profile is `/Users/<user>/Library/Application
  Support/Zepra` when `--user=<name>` names an existing `/Users/<name>`, else
  `/tmp/zepra`; fonts are `/System/Fonts` and `/Library/Fonts`. `--profile=`,
  `--cache=`, `--downloads=`, `--font-dir=` override.
- **Window backend.** libnxwindow gives one XRGB8888 buffer that keeps its
  contents and is busy from a commit until `NXW_EV_FRAME`. `presentSoftware()`
  copies only damaged rectangles (merged to at most 16), keeps the frame and
  its damage while the buffer is busy and presents it on `NXW_EV_FRAME`, and
  copies everything after a resize. Events: CONFIGURE gives Resize and
  Focus/Blur (the ACTIVE bit); CLOSE and DISCONNECTED give Close; buttons are
  diffed into MouseDown/MouseUp; the wheel is vertical and its sign is flipped
  to NXRender's; keys use PS/2 set 1 codes with the ASCII character (typed text
  rides on KeyDown, as on X11); OPEN_PATH gives FileDrop.
- **libnxwindow declarations.** Linux builds compile the backend against a copy
  of the libnxwindow 1.1 declarations (`platform/neolyx/nxwindow_api.h`, with
  attribution); NeolyxOS builds use the SDK's `nxwindow.h`. The ABI check
  compares 49 sizes, offsets and constants.
- **Linker script.** `zepra_nxapp.ld` follows the SDK's `nxapp.ld` but keeps
  `.eh_frame`, `.eh_frame_hdr`, `.gcc_except_table` and `.fini_array`, and fails
  the link when thread-local storage is present.
- **Smoke mode.** NeolyxOS's app drawer starts programs with no arguments, so
  `zepra-soft-smoke` on NeolyxOS treats "no arguments" as `--smoke`. This is a
  stop-gap; see "Open decisions".

## Next steps in Zepra (rest of phase 1)

In plan order; each should be its own pull request.

1. **GpuContext interface.** Rename the GL class to `GlContext`, add the abstract
   `GpuContext` with the API `SoftContext` already has, and a
   `createGpuContext(backend)`. `zepra_browser.cpp` (`g_nxGpu`) then holds a
   pointer. This is what lets the browser draw pages on NeolyxOS. It touches
   `zepra_browser.cpp`, which another workstream is editing, so it waits for
   that work to land.
2. **Move call sites to `zepra::os`**: `user_data.cpp`, `font_manager.cpp`,
   `text.cpp`, `font_fallback.cpp`, `media_environment.cpp`, `tab_suspender.cpp`,
   `heap/memory_pressure.cpp`, `utils/platform.cpp`, the crash handler and font
   paths in `zepra_browser.cpp`, then shrink `tools/neolyx/os_isolation_allowlist.txt`.
3. **Single-thread conversions**: `thread_pool.cpp`, `image_decoder.cpp`,
   detached threads in `zepra_browser.cpp`, `dns_resolver.cpp`, `nxmedia/player.cpp`,
   `heap/thread_manager.cpp`, `gc_conservative_scanner.cpp` (use `os::stackBounds()`),
   and `thread_local` to `ZEPRA_THREAD_LOCAL` (about 25 files).
4. **ZepraScript**: a `PageAllocator` on `os::reservePages`, `VirtualMemory.h`
   through it, a native stack limit for a 512 KB stack, and the JIT/WASM/GC
   switches in `source/zepraScript/CMakeLists.txt`.
5. **GL-only files** behind `ZEPRA_RENDER_GL`; a CPU tile path.
6. **Networking**: `os::net` in `http_client.cpp`, `nxhttp/client.cpp`,
   `connection_pool.cpp`, `websocket_client.cpp`; a TLS backend interface with
   `tls_nxtls.cpp` (send/recv over `os::net`, time from `os::unixSeconds()`,
   randomness from `os::randomBytes()`); CURL optional. NXNet is a submodule,
   so these are changes there.
7. **Fonts**: a `FontBackend` in `nxgfx/text/` (FreeType stays the default),
   HarfBuzz optional, `fontDirs()` from `os::paths`; `SoftContext::setTextRenderer`
   wired to it.
8. **Startup arguments** in the browser's `main` (`--profile=`, `--font-dir=`,
   `--backend=`, `--frames-dir=`, `--smoke`), and `PLATFORM_NEOLYX` for the
   media code after removing the invented hardware-decoder claims in
   `video_processor.cpp:207-222`.

## What NeolyxOS needs (phase 2)

Each item is a NeolyxOS change that needs the owner's sign-off.

| # | Item | Needed for | Found in phase 1 |
|---|---|---|---|
| N1 | **C++ runtime for apps**: libc++, libc++abi, LLVM libunwind on nxlibc (threads, localization, wide characters, filesystem and random_device off), or a hosted libstdc++ through an `x86_64-neolyx` GCC. clang is not installed on the build machine. | Linking anything C++ | `zepra-soft-smoke` needs `__cxa_*`, `__gxx_personality_v0`, `_Unwind_Resume` and `std::` symbols |
| N2 | **nxlibc for C++**: `__cplusplus` guards for `_Noreturn`/`_Static_assert` in `nx/sys.h`, `nx_ipc.h`, `nxwin_proto.h` (Zepra works around this in `neolyx_c_headers.h`); `__cxa_atexit` run by `exit()`; `dl_iterate_phdr` or `_dl_find_object` for the unwinder; `wchar.h`/`uchar.h` stubs; `__stack_chk_fail` | Building and linking C++ | |
| N3 | **C++ app linker script** keeping the exception tables, or approval for `cmake/neolyx/zepra_nxapp.ld` | Exceptions | |
| — | **SDK include layout**: `kernel/include/core` has its own `syscall.h` and `memory.h`; added with `-I` they hide the C library's and break libstdc++ (`SYS_futex`). Zepra adds those folders with `-idirafter`. Moving the nxwindow headers' dependencies to a separate SDK include folder would avoid it. | Any C++ app using `nxwindow.h` | Yes |
| N4 | `random.get` (57) with RDRAND/RDSEED | HTTPS, `crypto.getRandomValues`, DNS ids | `os::randomBytes()` returns false until then |
| N5 | `sock.poll`, `sock.setopt`, `net.resolve`; sockets waitable in `obj.wait` | No 16 s freezes, no polling | |
| N6 | nxtls and nxcrypto packaged for apps, plus a root CA bundle | HTTPS | |
| N7 | anonymous `mmap`, or a heap larger than 64 MB | Large pages | |
| N8 | User threads, FS base/TLS, futex | Multi-threaded Zepra (later) | |
| N9 | `EFER.NXE` and W^X, `mprotect` | A JIT, if ever | |
| N10 | Window protocol 1.2: clipboard, cursor shapes, Unicode text input, horizontal wheel | Copy and paste, cursors, non-ASCII typing | |
| N11 | Environment passing (optional) | | |
| N12 | Boot image larger than 64 MB, or a data partition for `/apps` | The full browser | |
| N13 | Install line in `config/image-apps.list` (from `package_app.sh`), optionally a dock entry; installing an app folder, not one file, for resources | Installing Zepra | |
| N14 | Retire `kernel/browser_session.c` and boot-menu entry 5 | Rule compliance | |
| N15 | An audio service (later) | Media | |

Minimum for a first run of `zepra-soft-smoke`: N1, N2 (the `exit()`/atexit
part), N3 (or approval of Zepra's script), N13.

## Owner test checklist

Preconditions: this branch merged; N1 to N3 landed (C++ runtime, linker
script); OVMF, mtools, nc and qemu-system-x86_64 installed.

1. **Build NeolyxOS**
   ```sh
   cd /me/dev/NEOLYXOS/neolyx-os
   ./build_all.sh
   make -C sdk/libc
   make -C sdk/nxwindow           # also runs `make check`
   ```
2. **Build Zepra for NeolyxOS** (see "NeolyxOS: full build")
   ```sh
   cd <zepra checkout>
   cmake -G Ninja -S . -B build-neolyx -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/neolyxos-x86_64.cmake \
     -DNEOLYXOS_ROOT=/me/dev/NEOLYXOS/neolyx-os -DNEOLYXOS_CXXRT=<N1 sysroot> -DCMAKE_BUILD_TYPE=MinSizeRel
   cmake --build build-neolyx --parallel 6
   tools/neolyx/check_elf.sh build-neolyx/bin/zepra      # expect RESULT: PASS
   tools/neolyx/package_app.sh build-neolyx              # expect RESULT: PASS package
   ```
3. **Install**: copy `build-neolyx/package/Zepra.app` to
   `/me/dev/NEOLYXOS/neolyx-os/apps-prebuilt/Zepra.app`, append the line from
   `build-neolyx/package/image-apps.line` to `config/image-apps.list` (S2 block),
   run `./build_all.sh` (or `./rebuild_image.sh`) and watch for an image-size
   error.
4. **Headless smoke in QEMU**
   ```sh
   scripts/qemu_run.sh --run Zepra:240 --screenshot --out build/qemu-zepra
   ```
   Pass: exit status 0; `build/qemu-zepra/summary.txt` reports the run passed;
   `serial.log` has `RESULT: PASS` from Zepra; `screen.ppm` shows the Zepra
   window with the start scene: dark title bar with "Zepra", indigo-to-pink
   banner, rounded search box, red triangle, teal square.
5. **Interactive** (device options as in `scripts/qemu_run.sh` / `boot_test.sh`)
   ```sh
   qemu-system-x86_64 -enable-kvm -m 4G -smp 2 -bios /usr/share/ovmf/OVMF.fd \
     -drive file=neolyx.img,format=raw -serial stdio -netdev user,id=n0 -device e1000,netdev=n0
   ```
   - [ ] Zepra is in the app drawer and starts; the window has the desktop title bar.
   - [ ] Colours are right (XRGB order: the title bar is dark blue-grey, the dot green, the triangle red, not blue).
   - [ ] Resize the window up to the screen size: the scene is redrawn, nothing crashes.
   - [ ] Focus another window and come back: no crash, the window redraws.
   - [ ] Close button: the process exits cleanly (serial shows the exit status), no fault lines.
   - [ ] Serial shows `[zepra] software renderer, backend neolyx, <w>x<h>, profile /tmp/zepra`.

   Once the browser itself runs (after "Next steps" 1 to 8), also: page text in
   NX Sans, keyboard (ASCII typing, arrows, Home, End, PgUp, PgDn, Delete,
   Ctrl+L, Ctrl+R), mouse (hover, links, wheel, selection, in-process copy and
   paste), an `http://` page (expect up to 16 s freezes on unreachable hosts
   until N5), `https://` only after N4 and N6, memory under the 64 MB heap
   (or exit 251 with a logged reason), profile files under `/tmp/zepra` or
   `/Users/<user>/Library/Application Support/Zepra`, the JS console, and
   "not supported" for workers, WebGL and media.
6. **Regression**: `scripts/regression.sh` still passes and the image still fits.

Send back `serial.log`, `screen.ppm` and `summary.txt` from `build/qemu-zepra/`.

## Open decisions for the owner

- C++ runtime: libc++ (needs clang installed) or libstdc++ (needs a cross-GCC).
- May Zepra ship `zepra_nxapp.ld`, or wait for an SDK `nxapp_cxx.ld`?
- RDRAND before `random.get`: recommendation is no HTTPS until N4.
- Image size budget, and installing app folders (resources) rather than one file.
- How the drawer asks for a smoke run (today: no arguments means smoke mode on
  NeolyxOS; alternatives: a `/apps/Zepra.smoke` marker, or a drawer argument).
- Retiring `kernel/browser_session.c` and boot-menu entry 5.
