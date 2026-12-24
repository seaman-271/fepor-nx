#!/usr/bin/env node
// SPDX-License-Identifier: GPL-2.0-or-later
// Clang from the kit's llvm.wasm as a normal command, for tools/build_kit.mjs: the parts of the
// port without game code are compiled by the very compiler that builds the game code in the browser,
// so their bitcode always fits together.
//
// LLVM_WASM=/path/to/llvm.wasm wasm-clang.mjs <clang arguments>
import { mkdirSync, readFileSync, readdirSync, statSync, writeFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { run } from '../lib/wasi.js';

const files = new Map();
const addTree = (dir, { as = dir, deep = true } = {}) => {
  let entries;
  try {
    entries = readdirSync(dir, { withFileTypes: true });
  } catch {
    return; // a missing include folder is not an error for a compiler either
  }
  for (const entry of entries) {
    const path = join(dir, entry.name);
    if (entry.isDirectory()) deep && addTree(path, { as: join(as, entry.name) });
    else if (statSync(path, { throwIfNoEntry: false })?.isFile()) files.set(join(as, entry.name), new Uint8Array(readFileSync(path)));
  }
};

// The program sees "/" as its working directory: make every path absolute.
const args = [];
const given = process.argv.slice(2);
let output;
for (let i = 0; i < given.length; i++) {
  const arg = given[i];
  if (arg === '-isystem' || arg === '-I') {
    const dir = resolve(given[++i]);
    addTree(dir);
    args.push(arg, dir);
  } else if (arg.startsWith('-I')) {
    const dir = resolve(arg.slice(2));
    addTree(dir);
    args.push(`-I${dir}`);
  } else if (arg === '-o') {
    output = resolve(given[++i]);
    args.push('-o', output);
    files.set(join(dirname(output), '.keep'), new Uint8Array(0));
  } else if (/\.(c|cpp)$/.test(arg)) {
    addTree(dirname(resolve(arg)), { deep: false });
    args.push(resolve(arg));
  } else if (arg.startsWith('-fprofile-use=')) {
    const path = resolve(arg.slice(14));
    files.set(path, new Uint8Array(readFileSync(path)));
    args.push(`-fprofile-use=${path}`);
  } else {
    args.push(arg);
  }
}

// Clang's own headers: next to llvm.wasm on the disk, in /usr/include for the program.
addTree(join(dirname(resolve(process.env.LLVM_WASM)), 'include'), { as: '/usr/include' });

const module = await WebAssembly.compile(readFileSync(process.env.LLVM_WASM));
const before = new Set(files.keys());
const result = await run(module, ['clang', ...args], files, { onLine: (line, fd) => (fd === 1 ? console.log(line) : console.error(line)) });
for (const [name, data] of files) {
  if (before.has(name) || name.startsWith('/tmp/clang')) continue;
  mkdirSync(dirname(name), { recursive: true });
  writeFileSync(name, data);
}
process.exit(result.code);
