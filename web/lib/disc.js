// SPDX-License-Identifier: GPL-2.0-or-later
// Reads main.dol from a GameCube disc image (.iso or .rvz) and applies the 16:9 code: the browser's
// version of tools/extract_dol.py and tools/gecko_wide.py. The code list itself is not repeated
// here; tools/build_kit.sh takes it from gecko_wide.py.
import { openRvz, RvzError } from './rvz.js';

export const DOL_SHA1 = '9d00d7d407750b82cb1cfccc56f8aa8a89cc8851'; // USA (GFEE01)
export const WIDE_SHA1 = '5a2716b2b801746c0bf0bc4c148831eaad43ee2e'; // after the 16:9 code

export class UserError extends Error {}

export async function hex(algorithm, data) {
  const digest = new Uint8Array(await crypto.subtle.digest(algorithm, data));
  return Array.from(digest, (b) => b.toString(16).padStart(2, '0')).join('');
}

const reader = (blob) => async (start, size) => {
  const buffer = await blob.slice(start, start + size).arrayBuffer();
  if (buffer.byteLength !== size) throw new UserError('This disc image is cut off. Dump or convert it again.');
  return new Uint8Array(buffer);
};

const latin1 = (data) => new TextDecoder('latin1').decode(data);

export const isRvz = async (file) => /^RVZ\x01/.test(latin1(await file.slice(0, 4).arrayBuffer()));

/** `read(offset, size)` for the disc in an .iso or .rvz. */
export async function openDisc(file) {
  try {
    const read = await isRvz(file) ? await openRvz(reader(file)) : reader(file);
    return async (start, size) => {
      try {
        return await read(start, size);
      } catch (error) {
        throw error instanceof RvzError ? new UserError(error.message) : error;
      }
    };
  } catch (error) {
    throw error instanceof RvzError ? new UserError(error.message) : error;
  }
}

/** The image's main.dol. `expected` is only changed by the tests, which use a made-up disc. */
export async function readDol(file, expected = DOL_SHA1) {
  return findDol(await openDisc(file), file, expected);
}

async function findDol(read, file, expected) {
  const id = latin1(file.size < 6 ? new Uint8Array() : await read(0, 6));
  if (id !== 'GFEE01') {
    if (/^(WIA\x01|CISO|\x01\xc0\x0b\xb1)/.test(id)) {
      throw new UserError('This kind of compressed image does not work. In Dolphin, right-click the game, pick Convert File and choose RVZ or ISO.');
    }
    if (id === 'GFEJ01') throw new UserError('This is the Japanese disc. The USA version goes here; the Japanese one goes in the box below.');
    if (/^GFE[A-Z]01$/.test(id)) {
      throw new UserError(`This is another region's disc (${id}). Only the USA version (GFEE01) works.`);
    }
    throw new UserError('This is not an .iso or .rvz of the USA disc (GFEE01).');
  }
  const view = async (start, size) => new DataView((await read(start, size)).buffer);
  const start = (await view(0x420, 4)).getUint32(0);
  const header = await view(start, 0x100);
  let size = 0;
  for (let i = 0; i < 18; i++) {
    size = Math.max(size, header.getUint32(4 * i) + header.getUint32(0x90 + 4 * i));
  }
  if (size > 16 << 20) throw new UserError('The game program on this disc image is damaged.');
  const dol = await read(start, size);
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
