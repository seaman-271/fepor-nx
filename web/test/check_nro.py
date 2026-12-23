#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Checks the structure of an NRO the way the Switch's loader and libnx's start code read it.

Usage: web/test/check_nro.py <fepor-nx.nro>
"""
import struct
import sys

d = open(sys.argv[1], "rb").read()
u32 = lambda o: struct.unpack_from("<I", d, o)[0]
i32 = lambda o: struct.unpack_from("<i", d, o)[0]
u64 = lambda o: struct.unpack_from("<Q", d, o)[0]
assert d[0x10:0x14] == b"NRO0", "magic"
size, bss = u32(0x18), u32(0x38)
segments = [(u32(0x20 + 8 * i), u32(0x24 + 8 * i)) for i in range(3)]
at = 0
for start, length in segments:
    assert start == at and length % 0x1000 == 0, "segments"
    at += length
assert at == size <= len(d) and bss % 0x1000 == 0, "size"
assert any(d[0x40:0x54]), "build id"

mod = u32(4)
assert d[mod:mod + 4] == b"MOD0" and mod < segments[0][1], "MOD0"
dynamic, bss_start, bss_end = (mod + i32(mod + 4 * i) for i in (1, 2, 3))
data_start = segments[2][0]
assert data_start <= dynamic < size, "dynamic section"
assert data_start <= bss_start <= bss_end <= size + bss, "bss"
assert not any(d[bss_start:size]), "bss is not empty"

tags = {}
while u64(dynamic):
    tags[u64(dynamic)] = u64(dynamic + 8)
    dynamic += 16
assert not tags.get(8) and not tags.get(2), "only RELR relocations expected"
entry, end = tags[36], tags[36] + tags[35]
relocations, where = 0, 0


def relocate(o):
    global relocations
    assert data_start <= o <= size - 8, "relocation outside the data"
    assert u64(o) <= size + bss, f"relocated pointer {u64(o):#x} points outside the program"
    relocations += 1


while entry < end:
    word = u64(entry)
    if word & 1:
        for bit in range(1, 64):
            if word >> bit & 1:
                relocate(where + 8 * (bit - 1))
        where += 8 * 63
    else:
        relocate(word)
        where = word + 8
    entry += 8

assert d[size:size + 4] == b"ASET", "assets"
icon, icon_size, nacp, nacp_size = (u64(size + 8 * i) for i in (1, 2, 3, 4))
assert d[size + icon:size + icon + 2] == b"\xff\xd8" and nacp_size == 0x4000
assert size + nacp + nacp_size == len(d), "asset size"
print(f"NRO ok: {len(d)} bytes, code {segments[0][1]:#x}, rodata {segments[1][1]:#x}, data {segments[2][1]:#x}, "
      f"bss {bss:#x}, {relocations} relocations, title {d[size + nacp:size + nacp + 40].split(bytes(1))[0].decode()!r}")
