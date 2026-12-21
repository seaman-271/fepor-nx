#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Apply the 16:9 widescreen Gecko code to a GFEE01 main.dol.

Usage: tools/gecko_wide.py <main.dol> <out.dol>
Supports the code types used by this code: 04 (32-bit write) and 06 (byte string).
"""
import struct
import sys

GECKO = """
04007B48 4BFFC0B9
04007FFC 4BFFBC05
04008378 4BFFB889
04008724 4BFFB4DD
04008A94 4BFFB16D
0404DDC8 3BE0FFFF
04056B38 C022B4A0
040683FC C002B398
040723D4 386001D0
0407CB74 C022B4A0
0407CB7C C06288B8
0407CB80 FC801890
0407CBE0 C022B4A0
040854CC C022B4A0
04085538 C022B4A0
0408F42C 3B801000
0409A714 C042B4A0
0409A808 C042B4A0
040A60D0 38C001E8
040A60D8 38800040
040A82D4 C022B4A0
040A82DC C0429000
040AEAC8 C022B4A0
040AEB28 C022B4A0
040B8BC4 3B23004C
040B8CCC 3B43FFB4
040C6134 4BF3DACD
040C64B0 4BF3D751
040C6818 4BF3D3E9
040C6F14 4BF3CCED
040E27BC C022B4A0
040E27CC C0429388
040E27D4 C082B4A4
0410A378 4BEF9894
0411A35C 38E0FFA8
0411A37C B0FF000A
0411A384 B09F000E
0411A394 B09F0016
041257BC C022B4A0
041257C4 C04297AC
041257C8 C082B4A4
04130874 38A000A0
041308C8 38600108
041308D4 38A000E8
04130928 38600108
04130934 38A000E0
041328B0 386001C8
04142F34 4BEC0CF0
04165670 3860FFA8
04165674 38A0032C
0416E104 C022B4A0
0416E10C C0429ED4
0418E71C C022B4A0
0418E724 C062A240
0418E728 FC801890
0418E788 C022B4A0
04190B40 3884FFD0
041B4444 C022B4A0
041EB9EC 38E0FFA8
041EBA0C B0FF000A
041EBA14 B09F000E
041EBA24 B09F0016
04236BB4 C882B508
04369138 444B0000
04369420 444B0000
043697A4 440A0000
043697A8 43F10000
04369B6C 444B0000
04369C9C 444B0000
0436AB24 444B0000
0436AD98 44378000
0436ADB8 43F40000
0436ADD8 444B0000
0436B0FC 44350000
0436C000 C2B00000
0436C004 44350000
""".strip().splitlines()

# The user's code also has two string writes. Keep them as (address, data) in order.
STRINGS = [
    (0x80003C00, bytes.fromhex(
        "C062B4A0 C082B4A4 481FEF34 A87F000C 28030260 4082000C 3800FFA8 3860032C "
        "4810675C 38E70040 39800010 B19D0114 4813F308")),
    (0x80056BA4, bytes.fromhex("C022B4A0 C04285A8 FC601090 FC801890")),
]

def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, dst = sys.argv[1], sys.argv[2]
    dol = bytearray(open(src, "rb").read())
    offs = struct.unpack(">7I", dol[0:0x1c]) + struct.unpack(">11I", dol[0x1c:0x48])
    addrs = struct.unpack(">7I", dol[0x48:0x64]) + struct.unpack(">11I", dol[0x64:0x90])
    sizes = struct.unpack(">7I", dol[0x90:0xac]) + struct.unpack(">11I", dol[0xac:0xd8])
    secs = [(a, a + s, o) for o, a, s in zip(offs, addrs, sizes) if o and a and s]
    def put(addr, data):
        for a, e, o in secs:
            if a <= addr and addr + len(data) <= e:
                p = o + addr - a
                dol[p:p + len(data)] = data
                return
        raise SystemExit(f"address {addr:08x} is outside the DOL")
    for line in GECKO:
        a_s, v_s = line.split()
        op, addr, val = int(a_s, 16) >> 24, 0x80000000 | (int(a_s, 16) & 0xFFFFFF), int(v_s, 16)
        if op != 4:
            raise SystemExit(f"unsupported line {line}")
        put(addr, struct.pack(">I", val))
    for addr, data in STRINGS:
        put(addr, data)
    open(dst, "wb").write(dol)
    print(f"wrote {dst}: {len(dol)} bytes")

if __name__ == "__main__":
    main()
