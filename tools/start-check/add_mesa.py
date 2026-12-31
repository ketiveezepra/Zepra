#!/usr/bin/env python3
# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
"""Puts Mesa's opengl32.dll and the DLLs it needs beside the program, in place of a graphics driver.

Usage: add_mesa.py <MSYS2 bin folder> <program folder>
"""
import shutil
import sys
from pathlib import Path

from package import dlls_named_in

source, app = Path(sys.argv[1]), Path(sys.argv[2])
# Mesa loads its driver by name, so no import table mentions it
todo = [n for n in ("opengl32.dll", "libgallium_wgl.dll") if (source / n).is_file()]
if "opengl32.dll" not in todo:
    raise SystemExit(f"error: no opengl32.dll in {source}")
added = []
while todo:
    name = todo.pop()
    if (app / name).exists():
        continue
    shutil.copy2(source / name, app)
    added.append(name)
    todo += [n for n in dlls_named_in(app / name) if (source / n).is_file() and n.lower() != "opengl32.dll"]
print("Mesa:", ", ".join(sorted(added)))
