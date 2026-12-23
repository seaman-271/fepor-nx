// SPDX-License-Identifier: GPL-2.0-or-later
// Reads main.dol from a plain GameCube disc image and applies the 16:9 code: the browser's
// version of tools/extract_dol.py and tools/gecko_wide.py. The code list itself is not repeated
// here; tools/build_kit.sh takes it from gecko_wide.py.

export const DOL_SHA1 = '9d00d7d407750b82cb1cfccc56f8aa8a89cc8851'; // USA (GFEE01)
export const WIDE_SHA1 = '5a2716b2b801746c0bf0bc4c148831eaad43ee2e'; // after the 16:9 code

export class UserError extends Error {}

export async function hex(algorithm, data) {
  const digest = new Uint8Array(await crypto.subtle.digest(algorithm, data));
  return Array.from(digest, (b) => b.toString(16).padStart(2, '0')).join('');
}

const read = async (blob, start, size) => {
  const buffer = await blob.slice(start, start + size).arrayBuffer();
  if (buffer.byteLength !== size) throw new UserError('This disc image is cut off. Dump or convert it again.');
  return buffer;
};

/** The image's main.dol. `expected` is only changed by the tests, which use a made-up disc. */
export async function readDol(file, expected = DOL_SHA1) {
  const id = new TextDecoder('latin1').decode(await file.slice(0, 6).arrayBuffer());
  if (id !== 'GFEE01') {
    if (/^(RVZ|WIA)\x01/.test(id) || /^(CISO|\x01\xc0\x0b\xb1)/.test(id)) {
      throw new UserError('This is a compressed image. In Dolphin, right-click the game, pick Convert File and choose ISO.');
    }
    if (/^GFE[A-Z]01$/.test(id)) {
      throw new UserError(`This is another region's disc (${id}). Only the USA version (GFEE01) works.`);
    }
    throw new UserError('This is not a plain .iso of the USA disc (GFEE01).');
  }
  const start = new DataView(await read(file, 0x420, 4)).getUint32(0);
  const header = new DataView(await read(file, start, 0x100));
  let size = 0;
  for (let i = 0; i < 18; i++) {
    size = Math.max(size, header.getUint32(4 * i) + header.getUint32(0x90 + 4 * i));
  }
  if (size > 16 << 20) throw new UserError('The game program on this disc image is damaged.');
  const dol = new Uint8Array(await read(file, start, size));
  if ((await hex('SHA-1', dol)) !== expected) {
    throw new UserError('The game program on this disc differs from the known USA version. Modified discs do not work.');
  }
  return dol;
}

/** Applies [address, hex data] writes to a copy of the DOL. */
export function patchDol(dol, writes) {
  const out = dol.slice();
  const view = new DataView(out.buffer);
  const sections = [];
  for (let i = 0; i < 18; i++) {
    const [offset, address, size] = [0, 0x48, 0x90].map((base) => view.getUint32(base + 4 * i));
    if (offset && address && size) sections.push({ offset, address, size });
  }
  for (const [address, text] of writes) {
    const data = Uint8Array.from(text.match(/../g), (b) => parseInt(b, 16));
    const s = sections.find((c) => c.address <= address && address + data.length <= c.address + c.size);
    if (!s) throw new Error(`address ${address.toString(16)} is outside the DOL`);
    out.set(data, s.offset + address - s.address);
  }
  return out;
}
