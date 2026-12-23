// SPDX-License-Identifier: GPL-2.0-or-later
// node --test web/test/*.test.mjs
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdtempSync, readFileSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import test from 'node:test';
import { patchDol, readDol, UserError } from '../lib/disc.js';
import { applyEdits, applyOps, parseEdits } from '../lib/edits.js';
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
