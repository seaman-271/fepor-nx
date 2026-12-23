#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Copy main.dol out of a plain GameCube disc image (.iso/.gcm).

Usage: tools/extract_dol.py <game.iso> <main.dol>
"""
import hashlib
import struct
import sys

EXPECT = "9d00d7d407750b82cb1cfccc56f8aa8a89cc8851"  # USA (GFEE01)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    with open(sys.argv[1], "rb") as f:
        if f.read(6) != b"GFEE01":
            sys.exit("extract_dol: this is not a plain image of the USA disc (GFEE01)")
        f.seek(0x420)
        start = struct.unpack(">I", f.read(4))[0]
        f.seek(start)
        head = f.read(0x100)
        offsets = struct.unpack(">18I", head[:0x48])
        sizes = struct.unpack(">18I", head[0x90:0xD8])
        f.seek(start)
        dol = f.read(max(o + s for o, s in zip(offsets, sizes)))
    if hashlib.sha1(dol).hexdigest() != EXPECT:
        sys.exit("extract_dol: main.dol differs from the known USA version (modified disc?)")
    with open(sys.argv[2], "wb") as f:
        f.write(dol)
    print(f"main.dol: {len(dol)} bytes, SHA-1 OK")


if __name__ == "__main__":
    main()
