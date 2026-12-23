#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Apply the port's own changes (switch/port_edits.txt) to freshly generated game code.

Usage: tools/port_edits.py <edits.txt> <generated dir>
Every file is checked by SHA-256 before and after, and nothing is written unless all
of them match. Files that already have the changes are left alone.
"""
import hashlib
import os
import re
import sys


def sha(text):
    return hashlib.sha256(text.encode()).hexdigest()


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    edits, gen = sys.argv[1:3]
    files = []
    for line in open(edits, encoding="utf-8").read().split("\n"):
        if line.startswith("@ "):
            name, before, after = line[2:].split()
            files.append((name, before, after, []))
        elif line.startswith("|"):
            files[-1][3][-1][2].append(line[1:])
        elif line and not line.startswith("#"):
            files[-1][3].append((line[0], line[2:], []))
    done = {}
    for name, before, after, ops in files:
        path = os.path.join(gen, name)
        text = open(path, encoding="utf-8").read()
        if sha(text) == after:
            continue
        if sha(text) != before:
            sys.exit(f"port_edits: {name} is not the expected generated file. Use the USA disc and "
                     "the fepor-recomp commit named in the README.")
        lines = text.split("\n")
        # Line numbers refer to the original file: edit in place, then assemble.
        drop, insert = set(), {}
        for op, args, block in ops:
            if op == "%":
                first, last = map(int, args.split())
                for i in range(first - 1, last):
                    lines[i] = re.sub(r"\bpsq_(ld|st)\(", r"::fepor::battle_\1(", lines[i])
            elif op == "~":
                n, col, length, new = args.split(" ", 3)
                n, col, length = int(n) - 1, int(col), int(length)
                lines[n] = lines[n][:col] + new + lines[n][col + length:]
            elif op == "-":
                n, count = map(int, args.split())
                drop.update(range(n, n + count))
            elif op == "+":
                n, count = map(int, args.split())
                assert len(block) == count, (name, args)
                insert[n] = block
            else:
                sys.exit(f"port_edits: unknown edit {op!r}")
        out = list(insert.get(0, []))
        for n, line in enumerate(lines, 1):
            if n not in drop:
                out.append(line)
            out += insert.get(n, [])
        done[path] = "\n".join(out)
        if sha(done[path]) != after:
            sys.exit(f"port_edits: {name} came out wrong; nothing was written")
    for path, text in done.items():
        open(path, "w", encoding="utf-8").write(text)
    print(f"port_edits: {len(done)} files changed, {len(files) - len(done)} already done")


if __name__ == "__main__":
    main()
