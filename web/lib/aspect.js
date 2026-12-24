// SPDX-License-Identifier: GPL-2.0-or-later
// The browser's version of tools/aspect_switch.py: lets the generated code run with or without the
// 16:9 code. Every line that the 16:9 code changed becomes a choice between the two lines.

// Functions with changed lines.
const PATCHED = `8004ddb8 80056b0c 8006826c 800723d4 8007cb3c 80085360 8008f400 8009a67c 8009a76c 800a60a4 800a82b0
800aea74 800b8ba8 800b8cb0 800e273c 8011a2fc 80125624 801328a4 8016562c 8016e0e4 8018de24 80190b00 801b3dc8
801eb98c`.split(/\s+/);

// Code that the 16:9 code put into free memory: the port makes it from three branches.
const ADDED = [
  ['80003c00', /((?:    f\[[34]\] = fill\(ldfs\(m, \(r\[2\] \+ 0xffffb4a[04]u\)\)\);\n){2})/g,
    '    if (::fepor::wide_screen) {\n$1    }\n'],
  ['80003c0c', /(    cr\[0\] = cmp_u\(r\[3\], 608u, xer\.so\);\n)    if \(!cr\[0\]\.eq\) \{\n/g,
    '$1    if (!cr[0].eq || !::fepor::wide_screen) {\n'],
  ['80003c24', /(    r\[7\] = r\[7\] \+ 0x59u;\n    r\[12\] = 0x10u;\n)    st16\(m, \(r\[29\] \+ 0x114u\), \(uint16_t\)r\[12\]\);\n/g,
    '    if (::fepor::wide_screen) {\n$1    }\n'
    + '    st16(m, (r[29] + 0x114u), (uint16_t)(::fepor::wide_screen ? r[12] : r[0]));\n'],
];

const HOOKS = '#include "fepor/port_hooks.h"';
const START = '#include "functions.h"\n';

/** Where the function is: [unit, first character, end]. */
function find(units, address) {
  const head = `\nvoid f_${address}(Context& __restrict c) {\n`;
  for (const [name, text] of units) {
    const at = text.indexOf(head);
    if (at >= 0) return [name, at + 1, text.indexOf('\n}\n', at) + 3];
  }
  throw new Error(`function ${address} is missing`);
}

export function merge(old, wide) {
  const a = old.split('\n'), b = wide.split('\n');
  if (a.length !== b.length) throw new Error('the 16:9 code does not match line for line');
  const out = [];
  for (let i = 0; i < b.length;) {
    if (a[i] === b[i]) {
      out.push(b[i++]);
      continue;
    }
    const from = i;
    while (i < b.length && a[i] !== b[i]) i++;
    out.push('    if (::fepor::wide_screen) {', ...b.slice(from, i), '    } else {', ...a.slice(from, i), '    }');
  }
  return out.join('\n');
}

/** Changes `units` (Map of name to bytes) in place; `original` was made without the 16:9 code. */
export function switchAspect(original, units) {
  const read = (map) => new Map([...map].filter(([name]) => /^unit_\d+\.cpp$/.test(name)).map(([name, data]) => [name, new TextDecoder().decode(data)]));
  const before = read(original), after = read(units);
  const changed = new Set();
  const change = (address, edit) => {
    const [name, from, to] = find(after, address);
    let text = after.get(name);
    text = text.slice(0, from) + edit(text.slice(from, to)) + text.slice(to);
    if (!text.includes(HOOKS)) {
      if (!text.includes(START)) throw new Error(`${name}: no place for the include`);
      text = text.replace(START, `${START}${HOOKS}\n`);
    }
    after.set(name, text);
    changed.add(name);
  };
  for (const address of PATCHED) {
    const [name, from, to] = find(before, address);
    change(address, (wide) => merge(before.get(name).slice(from, to), wide));
  }
  for (const [address, pattern, by] of ADDED) {
    change(address, (text) => {
      if (text.match(pattern)?.length !== 1) throw new Error(`function ${address} is not as expected`);
      return text.replace(pattern, by);
    });
  }
  for (const name of changed) units.set(name, new TextEncoder().encode(after.get(name)));
}
