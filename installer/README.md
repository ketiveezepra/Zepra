# Zepra Browser — Installer & Distribution Guide

> ⚠️ **Beta Release** — v0.1.0-beta

This directory contains the official installer scripts and package builders for all supported platforms.

---

## Quick Start

0.1.0-beta is released for Linux only. The Windows and macOS scripts are here for later releases and were not
checked for this one.

| Platform | Method | Command |
|---|---|---|
| **Windows** | GUI Installer | `powershell -ExecutionPolicy Bypass -File installer\windows\Install-ZepraBrowser.ps1` |
| **Windows** | Silent | `... Install-ZepraBrowser.ps1 -Silent` |
| **Linux** | .deb package | `sudo apt install ./dist/zepra-browser_0.1.0-beta_amd64.deb` |
| **Linux** | AppImage | `./dist/ZepraBrowser-0.1.0-beta-x86_64.AppImage` |
| **macOS** | DMG | Mount and drag to Applications |

---

## Building Distribution Packages

### Prerequisites

Build the browser first:
```bash
# Linux / macOS
./build.sh release

# Windows
cmake -G Ninja -B build-win -DCMAKE_BUILD_TYPE=Release
cmake --build build-win --parallel
```

### Windows — Create distributable .zip

```powershell
powershell -ExecutionPolicy Bypass -File installer\windows\build-installer.ps1
# Output: dist\ZepraBrowser-0.1.0-beta-win64.zip
```

### Linux — .deb and AppImage

```bash
./installer/linux/build-in-docker.sh    # builds both in an Ubuntu 24.04 container
./installer/linux/test-packages.sh      # checks both on a clean Ubuntu 24.04
# Output: dist/zepra-browser_0.1.0-beta_amd64.deb
#         dist/ZepraBrowser-0.1.0-beta-x86_64.AppImage
```

A package only runs on systems with the glibc it was built with or newer, so release
packages are built on Ubuntu 24.04: they run on Ubuntu 24.04, Debian 13 and later.
To package a build you already have, for this system, use `build-deb.sh [build folder]`
and `build-appimage.sh [build folder]`. They refuse a build that is not a Release build.

The version comes from the build (`ZEPRA_VERSION_STRING`). The `.deb` declares the
libraries the binary links. Sound, FFmpeg (H.264, HEVC, AAC) and the Noto fonts are
"recommended": apt installs them by default, and the browser starts without them.

### macOS — Build DMG

```bash
chmod +x installer/macos/build-dmg.sh
./installer/macos/build-dmg.sh
# Output: dist/ZepraBrowser-0.1.0-beta.dmg
```

---

## File Structure

```
installer/
├── windows/
│   ├── Install-ZepraBrowser.ps1      # WPF GUI installer (dark theme, EULA, progress)
│   ├── Uninstall-ZepraBrowser.ps1    # Clean uninstaller
│   └── build-installer.ps1           # Packages everything into a .zip
├── linux/
│   ├── build-in-docker.sh            # Builds both packages on Ubuntu 24.04
│   ├── build-deb.sh                  # .deb from a Release build
│   ├── build-appimage.sh             # AppImage from a Release build
│   ├── common.sh                     # What both packages contain
│   ├── test-packages.sh              # Install, start and uninstall on a clean system
│   ├── build-deps.txt                # Ubuntu packages needed to build
│   ├── install-zepra.sh              # Older interactive installer, not part of the beta
│   ├── zepra-browser.desktop         # Menu entry
│   └── zepra-browser.metainfo.xml.in # Software-centre metadata
└── macos/
    ├── build-dmg.sh                  # Creates .app bundle + .dmg
    └── Info.plist                    # App bundle metadata

legal/
├── EULA.md                           # Rich-text EULA (KetiveeAI)
└── EULA.txt                          # Plain-text EULA (embedded in installers)
```

---

## Install Locations

| Platform | Location |
|---|---|
| Windows | `C:\Program Files\KetiveeAI\ZepraBrowser\` |
| Linux (.deb) | `/opt/ketiveeai/zepra-browser/` |
| Linux (symlink) | `/usr/bin/zepra-browser` |
| macOS | `/Applications/ZepraBrowser.app` |

---

## Uninstalling

### Windows
- Via **Add/Remove Programs** → "Zepra Browser (Beta)"
- Or: `powershell -ExecutionPolicy Bypass -File "C:\Program Files\KetiveeAI\ZepraBrowser\Uninstall-ZepraBrowser.ps1"`

### Linux (.deb)
```bash
sudo apt remove zepra-browser
# or
sudo dpkg -r zepra-browser
```

### Linux (manual install)
```bash
sudo /opt/ketiveeai/zepra-browser/uninstall.sh
```

### macOS
Drag `ZepraBrowser.app` from Applications to Trash.

---

*Copyright © 2025-2026 KetiveeAI — Licensed under KPL-2.0*
