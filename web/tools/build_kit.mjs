#!/usr/bin/env node
// SPDX-License-Identifier: GPL-2.0-or-later
// Makes web/kit/, everything the web page needs that does not come from a disc. No game data goes in.
//
//   DEVKITPRO      devkitPro root (as in the README)
//   LLVM_WASM      llvm.wasm from tools/build_llvm.sh
//   RECOMP_WASM    fepor-recomp.wasm (cargo build --target wasm32-wasip1 -p fepor-recomp)
//   JOBS           parallel jobs (default 4)
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { cpSync, existsSync, mkdirSync, mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { basename, dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { gzipSync } from 'node:zlib';

const web = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const root = resolve(web, '..');
const env = (name) => {
  if (!process.env[name] || !existsSync(process.env[name])) throw new Error(`set ${name}`);
  return resolve(process.env[name]);
};
const dkp = env('DEVKITPRO');
const llvm = env('LLVM_WASM');
const recomp = env('RECOMP_WASM');
const cross = join(dkp, 'devkitA64/bin/aarch64-none-elf-');
const work = mkdtempSync(join(tmpdir(), 'fepor-kit-'));
const command = (program, args, options = {}) => execFileSync(program, args, {
  encoding: 'utf8', stdio: ['ignore', 'pipe', 'inherit'], maxBuffer: 1 << 28, ...options,
});

const files = new Map();
const add = (name, path) => files.set(name, readFileSync(path));

try {
  cpSync(join(root, 'switch'), join(work, 'switch'), { recursive: true });
  cpSync(join(root, 'tools'), join(work, 'tools'), { recursive: true });
  for (const old of ['switch/build', 'switch/thirdparty/nxthp/out']) rmSync(join(work, old), { recursive: true, force: true });
  const cwd = join(work, 'switch');
  const childEnv = { ...process.env, DEVKITPRO: dkp, LLVM_WASM: llvm, CLANG_BIN: join(web, 'tools/wasm-clang.mjs') };

  // The Makefile wants generated units; an empty one is enough to build everything else and to
  // read the flags that the real ones get.
  const gen = join(work, 'gen');
  mkdirSync(gen);
  writeFileSync(join(gen, 'unit_0000.cpp'), '');
  const make = (...args) => command('make', [`GEN_DIR=${gen}`, 'PGO=1', 'PGO_PROFILE=fepor.profdata', 'LTO=1', ...args], { cwd, env: childEnv });

  // 1. Every object without game code, as listed by the Makefile.
  const objects = make('--no-print-directory', '--eval', 'kit-objects: ; @echo $(filter-out $(GEN_OBJ) $(NXTHP_OBJ),$(GAME_OBJS))', 'kit-objects')
    .trim().split(/\s+/);
  console.log(`compiling ${objects.length} objects ...`);
  make(`-j${process.env.JOBS || 4}`, 'fepor-nx.nacp', ...objects);
  const names = objects.map((path) => `/obj/${path.replace(/^build\//, '')}`);
  objects.forEach((path, i) => add(names[i], join(cwd, path)));

  // 2. The flags of the game units, with the paths they have in the browser.
  const line = make('-n', 'build/gen/unit_0000.o').split('\n').find((l) => l.includes('unit_0000.cpp'));
  const generic = line.trim().split(/\s+/).slice(1).filter((a) => !/^(-I.*|-c|-o|-MMD|-MP|.*unit_0000\.(cpp|o))$/.test(a))
    .map((a) => a.replace(/^-fprofile-use=.*/, '-fprofile-use=/fepor.profdata'));
  if (!generic.includes('-flto=thin') || !generic.includes('-fprofile-use=/fepor.profdata')) throw new Error(`unexpected compile line: ${line}`);
  const wrapper = readFileSync(join(root, 'tools/switch-clang'), 'utf8');
  const target = /exec "\$CLANG_BIN" ([\s\S]*?)"\$@"/.exec(wrapper)[1].replace(/\\\n/g, ' ').replace(/-isystem "[^"]*"/g, '')
    .trim().split(/\s+/);
  const sysroot = join(dkp, 'devkitA64/aarch64-none-elf');
  const cxx = readdirSync(join(sysroot, 'include/c++'))[0];
  const system = [`include/c++/${cxx}`, `include/c++/${cxx}/aarch64-none-elf`, 'include'];
  const include = [...system.flatMap((dir) => ['-isystem', `/include/sdk/${dir.slice(8)}`.replace(/\/$/, '')]), '-I/include/port', '-I/gen'];
  const compile = [...target, ...generic, ...include];

  // 3. The headers those units use: what ppc.h, dispatch.h and the port's own edits include.
  const editText = readFileSync(join(root, 'switch/port_edits.txt'), 'utf8');
  const probe = ['#include "fepor/ppc.h"', '#include "fepor/dispatch.h"', '#include "fepor/port_hooks.h"',
    ...editText.split('\n').filter((l) => /^\|\s*#\s*include/.test(l)).map((l) => l.slice(1))];
  writeFileSync(join(work, 'probe.cpp'), `${[...new Set(probe)].join('\n')}\n`);
  const dependencies = command(join(root, 'tools/switch-clang'), ['-M', '-Iinclude', join(work, 'probe.cpp')], { cwd, env: childEnv });
  for (const path of dependencies.replace(/\\\n/g, ' ').split(/\s+/).slice(1)) {
    if (!path || path.endsWith('probe.cpp')) continue;
    if (path.startsWith(`${sysroot}/include/`)) add(`/include/sdk/${path.slice(sysroot.length + 9)}`, path);
    else if (path.startsWith(`${cwd}/include/`)) add(`/include/port/${path.slice(cwd.length + 9)}`, path);
    else if (path.startsWith('/usr/')) continue; // Clang's own headers, added below
    else throw new Error(`header from an unexpected place: ${path}`);
  }

  command('bash', [join(work, 'tools/build_nxthp.sh')], { env: childEnv });

  // 4. Libraries, without debug information.
  const gcc = command(`${cross}g++`, ['-fPIE', '-mtp=soft', '-print-libgcc-file-name']).trim();
  const libraries = {
    'crti.o': join(dirname(gcc), 'crti.o'),
    'crtbegin.o': join(dirname(gcc), 'crtbegin.o'),
    'crtend.o': join(dirname(gcc), 'crtend.o'),
    'crtn.o': join(dirname(gcc), 'crtn.o'),
    'libgcc.a': gcc,
    ...Object.fromEntries(['stdc++', 'm', 'c', 'sysbase'].map((l) => [`lib${l}.a`, join(sysroot, `lib/pic/lib${l}.a`)])),
    ...Object.fromEntries(['deko3d', 'nx'].map((l) => [`lib${l}.a`, join(dkp, `libnx/lib/lib${l}.a`)])),
    'nxthp.o': join(cwd, 'thirdparty/nxthp/out/nxthp.o'),
  };
  for (const [name, path] of Object.entries(libraries)) {
    const stripped = join(work, name);
    command(`${cross}objcopy`, ['--strip-debug', path, stripped]);
    add(`/lib/${name}`, stripped);
  }

  // libnx's linker script, changed for LLD: it wants the TLS segment to be named, it would store
  // the zeroes of .main.tls (and so of .bss) in the file, it has a second kind of .relr section, and
  // it cannot read two unused lines.
  let script = readFileSync(join(dkp, 'libnx/switch.ld'), 'utf8');
  for (const [from, to] of [
    [/^\s*SORT\(CONSTRUCTORS\)\n/m, ''],
    [/^\s*\.gnu_extab.*\n/m, ''],
    [/^(\s*)dyn(\s+)PT_DYNAMIC;\n/m, '$&$1tls$2PT_TLS;\n'],
    [/(\.tdata :\s*\{[^}]*\} :data)/, '$1 :tls'],
    [/(\.tbss :\s*\{[^}]*\} :data)/, '$1 :tls'],
    [/\*\(\.relr\.\*\)/, '*(.relr.dyn)'],
    [/(\.main\.tls ALIGN\(.*\)) :/, '$1 (NOLOAD) :'],
  ]) {
    if (!from.test(script)) throw new Error(`switch.ld has changed: ${from}`);
    script = script.replace(from, to);
  }
  files.set('/lib/switch.ld', Buffer.from(script));
  // GNU ld's --nx-module-name (a devkitPro addition) writes this section; LLD gets it as an object.
  writeFileSync(join(work, 'name.s'), '.section .nx-module-name,"a"\n.word 0\n.word 8\n.ascii "fepor-nx"\n.byte 0\n');
  command(`${cross}as`, [join(work, 'name.s'), '-o', join(work, 'name.o')]);
  add('/lib/name.o', join(work, 'name.o'));

  add('/fepor-nx.nacp', join(cwd, 'fepor-nx.nacp'));
  add('/icon.jpg', join(cwd, 'icon.jpg'));
  add('/fepor.profdata', join(cwd, 'fepor.profdata'));
  files.set('/port_edits.txt', Buffer.from(editText));

  const gecko = JSON.parse(command('python3', ['-c', `
import json, sys
sys.path.insert(0, sys.argv[1])
import gecko_wide as g
lines = [l.split() for l in g.GECKO]
assert all(a[:2] == "04" for a, _ in lines)
print(json.dumps([[0x80000000 | int(a, 16) & 0xFFFFFF, v] for a, v in lines] + [[a, d.hex()] for a, d in g.STRINGS]))
`, join(work, 'tools')]));

  const lib = (name) => `/lib/${name}`;
  files.set('/info.json', Buffer.from(JSON.stringify({
    objects: names,
    compile,
    backend: [...target.filter((a) => !a.startsWith('-std')), ...generic.filter((a, i) => a !== '-flto=thin'
      && !/^-W?(no-)?(fprofile-|profile-)|^-static-func/.test(a) && !(a === '-mllvm' && generic[i + 1].startsWith('-static-func')))],
    gecko,
    link: {
      before: ['-m', 'aarch64elf', '-T', lib('switch.ld'), '-pie', '--no-dynamic-linker', '--gc-sections', '-z', 'text', '-z', 'now',
        '--pack-dyn-relocs=relr', '--build-id=sha1', '-u', 'main', lib('crti.o'), lib('crtbegin.o'), lib('name.o')],
      after: ['nxthp.o', 'libdeko3d.a', 'libnx.a', 'libstdc++.a', 'libm.a'].map(lib).concat(
        '--start-group', ['libgcc.a', 'libc.a', 'libsysbase.a'].map(lib), '--end-group', lib('crtend.o'), lib('crtn.o')),
    },
  }, null, 1)));

  // Clang's own headers (stddef.h and so on) sit where the compiler looks for them.
  const resource = join(dirname(llvm), 'include');
  const own = ['stddef.h', 'stdint.h', 'stdarg.h', 'limits.h', 'float.h',
    ...readdirSync(resource).filter((f) => /^__(stddef|stdarg)_/.test(f))];
  for (const name of own) add(`/usr/include/${name}`, join(resource, name));

  const out = join(web, 'kit');
  rmSync(out, { recursive: true, force: true });
  mkdirSync(out);
  const sorted = [...files].sort(([a], [b]) => (a < b ? -1 : 1));
  const index = Buffer.from(JSON.stringify(sorted.map(([name, data]) => [name, data.length])));
  const length = Buffer.alloc(4);
  length.writeUInt32LE(index.length);
  const manifest = {};
  for (const [key, name, data] of [
    ['llvm', 'llvm.wasm', readFileSync(llvm)],
    ['recomp', 'fepor-recomp.wasm', readFileSync(recomp)],
    ['pack', 'pack.bin', Buffer.concat([length, index, ...sorted.map(([, data]) => data)])],
  ]) {
    const packed = gzipSync(data, { level: 9 });
    const sha256 = createHash('sha256').update(packed).digest('hex');
    const file = `${basename(name)}.${sha256.slice(0, 12)}.gz`;
    writeFileSync(join(out, file), packed);
    manifest[key] = { file, size: packed.length, sha256 };
    console.log(`${file}: ${(packed.length / 1e6).toFixed(1)} MB (${(data.length / 1e6).toFixed(1)} MB unpacked)`);
  }
  writeFileSync(join(out, 'manifest.json'), JSON.stringify(manifest, null, 1));
} finally {
  rmSync(work, { recursive: true, force: true });
}
