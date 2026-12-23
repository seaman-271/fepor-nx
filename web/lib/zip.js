// SPDX-License-Identifier: GPL-2.0-or-later
// An uncompressed zip as a Blob. The files stay where they are: a disc image is read once for
// its checksum and is otherwise only referred to, never held in memory.

const TABLES = Array.from({ length: 8 }, () => new Uint32Array(256));
for (let n = 0; n < 256; n++) {
  let c = n;
  for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
  TABLES[0][n] = c;
}
for (let n = 0; n < 256; n++) {
  for (let t = 1; t < 8; t++) TABLES[t][n] = (TABLES[t - 1][n] >>> 8) ^ TABLES[0][TABLES[t - 1][n] & 0xff];
}

/** Running CRC-32, eight bytes at a time. Start with 0. */
export function crc32(data, crc = 0) {
  const [t0, t1, t2, t3, t4, t5, t6, t7] = TABLES;
  let c = ~crc;
  let i = 0;
  for (; i + 8 <= data.length; i += 8) {
    c ^= data[i] | (data[i + 1] << 8) | (data[i + 2] << 16) | (data[i + 3] << 24);
    c = t7[c & 0xff] ^ t6[(c >>> 8) & 0xff] ^ t5[(c >>> 16) & 0xff] ^ t4[c >>> 24]
      ^ t3[data[i + 4]] ^ t2[data[i + 5]] ^ t1[data[i + 6]] ^ t0[data[i + 7]];
  }
  for (; i < data.length; i++) c = t0[(c ^ data[i]) & 0xff] ^ (c >>> 8);
  return ~c >>> 0;
}

async function blobCrc(blob, onBytes) {
  let crc = 0;
  const reader = blob.stream().getReader();
  for (;;) {
    const { done, value } = await reader.read();
    if (done) return crc;
    crc = crc32(value, crc);
    onBytes(value.length);
  }
}

/** files: [{ name, blob }]. All sizes must fit the plain (not 64-bit) zip format. */
export async function makeZip(files, onProgress = () => {}) {
  const total = files.reduce((sum, f) => sum + f.blob.size, 0);
  if (total > 0xfff00000) throw new Error('too large for a zip');
  const parts = [];
  const directory = [];
  let offset = 0;
  let done = 0;
  const now = new Date();
  const time = (now.getHours() << 11) | (now.getMinutes() << 5) | (now.getSeconds() >> 1);
  const date = ((now.getFullYear() - 1980) << 9) | ((now.getMonth() + 1) << 5) | now.getDate();
  for (const { name, blob } of files) {
    const crc = await blobCrc(blob, (n) => onProgress((done += n) / total));
    const path = new TextEncoder().encode(name);
    const fields = new DataView(new ArrayBuffer(26)); // shared by both headers
    fields.setUint16(0, 20, true);
    fields.setUint16(2, 0x800, true); // UTF-8 names
    fields.setUint16(6, time, true);
    fields.setUint16(8, date, true);
    fields.setUint32(10, crc, true);
    fields.setUint32(14, blob.size, true);
    fields.setUint32(18, blob.size, true);
    fields.setUint16(22, path.length, true);
    const tail = new DataView(new ArrayBuffer(14));
    tail.setUint32(10, offset, true);
    parts.push(Uint8Array.of(0x50, 0x4b, 3, 4), fields, path, blob);
    directory.push(Uint8Array.of(0x50, 0x4b, 1, 2, 20, 0), fields, tail, path);
    offset += 30 + path.length + blob.size;
  }
  const size = directory.reduce((sum, p) => sum + p.byteLength, 0);
  const end = new DataView(new ArrayBuffer(22));
  end.setUint32(0, 0x504b0506);
  end.setUint16(8, files.length, true);
  end.setUint16(10, files.length, true);
  end.setUint32(12, size, true);
  end.setUint32(16, offset, true);
  return new Blob([...parts, ...directory, end], { type: 'application/zip' });
}
