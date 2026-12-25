// SPDX-License-Identifier: GPL-2.0-or-later
import { buildNro, Cancelled } from './lib/build.js';
import { isRvz, readDol, UserError } from './lib/disc.js';
import { checkJapan, makeJapan, MANIAC, VOICES } from './lib/japan.js';
import { loadKit, loadManifest } from './lib/kit.js';
import { makeZip } from './lib/zip.js';
import { DISC_SHA1, VERIFY } from './config.js';

const $ = (id) => document.getElementById(id);
const FOLDER = ['switch', 'fepor-nx'];
const STAGES = ['kit', 'translate', 'compile', 'optimise', 'link'];
const state = { file: null, name: '', dol: null, manifest: null, kit: null, nro: null, abort: null, busy: false, japan: null };

const megabytes = (n) => `${Math.round(n / 1e6)} MB`;
const clock = (ms) => `${Math.floor(ms / 60000)}:${String(Math.floor(ms / 1000) % 60).padStart(2, '0')}`;

const extras = () => (state.japan ? MANIAC * $('maniac').checked | VOICES * $('voices').checked : 0);

function update() {
  const { file, dol, manifest, nro, abort, busy, japan } = state;
  $('iso').disabled = busy;
  $('build').disabled = busy || !dol || !manifest;
  $('cancel').hidden = !abort;
  $('jobs').disabled = busy;
  for (const id of ['saveCard', 'saveZip', 'saveNro']) $(id).disabled = busy || !nro || !file;
  $('japan').disabled = busy;
  for (const id of ['maniac', 'voices']) $(id).disabled = busy || !japan;
  $('saveJapan').hidden = $('japanHelp').hidden = !japan;
  $('saveJapan').disabled = busy || !file || !extras();
}

// ---- disc ----
async function choose(file) {
  if (!file || state.busy) return;
  Object.assign(state, { file: null, dol: null, nro: null });
  $('saveState').textContent = '';
  $('discState').className = '';
  $('discState').textContent = `Checking ${file.name} ...`;
  update();
  try {
    const dol = await readDol(file, DISC_SHA1);
    Object.assign(state, { file, name: await isRvz(file) ? 'game.rvz' : 'game.iso', dol });
    $('discState').className = 'good';
    $('discState').textContent = `${file.name}: this is the right disc.`;
  } catch (error) {
    $('discState').className = 'bad';
    $('discState').textContent = error instanceof UserError ? error.message : `Could not read ${file.name}: ${error.message}`;
  }
  update();
}
async function chooseJapan(file) {
  if (!file || state.busy) return;
  state.japan = null;
  let text = `${file.name}: this is the right disc.`;
  try {
    await checkJapan(file);
    state.japan = file;
  } catch (error) {
    text = error instanceof UserError ? error.message : `Could not read ${file.name}: ${error.message}`;
  }
  $('japanState').className = state.japan ? 'good' : 'bad';
  $('japanState').textContent = text;
  update();
}
for (const [input, area, take] of [['iso', 'drop', choose], ['japan', 'dropJapan', chooseJapan]]) {
  $(input).addEventListener('change', (event) => {
    take(event.target.files[0]);
    event.target.value = ''; // so that the same file can be chosen again
  });
  for (const type of ['dragenter', 'dragover', 'dragleave', 'drop']) {
    $(area).addEventListener(type, (event) => {
      event.preventDefault();
      $(area).classList.toggle('over', type === 'dragenter' || type === 'dragover');
      if (type === 'drop') take(event.dataTransfer.files[0]);
    });
  }
}
for (const id of ['maniac', 'voices']) $(id).addEventListener('change', update);

// ---- build ----
function show(stage, fraction = 0, text = '') {
  const at = STAGES.indexOf(stage);
  document.querySelectorAll('#stages li').forEach((li, i) => {
    li.className = i < at ? 'done' : i === at ? 'now' : '';
    if (i === at) li.setAttribute('aria-current', 'step');
    else li.removeAttribute('aria-current');
  });
  const [done, total] = /^(\d+) of (\d+)$/.exec(text)?.slice(1).map(Number) ?? [Math.floor(fraction * 24), 24];
  const map = $('map');
  while (map.children.length > total) map.lastChild.remove();
  while (map.children.length < total) map.append(document.createElement('i'));
  const lanes = /of/.test(text) ? +$('jobs').value : 1;
  [...map.children].forEach((tile, i) => {
    tile.className = i < done ? 'done' : i < done + lanes ? 'busy' : '';
  });
  state.progress = text;
}

$('build').addEventListener('click', async () => {
  const abort = new AbortController();
  Object.assign(state, { abort, busy: true, nro: null });
  $('failure').hidden = true;
  $('progress').hidden = false;
  $('saveState').textContent = '';
  update();
  const started = Date.now();
  const tick = () => {
    $('status').textContent = [state.progress, clock(Date.now() - started)].filter(Boolean).join(', ');
  };
  const timer = setInterval(tick, 1000);
  const wake = await navigator.wakeLock?.request('screen').catch(() => null);
  try {
    show('kit');
    state.kit ??= await loadKit(state.manifest, (f) => show('kit', f, `${Math.round(f * 100)} %`), abort.signal);
    const { nro, peak } = await buildNro({
      dol: state.dol, kit: state.kit, jobs: +$('jobs').value, signal: abort.signal, report: show, verify: VERIFY,
    });
    console.info(`fepor-nx.nro: ${nro.length} bytes; most memory used by one job: ${megabytes(peak)}`);
    state.nro = nro;
    document.querySelectorAll('#stages li').forEach((li) => { li.className = 'done'; li.removeAttribute('aria-current'); });
    document.querySelectorAll('#map i').forEach((tile) => { tile.className = 'done'; });
    $('status').textContent = `Done in ${clock(Date.now() - started)}. Now save it below.`;
  } catch (error) {
    if (abort.signal.aborted || error instanceof Cancelled) {
      $('progress').hidden = true;
    } else {
      console.error(error);
      const network = STAGES.indexOf('kit') === [...document.querySelectorAll('#stages li')].findIndex((li) => li.className === 'now');
      $('status').textContent = '';
      $('failureText').textContent = error.crash
        ? 'A build step crashed, most likely because it ran out of memory. Close other tabs and programs, choose fewer parallel jobs and build again.'
        : network ? 'Could not get the build tools. Check your connection and build again.'
          : 'The build failed. Please open an issue on GitHub with the details below.';
      $('failureLog').textContent = `${error.message}\n${navigator.userAgent}`;
      $('failure').hidden = false;
      document.querySelectorAll('#map i.busy').forEach((tile) => { tile.className = ''; });
    }
  } finally {
    clearInterval(timer);
    wake?.release();
    Object.assign(state, { abort: null, busy: false });
    update();
  }
});
$('cancel').addEventListener('click', () => state.abort?.abort());
addEventListener('beforeunload', (event) => {
  if (state.busy) event.preventDefault();
});

// ---- save ----
function download(blob, name) {
  const link = document.createElement('a');
  link.href = URL.createObjectURL(blob);
  link.download = name;
  link.click();
  setTimeout(() => URL.revokeObjectURL(link.href), 600000); // a large file takes a while to be written
}

/** japan.dat as a list of one file, or of none if it is not wanted. */
async function japanFile(say) {
  if (!extras()) return [];
  say('Preparing japan.dat ...');
  const blob = await makeJapan(state.file, state.japan, extras(), (f) => say(`Preparing japan.dat: ${Math.round(f * 100)} %`));
  return [{ name: 'japan.dat', blob }];
}

async function saving(work) {
  state.busy = true;
  update();
  const say = (text, kind = '') => {
    $('saveState').className = kind;
    $('saveState').textContent = text;
  };
  say('');
  try {
    await work(say);
  } catch (error) {
    if (error.name === 'AbortError') say('');
    else {
      console.error(error);
      say(error.name === 'QuotaExceededError' ? 'There is not enough free space.' : `Could not save: ${error.message}`, 'bad');
    }
  } finally {
    state.busy = false;
    update();
  }
}

$('saveNro').addEventListener('click', () => download(new Blob([state.nro]), 'fepor-nx.nro'));
$('saveJapan').addEventListener('click', () => saving(async (say) => {
  const [{ name, blob }] = await japanFile(say);
  download(blob, name);
  say('Your browser is saving japan.dat.', 'good');
}));
$('saveZip').addEventListener('click', () => saving(async (say) => {
  const folder = FOLDER.join('/');
  const zip = await makeZip([
    { name: `${folder}/fepor-nx.nro`, blob: new Blob([state.nro]) },
    ...(await japanFile(say)).map(({ name, blob }) => ({ name: `${folder}/${name}`, blob })),
    { name: `${folder}/${state.name}`, blob: state.file },
  ], (f) => say(`Preparing the zip: ${Math.round(f * 100)} %`));
  download(zip, 'fepor-nx.zip');
  say('Your browser is saving fepor-nx.zip. Keep this tab open until it is finished.', 'good');
}));
$('saveCard').addEventListener('click', () => saving(async (say) => {
  const card = await showDirectoryPicker({ id: 'sdcard', mode: 'readwrite' });
  // Someone may have picked switch or switch/fepor-nx instead of the card.
  const path = FOLDER.slice(FOLDER.indexOf(card.name) + 1);
  let folder = card;
  for (const name of path) folder = await folder.getDirectoryHandle(name, { create: true });
  const write = async (name, blob) => {
    const handle = await folder.getFileHandle(name, { create: true });
    const out = await handle.createWritable();
    try {
      let done = 0;
      const count = new TransformStream({
        transform(chunk, controller) {
          done += chunk.length;
          say(`Writing ${name}: ${Math.floor((done / blob.size) * 100)} %`);
          controller.enqueue(chunk);
        },
      });
      await blob.stream().pipeThrough(count).pipeTo(out);
    } catch (error) {
      await out.abort().catch(() => {});
      throw error;
    }
  };
  const more = await japanFile(say);
  await write('fepor-nx.nro', new Blob([state.nro]));
  for (const { name, blob } of more) await write(name, blob);
  // An update does not have to copy the disc image again.
  const old = await folder.getFileHandle(state.name).then((h) => h.getFile()).catch(() => null);
  if (old?.size !== state.file.size) await write(state.name, state.file);
  say(`Done: the files are in ${[card.name, ...path].join('/')}. Eject the card before you take it out.`, 'good');
}));

// ---- start ----
function missing() {
  if (!globalThis.isSecureContext) return 'Open this page over https.';
  if (!globalThis.DecompressionStream || !globalThis.WebAssembly || !crypto.subtle) {
    return 'This browser is too old. Use a current version of Chrome, Edge, Firefox or Safari.';
  }
  return '';
}

const cores = navigator.hardwareConcurrency || 4;
// A job takes up to about half a gigabyte. Browsers report at most 8 GB, and some report nothing.
const suggested = Math.max(1, Math.min(cores, (navigator.deviceMemory ?? 4) >= 8 ? 8 : 4));
for (let n = 1; n <= Math.min(cores, 16); n++) $('jobs').append(new Option(n, n, n === suggested, n === suggested));
if ('showDirectoryPicker' in globalThis) $('saveCard').hidden = $('cardHelp').hidden = false;

const problem = missing();
if (problem) {
  $('unsupported').textContent = problem;
  $('unsupported').hidden = false;
  $('iso').disabled = true;
} else {
  try {
    state.manifest = await loadManifest();
    $('kitSize').textContent = megabytes(Object.values(state.manifest).reduce((sum, f) => sum + f.size, 0));
  } catch (error) {
    $('unsupported').textContent = `The build tools could not be found: ${error.message}. Reload the page to try again.`;
    $('unsupported').hidden = false;
  }
  update();
}
