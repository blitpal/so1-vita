"""Keeps guest registers in C locals inside a translated function.

The translator writes every register access as a load or store of the Ctx structure.
Guest memory may alias it as far as the C compiler knows, so nothing stays in a host
register across a memory access. This pass parses the emitted C of one function, finds
by data flow which registers are live and which changed, and rewrites them as locals:
  - loaded from the Ctx at the entry, and after a call that changes them, where they are
    needed later;
  - stored back before a call that reads them and before a return, where they may have
    changed.
What a translated function reads and changes is computed over the whole program; for
calls by address, the system and hand-written functions the calling convention counts:
arguments in r4-r11 and f12-f19, results in r2, r3 and f0-f3, and r16-r23, r28-r30 and
f20-f31 kept. A function's own saves of such registers on the guest stack are left out
where the restored value is not needed (see .drop). Functions that do not keep those (shared epilogues reached by a jump) are
found by looking for the save and the restore. So a kept register normally lives only in
the local of the function using it, and the Ctx may hold an older value of it, which the
callee saves and restores without harm; r28 and r29 are always handed over. `recomp.py ... --check` writes code that
tests at run time that every register this relies on came back unchanged, `--poison` code
that puts garbage in every register it takes nobody to read, so that a mistake shows.
Interrupts run on a Ctx of their own and a preempted thread keeps its host stack, so a
preemption check needs nothing.
"""
import re

REG = re.compile(r'\bR\((\d+)\)|c->f\[(\d+)\]\.([uf])')
# helpers that take the Ctx but touch only hi/lo/fcc/fcr31, which stay in it
PURE = {'rt_div', 'rt_divu', 'rt_cfc1', 'rt_ctc1', 'rt_cvtws',
        'rt_bad_return', 'rt_break', 'rt_unimpl', 'rt_syscall'}      # these stop the program
BARRIER = re.compile(r'\b([A-Za-z_]\w*)\(c[,)]')


class Node:
    __slots__ = ('text', 'uses', 'defs', 'succ', 'kind', 'din', 'nout', 'nin', 'succ_fn', 'defs_', 'want', 'save', 'drop')
    def __init__(self, text, kind='s'):
        self.text, self.kind, self.save, self.drop = text, kind, 0, False       # kind: s simple, c call, x exit
        self.uses, self.defs, self.succ = set(), set(), []
        self.din, self.nout, self.nin = set(), set(), set()


def regs(s):
    return {('r', int(m[1])) if m[1] else ('f', int(m[2])) for m in REG.finditer(s)}


def analyse_simple(text):
    """uses and definitions of one expression statement"""
    n = Node(text)
    m = re.match(r'\s*(R\(\d+\)|c->f\[\d+\]\.[uf]) = ', text)
    if m:
        n.defs = regs(m[1]); n.uses = regs(text[m.end():])
    else:
        n.uses = regs(text)
    b = BARRIER.search(text)
    if b and b[1] not in PURE:
        if m: raise ValueError('call in an assignment: ' + text)
        n.kind = 'c'
    return n


class Parser:
    def __init__(self, src):
        self.s, self.i = src, 0
    def ws(self):
        while self.i < len(self.s) and self.s[self.i].isspace(): self.i += 1
    def peek(self, t):
        self.ws(); return self.s.startswith(t, self.i)
    def take(self, t):
        self.ws()
        if not self.s.startswith(t, self.i): raise ValueError('expected %r at %r' % (t, self.s[self.i:self.i + 60]))
        self.i += len(t)
    def paren(self):
        """text inside a balanced ( )"""
        self.take('('); d, j = 1, self.i
        while d:
            ch = self.s[self.i]; self.i += 1
            if ch == '(': d += 1
            elif ch == ')': d -= 1
        return self.s[j:self.i - 1]
    def stmt(self):
        self.ws()
        s, i = self.s, self.i
        if s[i] == '{':
            self.i += 1; b = []
            while not self.peek('}'): b.append(self.stmt())
            self.take('}')
            return ('block', b)
        if s[i] == ';': self.i += 1; return ('block', [])
        m = re.compile(r'(L_[0-9A-F]{8}):;').match(s, i)
        if m: self.i = m.end(); return ('label', m[1])
        m = re.compile(r'if\b').match(s, i)
        if m:
            self.i = m.end(); c = self.paren(); return ('if', c, self.stmt())
        m = re.compile(r'switch\b').match(s, i)
        if m:
            self.i = m.end(); c = self.paren(); self.take('{'); cases = []; dflt = []
            while not self.peek('}'):
                self.ws()
                m = re.compile(r'case (0x[0-9A-F]+): goto (L_[0-9A-F]{8});').match(s, self.i)
                if m: self.i = m.end(); cases.append((m[1], m[2])); continue
                if self.peek('default:'):
                    self.take('default:')
                    while not self.peek('}'): dflt.append(self.stmt())
            self.take('}')
            return ('switch', c, cases, dflt)
        j = s.index(';', i); self.i = j + 1
        t = s[i:j].strip()
        if t.startswith('goto '): return ('goto', t[5:])
        if t == 'LEAVE': return ['leave']          # a list: every one its own object (see .at)
        return ('s', t)



KEPT = {('r', i) for i in list(range(16, 24)) + [28, 29, 30]} | {('f', i) for i in range(20, 32)}
ARGS = {('r', i) for i in range(4, 12)} | {('f', i) for i in range(12, 20)} | {('r', 31)}
RESULT = {('r', 2), ('r', 3)} | {('f', i) for i in range(4)}
ALL = sorted({('r', i) for i in range(1, 32)} | {('f', i) for i in range(32)})
BIT = {r: 1 << i for i, r in enumerate(ALL)}
def mk(s):
    v = 0
    for r in s: v |= BIT[r]
    return v
def rs(v): return [r for r in ALL if v & BIT[r]]
KEPT, ARGS, RESULT = mk(KEPT), mk(ARGS), mk(RESULT)
HANDED = ARGS | mk({('r', 28), ('r', 29)})      # what any unknown callee may read
CHANGED = mk(ALL) & ~KEPT                       # what a call may change by convention


class Func:
    """one parsed function; None in .tree if it stays as it is (VFPU code)"""
    def __init__(self, name, lines):
        self.name, self.lines = name, lines
        self.livein, self.clob = 0, 0           # registers read before written; kept ones it changes
        body = '\n'.join(lines[1:-1])
        self.tree = None
        self.calls = {m[1] for m in BARRIER.finditer(body)} - PURE
        self.own_clob(body)
        if 'vfpu_exec' in body: self.livein = HANDED; return
        self.build(body)

    def own_clob(self, body):
        self.saved, self.saves, self.restores = 0, {}, {}      # text of a save / restore -> its register
        defs = {m[1] or 'f' + m[2] for m in re.finditer(r'(?:R\((\d+)\)|c->f\[(\d+)\]\.[uf]) = ', body)}
        for r in rs(KEPT):
            key = str(r[1]) if r[0] == 'r' else 'f%d' % r[1]
            if key not in defs: continue
            if r == ('r', 29):
                ks = [int(m[1], 16) for m in re.finditer(r'R\(29\) = R\(29\) \+ (0x[0-9A-F]+);', body)]
                n = len(re.findall(r'R\(29\) = ', body))
                down = {0x100000000 - k for k in ks if k >> 31}; up = {k for k in ks if not k >> 31}
                ok = n == len(ks) and len(down) == 1 and down == up
            else:
                reg = r'R\(%d\)' % r[1] if r[0] == 'r' else r'c->f\[%d\]\.u' % r[1]
                sv = set(re.findall(r'WR32\(\(?R\(29\)(?: \+ (0x[0-9A-F]+)\))?, %s\)' % reg, body))
                ld = set(re.findall(r'%s = RD32\(\(?R\(29\)(?: \+ (0x[0-9A-F]+)\))?\)' % reg, body))
                ok = bool(sv & ld)
                if ok:
                    for o in sv & ld: self.slot(r, o)
            if ok: self.saved |= BIT[r]
            else: self.clob |= BIT[r]
        for o in set(re.findall(r'WR32\(\(?R\(29\)(?: \+ (0x[0-9A-F]+)\))?, R\(31\)\)', body)) \
               & set(re.findall(r'R\(31\) = RD32\(\(?R\(29\)(?: \+ (0x[0-9A-F]+)\))?\)', body)): self.slot(('r', 31), o)

    def slot(self, r, o):
        a = '(R(29) + %s)' % o if o else 'R(29)'
        v = 'R(%d)' % r[1] if r[0] == 'r' else 'c->f[%d].u' % r[1]
        self.saves['WR32(%s, %s)' % (a, v)] = BIT[r]
        self.restores['%s = RD32(%s)' % (v, a)] = BIT[r]

    def build(self, body):
        p = Parser(body); tree = []
        p.ws()
        while p.i < len(p.s): tree.append(p.stmt()); p.ws()
        nodes, labels, gotos, self.at = [], {}, [], {}
        at = self.at
        def new(kind='s'):
            n = Node('', kind); nodes.append(n); return n
        # each statement links the open ends (nodes that fall into it) and returns its own
        def go(t, ends):
            k = t[0]
            if k == 'block':
                for x in t[1]: ends = go(x, ends)
                return ends
            if k == 'label': n = new('l'); labels[t[1]] = n
            elif k == 's': n = analyse_simple(t[1]); n.save = self.saves.get(t[1], 0); nodes.append(n)
            elif k in ('goto', 'leave'): n = new('x' if k == 'leave' else 'g')
            elif k in ('if', 'switch'):
                n = new(); n.uses = regs(t[1])
                if BARRIER.search(t[1]): raise ValueError('call in a condition')
            at[id(t)] = n
            for e in ends: e.succ.append(n)
            if k == 'goto': gotos.append((n, t[1]))
            if k in ('goto', 'leave'): return []
            if k == 'if': return go(t[2], [n]) + [n]
            if k == 'switch':
                for _, l in t[2]: gotos.append((n, l))
                ends = [n]
                for x in t[3]: ends = go(x, ends)
                return ends
            return [n]
        entry = new('e')
        ends = [entry]
        for t in tree: ends = go(t, ends)
        assert len(at) == sum(1 for n in nodes if n.kind != 'e')
        self.tail = None
        if ends:                                # falling off the end: a return
            self.tail = new('x')
            for e in ends: e.succ.append(self.tail)
        for n, l in gotos: n.succ.append(labels[l])
        seen = {id(entry)}; live = [entry]
        for n in live:
            for q in n.succ:
                if id(q) not in seen: seen.add(id(q)); live.append(q)
        self.seen = seen
        self.preds = {id(n): [] for n in live}
        for n in live:
            n.uses, n.defs = mk(n.uses), mk(n.defs)
            if n.kind == 'c':
                g = BARRIER.search(n.text)[1]
                n.succ_fn = g
            for q in n.succ: self.preds[id(q)].append(n)
        self.nodes, self.entry, self.tree = live, entry, tree

    def backward(self, use, kill):
        """needed registers before (nin) and after (nout) every statement"""
        work = list(self.nodes); inq = {id(n) for n in work}
        for n in work: n.nin = n.nout = 0
        while work:
            n = work.pop(); inq.discard(id(n))
            o = 0
            for q in n.succ: o |= q.nin
            n.nout = o
            i = use(n) | (o & ~kill(n))
            if i != n.nin:
                n.nin = i
                for q in self.preds[id(n)]:
                    if id(q) not in inq: inq.add(id(q)); work.append(q)


class Localizer:
    def __init__(self, funcs, hooked, check=False, poison=False):
        """funcs: {name: lines}; hooked: names whose calls reach hand-written code"""
        self.f = {n: Func(n, l) for n, l in funcs.items()}
        self.hooked, self.check, self.poison, self.odd = hooked, check, poison, []
        self.dropped = 0
        f = self.f
        callers = {}
        for x in f.values():
            for g in x.calls: callers.setdefault(g, set()).add(x.name)
        # kept registers that a function does change, through its calls too
        work = list(f)
        while work:
            x = f[work.pop()]
            c = x.clob
            for g in x.calls:
                if g in f and g not in hooked: c |= f[g].clob & ~x.saved
            if c != x.clob:
                x.clob = c; work.extend(callers.get(x.name, ()))
        # .results: registers that some caller reads after calling a function. Mostly r2, r3 and
        # f0, but the game's compiler also knew of small functions that leave a scratch register
        # alone, and kept values there across the call. The function may have passed such a
        # register through untouched, so it counts as read at its returns.
        self.results = dict.fromkeys(f, 0)
        work = list(f); inq = set(work)
        while work:
            x = f[work.pop()]; inq.discard(x.name)
            if x.tree is None: continue
            need = self.results[x.name]
            x.backward(lambda n: need if n.kind == 'x' else n.uses, lambda n: n.defs | (self.changes(n) if n.kind == 'c' else 0))
            for n in x.nodes:
                if n.kind != 'c' or n.succ_fn not in f: continue
                v = n.nout & CHANGED
                if v & ~self.results[n.succ_fn]:
                    self.results[n.succ_fn] |= v
                    if n.succ_fn not in inq: inq.add(n.succ_fn); work.append(n.succ_fn)
        self.odd = [(g, rs(v & ~RESULT)) for g, v in self.results.items() if v & ~RESULT]
        # what each function reads, given what its callees read
        work = list(f); inq = set(work)
        while work:
            x = f[work.pop()]; inq.discard(x.name)
            if x.tree is None: continue
            need = self.results[x.name]
            x.backward(lambda n: need if n.kind == 'x' else (n.uses & ~(n.save & ~need) if n.save else n.uses) | (self.reads(n) if n.kind == 'c' else 0),
                       lambda n: n.defs | (self.changes(n) if n.kind == 'c' else 0))
            if x.entry.nout != x.livein:
                x.livein = x.entry.nout
                for g in callers.get(x.name, ()):
                    if g not in inq: inq.add(g); work.append(g)

    def known(self, n): return n.succ_fn in self.f and n.succ_fn not in self.hooked
    def reads(self, n):
        if n.succ_fn == 'rt_jump': return mk(ALL)             # may be the middle of a function
        if self.known(n): return self.f[n.succ_fn].livein | self.f[n.succ_fn].clob
        return HANDED | self.results.get(n.succ_fn, 0) & ~RESULT      # ones it may pass through, see .results
    def changes(self, n): return CHANGED | (self.f[n.succ_fn].clob if self.known(n) else 0)

    def emit(self, name):
        x = self.f[name]
        if x.tree is None: return x.lines
        # at a return: the results, and the kept registers that this function or one it
        # calls may have changed in the Ctx
        ret = RESULT | self.results[name] | x.clob | BIT['r', 29]
        for n in x.nodes:
            if n.kind == 'c': ret |= KEPT if self.check else (self.reads(n) | self.changes(n)) & KEPT
        for n in x.nodes:
            n.din = 0
            n.defs_ = self.changes(n) if n.kind == 'c' else 0
            n.want = (mk(ALL) if self.check else self.reads(n)) if n.kind == 'c' else ret if n.kind == 'x' else 0
        # may differ from the Ctx, forward
        work = list(x.nodes); inq = {id(n) for n in work}
        while work:
            n = work.pop(); inq.discard(id(n))
            out = 0 if n.kind == 'x' else (n.din & ~n.want & ~n.defs_ if n.kind == 'c' else n.din | n.defs)
            for q in n.succ:
                if out & ~q.din:
                    q.din |= out
                    if id(q) not in inq: inq.add(id(q)); work.append(q)
        # a save of a register whose restored value nobody needs is dead work, and what the
        # Ctx holds is an older value anyway: leave it out (--check keeps it, --poison
        # saves garbage)
        dead = 0 if self.check else mk(ALL)
        while True:
            x.backward(lambda n: n.uses & ~(n.save & dead) | (n.din & n.want), lambda n: n.defs | n.defs_)
            live = 0
            for n in x.nodes:
                r = x.restores.get(n.text.strip(), 0) if n.kind == 's' else 0
                if r & dead & n.nout: live |= r
            if not live: break
            dead &= ~live
        for n in x.nodes: n.drop = bool(n.save & dead); self.dropped += n.drop
        at = x.at
        def slot(r): return 'c->r[%d]' % r[1] if r[0] == 'r' else 'c->f[%d].f' % r[1]
        def loc(r): return '%s%d' % r
        def stores(v): return ' '.join('%s = %s;' % (slot(r), loc(r)) for r in rs(v))
        def loads(v): return ' '.join('%s = %s;' % (loc(r), slot(r)) for r in rs(v))
        def tests(v): return ' '.join('ABICHK(%s, %s, "%s");' % (slot(r), loc(r), loc(r)) for r in rs(v))
        def spoil(v): return ' '.join('POISON(%s);' % slot(r) for r in rs(v))
        # float registers are float locals: bit moves where the translator uses .u
        def rw(text):
            m = re.match(r'c->f\[(\d+)\]\.u = (.*)$', text, re.S)
            if m:
                e = m[2]
                q = re.match(r'RD32\((.*)\)$', e, re.S)
                if q: return 'f%s = RDF(%s)' % (m[1], rw(q[1]))
                q = re.match(r'c->f\[(\d+)\]\.u$', e)
                if q: return 'f%s = f%s' % (m[1], q[1])
                return 'f%s = U2F(%s)' % (m[1], rw(e))
            m = re.match(r'WR32\((.*), c->f\[(\d+)\]\.u\)$', text, re.S)
            if m: return 'WRF(%s, f%s)' % (rw(m[1]), m[2])
            text = re.sub(r'\(float\)\(int32_t\)c->f\[(\d+)\]\.u', r'CVTSW(f\1)', text)
            text = re.sub(r'c->f\[(\d+)\]\.u', r'F2U(f\1)', text)
            text = re.sub(r'c->f\[(\d+)\]\.f', r'f\1', text)
            return re.sub(r'\bR\((\d+)\)', r'r\1', text)
        def em(t):
            k = t[0]
            if k == 'block': return '{ ' + ' '.join(em(q) for q in t[1]) + ' }' if t[1] else ';'
            if k == 'label': return t[1] + ':;'
            if k == 'goto': return 'goto %s;' % t[1]
            n = at[id(t)]
            if k == 'if': return 'if (%s) %s' % (rw(t[1]), em(t[2]))
            if k == 'switch':
                return 'switch (%s) { %s default: %s }' % (rw(t[1]), ' '.join('case %s: goto %s;' % c for c in t[2]), ' '.join(em(q) for q in t[3]))
            if id(n) not in x.seen: return ';' if k != 'leave' else 'LEAVE;'
            if k == 'leave':
                s = stores(n.din & ret)
                if self.poison: s += ' ' + spoil(n.din & CHANGED & ~ret)
                return '{ %s LEAVE; }' % s if s else 'LEAVE;'
            if n.kind == 'c':
                s = [stores(n.din & n.want), rw(t[1]) + ';', loads(n.nout & n.defs_)]
                if self.check: s.append(tests(n.nout & ~n.defs_))
                if self.poison:
                    bad = n.din & ~n.want; kept = bad & KEPT
                    s[0] = ' '.join('uint32_t k_%s = F2U_(%s);' % (loc(r), slot(r)) for r in rs(kept)) + ' ' + s[0] + ' ' + spoil(bad)
                    s.insert(2, ' '.join('%s = %s(k_%s);' % (slot(r), 'U2F' if r[0] == 'f' else '', loc(r)) for r in rs(kept)))
                return '{ ' + ' '.join(q for q in s if q) + ' }'
            if n.drop: return re.sub(r', [^,]*\)$', ', 0x7BADBAD1)', rw(t[1])).replace('WRF(', 'WR32(') + ';' if self.poison else ';'
            return rw(t[1]) + ';'
        used = 0
        for n in x.nodes: used |= n.uses | n.defs | n.nin | n.nout
        head = [x.lines[0]]
        ir = [loc(r) for r in rs(used) if r[0] == 'r']; fr = [loc(r) for r in rs(used) if r[0] == 'f']
        if ir: head.append('uint32_t ' + ', '.join(ir) + ';')
        if fr: head.append('float ' + ', '.join(fr) + ';')
        ld = loads(x.entry.nout)
        if ld: head.append(ld)
        out = [em(t) for t in x.tree]
        if x.tail is not None and id(x.tail) in x.seen:
            s = stores(x.tail.din & ret)
            if s: out.append(s)
        return head + out + ['}']
