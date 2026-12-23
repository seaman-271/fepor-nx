#!/usr/bin/env node
// SPDX-License-Identifier: GPL-2.0-or-later
// Serves the web installer on http://localhost:8080 (or the given port) for local use.
import { createReadStream, statSync } from 'node:fs';
import { createServer } from 'node:http';
import { extname, join, normalize, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const web = resolve(fileURLToPath(import.meta.url), '../..');
const TYPES = { '.html': 'text/html; charset=utf-8', '.js': 'text/javascript', '.css': 'text/css', '.json': 'application/json', '.jpg': 'image/jpeg', '.gz': 'application/octet-stream' };
const port = Number(process.argv[2] || 8080);

createServer((request, response) => {
  const path = normalize(decodeURIComponent(new URL(request.url, 'http://x').pathname));
  const file = path === '/icon.jpg' ? join(web, '../switch/icon.jpg') : join(web, path === '/' ? 'index.html' : path);
  try {
    if (!statSync(file).isFile()) throw new Error();
  } catch {
    response.writeHead(404).end();
    return;
  }
  response.writeHead(200, { 'content-type': TYPES[extname(file)] ?? 'application/octet-stream', 'cache-control': 'no-cache' });
  createReadStream(file).pipe(response);
}).listen(port, '127.0.0.1', () => console.log(`http://localhost:${port}/`));
