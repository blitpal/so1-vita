"""PSP (Allegrex MIPS) -> C static recompiler for Star Ocean: First Departure.

Usage:   python recomp/recomp.py BOOT.BIN OUTDIR [--check] [--no-locals] [--poison]
  BOOT.BIN      the game's decrypted executable (required, first)
  OUTDIR        folder for the C files, made if it is not there; files with the same names are replaced (required, second)
  --check       the code also tests that functions return where they should and keep the registers they must
  --no-locals   turns off the pass that keeps guest registers in C locals (localize.py); returns are tested too
  --poison      puts garbage in registers that nobody should read, so that a mistake of that pass shows
The three options are for testing and off by default.
Example: python recomp/recomp.py data/BOOT.BIN gen

Reads BOOT.BIN and, next to this script, patches.txt, hooks.txt, vram.txt, hot.txt and nids.txt.
Writes OUTDIR/funcs.h, OUTDIR/code_NN.c, OUTDIR/table.c, OUTDIR/nidnames.h and OUTDIR/info.txt. Needs only Python.
Generated code uses the macros and helpers in runtime/cpu.h.
"""
import sys, os, struct, bisect, re
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from localize import Localizer
from analyze import Elf, Program, classify, is_uncond_branch, sx16

NFILES = 48

def h(a): return '0x%08X' % (a & 0xFFFFFFFF)
def fn(a): return 'f_%08X' % a

def R(n): return '0' if n == 0 else 'R(%d)' % n

def setr(n, expr):
    if n == 0: return ''
    return 'R(%d) = %s;' % (n, expr)

def ea(rs, imm):
    if rs == 0: return h(imm & 0xFFFFFFFF)
    if imm == 0: return R(rs)
    return '(%s + %s)' % (R(rs), h(imm & 0xFFFFFFFF))


def xlate(w, a):
    """C statement for a non-control-flow instruction"""
    op = w >> 26
    rs, rt, rd, sa = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    imm = sx16(w & 0xFFFF)
    uimm = w & 0xFFFF
    if w == 0: return ''
    if op == 0:
        f = w & 63
        if f == 0: return setr(rd, '%s << %d' % (R(rt), sa))
        if f == 2:
            if rs == 1: return setr(rd, 'ROTR(%s, %d)' % (R(rt), sa))
            return setr(rd, '%s >> %d' % (R(rt), sa))
        if f == 3: return setr(rd, '(uint32_t)((int32_t)%s >> %d)' % (R(rt), sa))
        if f == 4: return setr(rd, '%s << (%s & 31)' % (R(rt), R(rs)))
        if f == 6:
            if sa == 1: return setr(rd, 'ROTR(%s, %s & 31)' % (R(rt), R(rs)))
            return setr(rd, '%s >> (%s & 31)' % (R(rt), R(rs)))
        if f == 7: return setr(rd, '(uint32_t)((int32_t)%s >> (%s & 31))' % (R(rt), R(rs)))
        if f == 0x0A: return 'if (%s == 0) { %s }' % (R(rt), setr(rd, R(rs))) if rd else ''
        if f == 0x0B: return 'if (%s != 0) { %s }' % (R(rt), setr(rd, R(rs))) if rd else ''
        if f == 0x0C: return 'rt_syscall(c, %s, %s);' % (h(a), h((w >> 6) & 0xFFFFF))
        if f == 0x0D: return 'rt_break(c, %s);' % h(a)
        if f == 0x0F: return ''
        if f == 0x10: return setr(rd, 'c->hi')
        if f == 0x11: return 'c->hi = %s;' % R(rs)
        if f == 0x12: return setr(rd, 'c->lo')
        if f == 0x13: return 'c->lo = %s;' % R(rs)
        if f == 0x16: return setr(rd, 'CLZ(%s)' % R(rs))
        if f == 0x17: return setr(rd, 'CLZ(~%s)' % R(rs))
        if f == 0x18: return 'MULT(%s, %s);' % (R(rs), R(rt))
        if f == 0x19: return 'MULTU(%s, %s);' % (R(rs), R(rt))
        if f == 0x1A: return 'rt_div(c, %s, %s);' % (R(rs), R(rt))
        if f == 0x1B: return 'rt_divu(c, %s, %s);' % (R(rs), R(rt))
        if f == 0x1C: return 'MADD(%s, %s);' % (R(rs), R(rt))
        if f == 0x1D: return 'MADDU(%s, %s);' % (R(rs), R(rt))
        if f == 0x2E: return 'MSUB(%s, %s);' % (R(rs), R(rt))
        if f == 0x2F: return 'MSUBU(%s, %s);' % (R(rs), R(rt))
        if f in (0x20, 0x21): return setr(rd, '%s + %s' % (R(rs), R(rt)))
        if f in (0x22, 0x23): return setr(rd, '%s - %s' % (R(rs), R(rt)))
        if f == 0x24: return setr(rd, '%s & %s' % (R(rs), R(rt)))
        if f == 0x25: return setr(rd, '%s | %s' % (R(rs), R(rt)))
        if f == 0x26: return setr(rd, '%s ^ %s' % (R(rs), R(rt)))
        if f == 0x27: return setr(rd, '~(%s | %s)' % (R(rs), R(rt)))
        if f == 0x2A: return setr(rd, '(int32_t)%s < (int32_t)%s' % (R(rs), R(rt)))
        if f == 0x2B: return setr(rd, '%s < %s' % (R(rs), R(rt)))
        if f == 0x2C: return setr(rd, '(uint32_t)MAXI((int32_t)%s, (int32_t)%s)' % (R(rs), R(rt)))
        if f == 0x2D: return setr(rd, '(uint32_t)MINI((int32_t)%s, (int32_t)%s)' % (R(rs), R(rt)))
        return None
    if op in (8, 9): return setr(rt, '%s + %s' % (R(rs), h(imm)))
    if op == 0x0A: return setr(rt, '(int32_t)%s < %d' % (R(rs), imm))
    if op == 0x0B: return setr(rt, '%s < %s' % (R(rs), h(imm)))
    if op == 0x0C: return setr(rt, '%s & %s' % (R(rs), h(uimm)))
    if op == 0x0D: return setr(rt, '%s | %s' % (R(rs), h(uimm)))
    if op == 0x0E: return setr(rt, '%s ^ %s' % (R(rs), h(uimm)))
    if op == 0x0F: return setr(rt, h(uimm << 16))
    if op == 0x20: return setr(rt, '(uint32_t)(int32_t)(int8_t)RD8(%s)' % ea(rs, imm))
    if op == 0x21: return setr(rt, '(uint32_t)(int32_t)(int16_t)RD16(%s)' % ea(rs, imm))
    if op == 0x22: return setr(rt, 'LWL(%s, %s)' % (R(rt), ea(rs, imm)))
    if op in (0x23, 0x30): return setr(rt, 'RD32(%s)' % ea(rs, imm))
    if op == 0x24: return setr(rt, 'RD8(%s)' % ea(rs, imm))
    if op == 0x25: return setr(rt, 'RD16(%s)' % ea(rs, imm))
    if op == 0x26: return setr(rt, 'LWR(%s, %s)' % (R(rt), ea(rs, imm)))
    if op == 0x28: return 'WR8(%s, %s);' % (ea(rs, imm), R(rt))
    if op == 0x29: return 'WR16(%s, %s);' % (ea(rs, imm), R(rt))
    if op == 0x2A: return 'SWL(%s, %s);' % (ea(rs, imm), R(rt))
    if op == 0x2B: return 'WR32(%s, %s);' % (ea(rs, imm), R(rt))
    if op == 0x2E: return 'SWR(%s, %s);' % (ea(rs, imm), R(rt))
    if op == 0x38: return 'WR32(%s, %s); %s' % (ea(rs, imm), R(rt), setr(rt, '1'))
    if op == 0x2F: return ''   # cache
    if op == 0x31: return 'c->f[%d].u = RD32(%s);' % (rt, ea(rs, imm))
    if op == 0x39: return 'WR32(%s, c->f[%d].u);' % (ea(rs, imm), rt)
    if op == 0x1F:
        f = w & 63
        if f == 0:   # ext
            size = rd + 1
            mask = (1 << size) - 1 if size < 32 else 0xFFFFFFFF
            return setr(rt, '(%s >> %d) & %s' % (R(rs), sa, h(mask)))
        if f == 4:   # ins
            msb, lsb = rd, sa
            size = msb - lsb + 1
            mask = (((1 << size) - 1) << lsb) & 0xFFFFFFFF
            return setr(rt, '(%s & %s) | ((%s << %d) & %s)' % (R(rt), h(~mask), R(rs), lsb, h(mask)))
        if f == 0x20:
            if sa == 0x02: return setr(rd, 'WSBH(%s)' % R(rt))
            if sa == 0x03: return setr(rd, 'WSBW(%s)' % R(rt))
            if sa == 0x10: return setr(rd, '(uint32_t)(int32_t)(int8_t)%s' % R(rt))
            if sa == 0x18: return setr(rd, '(uint32_t)(int32_t)(int16_t)%s' % R(rt))
            if sa == 0x14: return setr(rd, 'BITREV(%s)' % R(rt))
        return None
    if op == 0x11:
        fmt = rs
        ft, fs, fd = rt, rd, sa
        if fmt == 0: return setr(rt, 'c->f[%d].u' % fs)
        if fmt == 2: return setr(rt, 'rt_cfc1(c, %d)' % fs)
        if fmt == 4: return 'c->f[%d].u = %s;' % (fs, R(rt))
        if fmt == 6: return 'rt_ctc1(c, %d, %s);' % (fs, R(rt))
        f = w & 63
        F = lambda n: 'c->f[%d].f' % n
        if fmt == 0x10:
            if f == 0: return '%s = %s + %s;' % (F(fd), F(fs), F(ft))
            if f == 1: return '%s = %s - %s;' % (F(fd), F(fs), F(ft))
            if f == 2: return '%s = %s * %s;' % (F(fd), F(fs), F(ft))
            if f == 3: return '%s = %s / %s;' % (F(fd), F(fs), F(ft))
            if f == 4: return '%s = sqrtf(%s);' % (F(fd), F(fs))
            if f == 5: return '%s = fabsf(%s);' % (F(fd), F(fs))
            if f == 6: return 'c->f[%d].u = c->f[%d].u;' % (fd, fs)
            if f == 7: return '%s = -%s;' % (F(fd), F(fs))
            if f == 0xC: return 'c->f[%d].u = (uint32_t)F2I_ROUND(%s);' % (fd, F(fs))
            if f == 0xD: return 'c->f[%d].u = (uint32_t)F2I_TRUNC(%s);' % (fd, F(fs))
            if f == 0xE: return 'c->f[%d].u = (uint32_t)F2I_CEIL(%s);' % (fd, F(fs))
            if f == 0xF: return 'c->f[%d].u = (uint32_t)F2I_FLOOR(%s);' % (fd, F(fs))
            if f == 0x24: return 'c->f[%d].u = (uint32_t)rt_cvtws(c, %s);' % (fd, F(fs))
            if f >= 0x30: return 'c->fcc = FCMP(%s, %s, %d);' % (F(fs), F(ft), f & 15)
        if fmt == 0x14 and f == 0x20:
            return '%s = (float)(int32_t)c->f[%d].u;' % (F(fd), fs)
        return None
    if op in (0x12, 0x18, 0x19, 0x1B, 0x34, 0x37, 0x3C, 0x3F, 0x32, 0x35, 0x36, 0x3A, 0x3D, 0x3E):
        return 'vfpu_exec(c, %s, %s);' % (h(w), h(a))
    if op == 0x1C:
        return 'rt_unimpl(c, %s, %s);' % (h(w), h(a))
    return None


def branch_cond(w):
    op = w >> 26
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    if op in (4, 0x14): return '%s == %s' % (R(rs), R(rt))
    if op in (5, 0x15): return '%s != %s' % (R(rs), R(rt))
    if op in (6, 0x16): return '(int32_t)%s <= 0' % R(rs)
    if op in (7, 0x17): return '(int32_t)%s > 0' % R(rs)
    if op == 1:
        if rt in (0, 2, 0x10, 0x12): return '(int32_t)%s < 0' % R(rs)
        return '(int32_t)%s >= 0' % R(rs)
    if op == 0x11: return ('c->fcc' if rt & 1 else '!c->fcc')
    if op == 0x12:
        cc = (w >> 18) & 7
        return ('VFPU_CC(%d)' if rt & 1 else '!VFPU_CC(%d)') % cc
    raise ValueError(hex(w))


class Gen:
    def __init__(self, prog):
        self.p = prog
        self.e = prog.elf
        self.u = prog.elf.u32
        self.stub_fn = {}
        for a in prog.stubs:
            self.stub_fn[a] = fn(a)
        # words outside code pointing into text: candidate targets of unresolved jr
        self.dataptrs = set()
        lo = self.e.img_base
        for x in range(lo, lo + len(self.e.img) - 3, 4):
            if x in prog.code: continue
            t = self.u(x)
            if prog.in_text(t) and t in prog.code: self.dataptrs.add(t)
        self.dataptrs_sorted = sorted(self.dataptrs)
        self.unknown = 0

    def jump_to(self, t, body, cur):
        if t in body and (t == cur or t not in self.p.starts):
            return 'goto L_%08X;' % t
        if t in self.p.starts:
            return '{ %s(c); return; }' % fn(t)
        if t in self.stub_fn:
            return '{ %s(c); return; }' % self.stub_fn[t]
        self.unknown += 1
        return '{ rt_jump(c, %s); return; }' % h(t)

    def call(self, t):
        if t in self.p.starts: return '%s(c);' % fn(t)
        if t in self.stub_fn: return '%s(c);' % self.stub_fn[t]
        self.unknown += 1
        return 'rt_call(c, %s);' % h(t)

    def ins(self, a):
        w = self.u(a)
        s = xlate(w, a)
        if s is None:
            self.unknown += 1
            return 'rt_unimpl(c, %s, %s);' % (h(w), h(a))
        return s

    def function(self, s):
        p, u = self.p, self.u
        body = p.function_body(s)
        order = sorted(body)
        # emit from the entry point: code below the entry (shared tails reached by a
        # jump) goes after, so execution always starts at the function's own entry
        order = [a for a in order if a >= s] + [a for a in order if a < s]
        lo_addr, hi_addr = min(body), max(body)
        # in-function control targets
        targets = {s}
        dyn_cases = {}
        for a in order:
            w = u(a)
            k = classify(w, a)
            if not k: continue
            if k[0] in ('b', 'j') and k[1] in body: targets.add(k[1])
            if k[0] == 'jr' and k[1] != 31:
                if a in p.jtables:
                    targets.update(t for t in p.jtables[a][1] if t in body)
                else:
                    i = bisect.bisect_left(self.dataptrs_sorted, lo_addr)
                    j = bisect.bisect_right(self.dataptrs_sorted, hi_addr)
                    cs = [t for t in self.dataptrs_sorted[i:j] if t in body and t not in p.starts or t == s]
                    dyn_cases[a] = cs
                    targets.update(cs)
        out = []
        uses_ra = False
        consumed = set()
        for idx, a in enumerate(order):
            nxt = order[idx + 1] if idx + 1 < len(order) else None
            if a in consumed:
                if a in targets:
                    # someone branches into this delay slot
                    out.append(('L', a))
                    out.append(self.ins(a))
                    if a + 4 != nxt:
                        out.append(self.jump_to(a + 4, body, s))
                continue
            out.append(('L', a))
            w = u(a)
            k = classify(w, a)
            if not k:
                out.append(self.ins(a))
                if a + 4 != nxt:
                    out.append(self.jump_to(a + 4, body, s))
                continue
            consumed.add(a + 4)
            d = self.ins(a + 4)
            kind = k[0]
            fall = None
            if kind == 'b':
                t = k[1]
                if is_uncond_branch(w):
                    out.append('%s %s' % (d, self.jump_to(t, body, s)))
                else:
                    cond = branch_cond(w)
                    if k[2]:  # likely: delay only if taken
                        out.append('if (%s) { %s %s }' % (cond, d, self.jump_to(t, body, s)))
                    else:
                        out.append('{ int cnd = %s; %s if (cnd) %s }' % (cond, d, self.jump_to(t, body, s)))
                    fall = a + 8
            elif kind == 'bal':
                t = k[1]
                cond = branch_cond(w)
                if k[2]:
                    out.append('R(31) = %s; if (%s) { %s %s }' % (h(a + 8), cond, d, self.call(t)))
                else:
                    out.append('{ int cnd = %s; R(31) = %s; %s if (cnd) %s }' % (cond, h(a + 8), d, self.call(t)))
                fall = a + 8
            elif kind == 'j':
                out.append('%s %s' % (d, self.jump_to(k[1], body, s)))
            elif kind == 'jal':
                out.append('R(31) = %s; %s %s' % (h(a + 8), d, self.call(k[1])))
                fall = a + 8
            elif kind == 'jalr':
                rs, rd = (w >> 21) & 31, (w >> 11) & 31
                out.append('{ uint32_t tgt = %s; %s %s rt_call(c, tgt); }' % (R(rs), setr(rd, h(a + 8)), d))
                fall = a + 8
            elif kind == 'jr':
                rs = k[1]
                if rs == 31:
                    if not CHECK_RA: out.append('{ %s return; }' % d); continue
                    uses_ra = True
                    out.append('{ uint32_t tgt = R(31); %s if (tgt != ra_in) rt_bad_return(c, %s, tgt, ra_in); return; }' % (d, h(a)))
                else:
                    cases = p.jtables[a][1] if a in p.jtables else dyn_cases.get(a, [])
                    cs = ' '.join('case %s: goto L_%08X;' % (h(t), t) for t in sorted(set(cases)) if t in body)
                    out.append('{ uint32_t tgt = %s; %s switch (tgt) { %s default: rt_jump(c, tgt); return; } }' % (R(rs), d, cs))
            if fall is not None and fall != self.next_unconsumed(order, idx, targets):
                out.append(self.jump_to(fall, body, s))
        refs = set(int(m, 16) for x in out if not isinstance(x, tuple)
                   for m in re.findall(r'goto L_([0-9A-F]{8})', x))
        # labels reached by a backward edge (loop heads) get a preemption check
        label_pos = {x[1]: i for i, x in enumerate(out) if isinstance(x, tuple)}
        loop_heads = set()
        for i, x in enumerate(out):
            if isinstance(x, tuple): continue
            for m in re.findall(r'goto L_([0-9A-F]{8})', x):
                t = int(m, 16)
                if t in label_pos and label_pos[t] <= i: loop_heads.add(t)
        name = ('orig_' + fn(s)) if s in HOOKS else fn(s)    # hooked: runtime/hooks.c defines fn(s)
        lines = ['void %s(Ctx *c) {' % name, 'TRACE(%s);' % h(s)]
        out = [x.replace('return;', 'LEAVE;') if isinstance(x, str) else x for x in out]
        if uses_ra: lines.append('const uint32_t ra_in = R(31);')
        for x in out:
            if isinstance(x, tuple):
                if x[1] in refs:
                    lines.append('L_%08X:;' % x[1])
                    if x[1] in loop_heads: lines.append('PREEMPT_CHECK();')
            elif x: lines.append(x)
        lines.append('}')
        return lines, len(body)

    @staticmethod
    def next_unconsumed(order, idx, targets):
        # the address emitted right after the branch block: its delay slot is skipped,
        # unless it is a branch target (then it is emitted next and must be jumped over)
        j = idx + 1
        if j < len(order) and order[j] == order[idx] + 4 and order[j] not in targets:
            j += 1
        return order[j] if j < len(order) else None


# Functions replaced by hand-written versions in runtime/hooks.c (which may call the
# original, emitted as orig_f_XXXXXXXX): one hex address per line in hooks.txt.
HOOKS = set()
CHECK_RA = '--check' in sys.argv or '--no-locals' in sys.argv   # test that functions return where they should
LOCALS = '--no-locals' not in sys.argv    # registers as C locals (localize.py)

# Functions that touch VRAM (vram.txt, found by the PC build's check): their accesses stay
# checked, all others use the unchecked ...X accesses of cpu.h.
VRAM_FNS = set()
_REG = r'(?:r\d+|R\(\d+\))'
_ADDR = r'(?:\((%s) \+ (0x[0-9A-F]{8})\)|(%s|0x[0-9A-F]{8}))' % (_REG, _REG)
_ACC = re.compile(r'\b(RD32|RD16|RD8|RDF|WR32|WR16|WR8|WRF|SWL|SWR)\(' + _ADDR + r'(?=[,)])')
_ACCL = re.compile(r'\b(LWL|LWR)\((%s|0), ' % _REG + _ADDR + r'\)')
def fast_access(line):
    line = _ACC.sub(lambda m: '%sX(%s, %s' % (m[1], m[2] or m[4], m[3] or '0'), line)
    line = _ACCL.sub(lambda m: '%sX(%s, %s, %s)' % (m[1], m[2], m[3] or m[5], m[4] or '0'), line)
    if re.search(r'\b(RD32|RD16|RD8|RDF|WR32|WR16|WR8|WRF|SWL|SWR|LWL|LWR)\(', line): raise ValueError('access not converted: ' + line)
    return line

def main():
    src, outdir = sys.argv[1], sys.argv[2]
    here0 = os.path.dirname(os.path.abspath(__file__))
    for line in open(os.path.join(here0, 'hooks.txt')):
        line = line.split('#')[0].strip()
        if line: HOOKS.add(int(line, 16))
    for line in open(os.path.join(here0, 'vram.txt')):
        line = line.split('#')[0].strip()
        if line: VRAM_FNS.add(int(line, 16))
    os.makedirs(outdir, exist_ok=True)
    e = Elf(src)
    # instruction patches (patches.txt: "address new-word  # why"), applied before analysis
    img = bytearray(e.img)
    for line in open(os.path.join(here0, 'patches.txt')):
        line = line.split('#')[0].split()
        if not line: continue
        a, w = int(line[0], 16), int(line[1], 16)
        struct.pack_into('<I', img, a - e.img_base, w)
    e.img = bytes(img)
    p = Program(e)
    p.run()
    g = Gen(p)
    starts = sorted(p.starts)
    stubs = sorted(p.stubs)
    with open(os.path.join(outdir, 'funcs.h'), 'w') as f:
        f.write('/* generated by recomp.py */\n#pragma once\n#include "cpu.h"\n')
        hot = {int(l, 16) for l in open(os.path.join(here0, 'hot.txt')) if l.strip() and l[0] != '#'}
        at = lambda s: ' __attribute__((hot))' if s in hot else ''
        for s in starts: f.write('void %s(Ctx *c)%s;\n' % (fn(s), at(s)))
        for s in sorted(HOOKS): f.write('void orig_%s(Ctx *c)%s;\n' % (fn(s), at(s)))
        for s in stubs: f.write('void %s(Ctx *c);\n' % fn(s))
    files = [[] for _ in range(NFILES)]
    sizes = [0] * NFILES
    total = 0
    funcs = {s: g.function(s) for s in starts}
    if LOCALS:
        loc = Localizer({fn(s): l for s, (l, n) in funcs.items()}, {fn(s) for s in HOOKS}, '--check' in sys.argv, '--poison' in sys.argv)
        print('%d calls use a register the convention does not return' % len(loc.odd), loc.odd[:8])
        print('functions that change kept registers:', sum(1 for x in loc.f.values() if x.clob))
        funcs = {s: (loc.emit(fn(s)), n) for s, (l, n) in funcs.items()}
        print('register saves left out:', loc.dropped)
    for s in starts:
        if s not in VRAM_FNS and not any('vfpu_exec' in l for l in funcs[s][0]):
            funcs[s] = ([fast_access(l) for l in funcs[s][0]], funcs[s][1])
        code, n = '\n'.join(funcs[s][0]), funcs[s][1]
        i = min(range(NFILES), key=lambda k: sizes[k])
        files[i].append(code); sizes[i] += n; total += n
    for i, fl in enumerate(files):
        with open(os.path.join(outdir, 'code_%02d.c' % i), 'w') as f:
            f.write('/* generated by recomp.py */\n#include "funcs.h"\n\n')
            f.write('\n\n'.join(fl)); f.write('\n')
    with open(os.path.join(outdir, 'table.c'), 'w') as f:
        f.write('/* generated by recomp.py */\n#include "funcs.h"\n#include "runtime.h"\n\n')
        for i, s in enumerate(stubs):
            lib, nid = p.stubs[s]
            f.write('void %s(Ctx *c) { hle_call(c, %d); }\n' % (fn(s), i))
        f.write('\nconst HleImport hle_imports[] = {\n')
        for s in stubs:
            lib, nid = p.stubs[s]
            f.write('  { %s, %s, "%s" },\n' % (h(s), h(nid), lib))
        f.write('};\nconst int hle_import_count = %d;\n\n' % len(stubs))
        allf = sorted(starts + stubs)
        f.write('const FuncEntry func_table[] = {\n')
        for s in allf: f.write('  { %s, %s },\n' % (h(s), fn(s)))
        f.write('};\nconst int func_table_count = %d;\n' % len(allf))
        f.write('const uint32_t guest_entry = %s;\n' % h(e.entry))
    here = os.path.dirname(os.path.abspath(__file__))
    with open(os.path.join(outdir, 'nidnames.h'), 'w') as f:
        f.write('/* generated by recomp.py from nids.txt */\nstatic const NidName nid_names[] = {\n')
        for line in open(os.path.join(here, 'nids.txt')):
            if line.startswith('#') or not line.strip(): continue
            lib, nid, name = line.split()
            f.write('  { %s, "%s" },\n' % (nid, name))
        f.write('};\n')
    with open(os.path.join(outdir, 'info.txt'), 'w') as f:
        f.write('functions %d, instructions %d, jump tables %d, unresolved jr %d, unknown refs %d\n'
                % (len(starts), total, len(p.jtables), len(p.dyn_jr), g.unknown))
    print(open(os.path.join(outdir, 'info.txt')).read())

if __name__ == '__main__':
    main()
