// SPDX-License-Identifier: GPL-2.0-or-later
// A small WASI (preview 1) host with files in memory: what the recompiler, Clang and LLD need and
// no more. `files` maps absolute paths to Uint8Arrays; files the program writes are added to it.

const E = { ACCES: 2, BADF: 8, EXIST: 20, INVAL: 28, ISDIR: 31, NOENT: 44, NOSYS: 52, NOTDIR: 54, SPIPE: 70 };
const DIRECTORY = 3;
const REGULAR = 4;
const CHARACTER = 2;

class Exit extends Error {
  constructor(code) {
    super(`exit ${code}`);
    this.code = code;
  }
}

export function normalize(path) {
  const out = [];
  for (const part of path.split('/')) {
    if (part === '..') out.pop();
    else if (part && part !== '.') out.push(part);
  }
  return `/${out.join('/')}`;
}

/** A file being written; grows by doubling. */
class Node {
  constructor(data) {
    this.data = data;
    this.size = data.length;
    this.owned = false; // `data` belongs to the caller until the first write
  }
  reserve(size) {
    if (size <= this.data.length && this.owned) return;
    const data = new Uint8Array(size <= this.data.length ? this.data.length : Math.max(size, this.data.length * 2, 4096));
    data.set(this.data.subarray(0, this.size));
    this.data = data;
    this.owned = true;
  }
  write(at, bytes) {
    const end = at + bytes.length;
    this.reserve(end);
    this.data.set(bytes, at);
    if (end > this.size) this.size = end;
  }
  resize(size) {
    this.reserve(size);
    if (size < this.size) this.data.fill(0, size, this.size);
    this.size = size;
  }
}

/** Runs a WASI module once. Resolves to { code, stderr, memory } and updates `files`. The folders of `outputs` exist. */
export async function run(module, args, files, { onLine = () => {}, outputs = [] } = {}) {
  const nodes = new Map();
  const dirs = new Set(['/']);
  const inodes = new Map();
  const addParents = (path) => {
    for (let at = path.lastIndexOf('/'); at > 0; at = path.lastIndexOf('/', at - 1)) dirs.add(path.slice(0, at));
  };
  for (const [name, data] of files) {
    const path = normalize(name);
    nodes.set(path, new Node(data));
    addParents(path);
  }
  for (const path of outputs) addParents(path);
  dirs.add('/tmp');

  const text = new TextDecoder();
  const encoder = new TextEncoder();
  const output = ['', '', ''];
  const lineDecoders = [null, new TextDecoder(), new TextDecoder()];
  let stderr = '';
  let memory;
  let view;
  const mem = () => (view?.buffer === memory.buffer ? view : (view = new DataView(memory.buffer)));
  const bytes = (at, size) => new Uint8Array(memory.buffer, at >>> 0, size >>> 0);
  const string = (at, size) => text.decode(bytes(at, size));
  const u32 = (at, value) => mem().setUint32(at >>> 0, value, true);
  const u64 = (at, value) => mem().setBigUint64(at >>> 0, BigInt(value), true);

  const fds = [{ tty: 0 }, { tty: 1 }, { tty: 2 }, { dir: '/', preopen: true }];
  const open = (entry) => {
    let fd = fds.indexOf(null, 4);
    if (fd < 0) fd = fds.length;
    fds[fd] = entry;
    return fd;
  };
  const resolve = (fd, at, size) => {
    const base = fds[fd]?.dir;
    return base === undefined ? null : normalize(`${base}/${string(at, size)}`);
  };
  const inode = (path) => {
    if (!inodes.has(path)) inodes.set(path, inodes.size + 1);
    return inodes.get(path);
  };
  const stat = (at, type, size, path) => {
    bytes(at, 64).fill(0);
    u64(at, 1);
    u64(at + 8, inode(path));
    mem().setUint8((at >>> 0) + 16, type);
    u64(at + 24, 1);
    u64(at + 32, size);
    return 0;
  };
  const print = (fd, data) => {
    output[fd] += lineDecoders[fd].decode(data, { stream: true });
    const lines = output[fd].split('\n');
    output[fd] = lines.pop();
    for (const line of lines) {
      if (fd === 2) stderr += `${line}\n`;
      onLine(line, fd);
    }
  };
  const vectors = (at, count) => Array.from({ length: count }, (_, i) => {
    const p = (at >>> 0) + 8 * i;
    return bytes(mem().getUint32(p, true), mem().getUint32(p + 4, true));
  });
  const readAt = (node, position, at, count, result) => {
    let done = 0;
    for (const target of vectors(at, count)) {
      const part = node.data.subarray(Math.min(position + done, node.size), Math.min(position + done + target.length, node.size));
      target.set(part);
      done += part.length;
      if (part.length < target.length) break;
    }
    u32(result, done);
    return done;
  };
  const writeAt = (node, position, at, count, result) => {
    let done = 0;
    for (const source of vectors(at, count)) {
      node.write(position + done, source);
      done += source.length;
    }
    u32(result, done);
    return done;
  };
  const strings = (list) => ({
    sizes(countAt, sizeAt) {
      u32(countAt, list.length);
      u32(sizeAt, list.reduce((sum, s) => sum + encoder.encode(s).length + 1, 0));
      return 0;
    },
    get(pointers, buffer) {
      let at = buffer >>> 0;
      list.forEach((s, i) => {
        const data = encoder.encode(`${s}\0`);
        u32((pointers >>> 0) + 4 * i, at);
        bytes(at, data.length).set(data);
        at += data.length;
      });
      return 0;
    },
  });
  const argv = strings(args);
  const environment = strings(['PWD=/', 'TMPDIR=/tmp']);

  const wasi = {
    args_sizes_get: argv.sizes,
    args_get: argv.get,
    environ_sizes_get: environment.sizes,
    environ_get: environment.get,
    clock_res_get: (_, at) => (u64(at, 1000000), 0),
    clock_time_get: (id, _, at) => (u64(at, BigInt(Math.round((id === 0 ? Date.now() : performance.now()) * 1000)) * 1000n), 0),
    random_get(at, size) {
      for (let i = 0; i < size; i += 65536) crypto.getRandomValues(bytes(at + i, Math.min(65536, size - i)));
      return 0;
    },
    proc_exit(code) {
      throw new Exit(code);
    },
    sched_yield: () => 0,
    fd_prestat_get(fd, at) {
      if (!fds[fd]?.preopen) return E.BADF;
      u32(at, 0);
      u32(at + 4, 1);
      return 0;
    },
    fd_prestat_dir_name(fd, at) {
      if (!fds[fd]?.preopen) return E.BADF;
      bytes(at, 1)[0] = 0x2f;
      return 0;
    },
    fd_fdstat_get(fd, at) {
      const f = fds[fd];
      if (!f) return E.BADF;
      bytes(at, 24).fill(0);
      mem().setUint8(at >>> 0, f.node ? REGULAR : f.dir !== undefined ? DIRECTORY : CHARACTER);
      mem().setUint16((at >>> 0) + 2, f.append ? 1 : 0, true);
      // A terminal is a character device without seek rights; everything else may do anything.
      const rights = f.tty === undefined ? (1n << 30n) - 1n : 0x40n | 2n;
      u64(at + 8, rights);
      u64(at + 16, rights);
      return 0;
    },
    fd_fdstat_set_flags: () => 0,
    fd_advise: () => 0,
    fd_datasync: () => 0,
    fd_sync: () => 0,
    fd_filestat_set_times: () => 0,
    path_filestat_set_times: () => 0,
    fd_filestat_get(fd, at) {
      const f = fds[fd];
      if (!f) return E.BADF;
      if (f.node) return stat(at, REGULAR, f.node.size, f.path);
      return f.dir !== undefined ? stat(at, DIRECTORY, 0, f.dir) : stat(at, CHARACTER, 0, `tty${f.tty}`);
    },
    fd_filestat_set_size(fd, size) {
      if (!fds[fd]?.node) return E.BADF;
      fds[fd].node.resize(Number(size));
      return 0;
    },
    fd_allocate(fd, offset, size) {
      const node = fds[fd]?.node;
      if (!node) return E.BADF;
      if (Number(offset + size) > node.size) node.resize(Number(offset + size));
      return 0;
    },
    fd_close(fd) {
      if (!fds[fd]) return E.BADF;
      fds[fd] = null;
      return 0;
    },
    fd_renumber(from, to) {
      if (!fds[from]) return E.BADF;
      fds[to] = fds[from];
      fds[from] = null;
      return 0;
    },
    fd_read(fd, at, count, result) {
      const f = fds[fd];
      if (f?.tty === 0) return (u32(result, 0), 0);
      if (!f?.node) return f ? E.ISDIR : E.BADF;
      f.position += readAt(f.node, f.position, at, count, result);
      return 0;
    },
    fd_pread(fd, at, count, offset, result) {
      if (!fds[fd]?.node) return E.BADF;
      readAt(fds[fd].node, Number(offset), at, count, result);
      return 0;
    },
    fd_write(fd, at, count, result) {
      const f = fds[fd];
      if (f?.tty) {
        let done = 0;
        for (const part of vectors(at, count)) {
          print(f.tty, part);
          done += part.length;
        }
        u32(result, done);
        return 0;
      }
      if (!f?.node) return E.BADF;
      if (f.append) f.position = f.node.size;
      f.position += writeAt(f.node, f.position, at, count, result);
      return 0;
    },
    fd_pwrite(fd, at, count, offset, result) {
      if (!fds[fd]?.node) return E.BADF;
      writeAt(fds[fd].node, Number(offset), at, count, result);
      return 0;
    },
    fd_seek(fd, offset, whence, result) {
      const f = fds[fd];
      if (!f) return E.BADF;
      if (!f.node) return E.SPIPE;
      const position = [0, f.position, f.node.size][whence] + Number(offset);
      if (!(position >= 0)) return E.INVAL;
      f.position = position;
      u64(result, position);
      return 0;
    },
    fd_tell(fd, result) {
      if (!fds[fd]?.node) return E.SPIPE;
      u64(result, fds[fd].position);
      return 0;
    },
    fd_readdir(fd, at, size, cookie, result) {
      const dir = fds[fd]?.dir;
      if (dir === undefined) return E.BADF;
      const prefix = dir === '/' ? '/' : `${dir}/`;
      const child = (path) => path.startsWith(prefix) && path.length > prefix.length && !path.includes('/', prefix.length);
      const entries = [
        ...[...dirs].filter(child).map((path) => [path, DIRECTORY]),
        ...[...nodes.keys()].filter(child).map((path) => [path, REGULAR]),
      ];
      let used = 0;
      for (let i = Number(cookie); i < entries.length && used < size; i++) {
        const [path, type] = entries[i];
        const name = encoder.encode(path.slice(prefix.length));
        const entry = new Uint8Array(24 + name.length);
        const v = new DataView(entry.buffer);
        v.setBigUint64(0, BigInt(i + 1), true);
        v.setBigUint64(8, BigInt(inode(path)), true);
        v.setUint32(16, name.length, true);
        v.setUint8(20, type);
        entry.set(name, 24);
        const part = entry.subarray(0, size - used);
        bytes(at + used, part.length).set(part);
        used += part.length;
      }
      u32(result, used);
      return 0;
    },
    path_open(dirfd, _, at, size, flags, rights, __, fdflags, result) {
      const path = resolve(dirfd, at, size);
      if (path === null) return E.BADF;
      const [create, directory, exclusive, truncate] = [1, 2, 4, 8].map((bit) => (flags & bit) !== 0);
      if (dirs.has(path)) {
        if (create && exclusive) return E.EXIST;
        u32(result, open({ dir: path }));
        return 0;
      }
      let node = nodes.get(path);
      if (directory) return node ? E.NOTDIR : E.NOENT;
      if (node && create && exclusive) return E.EXIST;
      if (!node) {
        if (!create || !dirs.has(path.slice(0, path.lastIndexOf('/')) || '/')) return E.NOENT;
        nodes.set(path, (node = new Node(new Uint8Array(0))));
      }
      if (truncate) {
        node.data = new Uint8Array(0);
        node.size = 0;
      }
      u32(result, open({ node, path, position: 0, append: (fdflags & 1) !== 0 }));
      return 0;
    },
    path_filestat_get(fd, _, at, size, result) {
      const path = resolve(fd, at, size);
      if (path === null) return E.BADF;
      if (dirs.has(path)) return stat(result, DIRECTORY, 0, path);
      const node = nodes.get(path);
      return node ? stat(result, REGULAR, node.size, path) : E.NOENT;
    },
    path_create_directory(fd, at, size) {
      const path = resolve(fd, at, size);
      if (path === null) return E.BADF;
      if (dirs.has(path) || nodes.has(path)) return E.EXIST;
      if (!dirs.has(path.slice(0, path.lastIndexOf('/')) || '/')) return E.NOENT;
      dirs.add(path);
      return 0;
    },
    path_unlink_file(fd, at, size) {
      const path = resolve(fd, at, size);
      if (path === null) return E.BADF;
      return nodes.delete(path) ? 0 : dirs.has(path) ? E.ISDIR : E.NOENT;
    },
    path_remove_directory(fd, at, size) {
      return dirs.delete(resolve(fd, at, size)) ? 0 : E.NOENT;
    },
    path_rename(fd, at, size, toFd, toAt, toSize) {
      const from = resolve(fd, at, size);
      const to = resolve(toFd, toAt, toSize);
      if (from === null || to === null) return E.BADF;
      if (!nodes.has(from)) return E.NOENT;
      const node = nodes.get(from);
      nodes.delete(from);
      nodes.set(to, node);
      return 0;
    },
    path_readlink: (fd, at, size) => {
      const path = resolve(fd, at, size);
      return nodes.has(path) || dirs.has(path) ? E.INVAL : E.NOENT;
    },
    poll_oneoff: () => E.NOSYS,
  };

  // Anything else a program declares but should never call.
  const imports = {};
  for (const { module: from, name, kind } of WebAssembly.Module.imports(module)) {
    if (kind !== 'function') throw new Error(`unexpected import ${from}.${name}`);
    imports[from] ??= {};
    imports[from][name] = (from === 'wasi_snapshot_preview1' && wasi[name]) || (() => E.NOSYS);
  }
  const instance = await WebAssembly.instantiate(module, imports);
  memory = instance.exports.memory;
  let code = 0;
  try {
    instance.exports._start();
  } catch (error) {
    if (!(error instanceof Exit)) {
      if (stderr) error.message += `\n${stderr.trim().split('\n').slice(-12).join('\n')}`;
      throw error;
    }
    code = error.code;
  }
  for (const fd of [1, 2]) if (output[fd]) print(fd, encoder.encode('\n'));
  for (const name of [...files.keys()]) if (!nodes.has(normalize(name))) files.delete(name);
  for (const [path, node] of nodes) {
    if (node.owned || !files.has(path)) files.set(path, node.data.subarray(0, node.size));
  }
  return { code, stderr, memory: memory.buffer.byteLength };
}
