#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Let the generated game code run with or without the 16:9 patch.

usage: aspect_switch.py <code generated from the original dol> <code generated from the patched dol>

The recompiler sees the game after gecko_wide.py has changed it. Every line that
the patch changed becomes a choice between the changed and the original line, by
::fepor::wide_screen. The second folder is changed in place.
"""
import difflib
import pathlib
import re
import sys

# Functions with lines of the patch.
PATCHED = """8004ddb8 80056b0c 8006826c 800723d4 8007cb3c 80085360 8008f400 8009a67c 8009a76c 800a60a4 800a82b0
800aea74 800b8ba8 800b8cb0 800e273c 8011a2fc 80125624 801328a4 8016562c 8016e0e4 8018de24 80190b00 801b3dc8
801eb98c""".split()

# Code that the patch put into free memory: the port makes it from three branches.
ADDED = [
    ("80003c00", r"((?:    f\[[34]\] = fill\(ldfs\(m, \(r\[2\] \+ 0xffffb4a[04]u\)\)\);\n){2})",
     r"    if (::fepor::wide_screen) {\n\1    }\n"),
    ("80003c0c", r"(    cr\[0\] = cmp_u\(r\[3\], 608u, xer\.so\);\n)    if \(!cr\[0\]\.eq\) \{\n",
     r"\1    if (!cr[0].eq || !::fepor::wide_screen) {\n"),
    ("80003c24", r"(    r\[7\] = r\[7\] \+ 0x59u;\n    r\[12\] = 0x10u;\n)    st16\(m, \(r\[29\] \+ 0x114u\), \(uint16_t\)r\[12\]\);\n",
     r"    if (::fepor::wide_screen) {\n\1    }\n"
     r"    st16(m, (r[29] + 0x114u), (uint16_t)(::fepor::wide_screen ? r[12] : r[0]));\n"),
]


def functions(folder):
    """address -> (file, text of the function)"""
    found = {}
    for path in sorted(pathlib.Path(folder).glob("unit_*.cpp")):
        text = path.read_text()
        for m in re.finditer(r"(?m)^void f_([0-9a-f]{8})\(Context& __restrict c\) \{\n.*?^\}\n", text, re.S):
            found[m[1]] = (path, m[0])
    return found


def merge(old, new):
    a, b = old.splitlines(True), new.splitlines(True)
    out = []
    for kind, a0, a1, b0, b1 in difflib.SequenceMatcher(None, a, b, False).get_opcodes():
        if kind == "equal":
            out += b[b0:b1]
        else:
            if a1 - a0 != b1 - b0:
                sys.exit("not a line for a line:\n" + "".join(b[b0:b1]))
            out += ["    if (::fepor::wide_screen) {\n", *b[b0:b1], "    } else {\n", *a[a0:a1], "    }\n"]
    return "".join(out)


def replace(path, before, after):
    text = path.read_text()
    if text.count(before) != 1:
        sys.exit(f"{path}: function not found once")
    if '#include "fepor/port_hooks.h"' not in text:
        text = text.replace('#include "functions.h"\n', '#include "functions.h"\n#include "fepor/port_hooks.h"\n', 1)
        if "port_hooks.h" not in text:
            sys.exit(f"{path}: no place for the include")
    path.write_text(text.replace(before, after))


def main(original, patched):
    a, b = functions(original), functions(patched)
    for address in PATCHED:
        path, text = b[address]
        if "wide_screen" in text:
            sys.exit("already done")
        replace(path, text, merge(a[address][1], text))
    for address, pattern, by in ADDED:
        path, text = b[address]
        changed, count = re.subn(pattern, by, text)
        if count != 1:
            sys.exit(f"{address}: not as expected")
        replace(path, text, changed)
    print(f"{len(PATCHED) + len(ADDED)} functions")


main(*sys.argv[1:])
