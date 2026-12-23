// SPDX-License-Identifier: GPL-2.0-or-later
// The whole page in Chromium, with a made-up disc (any image that starts with GFEE01 and has a
// PowerPC main.dol with functions at the two HLE addresses of fepor-recomp's GFEE01.toml).
// The real disc's checks are switched off, so this shows that the build works, not that the game does.
//
// node web/test/browser.mjs <disc.iso> <out dir> [jobs]
import { spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { closeSync, openSync, readFileSync, readSync } from 'node:fs';
import { createRequire } from 'node:module';
import { join } from 'node:path';

const { chromium } = createRequire(import.meta.url)('playwright');
const [iso, out, jobs = '4'] = process.argv.slice(2);
const server = spawn('node', [new URL('../tools/serve.mjs', import.meta.url).pathname, '8099'], { stdio: ['ignore', 'pipe', 'inherit'] });
await new Promise((r) => server.stdout.once('data', r));

const fd = openSync(iso, 'r');
const read = (at, size) => (readSync(fd, (read.b = Buffer.alloc(size)), 0, size, at), read.b);
const start = read(0x420, 4).readUInt32BE();
const header = read(start, 0x100);
const size = Math.max(...Array.from({ length: 18 }, (_, i) => header.readUInt32BE(4 * i) + header.readUInt32BE(0x90 + 4 * i)));
const sha1 = createHash('sha1').update(read(start, size)).digest('hex');
closeSync(fd);

const browser = await chromium.launch();
try {
  const page = await browser.newPage({ acceptDownloads: true, viewport: { width: 1000, height: 1300 } });
  page.on('console', (m) => console.log(`[page] ${m.text()}`));
  page.on('pageerror', (e) => console.log(`[page error] ${e.message}`));
  await page.goto('http://localhost:8099/');
  await page.setInputFiles('#iso', iso);
  await page.waitForSelector('#discState.bad'); // not the real game: refused
  console.log('refused:', await page.textContent('#discState'));

  await page.route('**/config.js', (route) => route.fulfill({
    contentType: 'text/javascript', body: `export const DISC_SHA1 = '${sha1}'; export const VERIFY = false;`,
  }));
  await page.reload();
  await page.setInputFiles('#iso', iso);
  await page.waitForSelector('#build:enabled');
  if (await page.locator(`#jobs option[value="${jobs}"]`).count()) await page.selectOption('#jobs', jobs);
  await page.click('#build');
  let last = '';
  for (let shot = false; ;) {
    await page.waitForTimeout(2000);
    const now = await page.evaluate(() => `${document.querySelector('#stages .now')?.textContent}: ${document.querySelector('#status').textContent}`);
    if (now.split(',')[0] !== last && /of\s/.test(now)) console.log(now);
    last = now.split(',')[0];
    if (!shot && /^Compile: [1-9]/.test(now)) {
      await page.screenshot({ path: join(out, 'building.png') });
      shot = true;
    }
    if (await page.isVisible('#failure')) throw new Error(await page.textContent('#failure'));
    if (await page.isEnabled('#saveZip')) break;
  }
  await page.screenshot({ path: join(out, 'done.png') });
  for (const [button, name] of [['#saveNro', 'fepor-nx.nro'], ['#saveZip', 'fepor-nx.zip']]) {
    const [download] = await Promise.all([page.waitForEvent('download'), page.click(button)]);
    await download.saveAs(join(out, name));
    console.log(name, readFileSync(join(out, name)).length);
  }
} finally {
  await browser.close();
  server.kill();
}
