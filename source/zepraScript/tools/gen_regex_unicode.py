#!/usr/bin/env python3
"""Writes regex/regex_unicode_data.inc: the Unicode tables of the regex engine.

Usage: gen_regex_unicode.py [test262 checkout] > ../regex/regex_unicode_data.inc
       (default checkout: ~/.cache/zepra/test262, the one tools/test262 uses)

Two sources, no ICU and no download:

  * Property sets (General_Category, Script, Script_Extensions, the binary
    properties and the properties of strings) come from test262's generated
    property-escape tests, which list every code point of every property for
    the Unicode version the suite is pinned to. The tables are therefore the
    ones the conformance tests expect.
  * Case mappings come from Python's unicodedata (its Unicode version is
    written into the output): simple case folding for the u and v flags, and
    the single-code-unit toUpperCase mapping that patterns without them use.

Format of the property data: one byte stream of LEB128 numbers. A code point
set is `count` pairs (gap since the end of the previous range, length - 1).
A set of strings is `count` strings, each a length and its code points.
"""

import glob
import os
import re
import sys
import unicodedata

KIND_GC, KIND_BINARY, KIND_SCRIPT, KIND_SCRIPT_EXTENSIONS = range(4)


def leb128(n):
    out = []
    while True:
        byte = n & 0x7F
        n >>= 7
        if n:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return out


def normalise(ranges):
    merged = []
    for lo, hi in sorted(ranges):
        if merged and lo <= merged[-1][1] + 1:
            merged[-1][1] = max(merged[-1][1], hi)
        else:
            merged.append([lo, hi])
    return merged


def code_point_set(text):
    """The first buildString({...}) of a generated test: what \\p{...} matches."""
    start = text.index("const matchSymbols = buildString({")
    end = text.index("});", start)
    block = text[start:end]
    lone_start = block.index("loneCodePoints:")
    ranges_start = block.index("ranges:")
    lone = [int(h, 16) for h in re.findall(r"0x([0-9A-Fa-f]+)", block[lone_start:ranges_start])]
    pairs = [int(h, 16) for h in re.findall(r"0x([0-9A-Fa-f]+)", block[ranges_start:])]
    assert len(pairs) % 2 == 0
    ranges = [[c, c] for c in lone] + [[pairs[i], pairs[i + 1]] for i in range(0, len(pairs), 2)]
    return normalise(ranges)


def names_of(text, base):
    """(kind, name) for every spelling of the property the test uses."""
    out = set()
    for expression in re.findall(r"\\p\{([^}]+)\}", text):
        if "=" in expression:
            key, value = expression.split("=", 1)
            kind = {"General_Category": KIND_GC, "gc": KIND_GC, "Script": KIND_SCRIPT, "sc": KIND_SCRIPT,
                    "Script_Extensions": KIND_SCRIPT_EXTENSIONS, "scx": KIND_SCRIPT_EXTENSIONS}[key]
            out.add((kind, value))
        elif base.startswith("General_Category_-_"):
            out.add((KIND_GC, expression))
        else:
            out.add((KIND_BINARY, expression))
    return out


def js_string(literal):
    """The code points of a JavaScript string literal's body."""
    out = []
    i = 0
    while i < len(literal):
        if literal[i] != "\\":
            out.append(ord(literal[i]))
            i += 1
        elif literal[i + 1] == "u" and literal[i + 2] == "{":
            end = literal.index("}", i)
            out.append(int(literal[i + 3:end], 16))
            i = end + 1
        elif literal[i + 1] == "u":
            out.append(int(literal[i + 2:i + 6], 16))
            i += 6
        elif literal[i + 1] == "x":
            out.append(int(literal[i + 2:i + 4], 16))
            i += 4
        elif literal[i + 1] in "\\\"'":
            out.append(ord(literal[i + 1]))
            i += 2
        else:
            raise ValueError(literal)
    # Two \uXXXX halves written one after the other are one code point
    joined = []
    for c in out:
        if joined and 0xD800 <= joined[-1] <= 0xDBFF and 0xDC00 <= c <= 0xDFFF:
            joined[-1] = 0x10000 + ((joined[-1] - 0xD800) << 10) + (c - 0xDC00)
        else:
            joined.append(c)
    return tuple(joined)


def string_set(text):
    start = text.index("matchStrings: [")
    end = text.index("\n  ]", start)
    return sorted(set(js_string(s) for s in re.findall(r'"((?:[^"\\]|\\.)*)"', text[start:end])))


def simple_fold(c):
    """CaseFolding.txt status C or S, the code point itself when there is none."""
    # S mappings of code points whose casefold() is a longer F mapping and
    # whose lower case is not the S mapping
    special = {0x1FD3: 0x0390, 0x1FE3: 0x03B0, 0xFB05: 0xFB06}
    if c in special:
        return special[c]
    ch = chr(c)
    folded = ch.casefold()
    if len(folded) == 1:
        return ord(folded)
    lower = ch.lower()
    return ord(lower) if len(lower) == 1 else c


def legacy_upper(c):
    """Canonicalize without the u flag (ECMA-262 22.2.2.7.3)."""
    upper = chr(c).upper()
    if len(upper) != 1 or ord(upper) > 0xFFFF:
        return c
    if c >= 128 and ord(upper) < 128:
        return c
    return ord(upper)


def emit_bytes(name, data):
    print("static const uint8_t %s[] = {" % name)
    for i in range(0, len(data), 32):
        print("    " + ",".join(str(b) for b in data[i:i + 32]) + ",")
    print("};")


def emit_pairs(name, pairs):
    print("static const CasePair %s[] = {" % name)
    for i in range(0, len(pairs), 6):
        print("    " + " ".join("{0x%X,0x%X}," % p for p in pairs[i:i + 6]))
    print("};")


def main():
    root = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else "~/.cache/zepra/test262")
    generated = os.path.join(root, "test/built-ins/RegExp/property-escapes/generated")
    files = sorted(glob.glob(os.path.join(generated, "*.js")))
    if not files:
        sys.exit("no generated property-escape tests under " + generated)

    data = []
    offsets = {}       # the ranges of a set -> (offset, count); equal sets are stored once
    entries = []       # (kind, name, offset, count)
    version = None
    for path in files:
        text = open(path, encoding="utf-8").read()
        found = re.search(r"Unicode v([0-9.]+)", text)
        if found:
            version = found.group(1)
        base = os.path.basename(path)[:-3]
        ranges = code_point_set(text)
        key = tuple(map(tuple, ranges))
        if key not in offsets:
            offsets[key] = (len(data), len(ranges))
            previous_end = 0
            for lo, hi in ranges:
                data += leb128(lo - previous_end)
                data += leb128(hi - lo)
                previous_end = hi
        offset, count = offsets[key]
        for kind, name in names_of(text, base):
            entries.append((kind, name, offset, count))
    entries.sort()
    assert len(set((k, n) for k, n, _, _ in entries)) == len(entries)

    string_data = []
    string_entries = []  # (name, offset, count)
    sets = {}
    for path in sorted(glob.glob(os.path.join(generated, "strings", "*.js"))):
        base = os.path.basename(path)[:-3]
        if "-negative-" in base:
            continue
        sets[base] = string_set(open(path, encoding="utf-8").read())
    # RGI_Emoji is the union of the other six, so it is not stored
    union = sorted(set(s for name, strings in sets.items() if name != "RGI_Emoji" for s in strings))
    assert union == sets["RGI_Emoji"], "RGI_Emoji is no longer the union of the other properties of strings"
    for name in sorted(sets):
        if name == "RGI_Emoji":
            continue
        string_entries.append((name, len(string_data), len(sets[name])))
        for s in sets[name]:
            string_data += leb128(len(s))
            for c in s:
                string_data += leb128(c)

    folds = [(c, simple_fold(c)) for c in range(0x110000) if not 0xD800 <= c <= 0xDFFF and simple_fold(c) != c]
    uppers = [(c, legacy_upper(c)) for c in range(0x10000) if not 0xD800 <= c <= 0xDFFF and legacy_upper(c) != c]

    print("// Generated by tools/gen_regex_unicode.py. Do not edit.")
    print("// Property sets: Unicode %s (from test262's generated property-escape tests)." % version)
    print("// Case mappings: Unicode %s (Python unicodedata)." % unicodedata.unidata_version)
    print()
    emit_bytes("kPropertyData", data)
    print()
    print("// Sorted by kind, then by name in byte order")
    print("static const PropertyEntry kProperties[] = {")
    for kind, name, offset, count in entries:
        print('    {"%s", %d, %d, %d},' % (name, kind, offset, count))
    print("};")
    print()
    emit_bytes("kStringData", string_data)
    print()
    print("static const StringPropertyEntry kStringProperties[] = {")
    for name, offset, count in string_entries:
        print('    {"%s", %d, %d},' % (name, offset, count))
    print("};")
    print()
    print("// Simple case folding: (code point, what it folds to), by code point")
    emit_pairs("kSimpleFold", folds)
    print()
    print("// toUpperCase of one UTF-16 code unit, by code unit")
    emit_pairs("kLegacyUpper", uppers)


if __name__ == "__main__":
    main()
