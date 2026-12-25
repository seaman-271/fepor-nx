#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make japan.dat: the parts of your Japanese disc that the USA version does not have.

Usage: tools/japan.py <usa.iso|rvz> <japan.iso|rvz> <japan.dat> [maniac] [voices]
Without maniac or voices: both. web/lib/japan.js makes the same file in the browser.

maniac  The units of the Maniac difficulty. On the USA disc Easy took their place in every
        map's dispos.cmp, so they are added to it under another name, dispos_j.bin.
voices  The Japanese sound of the four movies with speech. Their pictures are the same.

The port lays the file over the USA disc when it reads from it (Disc::add_japan). Big-endian:
  "FEPORJP1", u32 flags (1 maniac, 2 voices), u32 pieces, u32 FNV-1a of the USA disc's file
  table, u32 size of this file, then per piece u32 disc offset, u32 length, u32 offset here.
"""
import struct
import sys

from disc_image import DiscError, open_disc

MANIAC, VOICES = 1, 2
MOVIES = ["Movie/s01.thp", "Movie/s02.thp", "Movie/s05.thp", "Movie/s08.thp"]
MAPS = [f"zmap/bmap{i:02}/dispos.cmp" for i in range(1, 32)]
SCRIPT = "Scripts/C30.cmb"
DISC_END = 0x57058000  # new files go after the end of a GameCube disc
DAMAGED = "This disc image is damaged. Dump it again."


def be32(data, at):
    return struct.unpack_from(">I", data, at)[0]


class Files:
    """The files of a disc: path -> (number, offset, size)."""

    def __init__(self, disc, game):
        self.disc = disc
        if disc.read(0, 6) != game.encode():
            raise DiscError(f"This is not the disc {game}.")
        self.table_at, size = struct.unpack(">II", disc.read(0x424, 8))
        self.table = t = disc.read(self.table_at, size)
        count, self.files = be32(t, 8), {}
        ends, path = [count], [""]
        for i in range(1, count):
            while i >= ends[-1]:
                ends.pop()
                path.pop()
            kind, at, size = struct.unpack_from(">III", t, 12 * i)
            start = 12 * count + (kind & 0xFFFFFF)
            name = path[-1] + t[start:t.index(0, start)].decode("latin1")
            if kind >> 24:
                ends.append(size)
                path.append(name + "/")
            else:
                self.files[name] = (i, at, size)

    def read(self, name):
        if name not in self.files:
            raise DiscError(DAMAGED)
        _, at, size = self.files[name]
        return self.disc.read(at, size)


def unpack(data):
    """The game's LZ77: up to 18 bytes from up to 4096 bytes back."""
    size, at = int.from_bytes(data[1:4], "little"), 4
    if data[0] != 0x10:
        raise DiscError(DAMAGED)
    out = bytearray()
    while len(out) < size:
        flags = data[at]
        at += 1
        for bit in range(8):
            if len(out) >= size:
                break
            if flags & 0x80 >> bit:
                word = data[at] << 8 | data[at + 1]
                at += 2
                for _ in range((word >> 12) + 3):
                    out.append(out[-(word & 0xFFF) - 1])
            else:
                out.append(data[at])
                at += 1
    return bytes(out[:size])


def pack(data):
    out = bytearray([0x10]) + len(data).to_bytes(3, "little")
    seen, at, end = {}, 0, len(data)
    while at < end:
        flags_at = len(out)
        out.append(0)
        for bit in range(8):
            if at >= end:
                break
            best, back = 0, 0
            for start in reversed(seen.get(data[at:at + 3], ())[-32:]):
                if at - start > 4096:
                    break
                n = 3
                while n < 18 and at + n < end and data[start + n] == data[at + n]:
                    n += 1
                if n > best:
                    best, back = n, at - start
            if best:
                out[flags_at] |= 0x80 >> bit
                word = (best - 3) << 12 | (back - 1)
                out += bytes([word >> 8, word & 255])
            else:
                out.append(data[at])
                best = 1
            for i in range(at, min(at + best, end - 2)):
                seen.setdefault(data[i:i + 3], []).append(i)
            at += best
    return bytes(out) + bytes(-len(out) % 32)


def open_archive(data):
    data = unpack(data)
    if data[:4] != b"pack":
        raise DiscError(DAMAGED)
    files = {}
    for i in range(struct.unpack_from(">H", data, 4)[0]):
        _, name, at, size = struct.unpack_from(">4I", data, 8 + 16 * i)
        files[data[name:data.index(0, name)].decode("latin1")] = data[at:at + size]
    return files


def make_archive(files):
    names, table, body = b"", b"", b""
    names_at = 8 + 16 * len(files)
    data_at = names_at + sum(len(name) + 1 for name in files)
    data_at += -data_at % 32
    for name, data in files.items():
        table += struct.pack(">4I", 0, names_at + len(names), data_at + len(body), len(data))
        names += name.encode("latin1") + b"\0"
        body += data + bytes(-len(data) % 32)
    head = b"pack" + struct.pack(">HH", len(files), 0) + table + names
    return pack(head + bytes(data_at - len(head)) + body)


def add_group(units, old, new):
    """Give a group of units a second name."""
    data, links, groups = be32(units, 4), be32(units, 8), be32(units, 12)
    table = 32 + data + 4 * links
    texts = table + 8 * groups
    for i in range(groups):
        at, name = struct.unpack_from(">II", units, table + 8 * i)
        if units[texts + name:].startswith(old + b"\0"):
            entry = struct.pack(">II", at, len(units) - texts)
            out = units[:texts] + entry + units[texts:] + new + b"\0"
            return struct.pack(">4I", len(out), data, links, groups + 1) + out[16:]
    raise DiscError(DAMAGED)


def fix_script(script):
    """One wave of chapter 30 has units of its own on Hard and Maniac. The USA version sends Easy's
    usual ones instead (z03 for z04), so it needs the name back; Easy's file gets it as well."""
    texts = struct.unpack_from("<I", script, 0x24)[0]

    def push(name):
        return struct.pack(">BH", 0x1D, script.index(name + b"\0", texts) - texts)

    before = push(b"bmap30_z04_h")
    old = before + push(b"bmap30_z03_m")
    if script.count(old) != 1:
        raise DiscError(DAMAGED)
    new = before + struct.pack(">BH", 0x1D, len(script) - texts)
    return script.replace(old, new) + b"bmap30_z04_m\0"


def maniac_files(usa, japan):
    files = {}
    for name in MAPS:
        archive = open_archive(usa.read(name))
        units = open_archive(japan.read(name)).get("dispos_m.bin")
        if not units or "dispos_m.bin" not in archive:
            raise DiscError(DAMAGED)
        if "bmap30" in name:
            archive["dispos_m.bin"] = add_group(archive["dispos_m.bin"], b"bmap30_z03_m", b"bmap30_z04_m")
        archive["dispos_j.bin"] = units
        files[name] = make_archive(archive)
    files[SCRIPT] = fix_script(usa.read(SCRIPT))
    return files


def voice_pieces(usa, japan):
    """The sound of every frame. A frame: size of the next and the last one, of picture and sound."""
    for name in MOVIES:
        for disc in (usa, japan):
            if name not in disc.files:
                raise DiscError(DAMAGED)
        _, to, size = usa.files[name]
        _, at, japan_size = japan.files[name]
        head = japan.disc.read(at, 0x60)
        if size != japan_size or head != usa.disc.read(to, 0x60):
            raise DiscError(DAMAGED)
        frames, frame, here = be32(head, 0x14), be32(head, 0x18), be32(head, 0x28)
        chunk_at, chunk = 0, b""
        for _ in range(frames):
            if frame < 16 or here + frame > size:
                raise DiscError(DAMAGED)
            if here + frame > chunk_at + len(chunk):
                chunk_at, chunk = here, japan.disc.read(at + here, min(max(frame, 1 << 22), size - here))
            i = here - chunk_at
            following, _, picture, sound = struct.unpack_from(">4I", chunk, i)
            start = 16 + picture
            if start + sound > frame:
                raise DiscError(DAMAGED)
            yield to + here + start, chunk[i + start:i + start + sound]
            here += frame
            frame = following


def make(usa_disc, japan_disc, flags):
    usa, japan = Files(usa_disc, "GFEE01"), Files(japan_disc, "GFEJ01")
    pieces, end = [], DISC_END
    if flags & MANIAC:
        for name, data in maniac_files(usa, japan).items():
            pieces.append((usa.table_at + 12 * usa.files[name][0] + 4, struct.pack(">II", end, len(data))))
            pieces.append((end, data))
            end += len(data) + -len(data) % 32
    if flags & VOICES:
        pieces += voice_pieces(usa, japan)
    pieces.sort(key=lambda p: p[0])
    fnv = 0x811C9DC5
    for byte in usa.table:
        fnv = (fnv ^ byte) * 0x01000193 & 0xFFFFFFFF
    here, table = 24 + 12 * len(pieces), b""
    for at, data in pieces:
        table += struct.pack(">3I", at, len(data), here)
        here += len(data)
    return b"FEPORJP1" + struct.pack(">4I", flags, len(pieces), fnv, here) + table + b"".join(d for _, d in pieces)


def main():
    if len(sys.argv) < 4 or set(sys.argv[4:]) - {"maniac", "voices"}:
        sys.exit(__doc__)
    want = sys.argv[4:] or ["maniac", "voices"]
    flags = MANIAC * ("maniac" in want) | VOICES * ("voices" in want)
    with open(sys.argv[1], "rb") as usa, open(sys.argv[2], "rb") as japan:
        try:
            data = make(open_disc(usa), open_disc(japan), flags)
        except DiscError as error:
            sys.exit(f"japan: {error}")
    with open(sys.argv[3], "wb") as f:
        f.write(data)
    print(f"japan.dat: {len(data)} bytes ({' and '.join(want)})")


if __name__ == "__main__":
    main()
