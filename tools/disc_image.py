# SPDX-License-Identifier: GPL-2.0-or-later
"""Reads parts of a GameCube disc from a plain image (.iso/.gcm) or Dolphin's .rvz.

The console's version is switch/runtime/src/rvz.cpp; here the disc's padding, which holds no
files, comes out as zeros. Python 3.14 can unpack Zstandard itself; older versions need the
`zstandard` module or the `zstd` command.
"""
import struct
import subprocess

SECTOR = 0x8000
COMPRESSED = 1 << 31


class DiscError(Exception):
    pass


def unzstd(data):
    try:
        from compression import zstd
        return zstd.decompress(data)
    except ImportError:
        pass
    try:
        import zstandard
        return zstandard.ZstdDecompressor().decompressobj().decompress(data)
    except ImportError:
        pass
    try:
        return subprocess.run(["zstd", "-dcq"], input=data, stdout=subprocess.PIPE, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        raise DiscError("reading an .rvz needs Python 3.14, the Python module zstandard or the command zstd")


class Plain:
    def __init__(self, f):
        self.f = f

    def read(self, start, size):
        self.f.seek(start)
        return self.f.read(size)


class Rvz(Plain):
    def __init__(self, f):
        super().__init__(f)
        head = super().read(0, 0x124)
        kind, method, _, self.chunk_size = struct.unpack_from(">4I", head, 0x48)
        if kind != 1:
            raise DiscError("this .rvz is not a GameCube disc")
        if method not in (0, 5):
            raise DiscError("this .rvz uses an unusual compression; convert it again in Dolphin and choose Zstandard")
        self.unpack = unzstd if method else bytes
        self.start = head[0x58:0xD8]
        runs, runs_at, runs_size, chunks, chunks_at, chunks_size = struct.unpack_from(">IQIIQI", head, 0x48 + 0xB4)
        self.runs = list(struct.iter_unpack(">QQII", self.unpack(super().read(runs_at, runs_size))[:runs * 24]))
        self.chunks = list(struct.iter_unpack(">III", self.unpack(super().read(chunks_at, chunks_size))[:chunks * 12]))

    def chunk(self, number, size):
        at, stored, packed = self.chunks[number]
        if not stored:
            return bytes(size)
        data = super().read(at * 4, stored & ~COMPRESSED)
        if stored & COMPRESSED:
            data = self.unpack(data)
        if not packed:
            return data[:size]
        # Stored bytes and stretches of padding in turn, each with its length.
        out, at = bytearray(), 0
        while len(out) < size:
            word = struct.unpack_from(">I", data, at)[0]
            n = word & ~COMPRESSED
            at += 4
            out += bytes(n) if word & COMPRESSED else data[at:at + n]
            at += 68 if word & COMPRESSED else n  # 68: the seed of the padding
        return bytes(out)

    def read(self, start, size):
        out = bytearray(size)
        for stored, length, first_chunk, _ in self.runs:
            first, end = stored - stored % SECTOR, stored + length  # the first run leaves out the disc's header
            k = max(0, (start - first) // self.chunk_size)
            while (at := first + k * self.chunk_size) < min(end, start + size):
                data = self.chunk(first_chunk + k, min(self.chunk_size, end - at))
                a, b = max(start, at), min(start + size, at + len(data))
                out[a - start:b - start] = data[a - at:b - at]
                k += 1
        if start < len(self.start):
            head = self.start[start:start + size]
            out[:len(head)] = head
        return bytes(out)


def open_disc(f):
    """The disc in the open file `f`: an object with read(start, size)."""
    f.seek(0)
    return Rvz(f) if f.read(4) == b"RVZ\x01" else Plain(f)
