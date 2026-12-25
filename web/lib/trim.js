// SPDX-License-Identifier: GPL-2.0-or-later
// The browser's version of tools/trim_calls.py: leaves out the register copies around calls that
// nobody reads. See there for how it works; the names are the same, and so is the output
// (web/test/lib.test.mjs compares them).

// One bit per register: r0-31, f0-31, cr0-7, lr, ctr, xer, fpscr.
const F = 32, CR = 64, LR = 72, CTR = 73, XER = 74, FPSCR = 75;
const BITS = Array.from({ length: 76 }, (_, n) => 1n << BigInt(n));
const bit = (n) => BITS[n];
const ALL = (1n << 76n) - 1n;
const rng = (a, b) => (1n << BigInt(b)) - (1n << BigInt(a));
const ALL_CR = rng(CR, LR);

const ABI_LIVE = bit(1) | bit(2) | bit(3) | bit(4) | rng(13, 32) | bit(F + 1) | rng(F + 14, F + 32) | rng(CR + 2, CR + 5) | bit(LR);
const NONVOLATILE = bit(1) | bit(2) | rng(13, 32) | rng(F + 14, F + 32) | rng(CR + 2, CR + 5);
const UNKNOWN_MOD = ALL & ~NONVOLATILE;
const ALWAYS = bit(1) | bit(2) | bit(13);

const NUM = '(0x[0-9a-f]+|\\d+)';
const RE_HEAD = /^(?:static )?void (f_[0-9a-f]{8}(?:_exact)?)\(Context& __restrict c\) \{$/;
const RE_CELL = /(?<![\w.])(?:(r|f|cr)\[(\d+)\](\.[xy])?|(lr|ctr|xer|fpscr)\b|(cr)\b)/g;
const RE_BITOP = /crbit_(?:get|set)\(cr, (0x[0-9a-f]+|\d+)u?/g;
const RE_ASSIGN = /^(?:(r|f|cr)\[(\d+)\](\.[xy])?|(lr|ctr|xer|fpscr)) = (.*)$/;
const RE_CALL = /^(f_[0-9a-f]{8}(?:_exact)?)\(c\);$/;
const RE_IND = /^lookup\(0x[0-9a-f]+u?, t\)\(c\);$/;
const RE_TAIL = /^\[\[clang::musttail\]\] return (f_[0-9a-f]{8}(?:_exact)?)\(c\);$/;
const RE_LABEL = /^(L_[0-9a-f]{8}):;$/;
const RE_GOTO = /^goto (L_[0-9a-f]{8});$/;
const RE_BAD = /unwind\(|paceWait|\bc\.(?:r|f|cr|lr|ctr|xer|fpscr)\b|fepor_hle|\bthrow\b|#|::fepor::(?!battle_)|return true/;
const RE_UPDATE = new RegExp(`^\\{ uint32_t ea = \\(r\\[1\\] \\+ ${NUM}u\\); st32\\(m, ea, r\\[1\\]\\); r\\[1\\] = ea; \\}$`);
const RE_ADDI = new RegExp(`^r\\[(\\d+)\\] = r\\[(\\d+)\\] \\+ ${NUM}u;$`);
const RE_STW = new RegExp(`^st32\\(m, \\(r\\[1\\] \\+ ${NUM}u\\), r\\[(\\d+)\\]\\);$`);
const RE_LWZ = new RegExp(`^r\\[(\\d+)\\] = ld32\\(m, \\(r\\[1\\] \\+ ${NUM}u\\)\\);$`);
const RE_STMW0 = new RegExp(`^\\{ uint32_t ea = \\(r\\[(1|11)\\] \\+ ${NUM}u\\);$`);
const RE_STMW = /^st32\(m, ea, r\[(\d+)\]\); ea \+= 4;$/;
const RE_LMW = /^r\[(\d+)\] = ld32\(m, ea\); ea \+= 4;$/;
const RE_STFD = new RegExp(`^stfd\\(m, \\(r\\[1\\] \\+ ${NUM}u\\), f\\[(\\d+)\\]\\.x\\);$`);
const RE_PSQST = new RegExp(`^psq_st\\(m, \\(r\\[1\\] \\+ ${NUM}u\\), c\\.spr\\[912\\], 0, f\\[(\\d+)\\]\\);$`);
const RE_LFD = new RegExp(`^f\\[(\\d+)\\]\\.x = ldfd\\(m, \\(r\\[1\\] \\+ ${NUM}u\\)\\);$`);
const RE_PSQL = new RegExp(`^f\\[(\\d+)\\] = psq_ld\\(m, \\(r\\[1\\] \\+ ${NUM}u\\), c\\.spr\\[912\\], 0\\);$`);
const RE_PROLOGUE = /^(\[\[maybe_unused\]\] (uint8_t\* const m = c\.ram;|auto (in|out) = )|(uint32_t r\[32\]|v2d f\[32\]|CRF cr\[8\]|uint32_t (lr|ctr|fpscr)|Xer xer);)/;

const BASE = { r: 0, f: F, cr: CR };
const NAMED = { lr: LR, ctr: CTR, xer: XER, fpscr: FPSCR };
const signed = (s) => Number(s) | 0;
const count = (s, c) => s.split(c).length - 1;

/** Registers mentioned in a piece of code. */
function cells(s) {
  let m = 0n;
  if (s.includes('crbit_')) {
    for (const [, n] of s.matchAll(RE_BITOP)) m |= bit(CR + (Number(n) >> 2));
    s = s.replace(RE_BITOP, 'crbit(');
  }
  for (const [, kind, n, , name] of s.matchAll(RE_CELL)) {
    m |= kind ? bit(BASE[kind] + +n) : name ? bit(NAMED[name]) : ALL_CR;
  }
  return m;
}

const memo = new Map();
/** [read before set, always set, maybe set] for one line without calls. */
function effects(line) {
  const known = memo.get(line);
  if (known) return known;
  let use = 0n, kill = 0n, maybe = 0n;
  for (let st of line.split(';')) {
    st = st.trim();
    while (st.startsWith('{') || st.startsWith('}')) st = st.slice(1).trim();
    if (!st) continue;
    const m = RE_ASSIGN.exec(st);
    let u, k = 0n, d = 0n;
    if (m) {
      const [, kind, n, part, name, rhs] = m;
      u = cells(rhs);
      d = kind ? bit(BASE[kind] + +n) : bit(NAMED[name]);
      if (part) u |= d;
      else k = d;
    } else {
      u = cells(st);
      if (st.startsWith('ctr -= ')) d = bit(CTR);
      else if (st.includes('crbit_set(') || st.includes('mtcrf(')) d = u & ALL_CR;
      else if (st.includes(' = ') && !/^(uint32_t |c\.|ea )/.test(st)) d = u;
    }
    if (/\bxer\b(?!\.)/.test(st) && !(m && m[4] === 'xer')) {
      u |= bit(XER);
      d |= bit(XER);
    }
    use |= u & ~kill;
    kill |= k;
    maybe |= d;
  }
  const e = [use, kill, maybe];
  memo.set(line, e);
  return e;
}

/** A stretch of straight code (kind 's') or one call, poll or exit. */
class Op {
  constructor(kind, line, arg = null) {
    Object.assign(this, { kind, line, arg, use: 0n, kill: 0n, maybe: 0n, succ: [], pred: [], live: 0n, dirty: 0n, loc: 0n, flush: 0n, load: 0n });
  }

  add(l) {
    const [u, k, d] = effects(l);
    this.use |= u & ~this.kill;
    this.kill |= k;
    this.maybe |= d;
  }
}

/** Calls visit(op, again) until nothing is queued; again(op) queues an op that is not yet. */
function settle(ops, visit) {
  const work = [...ops];
  const queued = new Set(work);
  const again = (o) => {
    if (queued.has(o)) return;
    queued.add(o);
    work.push(o);
  };
  for (let i = 0; i < work.length; i++) {
    const o = work[i];
    queued.delete(o);
    visit(o, again);
  }
}

let FUNCS; // name -> Func with a usable summary
let FIXED; // values of r2 and r13

class Func {
  constructor(name, lines) {
    this.name = name;
    this.lines = lines; // without the head and the closing brace
    this.opaque = false;
    this.ops = [];
    this.use = ALWAYS;
    this.mod = 0n;
    this.must = ALL;
    this.ret = 0n;
    this.callees = new Set();
    this.opaque = !this.parse();
  }

  parse() {
    const L = this.text = this.lines.map((l) => l.trim());
    const n = L.length;
    this.body = L.indexOf('in();');
    const head = this.body < 0 ? L : L.slice(0, this.body);
    if (!head.every((l) => RE_PROLOGUE.test(l)) || this.body < 0) return false;
    for (let i = this.body + 1; i < n; i++) if (RE_BAD.test(L[i])) return false;
    this.has = {};
    for (const [k, v] of Object.entries({ r: 'uint32_t r[', f: 'v2d f[', cr: 'CRF cr[', lr: 'uint32_t lr;', ctr: 'uint32_t ctr;', xer: 'Xer xer;', fpscr: 'uint32_t fpscr;' })) {
      this.has[k] = head.some((l) => l.startsWith(v));
    }
    // Matching braces of multi-line blocks.
    const close = new Map(), closers = new Map(), stack = [];
    for (let i = this.body + 1; i < n; i++) {
      const l = L[i];
      const d = count(l, '{') - count(l, '}');
      if (l === '}') {
        if (!stack.length) return false;
        const open = stack.pop();
        close.set(open, i);
        closers.set(i, open);
      } else if (d === 1 && (l.endsWith('{') || l.startsWith('{ uint32_t '))) stack.push(i);
      else if (d) return false;
    }
    if (stack.length) return false;

    const ops = [], start = new Map(), label = new Map(), after = [], jump = [];
    let cur = null, falls = true; // straight op being filled
    const add = (kind, line, arg = null, fall = true) => {
      const o = new Op(kind, line, arg);
      if (cur && falls) cur.succ.push(o);
      ops.push(o);
      cur = o;
      falls = fall;
      return o;
    };
    let i = this.body + 1;
    const straight = () => (cur && cur.kind === 's' && falls && !cur.succ.length ? cur : add('s', i));
    while (i < n) {
      const l = L[i];
      let m;
      if ((m = RE_LABEL.exec(l))) {
        label.set(m[1], add('s', i));
      } else if (l === 'out();') {
        const nx = L[i + 1];
        m = RE_CALL.exec(nx);
        if ((m || RE_IND.test(nx)) && L[i + 2] === 'in();') {
          add('c', i, m ? m[1] : null);
          i += 2;
        } else if (nx === 'return;') {
          add('r', i, null, false);
          i += 1;
        } else if ((m = RE_TAIL.exec(nx))) {
          add('t', i, m[1], false);
          i += 1;
        } else if (/^(unresolved|unimplemented|trap)\(/.test(nx)) {
          add('x', i, null, false);
          i += 1;
        } else return false;
      } else if (l.startsWith('if (__builtin_expect(--fepor_ticks == ')) {
        add('p', i);
      } else if (l.startsWith('if (tw_cond(')) {
        straight().add(l.slice(0, l.indexOf(') {')));
        add('p', i, 'trap');
      } else if (l.startsWith('out();')) {
        m = /^out\(\); (syscall|rfi)\(c, 0x[0-9a-f]+u?\); (in\(\);|return;)$/.exec(l);
        if (!m || m[1] === 'rfi') return false;
        add('c', i);
      } else if ((m = RE_GOTO.exec(l))) {
        jump.push([straight(), m[1]]);
        falls = false;
      } else if (l.startsWith('return') || RE_TAIL.test(l)) {
        if (cur && falls) return false;
      } else if (l.startsWith('switch (ctr) {')) {
        const o = straight();
        o.use |= bit(CTR) & ~o.kill;
        const cases = [];
        for (let j = i + 1; j < close.get(i); j++) if (L[j].startsWith('case ') || L[j] === 'default:') cases.push(j);
        after.push([o, cases]);
        falls = false;
      } else if (l.startsWith('case ') || l === 'default:') {
        start.set(i, add('s', i));
      } else if (l.startsWith('if (') && l.endsWith('{')) {
        const o = straight();
        o.add(l);
        after.push([o, [close.get(i) + 1]]);
        add('s', i);
      } else if (l === '}' || l === '') {
        // nothing
      } else if (/^(if |else|for|while)/.test(l)) {
        return false;
      } else {
        if (RE_CALL.test(l) || l.includes('lookup(') || l.includes('in();')) return false;
        straight().add(l);
      }
      if (!start.has(i)) start.set(i, null);
      i += 1;
      // The line after an if block is a branch target.
      if (closers.has(i - 1) && L[closers.get(i - 1)].startsWith('if (')) start.set(i, add('s', i));
    }
    const end = add('s', n);
    end.kind = 'e';
    for (const [o, targets] of after) {
      for (const t of targets) {
        if (!start.get(t)) return false;
        o.succ.push(start.get(t));
      }
    }
    for (const [o, t] of jump) {
      if (!label.has(t)) return false;
      o.succ.push(label.get(t));
    }
    // Keep what can be reached.
    const seen = new Set([ops[0]]);
    for (const o of seen) for (const q of o.succ) seen.add(q);
    if (seen.has(end)) return false;
    ops.forEach((o, k) => { o.end = ops[k + 1]?.line; });
    this.ops = ops.filter((o) => seen.has(o));
    for (const o of this.ops) for (const q of o.succ) q.pred.push(o);
    this.backwards = [...this.ops].reverse();
    this.callees = new Set(this.ops.filter((o) => (o.kind === 'c' || o.kind === 't') && o.arg).map((o) => o.arg));
    return true;
  }

  /** Registers that are not stored in the frame first and loaded back before every return. */
  findSaved() {
    const want = new Map([[this.ops[0], [0, 0n, new Map(), 0]]]);
    const work = [this.ops[0]];
    let bad = 0n;
    for (let at = 0; at < work.length; at++) {
      const o = work[at];
      if (at + 1 > 40 * this.ops.length + 200) return ALL;
      let [off, changed, slots, r11] = want.get(o); // offset of r1, changed, places, offset of r11
      slots = new Map(slots);
      if (o.kind === 's') {
        const keep = (m, base, key) => {
          const n = +m[2];
          if (n >= 14 && !(changed & bit(base + n)) && !slots.has(key + n)) slots.set(key + n, off + Number(m[1]));
        };
        for (let i = o.line; i < o.end; i++) {
          const l = this.text[i];
          let m = RE_UPDATE.exec(l);
          if (m) {
            if (off !== null) off += signed(m[1]);
            continue;
          }
          m = RE_ADDI.exec(l);
          if (m && (m[1] === '1' || m[1] === '11') && m[2] === '1') {
            const v = off === null ? null : off + signed(m[3]);
            if (m[1] === '1') off = v;
            else {
              r11 = v;
              changed |= bit(11);
            }
            continue;
          }
          if (off !== null) {
            if ((m = RE_STW.exec(l))) {
              keep(m, 0, '');
              continue;
            }
            if ((m = RE_STFD.exec(l))) {
              keep(m, F, 'd');
              continue;
            }
            if ((m = RE_PSQST.exec(l))) {
              keep(m, F, 'p');
              continue;
            }
            if ((m = RE_LWZ.exec(l)) && slots.get(m[1]) === off + Number(m[2])) {
              changed &= ~bit(+m[1]);
              continue;
            }
            if ((m = RE_PSQL.exec(l)) && slots.get(`p${m[1]}`) === off + Number(m[2])) {
              slots.set(`h${m[1]}`, 1);
              changed |= bit(F + +m[1]);
              continue;
            }
            if ((m = RE_LFD.exec(l)) && slots.get(`d${m[1]}`) === off + Number(m[2]) && slots.delete(`h${m[1]}`)) {
              changed &= ~bit(F + +m[1]);
              continue;
            }
          }
          if ((m = RE_STMW0.exec(l))) {
            const base = m[1] === '1' ? off : r11;
            slots.set('ea', base === null ? null : base + signed(m[2]));
            continue;
          }
          const ea = slots.get('ea') ?? null;
          if (ea !== null && (m = RE_STMW.exec(l))) {
            if (+m[1] >= 14 && !(changed & bit(+m[1])) && !slots.has(m[1])) slots.set(m[1], ea);
            slots.set('ea', ea + 4);
            continue;
          }
          if (ea !== null && (m = RE_LMW.exec(l))) {
            if (slots.get(m[1]) === ea) changed &= ~bit(+m[1]);
            else changed |= bit(+m[1]);
            slots.set('ea', ea + 4);
            continue;
          }
          if (l === '}') {
            slots.delete('ea');
            continue;
          }
          const d = effects(l)[2];
          changed |= d;
          if (d & bit(1)) off = null;
          if (d & bit(11)) r11 = null;
          if (d & rng(F + 14, F + 32)) for (let q = 14; q < 32; q++) if (d & bit(F + q)) slots.delete(`h${q}`);
        }
      } else if (o.kind === 'c') {
        const g = FUNCS.get(o.arg);
        const mod = g ? g.mod : o.arg ? ALL : UNKNOWN_MOD;
        changed |= mod & ~bit(1);
        if (mod & bit(1)) off = null;
        r11 = null;
      } else if (o.kind === 'r' || o.kind === 't') {
        const rest = o.kind === 'r' ? 0n : (FUNCS.get(o.arg)?.mod ?? ALL);
        bad |= changed | rest | (off === 0 ? 0n : bit(1));
        continue;
      }
      for (const q of o.succ) {
        const w = want.get(q);
        if (!w) {
          want.set(q, [off, changed, slots, r11]);
          work.push(q);
          continue;
        }
        const no = w[0] === off ? w[0] : null;
        const nc = w[1] | changed;
        const ns = new Map([...w[2]].filter(([k, v]) => (slots.get(k) ?? null) === v));
        const n1 = w[3] === r11 ? w[3] : null;
        if (no !== w[0] || nc !== w[1] || ns.size !== w[2].size || n1 !== w[3]) {
          want.set(q, [no, nc, ns, n1]);
          work.push(q);
        }
      }
    }
    return bad;
  }

  /** New [use, mod, must] from the current summaries of the callees. */
  summarise() {
    for (const o of this.ops) o.live = 0n;
    settle(this.backwards, (o, again) => {
      let out = 0n;
      for (const q of o.succ) out |= q.live;
      const v = need(o, out);
      if (v === o.live) return;
      o.live = v;
      o.pred.forEach(again);
    });
    const must = new Map(this.ops.map((o) => [o, ALL]));
    must.set(this.ops[0], 0n);
    settle(this.ops, (o, again) => {
      const v = must.get(o) | sets(o);
      for (const q of o.succ) {
        const w = must.get(q) & v;
        if (w === must.get(q)) continue;
        must.set(q, w);
        again(q);
      }
    });
    let exits = ALL;
    for (const o of this.ops) {
      if (o.kind === 'r') exits &= must.get(o);
      else if (o.kind === 't') exits &= must.get(o) | sets(o);
    }
    const mod = this.findSaved();
    return [this.ops[0].live, mod, exits & mod];
  }

  /** What is live with what the callers need at the returns. */
  liveness() {
    for (const o of this.ops) o.live = 0n;
    settle(this.backwards, (o, again) => {
      const v = need(o, this.after(o));
      if (v === o.live) return;
      o.live = v;
      o.pred.forEach(again);
    });
  }

  after(o) {
    if (o.kind === 'r' || o.kind === 't') return this.ret;
    let out = 0n;
    for (const q of o.succ) out |= q.live;
    return out;
  }

  /** Which registers to write before and read after every call. */
  place() {
    for (const o of this.ops) o.dirty = o.loc = 0n;
    settle(this.ops, (o, again) => {
      let d = o.dirty;
      if (o.kind === 's') d |= o.maybe | o.kill;
      else if (o.kind === 'c') {
        const g = FUNCS.get(o.arg);
        d = g ? d & ~(this.flushes(o, d) | g.mod) : 0n;
      }
      for (const q of o.succ) {
        if (!(d & ~q.dirty)) continue;
        q.dirty |= d;
        again(q);
      }
    });
    for (const o of this.ops) o.flush = o.kind === 's' ? 0n : this.flushes(o, o.dirty);
    settle(this.backwards, (o, again) => {
      let out = 0n;
      for (const q of o.succ) out |= q.loc;
      let v;
      if (o.kind === 's') v = (out & ~o.kill) | o.use;
      else if (o.kind === 'c') {
        const g = FUNCS.get(o.arg);
        o.load = out & (g ? g.mod : ALL);
        v = (out & ~o.load) | o.flush;
      } else if (o.kind === 'p') {
        o.load = out;
        v = out | o.flush;
      } else v = o.flush | (o.kind === 'x' ? cells(this.text[o.line + 1]) : 0n);
      if (v === o.loc) return;
      o.loc = v;
      o.pred.forEach(again);
    });
  }

  flushes(o, dirty) {
    const g = FUNCS.get(o.arg);
    if (o.kind === 'c') return g ? dirty & (g.use | (g.mod & ~g.must & this.after(o))) : dirty;
    if (o.kind === 'r') return dirty & this.ret;
    if (o.kind === 't') return g ? dirty & (g.use | (this.ret & ~g.must)) : dirty;
    return dirty;
  }
}

function sets(o) {
  if (o.kind === 's') return o.kill;
  if (o.kind === 'c' || o.kind === 't') return FUNCS.get(o.arg)?.must ?? 0n;
  return 0n;
}

function need(o, out) {
  if (o.kind === 's') return (out & ~o.kill) | o.use;
  if (o.kind === 'c' || o.kind === 't') {
    const g = FUNCS.get(o.arg);
    return g ? (out & ~g.must) | g.use : ALL;
  }
  return out;
}

const cellName = (i) => (i < F ? `r[${i}]` : i < CR ? `f[${i - F}]` : i < LR ? `cr[${i - CR}]` : ['lr', 'ctr', 'xer', 'fpscr'][i - LR]);
const copies = (m, one) => {
  const out = [];
  if (m) for (let i = 0; i < 76; i++) if (m & bit(i)) out.push(one(cellName(i)));
  return out.join(' ');
};
const store = (m) => copies(m, (n) => `c.${n} = ${n};`);
const load = (m) => copies(m, (n) => `${n} = c.${n};`);

const RE_BASE = new RegExp(`\\b(ld8|ld16|ld32|ldfs|ldfd|st8|st16|st32|stfs|stfd)\\(m, \\(r\\[(1|2|13)\\] \\+ ${NUM}u\\)(, )?`, 'g');
const RE_BLOCK = new RegExp(`^(\\s*)\\{ uint32_t ea = \\(r\\[1\\] \\+ ${NUM}u\\);$`);
const RE_SET = /\br\[(2|13)\] (?:[-+|&^]?=|[-+*/]=) (.*?);/g;
const setters = (l) => (l.includes(' auto ') ? [] : [...l.matchAll(RE_SET)]);
const fast = (op) => (op.startsWith('ld') ? `rd${op.slice(2)}` : `wr${op.slice(2)}`);

/** The fixed values of r2 and r13, from the start-up function that sets both. */
function smallData(functions) {
  const found = [];
  for (const { lines } of functions) {
    const v = {};
    for (const l of lines) {
      for (const [, n, e] of setters(l)) {
        const m = new RegExp(`^(?:r\\[${n}\\] ([|+]) )?${NUM}u$`).exec(e);
        if (!m || (m[1] && !(n in v))) v[n] = null;
        else if (v[n] !== null) {
          const k = Number(m[2]);
          v[n] = (!m[1] ? k : m[1] === '|' ? v[n] | k : v[n] + k) >>> 0;
        }
      }
    }
    if (v[2] && v[13]) found.push(v);
  }
  return found.length === 1 ? found[0] : {};
}

/** Accesses off r1, r2 and r13 without the range check. */
function direct(lines) {
  const moved = lines.some((l) => !l.includes('c.r[') && setters(l).length);
  const fixed = moved ? {} : FIXED;
  let block = false;
  return lines.map((l) => {
    const s = l.trim();
    let m = RE_UPDATE.exec(s);
    if (m) return `    wr32(ram_at(m, r[1], ${signed(m[1])}), r[1]); r[1] += 0x${Number(m[1]).toString(16)}u;`;
    if ((m = RE_BLOCK.exec(l))) {
      block = true;
      return `${m[1]}{ uint8_t* ea = ram_at(m, r[1], ${signed(m[2])});`;
    }
    if (block) {
      block = s !== '}';
      return l.replaceAll('st32(m, ea, ', 'wr32(ea, ').replaceAll('ld32(m, ea)', 'rd32(ea)');
    }
    // GQR0 is always 0: the game sets it once, and only restored threads set it again.
    return l.replaceAll('c.spr[912], ', '0u, ').replace(RE_BASE, (whole, op, n, offset, comma) => {
      if (n !== '1' && !(n in fixed)) return whole;
      const base = n === '1' ? 'r[1]' : `0x${fixed[n].toString(16)}u`;
      return `${op === 'ldfs' && n === '2' ? 'rdfs_const' : fast(op)}(ram_at(m, ${base}, ${signed(offset)})${comma ?? ''}`;
    });
  });
}

function emit(fn) {
  const L = [...fn.lines];
  let have = 0n;
  for (const [k, b] of Object.entries({ r: rng(0, 32), f: rng(F, F + 32), cr: ALL_CR, lr: bit(LR), ctr: bit(CTR), xer: bit(XER), fpscr: bit(FPSCR) })) {
    if (fn.has[k]) have |= b;
  }
  for (let i = 0; i < fn.body; i++) if (/ auto (in|out) = /.test(L[i])) L[i] = '';
  L[fn.body] = `    ${load(fn.ops[0].loc & have)}`;
  for (const o of fn.ops) {
    if (o.kind === 's') continue;
    const i = o.line;
    const before = store(o.flush & have), after = load(o.load & have);
    if (o.kind === 'p') {
      const a = L[i].indexOf('out();');
      L[i] = L[i].slice(0, a) + before + L[i].slice(a + 6).replaceAll('in();', after);
    } else if (L[i].trim().startsWith('out(); ')) {
      L[i] = `    ${before}${L[i].trim().slice(6).replaceAll('in();', after)}`;
    } else {
      if (o.kind === 'c') L[i + 2] = `    ${after}`;
      L[i] = `    ${before}`;
    }
  }
  // Code that is never reached still has to compile.
  for (let i = fn.body + 1; i < L.length; i++) L[i] = L[i].replace(/\bout\(\);|\bin\(\);/g, '');
  return direct(L);
}

/** units: Map of file name to text of every unit_NNNN.cpp. Returns the same with fewer copies. */
export function trimCalls(units) {
  FUNCS = new Map();
  const names = [...units.keys()].filter((f) => /^unit_\d+\.cpp$/.test(f)).sort();
  const text = new Map(names.map((f) => [f, units.get(f).split('\n')]));
  const where = [];
  for (const [f, lines] of text) {
    for (let i = 0; i < lines.length; i++) {
      const m = RE_HEAD.exec(lines[i]);
      if (!m) continue;
      const j = lines.indexOf('}', i + 1);
      where.push([f, i + 1, j, new Func(m[1], lines.slice(i + 1, j))]);
      i = j;
    }
  }
  const full = new Set(); // functions called by code this does not understand
  for (const [, , , fn] of where) {
    if (!fn.opaque) FUNCS.set(fn.name, fn);
    else for (const l of fn.lines) for (const [name] of l.matchAll(/\bf_[0-9a-f]{8}(?:_exact)?\b/g)) full.add(name);
  }
  // Functions defined more than once or outside the generated units stay unknown.
  for (const lines of text.values()) {
    for (const l of lines) {
      const m = /^(?:static )?void (f_[0-9a-f]{8}(?:_exact)?)\(Context& __restrict c\)(?: \{ .*|;)$/.exec(l);
      if (m && l.trimEnd().endsWith('}')) FUNCS.delete(m[1]);
    }
  }
  const callers = new Map();
  for (const [n, fn] of FUNCS) {
    for (const c of fn.callees) {
      if (!callers.has(c)) callers.set(c, new Set());
      callers.get(c).add(n);
    }
  }
  // Summaries: smallest solution, starting from "reads and changes nothing".
  settle(FUNCS.keys(), (n, again) => {
    const fn = FUNCS.get(n);
    let [use, mod, must] = fn.summarise();
    use |= fn.use;
    mod |= fn.mod;
    must &= fn.must;
    if (use === fn.use && mod === fn.mod && must === fn.must) return;
    Object.assign(fn, { use, mod, must });
    for (const c of callers.get(n) ?? []) if (FUNCS.has(c)) again(c);
  });
  // What is still needed after each function returns.
  for (const [n, fn] of FUNCS) fn.ret = full.has(n) ? ALL : ABI_LIVE;
  let indirect = ABI_LIVE;
  settle(FUNCS.keys(), (n, again) => {
    const fn = FUNCS.get(n);
    fn.liveness();
    for (const o of fn.ops) {
      if (o.kind !== 'c' && o.kind !== 't') continue;
      const v = fn.after(o);
      // A native replacement may fall back to the original.
      const g = FUNCS.get(o.arg) ?? FUNCS.get(`${o.arg ?? ''}_exact`);
      if (g) {
        if (v & ~g.ret) {
          g.ret |= v;
          again(g.name);
        }
      } else if (o.arg === null && v & ~indirect) {
        indirect |= v;
        for (const [name, other] of FUNCS) {
          if (!(indirect & ~other.ret)) continue;
          other.ret |= indirect;
          again(name);
        }
      }
    }
  });
  FIXED = smallData(where.map((w) => w[3]));
  for (const [f, a, b, fn] of where.reverse()) {
    if (FUNCS.get(fn.name) !== fn) continue;
    fn.liveness();
    fn.place();
    text.get(f).splice(a, b - a, ...emit(fn));
  }
  memo.clear();
  FUNCS = FIXED = null;
  return new Map([...text].map(([f, lines]) => [f, lines.join('\n')]));
}
