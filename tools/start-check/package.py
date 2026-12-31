#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""Puts a Windows or macOS Release build into one folder that starts without the build's machine.

Usage: package.py <build folder> <output folder>

  Windows  <output>/ZepraBrowser-test-win64.zip     zepra_browser.exe, its DLLs, resources/, legal/
  macOS    <output>/ZepraBrowser-test-macos.zip     ZepraBrowser.app with its libraries inside

For testing only: nothing is signed with a certificate, so both systems warn about the download.
"""
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# What the Linux packages ship too (installer/linux/common.sh)
RESOURCES = ["icons", "start", "whatsnew", "extensions", "web"]


def run(*command):
    return subprocess.run([str(c) for c in command], check=True, stdout=subprocess.PIPE, text=True).stdout


def copy_data(resources: Path, legal: Path):
    for name in RESOURCES:
        if (ROOT / "resources" / name).is_dir():
            shutil.copytree(ROOT / "resources" / name, resources / name)
    shutil.copytree(ROOT / "legal", legal, dirs_exist_ok=True)
    for name in ("LICENSE.md", "RELEASE_NOTES.md"):
        if (ROOT / name).is_file():
            shutil.copy2(ROOT / name, legal)


def windows(build: Path, out: Path):
    app = out / "ZepraBrowser"
    app.mkdir(parents=True)
    # The build puts the DLLs it needs beside the program (CMakeLists.txt): whether
    # that list is complete is one of the things the start check finds out
    shutil.copy2(build / "bin" / "zepra_browser.exe", app)
    for dll in (build / "bin").glob("*.dll"):
        shutil.copy2(dll, app)
    copy_data(app / "resources", app / "legal")
    print("DLLs:", ", ".join(sorted(p.name for p in app.glob("*.dll"))))
    shutil.make_archive(str(out / "ZepraBrowser-test-win64"), "zip", out, "ZepraBrowser")


def mac_libraries(binary: Path):
    """The libraries `binary` names that are not part of macOS."""
    names = [line.split(" (compatibility")[0].strip() for line in run("otool", "-L", binary).splitlines()[1:]]
    return [n for n in names if not n.startswith(("/usr/lib/", "/System/", "@executable_path/"))]


def macos(build: Path, out: Path):
    app = out / "ZepraBrowser.app"
    contents = app / "Contents"
    frameworks = contents / "Frameworks"
    (contents / "MacOS").mkdir(parents=True)
    frameworks.mkdir()
    program = contents / "MacOS" / "ZepraBrowser"
    shutil.copy2(build / "bin" / "zepra_browser", program)
    shutil.copy2(ROOT / "installer" / "macos" / "Info.plist", contents)
    (contents / "PkgInfo").write_text("APPL????")
    copy_data(contents / "Resources", contents / "Resources" / "legal")

    # Homebrew's libraries go into the bundle: most Macs do not have them
    rpaths = re.findall(r"cmd LC_RPATH\n.*\n\s+path (\S+)", run("otool", "-l", program))
    prefix = Path(run("brew", "--prefix").strip())
    search = [Path(r) for r in rpaths] + [prefix / "lib"]
    todo, done = [(program, program)], {}
    while todo:
        binary, original = todo.pop()
        for name in mac_libraries(binary):
            base = os.path.basename(name)
            if binary.parent == frameworks and base == binary.name:
                continue   # its own id
            if name.startswith(("@rpath/", "@loader_path/")):
                places = [original.parent] + search
                source = next((p / base for p in places if (p / base).exists()), None)
            else:
                source = Path(name)
            if source is None or not source.exists():
                raise SystemExit(f"error: {original} needs {name}, which was not found")
            source = source.resolve()
            if base not in done:
                target = frameworks / base
                shutil.copy(source, target)
                target.chmod(0o755)
                run("install_name_tool", "-id", f"@executable_path/../Frameworks/{base}", target)
                done[base] = source
                todo.append((target, source))
            run("install_name_tool", "-change", name, f"@executable_path/../Frameworks/{base}", binary)
    for library in frameworks.iterdir():
        run("codesign", "--force", "--sign", "-", library)
    run("codesign", "--force", "--sign", "-", app)
    print("Libraries in the app:", ", ".join(sorted(done)))
    for binary in [program, *sorted(frameworks.iterdir())]:
        if left := [n for n in mac_libraries(binary) if os.path.basename(n) != binary.name]:
            raise SystemExit(f"error: {binary.name} still needs {left}")
        minimum = re.search(r"minos (\S+)", run("otool", "-l", binary))
        print(f"  {binary.name}: needs macOS {minimum.group(1) if minimum else '?'} or newer")
    run("ditto", "-c", "-k", "--keepParent", app, out / "ZepraBrowser-test-macos.zip")


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    build, out = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    out.mkdir(parents=True, exist_ok=True)
    if sys.platform == "win32":
        windows(build, out)
    elif sys.platform == "darwin":
        macos(build, out)
    else:
        raise SystemExit("Linux packages are made by installer/linux/")


if __name__ == "__main__":
    main()
