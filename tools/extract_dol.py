#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Copy main.dol out of a GameCube disc image (.iso/.gcm/.rvz).

Usage: tools/extract_dol.py <game.iso|game.rvz> <main.dol>
"""
import hashlib
import struct
import sys

from disc_image import DiscError, open_disc

EXPECT = "9d00d7d407750b82cb1cfccc56f8aa8a89cc8851"  # USA (GFEE01)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    with open(sys.argv[1], "rb") as f:
        try:
            disc = open_disc(f)
            if disc.read(0, 6) != b"GFEE01":
                sys.exit("extract_dol: this is not an .iso or .rvz of the USA disc (GFEE01)")
        except DiscError as error:
            sys.exit(f"extract_dol: {error}")
        start = struct.unpack(">I", disc.read(0x420, 4))[0]
        head = disc.read(start, 0x100)
        offsets = struct.unpack(">18I", head[:0x48])
        sizes = struct.unpack(">18I", head[0x90:0xD8])
        dol = disc.read(start, max(o + s for o, s in zip(offsets, sizes)))
    if hashlib.sha1(dol).hexdigest() != EXPECT:
        sys.exit("extract_dol: main.dol differs from the known USA version (modified disc?)")
    with open(sys.argv[2], "wb") as f:
        f.write(dol)
    print(f"main.dol: {len(dol)} bytes, SHA-1 OK")


if __name__ == "__main__":
    main()
