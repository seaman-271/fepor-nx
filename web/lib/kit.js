// SPDX-License-Identifier: GPL-2.0-or-later
// Downloads the build kit (made by tools/build_kit.mjs): the recompiler, Clang and LLD as
// WebAssembly, and the parts of the port that have no game code in them. Checked by SHA-256 and
// kept in the browser's cache, so it is only downloaded again when it changes.
import { hex } from './disc.js';

const CACHE = 'fepor-kit';

export function unpack(data) {
  const size = new DataView(data.buffer, data.byteOffset).getUint32(0, true);
  const index = JSON.parse(new TextDecoder().decode(data.subarray(4, 4 + size)));
  const files = new Map();
  let at = 4 + size;
  for (const [name, length] of index) {
    files.set(name, data.slice(at, at + length));
    at += length;
  }
  return files;
}

async function gunzip(data) {
  const stream = new Blob([data]).stream().pipeThrough(new DecompressionStream('gzip'));
  return new Uint8Array(await new Response(stream).arrayBuffer());
}

export async function loadManifest() {
  const response = await fetch('kit/manifest.json', { cache: 'no-cache' });
  if (!response.ok) throw new Error(`the build kit is missing (${response.status})`);
  return response.json();
}

export async function loadKit(manifest, onProgress, signal) {
  const total = Object.values(manifest).reduce((sum, f) => sum + f.size, 0);
  const cache = await globalThis.caches?.open(CACHE).catch(() => null);
  let done = 0;
  const load = async ({ file, size, sha256 }) => {
    const url = new URL(`kit/${file}`, document.baseURI).href;
    const cached = await cache?.match(url).catch(() => null);
    const response = cached ?? (await fetch(url, { signal }));
    if (!response.ok) throw new Error(`could not download ${file} (${response.status})`);
    const data = new Uint8Array(size);
    let at = 0;
    const reader = response.body.getReader();
    for (;;) {
      const part = await reader.read();
      if (part.done) break;
      if (at + part.value.length > size) throw new Error(`${file} has the wrong size. Reload the page.`);
      data.set(part.value, at);
      at += part.value.length;
      onProgress((done += part.value.length) / total);
    }
    if ((await hex('SHA-256', data)) !== sha256) {
      await cache?.delete(url).catch(() => {});
      throw new Error(`${file} arrived damaged. Try again.`);
    }
    if (!cached) await cache?.put(url, new Response(data)).catch(() => {}); // a full disk only costs the cache
    return gunzip(data);
  };
  const [llvm, recomp, pack] = await Promise.all([
    load(manifest.llvm).then((d) => WebAssembly.compile(d)),
    load(manifest.recomp).then((d) => WebAssembly.compile(d)),
    load(manifest.pack).then(unpack),
  ]);
  const current = new Set(Object.values(manifest).map((f) => new URL(`kit/${f.file}`, document.baseURI).href));
  for (const request of (await cache?.keys().catch(() => null)) ?? []) {
    if (!current.has(request.url)) await cache.delete(request);
  }
  return { llvm, recomp, files: pack, info: JSON.parse(new TextDecoder().decode(pack.get('/info.json'))) };
}
