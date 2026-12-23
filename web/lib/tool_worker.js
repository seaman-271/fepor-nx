// SPDX-License-Identifier: GPL-2.0-or-later
// Runs one WebAssembly program (the recompiler, Clang or LLD) and hands back the files it wrote.
import { run } from './wasi.js';

self.onmessage = async ({ data: { module, args, files, want } }) => {
  try {
    const all = new Map(files);
    const result = await run(module, args, all, { outputs: want });
    const out = [];
    for (const [name, data] of all) {
      // copies, so that nothing but the result itself is sent back
      if (want.some((w) => name === w || (w.endsWith('/') && name.startsWith(w)))) out.push([name, data.slice()]);
    }
    self.postMessage({ ...result, files: out }, out.map(([, data]) => data.buffer));
  } catch (error) {
    self.postMessage({ crash: String(error?.message ?? error) });
  }
};
