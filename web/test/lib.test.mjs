// SPDX-License-Identifier: GPL-2.0-or-later
// node --test web/test/*.test.mjs
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdirSync, mkdtempSync, readFileSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import test from 'node:test';
import { switchAspect } from '../lib/aspect.js';
import { patchDol, readDol, UserError } from '../lib/disc.js';
import { applyEdits, applyOps, parseEdits } from '../lib/edits.js';
import { trimCalls } from '../lib/trim.js';
import { crc32, makeZip } from '../lib/zip.js';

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
  await fails('RVZ\x01........', /compressed/);
  await fails(Buffer.from('01c00bb100000000', 'hex'), /compressed/);
  await fails('CISO....', /compressed/);
  await fails('GFEP01....', /another region/);
  await fails('', /not a plain/);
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
