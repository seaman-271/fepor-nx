// SPDX-License-Identifier: GPL-2.0-or-later
// Zstandard decompression, written from RFC 8878: the browser's version of
// switch/runtime/src/zstd.cpp. One frame, no dictionary; checksums are skipped.

const BLOCK_MAX = 128 << 10;
const damaged = () => { throw new Error('damaged Zstandard data'); };
const highBit = (v) => 31 - Math.clz32(v);

/** Reads bits from the end towards the start. Below the start there are zeros. */
class Backwards {
  constructor(data) {
    if (!data.length || !data[data.length - 1]) damaged();
    this.data = data;
    this.left = data.length * 8 - 8 + highBit(data[data.length - 1]); // negative: read too many
  }
  read(n) {
    this.left -= n;
    const at = Math.floor(this.left / 8);
    let v = 0;
    for (let i = 4; i >= 0; i--) v = v * 256 + (this.data[at + i] ?? 0);
    return Math.floor(v / 2 ** (this.left - at * 8)) % 2 ** n;
  }
}

function buildTable(share, log) {
  const size = 1 << log;
  const symbol = new Uint8Array(size);
  const seen = share.slice();
  let high = size;
  share.forEach((n, s) => {
    if (n !== -1) return;
    if (!high) damaged();
    symbol[--high] = s;
    seen[s] = 1;
  });
  const step = (size >> 1) + (size >> 3) + 3;
  let at = 0;
  share.forEach((n, s) => {
    for (let i = 0; i < n; i++) {
      symbol[at] = s;
      do at = (at + step) & (size - 1); while (at >= high);
    }
  });
  if (at) damaged();
  const states = Array.from(symbol, (s) => {
    const x = seen[s]++;
    const bits = log - highBit(x);
    return { symbol: s, bits, next: (x << bits) - size };
  });
  return { log, states };
}

/** The description of a table: how often each symbol occurs. */
function readTable(data, most, maxLog) {
  let bit = 0;
  const read = (n) => {
    let v = 0;
    for (let i = 0; i < n; i++, bit++) v |= ((data[bit >> 3] ?? 0) >> (bit & 7) & 1) << i;
    return v;
  };
  const log = read(4) + 5;
  if (log > maxLog) damaged();
  const share = [];
  for (let left = 1 << log; left > 0;) {
    if (share.length >= most) damaged();
    const bits = highBit(left + 1) + 1;
    let v = read(bits);
    const low = (1 << (bits - 1)) - 1;
    const extra = (1 << bits) - 2 - left;
    if ((v & low) < extra) {
      bit--;
      v &= low;
    } else if (v > low) {
      v -= extra;
    }
    const n = v - 1; // -1: less than one
    left -= n < 0 ? 1 : n;
    if (left < 0) damaged();
    share.push(n);
    if (n === 0) {
      for (let more = 3; more === 3;) {
        more = read(2);
        for (let i = 0; i < more; i++) share.push(0);
        if (share.length > most) damaged();
      }
    }
  }
  const used = (bit + 7) >> 3;
  if (used > data.length) damaged();
  return { used, table: buildTable(share, log) };
}

const LITERAL_BITS = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16];
const MATCH_BITS = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3,
  4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16];
const LITERAL_BASE = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024,
  2048, 4096, 8192, 16384, 32768, 65536];
const MATCH_BASE = [3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33,
  34, 35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539];
const LITERAL_USUAL = buildTable([4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1,
  -1, -1, -1, -1], 6);
const OFFSET_USUAL = buildTable([1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1], 5);
const MATCH_USUAL = buildTable([1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1], 6);

/** How many bits each byte has. */
function readLetters(data) {
  if (!data.length) damaged();
  const weight = [];
  let used = 1;
  if (data[0] >= 128) {
    const n = data[0] - 127;
    used += (n + 1) >> 1;
    if (used > data.length) damaged();
    for (let i = 0; i < n; i++) weight.push(i & 1 ? data[1 + (i >> 1)] & 15 : data[1 + (i >> 1)] >> 4);
  } else {
    used += data[0];
    if (used > data.length) damaged();
    const { used: head, table } = readTable(data.subarray(1, used), 256, 6);
    const bits = new Backwards(data.subarray(1 + head, used));
    const at = [bits.read(table.log), bits.read(table.log)];
    for (let k = 0; ; k ^= 1) {
      if (weight.length >= 254) damaged();
      const s = table.states[at[k]];
      weight.push(s.symbol);
      at[k] = s.next + bits.read(s.bits);
      if (bits.left < 0) {
        weight.push(table.states[at[k ^ 1]].symbol);
        break;
      }
    }
  }
  const sum = weight.reduce((total, w) => total + (w ? 1 << (w - 1) : 0), 0);
  if (!sum) damaged();
  const log = highBit(sum) + 1;
  const rest = (1 << log) - sum;
  if (log > 11 || rest & (rest - 1)) damaged();
  weight.push(highBit(rest) + 1);
  const symbol = new Uint8Array(1 << log);
  const bits = new Uint8Array(1 << log);
  let at = 0;
  for (let w = 1; w <= log; w++) {
    weight.forEach((v, s) => {
      if (v !== w) return;
      const next = at + (1 << (w - 1));
      symbol.fill(s, at, next);
      bits.fill(log + 1 - w, at, next);
      at = next;
    });
  }
  if (at !== 1 << log) damaged();
  return { used, letters: { log, symbol, bits } };
}

function readStream({ log, symbol, bits }, data, out) {
  const from = new Backwards(data);
  for (let i = 0; i < out.length; i++) {
    const at = from.read(log);
    from.left += log - bits[at];
    out[i] = symbol[at];
  }
  if (from.left !== 0) damaged();
}

class Unpacker {
  constructor(out) {
    this.out = out;
    this.at = 0;
    this.last = [1, 4, 8];
  }

  copyIn(data) {
    if (data.length > this.out.length - this.at) damaged();
    this.out.set(data, this.at);
    this.at += data.length;
  }

  readLiterals(data) {
    const kind = data[0] & 3;
    const form = data[0] >> 2 & 3;
    const head = kind < 2 ? [1, 2, 1, 3][form] : [3, 3, 4, 5][form];
    if (data.length < head) damaged();
    let v = 0;
    for (let i = head - 1; i >= 0; i--) v = v * 256 + data[i];
    if (kind < 2) { // as they are, or one repeated
      const count = Math.floor(v / (head === 1 ? 8 : 16));
      const used = head + (kind ? 1 : count);
      if (count > BLOCK_MAX || data.length < used) damaged();
      return { used, literals: kind ? new Uint8Array(count).fill(data[head]) : data.subarray(head, used) };
    }
    const field = 2 ** [10, 10, 14, 18][form];
    const count = Math.floor(v / 16) % field;
    const used = head + Math.floor(v / 16 / field) % field;
    if (count > BLOCK_MAX || data.length < used) damaged();
    let from = data.subarray(head, used);
    if (kind === 2) {
      const got = readLetters(from);
      this.letters = got.letters;
      from = from.subarray(got.used);
    }
    if (!this.letters) damaged();
    const literals = new Uint8Array(count);
    if (form === 0) {
      readStream(this.letters, from, literals);
      return { used, literals };
    }
    if (from.length < 6) damaged();
    const part = (count + 3) >> 2;
    if (part * 3 > count) damaged();
    let at = 6;
    for (let i = 0; i < 4; i++) {
      const size = i < 3 ? from[2 * i] + from[2 * i + 1] * 256 : from.length - at;
      if (size < 0 || at + size > from.length) damaged();
      readStream(this.letters, from.subarray(at, at + size), literals.subarray(part * i, i < 3 ? part * (i + 1) : count));
      at += size;
    }
    return { used, literals };
  }

  block(data) {
    const { used, literals } = this.readLiterals(data);
    let at = used;
    const byte = () => (at < data.length ? data[at++] : damaged());
    let n = byte();
    if (n === 255) n = byte() + byte() * 256 + 0x7F00;
    else if (n >= 128) n = (n - 128) * 256 + byte();
    if (n === 0) {
      if (at !== data.length) damaged();
      this.copyIn(literals);
      return;
    }
    const modes = byte();
    if (modes & 3) damaged();
    const choose = (name, mode, usual, symbols, maxLog) => {
      if (mode === 0) this[name] = usual;
      if (mode === 1) {
        const symbol = byte();
        if (symbol >= symbols) damaged();
        this[name] = { log: 0, states: [{ symbol, bits: 0, next: 0 }] };
      }
      if (mode === 2) {
        const got = readTable(data.subarray(at), symbols, maxLog);
        this[name] = got.table;
        at += got.used;
      }
      return this[name] ?? damaged();
    };
    const literal = choose('literal', modes >> 6, LITERAL_USUAL, 36, 9);
    const offset = choose('offset', modes >> 4 & 3, OFFSET_USUAL, 32, 8);
    const match = choose('match', modes >> 2 & 3, MATCH_USUAL, 53, 9);
    const bits = new Backwards(data.subarray(at));
    let l = literal.states[bits.read(literal.log)];
    let o = offset.states[bits.read(offset.log)];
    let m = match.states[bits.read(match.log)];
    const { out, last } = this;
    let from = 0;
    while (n--) {
      const value = 2 ** o.symbol + bits.read(o.symbol);
      const length = MATCH_BASE[m.symbol] + bits.read(MATCH_BITS[m.symbol]);
      const plain = LITERAL_BASE[l.symbol] + bits.read(LITERAL_BITS[l.symbol]);
      let back = value - 3;
      if (value > 3) {
        last.pop();
        last.unshift(back);
      } else {
        const which = value - 1 + (plain === 0 ? 1 : 0);
        back = which === 3 ? last[0] - 1 : last[which];
        last.splice(Math.min(which, 2), 1);
        last.unshift(back);
      }
      if (n) {
        l = literal.states[l.next + bits.read(l.bits)];
        m = match.states[m.next + bits.read(m.bits)];
        o = offset.states[o.next + bits.read(o.bits)];
      }
      if (bits.left < 0 || from + plain > literals.length) damaged();
      this.copyIn(literals.subarray(from, from + plain));
      from += plain;
      if (back <= 0 || back > this.at || length > out.length - this.at) damaged();
      for (const end = this.at + length; this.at < end; this.at++) out[this.at] = out[this.at - back];
    }
    if (bits.left !== 0) damaged();
    this.copyIn(literals.subarray(from));
  }
}

/** Unpacks one frame of at most `room` bytes. */
export function unzstd(data, room) {
  const head = data[4];
  if (data.length < 6 || data[0] !== 0x28 || data[1] !== 0xB5 || data[2] !== 0x2F || data[3] !== 0xFD || head & 3) damaged();
  const single = head >> 5 & 1;
  let at = 6 - single + (head >> 6 ? 1 << (head >> 6) : single);
  const u = new Unpacker(new Uint8Array(room));
  for (let last = 0; !last;) {
    if (at + 3 > data.length) damaged();
    const b = data[at] + data[at + 1] * 256 + data[at + 2] * 65536;
    at += 3;
    last = b & 1;
    const kind = b >> 1 & 3;
    const n = b >> 3;
    const stored = data.subarray(at, at + (kind === 1 ? 1 : n));
    if (kind === 3 || stored.length < (kind === 1 ? 1 : n) || (kind && n > BLOCK_MAX)) damaged();
    if (kind === 0) u.copyIn(stored);
    else if (kind === 1) u.copyIn(new Uint8Array(n).fill(stored[0]));
    else u.block(stored);
    at += stored.length;
  }
  return u.out.subarray(0, u.at);
}
