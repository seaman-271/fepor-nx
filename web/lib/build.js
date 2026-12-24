// SPDX-License-Identifier: GPL-2.0-or-later
// Builds fepor-nx.nro from main.dol, with the same steps as tools/prepare_game.sh and
// switch/Makefile. ThinLTO is split into its three parts so that the long one runs in parallel:
//   compile every unit to bitcode, link the summaries, optimise every module, link.
import { hex, patchDol, WIDE_SHA1 } from './disc.js';
import { switchAspect } from './aspect.js';
import { applyEdits } from './edits.js';
import { elfToNro } from './nro.js';

export class Cancelled extends Error {}

/** Runs jobs in Web Workers, each in a new one: that is the only sure way to get its memory back. */
export class Pool {
  constructor(size, signal) {
    this.size = size;
    this.signal = signal;
    this.peak = 0;
  }

  run(module, args, files, want) {
    return new Promise((resolve, reject) => {
      if (this.signal?.aborted) return reject(new Cancelled());
      const worker = new Worker(new URL('./tool_worker.js', import.meta.url), { type: 'module' });
      const finish = (settle, value) => {
        worker.terminate();
        this.signal?.removeEventListener('abort', abort);
        settle(value);
      };
      const abort = () => finish(reject, new Cancelled());
      this.signal?.addEventListener('abort', abort);
      const crash = (message) => finish(reject, Object.assign(new Error(message), { crash: true }));
      worker.onerror = (event) => crash(event.message || 'the browser stopped a build step');
      worker.onmessageerror = () => crash('the browser could not pass on a result');
      worker.onmessage = ({ data }) => {
        if (data.crash) return crash(data.crash);
        this.peak = Math.max(this.peak, data.memory);
        if (data.code !== 0) return finish(reject, new Error(`${args[0]} stopped (${data.code})\n${data.stderr.slice(-2000)}`));
        finish(resolve, new Map(data.files));
      };
      worker.postMessage({ module, args, files: [...files], want });
    });
  }

  /**
   * Runs every job, `size` at a time and the biggest first. A job that crashes (nearly always
   * because memory ran out) gets a second try at the end, with nothing else running.
   */
  async all(jobs, onDone) {
    const queue = [...jobs].sort((a, b) => b.weight - a.weight);
    const again = [];
    let done = 0;
    let failed = false;
    const attempt = async (job) => {
      job.accept(await this.run(job.module, job.args, job.files(), job.want));
      onDone(++done, jobs.length);
    };
    const lane = async () => {
      while (queue.length && !failed) {
        const job = queue.shift();
        try {
          await attempt(job);
        } catch (error) {
          if (!error.crash) {
            failed = true;
            throw error;
          }
          again.push(job);
        }
      }
    };
    await Promise.all(Array.from({ length: Math.min(this.size, jobs.length) }, lane));
    for (const job of again) await attempt(job);
  }
}

const pick = (map, test) => [...map].filter(([name]) => test(name));

/** The step of tools/trim_calls.py, for every generated unit. */
function trim(units, signal) {
  return new Promise((resolve, reject) => {
    const worker = new Worker(new URL('./trim_worker.js', import.meta.url), { type: 'module' });
    const finish = (settle, value) => {
      worker.terminate();
      signal?.removeEventListener('abort', abort);
      settle(value);
    };
    const abort = () => finish(reject, new Cancelled());
    signal?.addEventListener('abort', abort);
    if (signal?.aborted) return abort();
    worker.onerror = (event) => finish(reject, new Error(event.message || 'the browser stopped a build step'));
    worker.onmessage = ({ data }) => finish(resolve, data);
    worker.postMessage(units);
  });
}

/**
 * kit: { info, files, llvm, recomp } from kit.js. report(stage, fraction, text) follows progress;
 * stages: 'translate', 'compile', 'optimise', 'link'.
 */
export async function buildNro({ dol, kit, jobs, signal, report, verify = true }) {
  const { info, files } = kit;
  const pool = new Pool(jobs, signal);

  report('translate', 0);
  const wide = verify ? patchDol(dol, info.gecko) : dol;
  if (verify && (await hex('SHA-1', wide)) !== WIDE_SHA1) throw new Error('main.dol came out wrong after the 16:9 code');
  const boot = new Uint8Array(0x440);
  boot.set(new TextEncoder().encode('GFEE01'));
  const translate = async (program) => {
    const lifted = await pool.run(
      kit.recomp,
      ['fepor-recomp', '--game', '/game', '--output', '/out', 'generate', '--runtime-dir', '/runtime'],
      [['/game/sys/main.dol', program], ['/game/sys/boot.bin', boot], ['/game/files/.keep', new Uint8Array(0)],
        ['/runtime/.keep', new Uint8Array(0)]],
      ['/out/generated/'],
    );
    const units = new Map([...lifted].map(([name, data]) => [name.slice('/out/generated/'.length), data]));
    units.delete('CMakeLists.txt');
    return units;
  };
  const units = await translate(wide);
  if (verify) {
    await applyEdits(units, new TextDecoder().decode(files.get('/port_edits.txt')));
    // The game without the 16:9 code, for the 4:3 picture.
    switchAspect(await translate(dol), units);
  }
  for (const [name, data] of await trim(new Map(pick(units, (name) => /^unit_\d+\.cpp$/.test(name))), signal)) units.set(name, data);
  report('translate', 1);

  // Compile. functions.h goes along with every unit.
  const objects = new Map(pick(files, (name) => name.startsWith('/obj/')));
  const headers = pick(files, (name) => /^\/(usr\/)?include\//.test(name));
  const shared = [['/gen/functions.h', units.get('functions.h')], ['/fepor.profdata', files.get('/fepor.profdata')]];
  const sources = [...units].filter(([name]) => name.endsWith('.cpp'));
  report('compile', 0, `0 of ${sources.length}`);
  await pool.all(
    sources.map(([name, data]) => {
      const object = `/obj/gen/${name.replace('.cpp', '.o')}`;
      return {
        module: kit.llvm,
        args: ['clang', ...info.compile, '-c', `/gen/${name}`, '-o', object],
        files: () => [...headers, ...shared, [`/gen/${name}`, data]],
        want: [object],
        weight: data.length,
        accept: (out) => objects.set(object, out.get(object)),
      };
    }),
    (done, total) => report('compile', done / total, `${done} of ${total}`),
  );

  // Link the summaries: what each module may take from which others.
  report('optimise', 0, 'reading the summaries');
  const libraries = pick(files, (name) => name.startsWith('/lib/'));
  const names = [...info.objects, ...sources.map(([name]) => `/obj/gen/${name.replace('.cpp', '.o')}`).sort()];
  const link = (inputs, extra) => ['ld.lld', ...info.link.before, ...inputs, ...info.link.after, ...extra];
  const index = await pool.run(
    kit.llvm,
    link(names, ['--thinlto-index-only=/obj/list', '--thinlto-emit-imports-files', '-o', '/fepor.elf']),
    [...libraries, ...objects],
    ['/obj/'],
  );
  const text = (data) => new TextDecoder().decode(data);
  const modules = text(index.get('/obj/list')).split('\n').filter(Boolean);

  report('optimise', 0, `0 of ${modules.length}`);
  // Optimise every module. The few objects that are not bitcode go to the last link as they are.
  const nativeName = (name) => name.replace('/obj/', '/native/');
  const native = new Map(names.filter((name) => !modules.includes(name)).map((name) => [nativeName(name), objects.get(name)]));
  await pool.all(
    modules.map((name) => {
      const imports = text(index.get(`${name}.imports`) ?? new Uint8Array(0)).split('\n').filter(Boolean);
      const summary = `${name}.thinlto.bc`;
      const output = nativeName(name);
      return {
        module: kit.llvm,
        args: ['clang', ...info.backend, `-fthinlto-index=${summary}`, '-x', 'ir', name, '-c', '-o', output],
        files: () => [
          [summary, index.get(summary)],
          ...[...new Set([name, ...imports])].map((n) => [n, objects.get(n)]),
        ],
        want: [output],
        weight: objects.get(name).length,
        accept: (out) => native.set(output, out.get(output)),
      };
    }),
    (done, total) => report('optimise', done / total, `${done} of ${total}`),
  );

  report('link', 0);
  const linked = await pool.run(
    kit.llvm,
    link(names.map(nativeName), ['-o', '/fepor.elf']),
    [...libraries, ...native],
    ['/fepor.elf'],
  );
  const elf = linked.get('/fepor.elf');
  const nro = elfToNro(elf, files.get('/icon.jpg'), files.get('/fepor-nx.nacp'));
  report('link', 1);
  return { nro, elf, peak: pool.peak };
}
