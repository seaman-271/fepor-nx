// SPDX-License-Identifier: GPL-2.0-or-later
// node --test web/test/*.test.mjs
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdirSync, mkdtempSync, readFileSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import test from 'node:test';
import * as zlib from 'node:zlib';
import { switchAspect } from '../lib/aspect.js';
import { patchDol, readDol, UserError } from '../lib/disc.js';
import { applyEdits, applyOps, parseEdits } from '../lib/edits.js';
import { checkJapan, makeJapan, pack, unpack } from '../lib/japan.js';
import { trimCalls } from '../lib/trim.js';
import { crc32, makeZip } from '../lib/zip.js';

const { zstdCompressSync } = zlib; // since Node 22.15
const root = new URL('../..', import.meta.url).pathname;
const dir = mkdtempSync(join(tmpdir(), 'fepor-test-'));
const sha = (kind, data) => createHash(kind).update(data).digest('hex');

/** A made-up DOL: one big section, so that every address of the 16:9 code exists. */
function madeUpDol() {
  const size = 0x380000;
  const dol = Buffer.alloc(0x100 + size, 0x11);
  dol.fill(0, 0, 0x100);
  dol.writeUInt32BE(0x100, 0);
  dol.writeUInt32BE(0x80003100 - 0x3100, 0x48);
  dol.writeUInt32BE(size, 0x90);
  return dol;
}

test('16:9 code: same result as tools/gecko_wide.py', () => {
  const dol = madeUpDol();
  writeFileSync(join(dir, 'main.dol'), dol);
  execFileSync('python3', [join(root, 'tools/gecko_wide.py'), join(dir, 'main.dol'), join(dir, 'wide.dol')]);
  const writes = JSON.parse(execFileSync('python3', ['-c', `
import json, sys
sys.path.insert(0, ${JSON.stringify(join(root, 'tools'))})
import gecko_wide as g
print(json.dumps([[0x80000000 | int(l[2:8], 16), l[9:]] for l in g.GECKO] + [[a, d.hex()] for a, d in g.STRINGS]))`]));
  assert.deepEqual(Buffer.from(patchDol(new Uint8Array(dol), writes)), readFileSync(join(dir, 'wide.dol')));
});

test('disc image: reads the DOL and explains wrong files', async () => {
  const dol = madeUpDol();
  const iso = Buffer.concat([Buffer.alloc(0x2000), dol, Buffer.alloc(100)]);
  iso.write('GFEE01');
  iso.writeUInt32BE(0x2000, 0x420);
  assert.deepEqual(Buffer.from(await readDol(new Blob([iso]), sha('sha1', dol))), dol);
  const fails = (data, pattern) => assert.rejects(readDol(new Blob([data])), (e) => e instanceof UserError && pattern.test(e.message));
  await fails(iso, /differs from the known USA version/);
  await fails(iso.subarray(0, 0x3000), /cut off/);
  await fails('RVZ\x01........', /cut off/);
  await fails('WIA\x01....', /compressed/);
  await fails(Buffer.from('01c00bb100000000', 'hex'), /compressed/);
  await fails('CISO....', /compressed/);
  await fails('GFEP01....', /another region/);
  await fails('', /not an .iso or .rvz/);
});

/** An .rvz of `disc` with 128 KB chunks; the last chunk ends in padding. */
function madeUpRvz(disc, pack) {
  const CHUNK = 0x20000;
  const be = (...words) => Buffer.concat(words.map((w) => { const b = Buffer.alloc(4); b.writeUInt32BE(w); return b; }));
  const parts = [Buffer.alloc(0x124)];
  let at = 0x124;
  const add = (data) => {
    const start = at;
    parts.push(data, Buffer.alloc(-data.length & 3));
    at += data.length + (-data.length & 3);
    return start;
  };
  const chunks = [];
  for (let i = 0; i < disc.length; i += CHUNK) {
    const data = disc.subarray(i, i + CHUNK);
    const last = i + CHUNK >= disc.length;
    const plain = last ? Buffer.concat([be(data.length - 64), data.subarray(0, -64), be(0x80000040), Buffer.alloc(68, 7)]) : data;
    const stored = pack(plain);
    chunks.push(data.some((b) => b) ? be(add(stored) / 4, (stored.length | 0x80000000) >>> 0, last ? plain.length : 0) : be(0, 0, 0));
  }
  const runs = pack(be(0, 0x80, 0, disc.length - 0x80, 0, chunks.length));
  const list = pack(Buffer.concat(chunks));
  const head = parts[0];
  head.write('RVZ\x01', 'latin1');
  be(1, pack === Buffer.from ? 0 : 5, 0, CHUNK).copy(head, 0x48);
  disc.copy(head, 0x58, 0, 0x80);
  be(1, 0, add(runs), runs.length, chunks.length, 0, add(list), list.length).copy(head, 0x48 + 0xB4);
  return Buffer.concat(parts);
}

test('.rvz: the browser and tools/extract_dol.py read the same program', { skip: !zstdCompressSync }, async () => {
  const dol = madeUpDol();
  for (let i = 0x400; i < 0x200000; i += 3) dol[i] = i * i >> 7;
  const iso = Buffer.concat([Buffer.alloc(0x2440), dol, Buffer.alloc(0x9000)]);
  iso.write('GFEE01');
  iso.writeUInt32BE(0x2440, 0x420);
  for (const pack of [Buffer.from, zstdCompressSync]) {
    const rvz = madeUpRvz(iso, pack);
    assert.deepEqual(Buffer.from(await readDol(new Blob([rvz]), sha('sha1', dol))), dol);
    writeFileSync(join(dir, 'game.rvz'), rvz);
    execFileSync('python3', ['-c', `
import sys
sys.path.insert(0, ${JSON.stringify(join(root, 'tools'))})
from disc_image import open_disc
open(sys.argv[2], "wb").write(open_disc(open(sys.argv[1], "rb")).read(0x2440, ${dol.length}))`, join(dir, 'game.rvz'), join(dir, 'rvz.dol')]);
    assert.deepEqual(readFileSync(join(dir, 'rvz.dol')), dol);
    rvz[0x4F] = 3;
    await assert.rejects(readDol(new Blob([rvz])), /unusual compression/);
    await assert.rejects(readDol(new Blob([rvz.subarray(0, 0x3000)])), UserError);
  }
});

test('port edits: same result as tools/port_edits.py', async () => {
  const before = Array.from({ length: 12 }, (_, i) => `line ${i + 1} psq_ld(m, 1); xpsq_st(2); psq_st(3) é`).join('\n');
  const edits = (a, b) => `# comment\n@ unit.cpp ${a} ${b}\n% 2 3\n~ 5 5 1 with  two spaces\n- 7 2\n+ 0 1\n|first\n+ 8 2\n|\n|after eight\n`;
  const after = applyOps('unit.cpp', before, parseEdits(edits('a', 'b'))[0].ops);
  const list = edits(sha('sha256', before), sha('sha256', after));
  writeFileSync(join(dir, 'edits.txt'), list);
  writeFileSync(join(dir, 'unit.cpp'), before);
  execFileSync('python3', [join(root, 'tools/port_edits.py'), join(dir, 'edits.txt'), dir]);
  assert.equal(readFileSync(join(dir, 'unit.cpp'), 'utf8'), after);

  const units = new Map([['unit.cpp', new TextEncoder().encode(before)]]);
  await applyEdits(units, list);
  assert.equal(new TextDecoder().decode(units.get('unit.cpp')), after);
  await assert.rejects(applyEdits(units, list), /not the expected generated file/);
});

test('the real edit list parses', () => {
  const files = parseEdits(readFileSync(join(root, 'switch/port_edits.txt'), 'utf8'));
  assert.ok(files.length > 10);
  for (const f of files) {
    assert.match(f.after, /^[0-9a-f]{64}$/);
    for (const { op, args, block } of f.ops) {
      assert.ok('%~-+'.includes(op));
      if (op === '+') assert.equal(block.length, +args.split(' ')[1]);
    }
  }
});

test('16:9 or 4:3: same result as tools/aspect_switch.py', () => {
  const tool = readFileSync(join(root, 'tools/aspect_switch.py'), 'utf8');
  const patched = /PATCHED = """([\s\S]*?)"""/.exec(tool)[1].split(/\s+/);
  const made = (name, body) => `void f_${name}(Context& __restrict c) {\n${body.map((l) => `    ${l}\n`).join('')}}\n`;
  const code = (wide) => ['#include "fepor/ppc.h"', '#include "functions.h"',
    ...patched.map((name, i) => made(name, ['r[3] = 0x1u;', `r[4] = ${wide ? '0x358u' : '0x260u'};`,
      ...(i % 2 ? ['r[5] = r[4];'] : []), `f[1] = ${wide};`, 'return;'])),
    made('80003c00', ['f[3] = fill(ldfs(m, (r[2] + 0xffffb4a0u)));', 'f[4] = fill(ldfs(m, (r[2] + 0xffffb4a4u)));', 'return;']),
    made('80003c0c', ['cr[0] = cmp_u(r[3], 608u, xer.so);', 'if (!cr[0].eq) {', '}']),
    made('80003c24', ['r[7] = r[7] + 0x59u;', 'r[12] = 0x10u;', 'st16(m, (r[29] + 0x114u), (uint16_t)r[12]);']),
    ''].join('\n');
  const from = join(dir, 'original'), to = join(dir, 'wide');
  for (const [folder, wide] of [[from, false], [to, true]]) {
    mkdirSync(folder);
    writeFileSync(join(folder, 'unit_0000.cpp'), code(wide));
  }
  execFileSync('python3', [join(root, 'tools/aspect_switch.py'), from, to]);
  const map = (wide) => new Map([['unit_0000.cpp', new TextEncoder().encode(code(wide))]]);
  const units = map(true);
  switchAspect(map(false), units);
  const out = new TextDecoder().decode(units.get('unit_0000.cpp'));
  assert.equal(out, readFileSync(join(to, 'unit_0000.cpp'), 'utf8'));
  assert.match(out, /if \(::fepor::wide_screen\) \{\n    r\[4\] = 0x358u;/);
});

test('trimmed calls: same result as tools/trim_calls.py', () => {
  const made = (name, body) => `void f_${name}(Context& __restrict c) {
    [[maybe_unused]] uint8_t* const m = c.ram;
    uint32_t r[32]; v2d f[32]; uint32_t lr;
    [[maybe_unused]] auto in = [&]() { memcpy(r, c.r, sizeof r); };
    [[maybe_unused]] auto out = [&]() { memcpy(c.r, r, sizeof r); };
    in();
${body.map((l) => `    ${l}`).join('\n')}
}`;
  const code = [
    '#include "functions.h"',
    made('80003100', ['r[2] = 0x803a0000u;', 'r[2] = r[2] | 0x1234u;', 'r[13] = 0x80390000u;', 'r[13] = r[13] + 0xfffffff0u;',
      'out();', 'f_80004000(c);', 'in();', 'out();', 'return;']),
    made('80004000', ['{ uint32_t ea = (r[1] + 0xfffffff0u); st32(m, ea, r[1]); r[1] = ea; }', 'st32(m, (r[1] + 0xcu), r[31]);',
      'r[31] = r[3] + 0x1u;', 'if (r[4] == 0) {', 'goto L_80004040;', '}', 'out();', 'f_80005000(c);', 'in();', 'L_80004040:;',
      'r[3] = r[31] + ld32(m, (r[13] + 0x10u));', 'f[1].x = ldfs(m, (r[2] + 0xffff8000u));', 'r[31] = ld32(m, (r[1] + 0xcu));',
      'r[1] = r[1] + 0x10u;', 'out();', 'return;']),
    made('80005000', ['r[3] = r[5] + r[6];', 'r[7] = r[3];', 'out();', '[[clang::musttail]] return f_80006000(c);']),
    made('80006000', ['r[8] = r[7];', 'out();', 'lookup(0x80006000u, t)(c);', 'in();', 'out();', 'return;']),
    '',
  ].join('\n');
  const from = join(dir, 'gen'), to = join(dir, 'trimmed');
  mkdirSync(from);
  writeFileSync(join(from, 'unit_0000.cpp'), code);
  execFileSync('python3', [join(root, 'tools/trim_calls.py'), from, to]);
  const out = trimCalls(new Map([['unit_0000.cpp', code]])).get('unit_0000.cpp');
  assert.equal(out, readFileSync(join(to, 'unit_0000.cpp'), 'utf8'));
  assert.match(out, /c\.r\[3\] = r\[3\];/); // calls still pass values on
  assert.match(out, /rd32\(ram_at\(m, 0x8038fff0u, 16\)\)/);
  assert.ok(!out.includes('memcpy'));
});

test('zip: readable by another program, checksums right', async () => {
  assert.equal(crc32(new TextEncoder().encode('123456789')), 0xcbf43926);
  const big = Buffer.alloc(3_000_001, 'fepor');
  const zip = await makeZip([{ name: 'switch/a.nro', blob: new Blob(['hello']) }, { name: 'switch/game.iso', blob: new Blob([big]) }]);
  writeFileSync(join(dir, 'a.zip'), Buffer.from(await zip.arrayBuffer()));
  const out = execFileSync('python3', ['-c', `
import sys, zipfile, hashlib
z = zipfile.ZipFile(sys.argv[1])
assert z.testzip() is None
print([(n, hashlib.sha256(z.read(n)).hexdigest()) for n in z.namelist()])`, join(dir, 'a.zip')], { encoding: 'utf8' });
  assert.ok(out.includes('switch/a.nro') && out.includes(sha('sha256', big)));
});

/** A made-up disc with everything that japan.dat is made from. */
function madeUpDisc(id, seed) {
  const be = (...list) => { const b = Buffer.alloc(4 * list.length); list.forEach((w, i) => b.writeUInt32BE(w, 4 * i)); return b; };
  const units = (map, kind, names) => {
    const texts = Buffer.from(names.map((n) => `bmap${map}_${n}_${kind}\0`).join(''));
    const data = Buffer.from(`units of ${map} ${kind} ${seed}`.padEnd(64 + 4 * map));
    let at = 0;
    const table = names.map((n, i) => { const e = be(4 * i, at); at += `bmap${map}_${n}_${kind}\0`.length; return e; });
    const body = Buffer.concat([be(data.length, 0, names.length), Buffer.alloc(16), data, ...table, texts]);
    return Buffer.concat([be(body.length + 4), body]);
  };
  const archive = (files) => {
    const names = files.map(([n]) => Buffer.from(`${n}\0`));
    let nameAt = 8 + 16 * files.length, at = nameAt + Buffer.concat(names).length;
    const table = files.map(([, d], i) => { const e = be(0, nameAt, at, d.length); nameAt += names[i].length; at += d.length; return e; });
    return pack(Buffer.concat([Buffer.from('pack'), Buffer.from([0, files.length, 0, 0]), ...table, ...names, ...files.map(([, d]) => d)]));
  };
  const maps = Array.from({ length: 31 }, (_, i) => String(i + 1).padStart(2, '0')).map((map) => [`bmap${map}`, [['dispos.cmp',
    archive(['h', 'n', 'c', 'm'].map((k) => [`dispos_${k}.bin`, units(map, k, map === '30' ? ['first', 'z03'] : ['first'])]))]]]);
  const texts = Buffer.from('first\0bmap30_z03_n\0bmap30_z04_h\0bmap30_z03_m\0');
  const push = (n) => { const b = Buffer.from([0x1D, 0, 0]); b.writeUInt16BE(texts.indexOf(n), 1); return b; };
  const script = Buffer.concat([Buffer.alloc(0x2C), texts, push('bmap30_z04_h'), push('bmap30_z03_m'), Buffer.from([0x38, 0, 0, 3])]);
  script.writeUInt32LE(0x2C, 0x24);
  const movie = (n) => {
    const frames = [5, 9, 7].map((k) => [Buffer.alloc(16 * k, 3), Buffer.alloc(32 + 16 * (k % 2), seed.charCodeAt(0) + n)]);
    const sizes = frames.map(([v, s]) => 16 + v.length + s.length);
    const head = Buffer.alloc(0x60);
    be(frames.length, sizes[0]).copy(head, 0x14);
    be(0x60).copy(head, 0x28);
    return Buffer.concat([head, ...frames.flatMap(([v, s], i) => [be(sizes[i + 1] ?? 0, sizes[i - 1] ?? 0, v.length, s.length), v, s])]);
  };
  const root = [['Movie', ['s01', 's02', 's05', 's08'].map((n, i) => [`${n}.thp`, movie(i)])], ['Scripts', [['C30.cmb', script]]], ['zmap', maps]];
  const entries = [], names = [];
  const walk = (list) => list.forEach(([name, what]) => {
    const e = { name, file: Array.isArray(what) ? null : what };
    entries.push(e);
    if (!e.file) { walk(what); e.end = entries.length + 1; }
  });
  walk(root);
  let nameAt = 0, at = 0x8000;
  const table = [be(0x01000000, 0, entries.length + 1)];
  const parts = [];
  for (const e of entries) {
    table.push(e.file ? be(nameAt, at, e.file.length) : be(0x01000000 | nameAt, 0, e.end));
    names.push(Buffer.from(`${e.name}\0`));
    nameAt += e.name.length + 1;
    if (e.file) { parts.push(e.file); at += e.file.length; }
  }
  const fst = Buffer.concat([...table, ...names]);
  const disc = Buffer.alloc(0x8000);
  disc.write(id);
  be(0x2440, fst.length).copy(disc, 0x424);
  fst.copy(disc, 0x2440);
  return Buffer.concat([disc, ...parts]);
}

test('japan.dat: same result as tools/japan.py, and only the right discs', async () => {
  const noise = Buffer.from(Array.from({ length: 9000 }, (_, i) => (i * i >> 5) % 7));
  assert.deepEqual(Buffer.from(unpack(pack(noise))), noise);
  const usa = madeUpDisc('GFEE01', 'usa'), japan = madeUpDisc('GFEJ01', 'japan');
  writeFileSync(join(dir, 'usa.iso'), usa);
  writeFileSync(join(dir, 'japan.iso'), japan);
  for (const [flags, words] of [[1, ['maniac']], [2, ['voices']], [3, []]]) {
    execFileSync('python3', [join(root, 'tools/japan.py'), join(dir, 'usa.iso'), join(dir, 'japan.iso'), join(dir, 'japan.dat'), ...words]);
    const made = Buffer.from(await (await makeJapan(new Blob([usa]), new Blob([japan]), flags)).arrayBuffer());
    assert.deepEqual(made, readFileSync(join(dir, 'japan.dat')));
    assert.equal(made.readUInt32BE(12), (flags & 1 ? 64 : 0) + (flags & 2 ? 12 : 0));
  }
  await checkJapan(new Blob([japan]));
  await assert.rejects(checkJapan(new Blob([usa])), UserError);
  await assert.rejects(checkJapan(new Blob([])), UserError);
  await assert.rejects(makeJapan(new Blob([japan]), new Blob([japan]), 3), UserError);
});
