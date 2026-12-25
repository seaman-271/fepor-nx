// SPDX-License-Identifier: GPL-2.0-or-later
// Makes japan.dat, the Maniac units and the Japanese voices, from the two discs: the browser's
// version of tools/japan.py, which explains the file and why each part is needed.
import { openDisc, UserError } from './disc.js';

export const MANIAC = 1, VOICES = 2;
const MOVIES = ['Movie/s01.thp', 'Movie/s02.thp', 'Movie/s05.thp', 'Movie/s08.thp'];
const MAPS = Array.from({ length: 31 }, (_, i) => `zmap/bmap${String(i + 1).padStart(2, '0')}/dispos.cmp`);
const SCRIPT = 'Scripts/C30.cmb';
const DISC_END = 0x57058000;

const damaged = () => { throw new UserError('This disc image is damaged. Dump it again.'); };
const view = (data) => new DataView(data.buffer, data.byteOffset, data.byteLength);
const latin1 = new TextDecoder('latin1');
const bytes = (text) => Uint8Array.from(text, (c) => c.charCodeAt(0));
const words = (...list) => {
  const out = new Uint8Array(4 * list.length);
  list.forEach((word, i) => view(out).setUint32(4 * i, word));
  return out;
};
const join = (...parts) => {
  const out = new Uint8Array(parts.reduce((sum, p) => sum + p.length, 0));
  let at = 0;
  for (const part of parts) {
    out.set(part, at);
    at += part.length;
  }
  return out;
};
const padding = (size) => (32 - (size % 32)) % 32;
const textAt = (data, at) => latin1.decode(data.subarray(at, data.indexOf(0, at)));

function find(data, wanted, from = 0) {
  for (let at = from; (at = data.indexOf(wanted[0], at)) >= 0; at++) {
    if (at + wanted.length <= data.length && wanted.every((b, i) => data[at + i] === b)) return at;
  }
  return -1;
}

/** The files of a disc: path -> { number, at, size }. */
async function openFiles(file, game) {
  const read = await openDisc(file);
  if (latin1.decode(await read(0, 6)) !== game) throw new UserError(`This is not the disc ${game}.`);
  const place = view(await read(0x424, 8));
  const tableAt = place.getUint32(0);
  if (place.getUint32(4) > 1 << 22) damaged();
  const table = await read(tableAt, place.getUint32(4));
  const t = view(table);
  const count = t.getUint32(8);
  const files = new Map();
  const ends = [count], path = [''];
  for (let i = 1; i < count; i++) {
    while (i >= ends.at(-1)) {
      ends.pop();
      path.pop();
    }
    const kind = t.getUint32(12 * i), at = t.getUint32(12 * i + 4), size = t.getUint32(12 * i + 8);
    const name = path.at(-1) + textAt(table, 12 * count + (kind & 0xFFFFFF));
    if (kind >>> 24) {
      ends.push(size);
      path.push(`${name}/`);
    } else files.set(name, { number: i, at, size });
  }
  const get = (name) => files.get(name) ?? damaged();
  return { read, table, tableAt, get, load: (name) => read(get(name).at, get(name).size) };
}

export function unpack(data) {
  if (data[0] !== 0x10) damaged();
  const out = new Uint8Array(data[1] | data[2] << 8 | data[3] << 16);
  for (let at = 4, done = 0; done < out.length;) {
    if (at >= data.length) damaged();
    const flags = data[at++];
    for (let bit = 0x80; bit && done < out.length; bit >>= 1) {
      if (flags & bit) {
        const word = data[at] << 8 | data[at + 1];
        at += 2;
        for (let n = (word >> 12) + 3; n && done < out.length; n--, done++) out[done] = out[done - (word & 0xFFF) - 1];
      } else out[done++] = data[at++];
    }
  }
  return out;
}

export function pack(data) {
  const end = data.length;
  const out = [0x10, end & 255, end >> 8 & 255, end >> 16];
  const seen = new Map();
  const key = (at) => data[at] | data[at + 1] << 8 | data[at + 2] << 16;
  for (let at = 0; at < end;) {
    const flagsAt = out.length;
    out.push(0);
    for (let bit = 0x80; bit && at < end; bit >>= 1) {
      let best = 0, back = 0;
      const starts = at + 2 < end ? seen.get(key(at)) ?? [] : [];
      for (let i = starts.length - 1; i >= 0 && i >= starts.length - 32 && at - starts[i] <= 4096; i--) {
        let n = 3;
        while (n < 18 && at + n < end && data[starts[i] + n] === data[at + n]) n++;
        if (n > best) [best, back] = [n, at - starts[i]];
      }
      if (best) {
        out[flagsAt] |= bit;
        const word = (best - 3) << 12 | (back - 1);
        out.push(word >> 8, word & 255);
      } else {
        out.push(data[at]);
        best = 1;
      }
      for (const stop = Math.min(at + best, end); at < stop; at++) {
        if (at + 2 >= end) continue;
        const list = seen.get(key(at));
        if (list) list.push(at);
        else seen.set(key(at), [at]);
      }
    }
  }
  return join(Uint8Array.from(out), new Uint8Array(padding(out.length)));
}

function openArchive(packed) {
  const data = unpack(packed);
  if (latin1.decode(data.subarray(0, 4)) !== 'pack') damaged();
  const v = view(data);
  const files = new Map();
  for (let i = 0; i < v.getUint16(4); i++) {
    const [name, at, size] = [12, 16, 20].map((o) => v.getUint32(16 * i + o));
    files.set(textAt(data, name), data.subarray(at, at + size));
  }
  return files;
}

function makeArchive(files) {
  const names = [...files.keys()].map((name) => bytes(`${name}\0`));
  const head = [bytes('pack'), Uint8Array.of(0, files.size, 0, 0)];
  let nameAt = 8 + 16 * files.size;
  let at = nameAt + names.reduce((sum, n) => sum + n.length, 0);
  const gap = new Uint8Array(padding(at));
  at += gap.length;
  const body = [];
  [...files.values()].forEach((data, i) => {
    head.push(words(0, nameAt, at, data.length));
    nameAt += names[i].length;
    at += data.length + padding(data.length);
    body.push(data, new Uint8Array(padding(data.length)));
  });
  return pack(join(...head, ...names, gap, ...body));
}

/** Gives a group of units a second name. */
function addGroup(units, old, name) {
  const v = view(units);
  const [data, links, groups] = [4, 8, 12].map((o) => v.getUint32(o));
  const table = 32 + data + 4 * links;
  const texts = table + 8 * groups;
  for (let i = 0; i < groups; i++) {
    if (textAt(units, texts + v.getUint32(table + 8 * i + 4)) !== old) continue;
    const added = join(units.subarray(16, texts), words(v.getUint32(table + 8 * i), units.length - texts),
      units.subarray(texts), bytes(`${name}\0`));
    return join(words(added.length + 16, data, links, groups + 1), added);
  }
  return damaged();
}

function fixScript(script) {
  const texts = view(script).getUint32(0x24, true);
  const push = (offset) => Uint8Array.of(0x1D, offset >> 8, offset & 255);
  const place = (name) => push(find(script, bytes(`${name}\0`), texts) - texts);
  const before = place('bmap30_z04_h');
  const old = join(before, place('bmap30_z03_m'));
  const at = find(script, old);
  if (at < 0 || find(script, old, at + 1) >= 0) damaged();
  const out = join(script, bytes('bmap30_z04_m\0'));
  out.set(push(script.length - texts), at + before.length);
  return out;
}

async function maniacFiles(usa, japan) {
  const files = [];
  for (const name of MAPS) {
    const archive = openArchive(await usa.load(name));
    const units = openArchive(await japan.load(name)).get('dispos_m.bin');
    const easy = archive.get('dispos_m.bin');
    if (!units || !easy) damaged();
    if (name.includes('bmap30')) archive.set('dispos_m.bin', addGroup(easy, 'bmap30_z03_m', 'bmap30_z04_m'));
    archive.set('dispos_j.bin', units);
    files.push([name, makeArchive(archive)]);
  }
  files.push([SCRIPT, fixScript(await usa.load(SCRIPT))]);
  return files;
}

async function voicePieces(usa, japan, report) {
  const pieces = [];
  for (const [index, name] of MOVIES.entries()) {
    const to = usa.get(name), from = japan.get(name);
    const headData = await japan.read(from.at, 0x60);
    const same = await usa.read(to.at, 0x60);
    if (to.size !== from.size || headData.some((b, i) => b !== same[i])) damaged();
    const head = view(headData);
    let frame = head.getUint32(0x18), here = head.getUint32(0x28), chunkAt = 0, chunk = new Uint8Array(0);
    for (let left = head.getUint32(0x14); left; left--) {
      if (frame < 16 || here + frame > to.size) damaged();
      if (here + frame > chunkAt + chunk.length) {
        report((index + here / to.size) / MOVIES.length);
        chunkAt = here;
        chunk = await japan.read(from.at + here, Math.min(Math.max(frame, 1 << 22), to.size - here));
      }
      const i = here - chunkAt;
      const [following, , picture, sound] = [0, 4, 8, 12].map((o) => view(chunk).getUint32(i + o));
      const start = 16 + picture;
      if (start + sound > frame) damaged();
      pieces.push([to.at + here + start, chunk.slice(i + start, i + start + sound)]);
      here += frame;
      frame = following;
    }
  }
  return pieces;
}

/** Checks that a file is the Japanese disc. */
export async function checkJapan(file) {
  const id = latin1.decode(file.size < 6 ? new Uint8Array() : await (await openDisc(file))(0, 6));
  if (/^(WIA\x01|CISO|\x01\xc0\x0b\xb1)/.test(id)) {
    throw new UserError('This kind of compressed image does not work. In Dolphin, right-click the game, pick Convert File and choose RVZ or ISO.');
  }
  if (id !== 'GFEJ01') throw new UserError('This is not an .iso or .rvz of the Japanese disc (GFEJ01).');
}

/** `flags`: MANIAC, VOICES or both. */
export async function makeJapan(usaFile, japanFile, flags, report = () => {}) {
  const usa = await openFiles(usaFile, 'GFEE01'), japan = await openFiles(japanFile, 'GFEJ01');
  const pieces = [];
  if (flags & MANIAC) {
    let end = DISC_END;
    for (const [name, data] of await maniacFiles(usa, japan)) {
      pieces.push([usa.tableAt + 12 * usa.get(name).number + 4, words(end, data.length)], [end, data]);
      end += data.length + padding(data.length);
    }
  }
  if (flags & VOICES) pieces.push(...await voicePieces(usa, japan, report));
  pieces.sort((a, b) => a[0] - b[0]);
  const fnv = usa.table.reduce((hash, byte) => Math.imul(hash ^ byte, 0x01000193), 0x811C9DC5) >>> 0;
  let here = 24 + 12 * pieces.length;
  const table = pieces.flatMap(([at, data]) => {
    here += data.length;
    return [at, data.length, here - data.length];
  });
  return new Blob([bytes('FEPORJP1'), words(flags, pieces.length, fnv, here), words(...table), ...pieces.map((p) => p[1])]);
}
