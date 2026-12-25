#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Shrink the register traffic around calls in the generated game code.

The recompiler keeps the PowerPC registers of a function in local variables. Before
every call it writes all of them to the shared Context (out()) and reads all of
them back afterwards (in()). Most of that is never looked at. This step works out,
over the whole game, what each function reads, may change and always sets, and
copies only what somebody needs:

  before a call  registers changed since they were last written, if the callee
                 reads them (or may pass them through to code that needs them),
                 and always the stack pointer, which interrupts use
  after a call   registers the callee may change, if they are used later
  at the start   registers that are read before they are set
  at a return    changed registers that some caller still needs

Calls through pointers and calls to anything that is not generated code keep the
full copy. A saved register counts as unchanged by a function only if the function
stores it in its stack frame first and loads it from there before every return.

Accesses off the stack pointer and the two small-data pointers are also written
without the check for hardware registers: they always hit main memory. GQR0 becomes
the 0 it always is: the game sets it once, and only restored threads set it again.

    trim_calls.py <generated dir> <output dir> [--poison]

--poison (tests on the PC) puts garbage into every register that is claimed to be
unneeded, and checks after each call that the ones claimed unchanged still are.
"""
import os
import re
import sys
from collections import deque

# One bit per register: r0-31, f0-31, cr0-7, lr, ctr, xer, fpscr.
R, F, CR, LR, CTR, XER, FPSCR = 0, 32, 64, 72, 73, 74, 75
NREG = 76
ALL = (1 << NREG) - 1
ALL_CR = 0xFF << CR


def bit(n):
    return 1 << n


def rng(a, b):
    return sum(1 << i for i in range(a, b))


# What the calling convention lets a caller (or the runtime) look at after a call.
ABI_LIVE = (bit(1) | bit(2) | bit(3) | bit(4) | rng(13, 32) | bit(F + 1) | rng(F + 14, F + 32) | rng(CR + 2, CR + 5)
            | bit(LR))

# Calls through pointers reach ordinary compiled functions, which keep these.
NONVOLATILE = bit(1) | bit(2) | rng(13, 32) | rng(F + 14, F + 32) | rng(CR + 2, CR + 5)
UNKNOWN_MOD = ALL & ~NONVOLATILE
ALWAYS = bit(1) | bit(2) | bit(13)

RE_HEAD = re.compile(r'^(?:static )?void (f_[0-9a-f]{8}(?:_exact)?)\(Context& __restrict c\) \{$')
RE_CELL = re.compile(r'(?<![\w.])(?:(r|f|cr)\[(\d+)\](\.[xy])?|(lr|ctr|xer|fpscr)\b|(cr)\b)')
RE_BITOP = re.compile(r'crbit_(?:get|set)\(cr, (0x[0-9a-f]+|\d+)u?')
RE_ASSIGN = re.compile(r'^(?:(r|f|cr)\[(\d+)\](\.[xy])?|(lr|ctr|xer|fpscr)) = (.*)$')
RE_CALL = re.compile(r'^(f_[0-9a-f]{8}(?:_exact)?)\(c\);$')
RE_IND = re.compile(r'^lookup\(0x[0-9a-f]+u?, t\)\(c\);$')
RE_TAIL = re.compile(r'^\[\[clang::musttail\]\] return (f_[0-9a-f]{8}(?:_exact)?)\(c\);$')
RE_LABEL = re.compile(r'^(L_[0-9a-f]{8}):;$')
RE_GOTO = re.compile(r'^goto (L_[0-9a-f]{8});$')
RE_BAD = re.compile(r'unwind\(|paceWait|\bc\.(?:r|f|cr|lr|ctr|xer|fpscr)\b|fepor_hle|\bthrow\b|#|::fepor::(?!battle_)|return true')
RE_UPDATE = re.compile(r'^\{ uint32_t ea = \(r\[1\] \+ (0x[0-9a-f]+|\d+)u\); st32\(m, ea, r\[1\]\); r\[1\] = ea; \}$')
RE_ADDI = re.compile(r'^r\[(\d+)\] = r\[(\d+)\] \+ (0x[0-9a-f]+|\d+)u;$')
RE_STW = re.compile(r'^st32\(m, \(r\[1\] \+ (0x[0-9a-f]+|\d+)u\), r\[(\d+)\]\);$')
RE_LWZ = re.compile(r'^r\[(\d+)\] = ld32\(m, \(r\[1\] \+ (0x[0-9a-f]+|\d+)u\)\);$')
RE_STMW0 = re.compile(r'^\{ uint32_t ea = \(r\[(1|11)\] \+ (0x[0-9a-f]+|\d+)u\);$')
RE_STMW = re.compile(r'^st32\(m, ea, r\[(\d+)\]\); ea \+= 4;$')
RE_LMW = re.compile(r'^r\[(\d+)\] = ld32\(m, ea\); ea \+= 4;$')
RE_STFD = re.compile(r'^stfd\(m, \(r\[1\] \+ (0x[0-9a-f]+|\d+)u\), f\[(\d+)\]\.x\);$')
RE_PSQST = re.compile(r'^psq_st\(m, \(r\[1\] \+ (0x[0-9a-f]+|\d+)u\), c\.spr\[912\], 0, f\[(\d+)\]\);$')
RE_LFD = re.compile(r'^f\[(\d+)\]\.x = ldfd\(m, \(r\[1\] \+ (0x[0-9a-f]+|\d+)u\)\);$')
RE_PSQL = re.compile(r'^f\[(\d+)\] = psq_ld\(m, \(r\[1\] \+ (0x[0-9a-f]+|\d+)u\), c\.spr\[912\], 0\);$')

BASE = {'r': R, 'f': F, 'cr': CR}
NAMED = {'lr': LR, 'ctr': CTR, 'xer': XER, 'fpscr': FPSCR}


def num(s):
    return int(s, 0)


def cells(s):
    """Registers mentioned in a piece of code."""
    m = 0
    if 'crbit_' in s:
        for n in RE_BITOP.findall(s):
            m |= bit(CR + (num(n) >> 2))
        s = RE_BITOP.sub('crbit(', s)
    for kind, n, _, name, whole in RE_CELL.findall(s):
        if kind:
            m |= bit(BASE[kind] + int(n))
        elif name:
            m |= bit(NAMED[name])
        else:
            m |= ALL_CR
    return m


def effects(line, memo={}):
    """(read before set, always set, maybe set) for one line without calls."""
    e = memo.get(line)
    if e:
        return e
    use = kill = maybe = 0
    for st in line.split(';'):
        st = st.strip()
        while st.startswith('{') or st.startswith('}'):
            st = st[1:].strip()
        if not st:
            continue
        m = RE_ASSIGN.match(st)
        if m:
            kind, n, part, name, rhs = m.groups()
            u = cells(rhs)
            d = bit(BASE[kind] + int(n)) if kind else bit(NAMED[name])
            if part:
                u |= d
                k = 0
            else:
                k = d
        else:
            u, k, d = cells(st), 0, 0
            # Everything that can change a register without being a plain assignment.
            if st.startswith('ctr -= '):
                d = bit(CTR)
            elif 'crbit_set(' in st or 'mtcrf(' in st:
                d = u & ALL_CR
            elif ' = ' in st and not st.startswith('uint32_t ') and not st.startswith('c.') and not st.startswith('ea '):
                d = u  # chains such as xer.so = xer.ov = 0
        if 'xer' in st and re.search(r'\bxer\b(?!\.)', st) and not (m and m.group(4) == 'xer'):
            u |= bit(XER)  # passed by reference: carry and overflow
            d |= bit(XER)
        use |= u & ~kill
        kill |= k
        maybe |= d
    e = memo[line] = (use, kill, maybe)
    return e


class Op:
    """A stretch of straight code (kind 's') or one call, poll or exit."""
    __slots__ = ('kind', 'arg', 'line', 'use', 'kill', 'maybe', 'succ', 'pred', 'live', 'dirty', 'loc', 'flush', 'load')

    def __init__(self, kind, line, arg=None):
        self.kind, self.line, self.arg = kind, line, arg
        self.use = self.kill = self.maybe = 0
        self.succ, self.pred = [], []
        self.live = self.dirty = self.loc = self.flush = self.load = 0


class Func:
    def __init__(self, name, lines, first):
        self.name, self.lines, self.first = name, lines, first  # lines excludes the head and the closing brace
        self.opaque = None
        self.ops = []
        # An interrupt inside any function runs its handler on the stack of c.r[1].
        self.use, self.mod, self.must, self.ret = ALWAYS, 0, ALL, 0
        self.saved = 0
        self.callees = set()

    def parse(self):
        L = [l.strip() for l in self.lines]
        self.text = L
        n = len(L)
        i = 0
        self.body = None
        while i < n and self.body is None:
            if L[i] == 'in();':
                self.body = i
            elif not re.match(r'^(\[\[maybe_unused\]\] (uint8_t\* const m = c\.ram;|auto (in|out) = )|(uint32_t r\[32\]|v2d f\[32\]|CRF cr\[8\]|uint32_t (lr|ctr|fpscr)|Xer xer);)', L[i]):
                self.opaque = 'prologue: ' + L[i][:60]
                return
            i += 1
        if self.body is None:
            # Functions that never touch a register have no in().
            self.opaque = 'no registers'
            return
        for l in L[self.body + 1:]:
            if RE_BAD.search(l):
                self.opaque = l[:80]
                return
        self.has = {k: any(l.startswith(v) for l in L[:self.body]) for k, v in
                    (('r', 'uint32_t r['), ('f', 'v2d f['), ('cr', 'CRF cr['), ('lr', 'uint32_t lr;'), ('ctr', 'uint32_t ctr;'),
                     ('xer', 'Xer xer;'), ('fpscr', 'uint32_t fpscr;'))}
        # Matching braces of multi-line blocks.
        close, stack = {}, []
        for i in range(self.body + 1, n):
            l = L[i]
            d = l.count('{') - l.count('}')
            if l == '}':
                if not stack:
                    self.opaque = 'braces'
                    return
                close[stack.pop()] = i
            elif d == 1 and (l.endswith('{') or l.startswith('{ uint32_t ')):
                stack.append(i)
            elif d:
                self.opaque = 'braces: ' + l[:60]
                return
        if stack:
            self.opaque = 'braces'
            return
        ops, start, label, after, jump = [], {}, {}, [], []
        cur = None  # straight op being filled
        i = self.body + 1

        def new(kind, line, arg=None, fall=True):
            nonlocal cur
            o = Op(kind, line, arg)
            if cur is not None and cur_falls[0]:
                cur.succ.append(o)
            ops.append(o)
            cur = o
            cur_falls[0] = fall
            return o

        cur_falls = [True]
        closers = {v: k for k, v in close.items()}
        while i < n:
            l = L[i]
            start_op = lambda: cur if cur is not None and cur.kind == 's' and cur_falls[0] and not cur.succ else new('s', i)
            m = RE_LABEL.match(l)
            if m:
                o = new('s', i)
                label[m.group(1)] = o
            elif l == 'out();':
                nx = L[i + 1]
                m = RE_CALL.match(nx)
                if (m or RE_IND.match(nx)) and L[i + 2] == 'in();':
                    new('c', i, m.group(1) if m else None)
                    if m:
                        self.callees.add(m.group(1))
                    i += 2
                elif nx == 'return;':
                    new('r', i, None, False)
                    i += 1
                elif RE_TAIL.match(nx):
                    t = RE_TAIL.match(nx).group(1)
                    new('t', i, t, False)
                    self.callees.add(t)
                    i += 1
                elif nx.startswith('unresolved(') or nx.startswith('unimplemented(') or nx.startswith('trap('):
                    new('x', i, None, False)
                    i += 1
                else:
                    self.opaque = 'out: ' + nx[:60]
                    return
            elif l.startswith('if (__builtin_expect(--fepor_ticks == '):
                new('p', i)
            elif l.startswith('if (tw_cond('):
                o = start_op()
                self.add(o, l[:l.index(') {')])
                o = new('p', i, 'trap')
            elif l.startswith('out();'):
                m = re.match(r'^out\(\); (syscall|rfi)\(c, 0x[0-9a-f]+u?\); (in\(\);|return;)$', l)
                if not m or m.group(1) == 'rfi':
                    self.opaque = l[:60]
                    return
                new('c', i, None)
            elif RE_GOTO.match(l):
                o = start_op()
                jump.append((o, RE_GOTO.match(l).group(1)))
                cur_falls[0] = False
            elif l == 'return;' or RE_TAIL.match(l) or l.startswith('return'):
                # A return without out(): nothing was changed, or code after the last exit.
                if cur is not None and cur_falls[0]:
                    self.opaque = 'bare ' + l[:60]
                    return
            elif l.startswith('switch (ctr) {'):
                o = start_op()
                o.use |= bit(CTR) & ~o.kill
                cases = []
                j = i + 1
                while j < close[i]:
                    if L[j].startswith('case ') or L[j] == 'default:':
                        cases.append(j)
                    j += 1
                after.append((o, cases))
                cur_falls[0] = False
            elif l.startswith('case ') or l == 'default:':
                o = new('s', i)
                start[i] = o
            elif l.startswith('if (') and l.endswith('{'):
                o = start_op()
                self.add(o, l)
                after.append((o, [close[i] + 1]))
                new('s', i)
            elif l == '}' or l == '':
                pass
            elif l.startswith('if ') or l.startswith('else') or l.startswith('for') or l.startswith('while'):
                self.opaque = l[:60]
                return
            else:
                if RE_CALL.match(l) or 'lookup(' in l or l == 'in();' or 'in();' in l:
                    self.opaque = 'call: ' + l[:60]
                    return
                self.add(start_op(), l)
            start.setdefault(i, None)
            i += 1
            # The line after an if block is a branch target.
            if (i - 1) in closers and L[closers[i - 1]].startswith('if ('):
                start[i] = new('s', i)
        end = new('s', n)
        end.kind = 'e'
        for o, targets in after:
            for t in targets:
                q = start.get(t)
                if q is None:
                    self.opaque = 'target'
                    return
                o.succ.append(q)
        for o, t in jump:
            if t not in label:
                self.opaque = 'label ' + t
                return
            o.succ.append(label[t])
        # Keep what can be reached.
        seen, st = {id(ops[0])}, [ops[0]]
        while st:
            o = st.pop()
            for q in o.succ:
                if id(q) not in seen:
                    seen.add(id(q))
                    st.append(q)
        if id(end) in seen:
            self.opaque = 'runs off the end'
            return
        self.end = {id(o): q.line for o, q in zip(ops, ops[1:])}
        self.ops = [o for o in ops if id(o) in seen]
        for o in self.ops:
            for q in o.succ:
                q.pred.append(o)
        self.callees = {o.arg for o in self.ops if o.kind in 'ct' and o.arg}

    @staticmethod
    def add(o, l):
        u, k, d = effects(l)
        o.use |= u & ~o.kill
        o.kill |= k
        o.maybe |= d

    def find_saved(self):
        """Registers that are stored in the frame first and loaded back before every return."""
        L = self.text
        order = self.ops
        want = {id(o): None for o in order}
        want[id(order[0])] = (0, 0, {}, 0)
        # State: r1 offset, changed registers, slots {reg: offset from the entry r1}, r11 offset.
        work = deque([order[0]])
        bad = 0
        count = 0
        while work:
            o = work.popleft()
            count += 1
            if count > 40 * len(order) + 200:
                return ALL
            off, changed, slots, r11 = want[id(o)]
            slots = dict(slots)
            if o.kind == 's':
                for l in self.oplines(o):
                    m = RE_UPDATE.match(l)
                    if m:
                        d = num(m.group(1))
                        if off is not None:
                            off += d - (1 << 32) if d >> 31 else d
                        continue
                    m = RE_ADDI.match(l)
                    if m and m.group(1) in ('1', '11') and m.group(2) == '1':
                        d = num(m.group(3))
                        d = d - (1 << 32) if d >> 31 else d
                        v = None if off is None else off + d
                        if m.group(1) == '1':
                            off = v
                        else:
                            r11 = v
                            changed |= bit(11)
                        continue
                    if off is not None:
                        m = RE_STW.match(l)
                        if m:
                            n = int(m.group(2))
                            if n >= 14 and not changed & bit(n) and n not in slots:
                                slots[n] = off + num(m.group(1))
                            continue
                        m = RE_STFD.match(l)
                        if m:
                            n = int(m.group(2))
                            if n >= 14 and not changed & bit(F + n) and ('d', n) not in slots:
                                slots[('d', n)] = off + num(m.group(1))
                            continue
                        m = RE_PSQST.match(l)
                        if m:
                            n = int(m.group(2))
                            if n >= 14 and not changed & bit(F + n) and ('p', n) not in slots:
                                slots[('p', n)] = off + num(m.group(1))
                            continue
                        m = RE_LWZ.match(l)
                        if m and slots.get(int(m.group(1))) == off + num(m.group(2)):
                            changed &= ~bit(int(m.group(1)))
                            continue
                        m = RE_PSQL.match(l)
                        if m and slots.get(('p', int(m.group(1)))) == off + num(m.group(2)):
                            slots[('h', int(m.group(1)))] = 1
                            changed |= bit(F + int(m.group(1)))
                            continue
                        m = RE_LFD.match(l)
                        if m and slots.get(('d', int(m.group(1)))) == off + num(m.group(2)) and slots.pop(('h', int(m.group(1))), 0):
                            changed &= ~bit(F + int(m.group(1)))
                            continue
                    m = RE_STMW0.match(l)
                    if m:
                        b = off if m.group(1) == '1' else r11
                        ea = None if b is None else b + num(m.group(2))
                        if ea is not None and num(m.group(2)) >> 31:
                            ea -= 1 << 32
                        slots['ea'] = ea
                        continue
                    ea = slots.get('ea')
                    m = RE_STMW.match(l)
                    if m and ea is not None:
                        n = int(m.group(1))
                        if n >= 14 and not changed & bit(n) and n not in slots:
                            slots[n] = ea
                        slots['ea'] = ea + 4
                        continue
                    m = RE_LMW.match(l)
                    if m and ea is not None:
                        n = int(m.group(1))
                        if slots.get(n) == ea:
                            changed &= ~bit(n)
                        else:
                            changed |= bit(n)
                        slots['ea'] = ea + 4
                        continue
                    if l == '}':
                        slots.pop('ea', None)
                        continue
                    d = effects(l)[2]
                    changed |= d
                    if d & bit(1):
                        off = None
                    if d & bit(11):
                        r11 = None
                    for q in range(14, 32):
                        if d & bit(F + q):
                            slots.pop(('h', q), None)
            elif o.kind == 'c':
                g = FUNCS.get(o.arg)
                mod = g.mod if g else ALL if o.arg else UNKNOWN_MOD
                changed |= mod & ~bit(1)
                if mod & bit(1):
                    off = None
                r11 = None
            elif o.kind in 'rt':
                keep = 0 if o.kind == 'r' else (FUNCS[o.arg].mod if o.arg in FUNCS else ALL)
                c = changed | keep | (0 if off == 0 else bit(1))
                bad |= c
                continue
            for q in o.succ:
                w = want[id(q)]
                if w is None:
                    want[id(q)] = (off, changed, slots, r11)
                    work.append(q)
                else:
                    no = w[0] if w[0] == off else None
                    nc = w[1] | changed
                    ns = {k: v for k, v in w[2].items() if slots.get(k) == v} if w[2] != slots else w[2]
                    n1 = w[3] if w[3] == r11 else None
                    if no != w[0] or nc != w[1] or len(ns) != len(w[2]) or n1 != w[3]:
                        want[id(q)] = (no, nc, ns, n1)
                        work.append(q)
        return bad  # everything that may differ at some exit

    def oplines(self, o):
        return self.text[o.line:self.end[id(o)]]

    def summarise(self):
        """New (use, mod, must) from the current summaries of the callees."""
        # Backward: what is read of the incoming registers.
        for o in self.ops:
            o.live = 0
        work = deque(reversed(self.ops))
        queued = {id(o) for o in self.ops}
        while work:
            o = work.popleft()
            queued.discard(id(o))
            out = 0
            for q in o.succ:
                out |= q.live
            v = self.need(o, out)
            if v != o.live:
                o.live = v
                for p in o.pred:
                    if id(p) not in queued:
                        queued.add(id(p))
                        work.append(p)
        use = self.ops[0].live
        # Forward: what every way out has set.
        must = {id(o): ALL for o in self.ops}
        must[id(self.ops[0])] = 0
        work = deque(self.ops)
        queued = {id(o) for o in self.ops}
        exits = ALL
        while work:
            o = work.popleft()
            queued.discard(id(o))
            v = must[id(o)] | self.sets(o)
            for q in o.succ:
                w = must[id(q)] & v
                if w != must[id(q)]:
                    must[id(q)] = w
                    if id(q) not in queued:
                        queued.add(id(q))
                        work.append(q)
        for o in self.ops:
            if o.kind == 'r':
                exits &= must[id(o)]
            elif o.kind == 't':
                exits &= must[id(o)] | self.sets(o)
        mod = self.find_saved()
        return use, mod, exits & mod

    @staticmethod
    def sets(o):
        if o.kind == 's':
            return o.kill
        if o.kind in 'ct':
            g = FUNCS.get(o.arg)
            return g.must if g else 0
        return 0

    @staticmethod
    def need(o, out):
        if o.kind == 's':
            return (out & ~o.kill) | o.use
        if o.kind in 'ct':
            g = FUNCS.get(o.arg)
            return (out & ~g.must) | g.use if g else ALL
        if o.kind == 'p':
            return out
        return out  # returns are given their own live set by the caller of need()

    def liveness(self):
        """Architectural liveness with what the callers need at the returns."""
        for o in self.ops:
            o.live = 0
        work = deque(reversed(self.ops))
        queued = {id(o) for o in self.ops}
        while work:
            o = work.popleft()
            queued.discard(id(o))
            v = self.need(o, self.after(o))
            if v != o.live:
                o.live = v
                for p in o.pred:
                    if id(p) not in queued:
                        queued.add(id(p))
                        work.append(p)

    def after(self, o):
        if o.kind in 'rt':
            return self.ret
        out = 0
        for q in o.succ:
            out |= q.live
        return out

    def place(self):
        """Which registers to write before and read after every call."""
        dirty = {id(o): 0 for o in self.ops}
        work = deque(self.ops)
        queued = {id(o) for o in self.ops}
        while work:
            o = work.popleft()
            queued.discard(id(o))
            d = dirty[id(o)]
            o.dirty = d
            if o.kind == 's':
                d |= o.maybe | o.kill
            elif o.kind == 'c':
                g = FUNCS.get(o.arg)
                if g:
                    d &= ~(self.flushes(o, d) | g.mod)
                else:
                    d = 0
            for q in o.succ:
                if d & ~dirty[id(q)]:
                    dirty[id(q)] |= d
                    if id(q) not in queued:
                        queued.add(id(q))
                        work.append(q)
        for o in self.ops:
            o.dirty = dirty[id(o)]
            o.flush = self.flushes(o, o.dirty) if o.kind != 's' else 0
            o.loc = 0
        work = deque(reversed(self.ops))
        queued = {id(o) for o in self.ops}
        while work:
            o = work.popleft()
            queued.discard(id(o))
            out = 0
            for q in o.succ:
                out |= q.loc
            if o.kind == 's':
                v = (out & ~o.kill) | o.use
            elif o.kind == 'c':
                g = FUNCS.get(o.arg)
                o.load = out & (g.mod if g else ALL)
                v = (out & ~o.load) | o.flush
            elif o.kind == 'p':
                o.load = out
                v = out | o.flush
            else:
                v = o.flush | (cells(self.text[o.line + 1]) if o.kind == 'x' else 0)
            if v != o.loc:
                o.loc = v
                for p in o.pred:
                    if id(p) not in queued:
                        queued.add(id(p))
                        work.append(p)

    def flushes(self, o, dirty):
        if o.kind == 'c':
            g = FUNCS.get(o.arg)
            return dirty & (g.use | (g.mod & ~g.must & self.after(o))) if g else dirty
        if o.kind == 'r':
            return dirty & self.ret
        if o.kind == 't':
            g = FUNCS.get(o.arg)
            return dirty & (g.use | (self.ret & ~g.must)) if g else dirty
        return dirty


FIXED = {}  # values of r2 and r13
FUNCS = {}  # name -> Func with a usable summary


def store(m):
    return copies(m, 'c.%s = %s;', False)


def load(m):
    return copies(m, '%s = c.%s;', True)


def copies(m, f, is_load):
    out = []
    i = 0
    while m >> i:
        if m >> i & 1:
            n = ('r[%d]' % i if i < F else 'f[%d]' % (i - F) if i < CR else 'cr[%d]' % (i - CR) if i < LR else
                 ('lr', 'ctr', 'xer', 'fpscr')[i - LR])
            out.append(f % (n, n))
        i += 1
    return ' '.join(out)


def poison(m, at):
    return ('FEPOR_POISON(0x%xu, 0x%xu, 0x%xu, 0x%s);' % (m & 0xFFFFFFFF, m >> 32 & 0xFFFFFFFF, m >> 64, at)) if m else ''


def kept(m, addr):
    out = []
    for i in range(LR + 2):
        if m >> i & 1 and not CR <= i < LR:
            n = 'r[%d]' % i if i < F else 'f[%d]' % (i - F) if i < CR else ('lr', 'ctr')[i - LR]
            out.append('FEPOR_KEPT(%s, "%s", %s);' % (n, n, addr))
    return ' '.join(out)


RE_BASE = re.compile(r'\b(ld8|ld16|ld32|ldfs|ldfd|st8|st16|st32|stfs|stfd)\(m, \(r\[(1|2|13)\] \+ (0x[0-9a-f]+|\d+)u\)(, )?')
RE_BLOCK = re.compile(r'^(\s*)\{ uint32_t ea = \(r\[1\] \+ (0x[0-9a-f]+|\d+)u\);$')
RE_SET = re.compile(r'\br\[(2|13)\] (?:[-+|&^]?=|[-+*/]=) (.*?);')
FAST = {'ld8': 'rd8', 'ld16': 'rd16', 'ld32': 'rd32', 'ldfs': 'rdfs', 'ldfd': 'rdfd',
        'st8': 'wr8', 'st16': 'wr16', 'st32': 'wr32', 'stfs': 'wrfs', 'stfd': 'wrfd'}


def signed(s):
    v = num(s)
    return v - (1 << 32) if v >> 31 else v


def small_data(functions):
    """The fixed values of r2 and r13, from the start-up function that sets both."""
    found = []
    for lines in functions:
        v = {}
        for l in lines:
            for n, e in RE_SET.findall(l) if ' auto ' not in l else ():
                m = re.match(r'^(?:r\[%s\] ([|+]) )?(0x[0-9a-f]+|\d+)u$' % n, e)
                if not m or m.group(1) and n not in v:
                    v[n] = None
                elif v.get(n, 0) is not None:
                    k = num(m.group(2))
                    v[n] = k if not m.group(1) else v[n] | k if m.group(1) == '|' else (v[n] + k) & 0xFFFFFFFF
        if v.get('2') and v.get('13'):
            found.append(v)
    return found[0] if len(found) == 1 else {}


def direct(lines, fixed):
    """Accesses off r1, r2 and r13 without the range check."""
    if any(RE_SET.search(l) and ' auto ' not in l and 'c.r[' not in l for l in lines):
        fixed = {}
    fixed = dict(fixed, **{'1': None})

    def one(m):
        op, n, off, comma = m.groups()
        if n not in fixed:
            return m.group(0)
        base = 'r[1]' if n == '1' else '0x%xu' % fixed[n]
        f = 'rdfs_const' if op == 'ldfs' and n == '2' else FAST[op]
        return '%s(ram_at(m, %s, %d)%s' % (f, base, signed(off), comma or '')

    out = []
    block = False
    for l in lines:
        s = l.strip()
        u = RE_UPDATE.match(s)
        b = RE_BLOCK.match(l)
        if u:
            l = '    wr32(ram_at(m, r[1], %d), r[1]); r[1] += 0x%xu;' % (signed(u.group(1)), num(u.group(1)))
        elif b:
            block = True
            l = '%s{ uint8_t* ea = ram_at(m, r[1], %d);' % (b.group(1), signed(b.group(2)))
        elif block:
            block = s != '}'
            l = l.replace('st32(m, ea, ', 'wr32(ea, ').replace('ld32(m, ea)', 'rd32(ea)')
        else:
            l = RE_BASE.sub(one, l).replace('c.spr[912], ', '0u, ')
        out.append(l)
    return out


def emit(fn, check):
    L = list(fn.lines)
    have = 0
    for k, b in (('r', rng(0, 32)), ('f', rng(F, F + 32)), ('cr', ALL_CR), ('lr', bit(LR)), ('ctr', bit(CTR)), ('xer', bit(XER)),
                 ('fpscr', bit(FPSCR))):
        if fn.has[k]:
            have |= b
    for i in range(fn.body):
        if ' auto in = ' in L[i] or ' auto out = ' in L[i]:
            L[i] = ''
    L[fn.body] = '    ' + load(fn.ops[0].loc & have)
    # Code that is never reached still has to compile.
    reached = set()
    for o in fn.ops:
        i = o.line
        if o.kind == 's':
            continue
        f, l = o.flush & have, o.load & have
        reached.add(i)
        if o.kind == 'p':
            old = L[i]
            a = old.index('out();')
            tail = old[a + 6:].replace('in();', load(l) + (''))
            L[i] = old[:a] + store(f) + tail
        elif L[i].strip().startswith('out(); '):
            s = L[i].strip()
            L[i] = '    ' + store(f) + s[6:].replace('in();', load(l))
        else:
            left = 0
            if check and o.kind in 'rt':
                g = FUNCS.get(o.arg) if o.kind == 't' else None
                left = fn_dead(fn, o, g) if o.kind == 'r' or g else 0
            if check and o.kind == 'c' and o.arg in FUNCS:
                g = FUNCS[o.arg]
                left = (ALL & ~g.use & ~(fn.after(o) & ~g.must) | o.dirty & ~f) & ~KEEP_POISON
                same = AFTER[id(o)] & ~g.mod & have & ~left & ~(o.dirty & ~f)
                L[i + 2] = '    ' + kept(same, '0x' + (fn.name[2:10])) + ' ' + load(l)
            elif o.kind == 'c':
                L[i + 2] = '    ' + load(l)
                if check and not o.arg:
                    L[i + 1] = '    FEPOR_SNAP(0x%s) %s FEPOR_SNAP_END' % (fn.name[2:10], L[i + 1].strip())
            L[i] = '    ' + store(f) + (' ' + poison(left, fn.name[2:10]) if check else '')
    for i in range(fn.body + 1, len(L)):
        s = L[i]
        if 'out();' in s or 'in();' in s:
            L[i] = re.sub(r'\bout\(\);|\bin\(\);', '', s)
    return direct(L, FIXED)


KEEP_POISON = bit(LR) | bit(1) | bit(2) | bit(13)


def fn_dead(fn, o, g):
    live = fn.ret if g is None else (g.use | (fn.ret & ~g.must))
    return ALL & ~live & ~KEEP_POISON


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    check = '--poison' in sys.argv
    src, dst = args
    files = sorted(f for f in os.listdir(src) if re.match(r'^unit_\d+\.cpp$', f))
    text = {}
    where = []
    for f in files:
        with open(os.path.join(src, f), encoding='utf-8', newline='\n') as h:
            lines = text[f] = h.read().split('\n')
        i = 0
        while i < len(lines):
            m = RE_HEAD.match(lines[i])
            if m:
                j = i + 1
                while lines[j] != '}':
                    j += 1
                fn = Func(m.group(1), lines[i + 1:j], i + 1)
                fn.parse()
                where.append((f, i + 1, j, fn))
                i = j
            i += 1
    full = set()  # functions called by code this script does not understand
    for f, a, b, fn in where:
        if fn.opaque:
            for l in fn.lines:
                full.update(re.findall(r'\bf_[0-9a-f]{8}(?:_exact)?\b', l))
        else:
            FUNCS[fn.name] = fn
    # Functions defined more than once or outside the generated units stay unknown.
    for f in files:
        for l in text[f]:
            m = re.match(r'^(?:static )?void (f_[0-9a-f]{8}(?:_exact)?)\(Context& __restrict c\)(?: \{ .*|;)$', l)
            if m and l.rstrip().endswith('}'):
                FUNCS.pop(m.group(1), None)
    callers = {}
    for n, fn in FUNCS.items():
        for c in fn.callees:
            callers.setdefault(c, set()).add(n)
    # Summaries: smallest solution, starting from "reads and changes nothing".
    work = deque(FUNCS)
    queued = set(work)
    rounds = 0
    while work:
        n = work.popleft()
        queued.discard(n)
        fn = FUNCS[n]
        s = fn.summarise()
        rounds += 1
        # Only ever grow (shrink for must), so that this ends.
        s = (s[0] | fn.use, s[1] | fn.mod, s[2] & fn.must)
        if s != (fn.use, fn.mod, fn.must):
            fn.use, fn.mod, fn.must = s
            for c in callers.get(n, ()):
                if c not in queued:
                    queued.add(c)
                    work.append(c)
    # What is still needed after each function returns.
    for n, fn in FUNCS.items():
        fn.ret = ALL if n in full else ABI_LIVE
    ind = ABI_LIVE
    work = deque(FUNCS)
    queued = set(work)
    while work:
        n = work.popleft()
        queued.discard(n)
        fn = FUNCS[n]
        fn.liveness()
        for o in fn.ops:
            if o.kind in 'ct':
                v = fn.after(o)
                # A native replacement may fall back to the original.
                g = FUNCS.get(o.arg) or FUNCS.get((o.arg or '') + '_exact')
                if g:
                    if v & ~g.ret:
                        g.ret |= v
                        if g.name not in queued:
                            queued.add(g.name)
                            work.append(g.name)
                elif o.arg is None and v & ~ind:
                    ind |= v
                    for m, g in FUNCS.items():
                        if ind & ~g.ret:
                            g.ret |= ind
                            if m not in queued:
                                queued.add(m)
                                work.append(m)
    FIXED.update(small_data(fn.lines for _, _, _, fn in where))
    before = after = 0
    for f, a, b, fn in reversed(where):
        if FUNCS.get(fn.name) is not fn:
            continue
        fn.liveness()
        fn.place()
        if check:
            for o in fn.ops:
                o_after = 0
                for q in o.succ:
                    o_after |= q.loc
                AFTER[id(o)] = o_after
        text[f][a:b] = emit(fn, check)
        for o in fn.ops:
            if o.kind == 'c':
                after += bin(o.flush).count('1') + bin(o.load).count('1')
                before += 1
    os.makedirs(dst, exist_ok=True)
    for f in files:
        t = '\n'.join(text[f])
        p = os.path.join(dst, f)
        old = None
        if os.path.exists(p):
            with open(p, encoding='utf-8', newline='\n') as h:
                old = h.read()
        if old != t:
            with open(p, 'w', encoding='utf-8', newline='\n') as h:
                h.write(t)
    bad = [fn for _, _, _, fn in where if fn.opaque]
    print('trim-calls: %d functions, %d left as they are, %.1f register copies per call (%d calls)'
          % (len(where), len(bad), after / max(before, 1), before))
    if '--verbose' in sys.argv:
        import collections
        for k, v in collections.Counter(re.sub(r'[0-9a-f]{8}', 'N', fn.opaque) for fn in bad).most_common(30):
            print('  ', v, k)
        print('   summaries computed', rounds)


AFTER = {}
if __name__ == '__main__':
    main()
