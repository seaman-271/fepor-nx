// SPDX-License-Identifier: GPL-2.0-or-later
// Reads parts of a GameCube disc in Dolphin's .rvz format: the browser's version of
// switch/runtime/src/rvz.cpp, except that the disc's padding comes out as zeros.
import { unzstd } from './zstd.js';

const NONE = 0, ZSTD = 5;
const SECTOR = 0x8000;
const COMPRESSED = 0x80000000;

export class RvzError extends Error {}

const damaged = () => { throw new RvzError('This .rvz file is damaged. Dump or convert the disc again.'); };

/** Stored bytes and stretches of padding in turn, each with its length. */
function leaveOutPadding(data, size) {
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  const out = new Uint8Array(size);
  for (let at = 0, done = 0; done < size;) {
    const word = view.getUint32(at);
    const n = word % COMPRESSED;
    at += 4;
    if (n > size - done) damaged();
    if (word < COMPRESSED) out.set(data.subarray(at, at + n), done);
    at += word < COMPRESSED ? n : 68; // the seed of the padding
    done += n;
  }
  return out;
}

/** `read(start, size)` gives bytes of the file. Returns the same for the disc in it. */
export async function openRvz(read) {
  const head = new DataView((await read(0, 0x124)).buffer);
  const at = (offset) => head.getUint32(0x48 + offset);
  const long = (offset) => Number(head.getBigUint64(0x48 + offset));
  if (at(0) !== 1) throw new RvzError('This .rvz file is not a GameCube disc.');
  const method = at(4);
  if (method !== NONE && method !== ZSTD) {
    throw new RvzError('This .rvz file uses an unusual compression. Convert it again in Dolphin and choose Zstandard.');
  }
  const chunkSize = at(0x0C);
  if (chunkSize < SECTOR || chunkSize > 2 << 20) damaged();
  const unpack = (data, room) => {
    try {
      return method === ZSTD ? unzstd(data, room) : data;
    } catch {
      return damaged();
    }
  };
  const table = async (offset, stored, size) => {
    const data = unpack(await read(offset, stored), size);
    if (data.length !== size) damaged();
    return new DataView(data.buffer, data.byteOffset, size);
  };
  const runs = await table(long(0xB8), at(0xC0), at(0xB4) * 24);
  const chunks = await table(long(0xC8), at(0xD0), at(0xC4) * 12);

  const readChunk = async (number, size) => {
    if ((number + 1) * 12 > chunks.byteLength) damaged();
    const word = chunks.getUint32(12 * number + 4);
    const stored = word % COMPRESSED;
    if (!stored) return new Uint8Array(size);
    const raw = await read(chunks.getUint32(12 * number) * 4, stored);
    const packed = chunks.getUint32(12 * number + 8);
    const data = word >= COMPRESSED ? unpack(raw, packed || size) : raw;
    const out = packed ? leaveOutPadding(data, size) : data;
    return out.length >= size ? out : damaged();
  };

  return async (start, size) => {
    const out = new Uint8Array(size);
    out.set(new Uint8Array(head.buffer, 0x58, 0x80).subarray(start, start + size));
    for (let i = 0; i < runs.byteLength; i += 24) {
      const stored = Number(runs.getBigUint64(i));
      const first = stored - stored % SECTOR; // the first run leaves out the disc's header
      const end = stored + Number(runs.getBigUint64(i + 8));
      for (let k = Math.max(0, Math.floor((start - first) / chunkSize)); ; k++) {
        const from = first + k * chunkSize;
        if (from >= Math.min(end, start + size)) break;
        const data = await readChunk(runs.getUint32(i + 16) + k, Math.min(chunkSize, end - from));
        const a = Math.max(start, from, stored);
        const b = Math.min(start + size, from + data.length);
        if (a < b) out.set(data.subarray(a - from, b - from), a - start);
      }
    }
    return out;
  };
}
