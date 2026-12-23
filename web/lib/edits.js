// SPDX-License-Identifier: GPL-2.0-or-later
// The browser's version of tools/port_edits.py: applies switch/port_edits.txt to the generated C++.
// Every file is checked by SHA-256 before and after.
import { hex } from './disc.js';

export function parseEdits(text) {
  const files = [];
  for (const line of text.split('\n')) {
    if (line.startsWith('@ ')) {
      const [name, before, after] = line.slice(2).trim().split(/\s+/);
      files.push({ name, before, after, ops: [] });
    } else if (line.startsWith('|')) {
      files.at(-1).ops.at(-1).block.push(line.slice(1));
    } else if (line && !line.startsWith('#')) {
      files.at(-1).ops.push({ op: line[0], args: line.slice(2), block: [] });
    }
  }
  return files;
}

export function applyOps(name, text, ops) {
  const lines = text.split('\n');
  const drop = new Set();
  const insert = new Map();
  for (const { op, args, block } of ops) {
    if (op === '~') {
      const [, n, column, length, replacement] = /^(\d+) (\d+) (\d+) (.*)$/s.exec(args);
      const line = lines[n - 1];
      lines[n - 1] = line.slice(0, +column) + replacement + line.slice(+column + +length);
      continue;
    }
    const [first, second] = args.trim().split(/\s+/).map(Number);
    if (op === '%') {
      for (let i = first - 1; i < second; i++) {
        lines[i] = lines[i].replace(/\bpsq_(ld|st)\(/g, '::fepor::battle_$1(');
      }
    } else if (op === '-') {
      for (let i = first; i < first + second; i++) drop.add(i);
    } else if (op === '+') {
      if (block.length !== second) throw new Error(`${name}: bad edit list`);
      insert.set(first, block);
    } else {
      throw new Error(`unknown edit ${op}`);
    }
  }
  const out = [...(insert.get(0) ?? [])];
  lines.forEach((line, i) => {
    if (!drop.has(i + 1)) out.push(line);
    out.push(...(insert.get(i + 1) ?? []));
  });
  return out.join('\n');
}

/** Changes `units` (Map of name to bytes) in place. */
export async function applyEdits(units, editText) {
  for (const { name, before, after, ops } of parseEdits(editText)) {
    const bytes = units.get(name);
    if (!bytes || (await hex('SHA-256', bytes)) !== before) {
      throw new Error(`${name} is not the expected generated file`);
    }
    const out = new TextEncoder().encode(applyOps(name, new TextDecoder().decode(bytes), ops));
    if ((await hex('SHA-256', out)) !== after) throw new Error(`${name} came out wrong after the port's changes`);
    units.set(name, out);
  }
}
