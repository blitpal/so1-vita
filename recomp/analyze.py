"""Static analysis of the PSP executable (BOOT.BIN, plain ELF).

Finds code by recursive descent from the entry point, the module's exported
functions and function pointers, splits it into functions and resolves jump
tables. Used by recomp.py.
"""
import struct, collections

def sx16(v):
    return v - 0x10000 if v & 0x8000 else v

class Elf:
    def __init__(self, path):
        d = self.d = open(path, 'rb').read()
        (_, _, _, self.entry, phoff, shoff, _, _, phsz, phn, shsz, shn, shstr) = \
            struct.unpack_from('<HHIIIIIHHHHHH', d, 16)
        self.segs = []
        for i in range(phn):
            p = struct.unpack_from('<8I', d, phoff + i * phsz)
            if p[0] == 1:
                self.segs.append((p[2], p[1], p[4], p[5]))  # vaddr, off, filesz, memsz
        secs = [struct.unpack_from('<10I', d, shoff + i * shsz) for i in range(shn)]
        so = secs[shstr][4]
        self.sec = {}
        for s in secs:
            n = d[so + s[0]:d.index(b'\0', so + s[0])].decode()
            self.sec[n] = (s[3], s[5])  # addr, size
        va, off, fsz, msz = self.segs[0]
        self.img_base, self.img = va, d[off:off + fsz]
        self.img_end = va + msz

    def has(self, a):
        return self.img_base <= a < self.img_base + len(self.img) - 3

    def u32(self, a):
        return struct.unpack_from('<I', self.img, a - self.img_base)[0]

    def cstr(self, a):
        o = a - self.img_base
        return self.img[o:self.img.index(b'\0', o)].decode()


def imports(elf):
    """stub address -> (lib, nid)"""
    a, sz = elf.sec['.lib.stub']
    out = {}
    for i in range(sz // 20):
        o = a + i * 20
        name = elf.u32(o)
        nf = struct.unpack_from('<H', elf.img, o + 10 - elf.img_base)[0]
        nids, stubs = elf.u32(o + 12), elf.u32(o + 16)
        lib = elf.cstr(name)
        for k in range(nf):
            out[stubs + 8 * k] = (lib, elf.u32(nids + 4 * k))
    return out


# ---- instruction classification -------------------------------------------------
# kinds: 'b' conditional branch (+likely flag), 'j' jump, 'jal', 'jr', 'jalr', None
def classify(w, a):
    op = w >> 26
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    off = a + 4 + (sx16(w & 0xFFFF) << 2)
    if op == 0:
        f = w & 63
        if f == 8: return ('jr', rs)
        if f == 9: return ('jalr', rs)
        return None
    if op == 1:
        if rt in (0, 1): return ('b', off, False)
        if rt in (2, 3): return ('b', off, True)
        if rt in (0x10, 0x11): return ('bal', off, False)
        if rt in (0x12, 0x13): return ('bal', off, True)
        return None
    if op == 2: return ('j', ((a + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2))
    if op == 3: return ('jal', ((a + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2))
    if op in (4, 5, 6, 7): return ('b', off, False)
    if op in (0x14, 0x15, 0x16, 0x17): return ('b', off, True)
    if op == 0x11 and rs == 8: return ('b', off, bool(rt & 2))      # bc1f/t(l)
    if op == 0x12 and rs == 8: return ('b', off, bool(rt & 2))      # bvf/bvt(l)
    return None


def is_uncond_branch(w):
    """beq r,r / b (beq $0,$0) / bgez $0 are unconditional"""
    op = w >> 26
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    if op == 4 and rs == rt: return True
    if op == 1 and rt == 1 and rs == 0: return True
    return False


class Program:
    def __init__(self, elf):
        self.elf = elf
        self.stubs = imports(elf)
        ta, tsz = elf.sec['.text']
        self.text_lo, self.text_hi = ta, ta + tsz
        self.code = set()          # addresses decoded as instructions
        self.starts = set()        # function starts
        self.jtables = {}          # jr address -> (table addr, [targets])
        self.jt_words = set()      # addresses of jump-table entries (data)
        self.dyn_jr = set()        # jr rs that we could not resolve (tail call via pointer)
        self.notes = collections.Counter()
        self.jal_targets = set()
        self.islands = []          # code the linker placed inside .data: [(lo, hi)]
        self.ctor_roots = set()
        self.find_code_islands()

    def in_text(self, a):
        if a & 3: return False
        if self.text_lo <= a < self.text_hi: return True
        return any(lo <= a < hi for lo, hi in self.islands)

    def find_code_islands(self):
        # A constructor table: a run of >= 4 words in .data, each pointing to a
        # function prologue (addiu sp,sp,-N) that itself lies in .data below the table.
        e = self.elf
        if '.data' not in e.sec: return
        da, dsz = e.sec['.data']
        def prologue(t):
            if not (da <= t < da + dsz) or t & 3: return False
            w = e.u32(t)
            return (w & 0xFFFF0000) == 0x27BD0000 and (w & 0x8000)
        def below(t, a): return da <= t < a and a - t < 0x10000 and not (t & 3)
        a = da
        while a < da + dsz:
            b = a
            while b < da + dsz and below(e.u32(b), a): b += 4
            n = (b - a) // 4
            if n >= 4 and sum(prologue(e.u32(x)) for x in range(a, b, 4)) * 2 >= n:
                tg = [e.u32(x) for x in range(a, b, 4)]
                self.islands.append((min(tg), a))
                self.ctor_roots |= set(tg)
                a = b
            else:
                a += 4

    def is_callable(self, a):
        return self.in_text(a) or a in self.stubs

    # -- jump table recognition ---------------------------------------------------
    def find_jtable(self, a, reg):
        """constant-propagate the straight-line code before the jr at a"""
        u = self.elf.u32
        p = a - 4
        n = 0
        while n < 24 and p - 4 >= self.text_lo:
            k = classify(u(p - 8), p - 8) if p - 8 >= self.text_lo else None
            if k and (k[0] in ('j', 'jr') or (k[0] == 'b' and is_uncond_branch(u(p - 8)))):
                break   # p-4 is the delay slot of a jump: nothing falls through to p
            p -= 4
            n += 1
        val = {}      # reg -> ('c', const) | ('b', base) | ('t', table)
        bound = None
        for q in range(p, a, 4):
            w = u(q)
            op = w >> 26
            rs, rt, rd = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
            imm = sx16(w & 0xFFFF)
            dst, v = None, None
            if classify(w, q) and classify(w, q)[0] in ('jal', 'jalr', 'bal'):
                val.clear(); continue
            if op == 0x0F:
                dst, v = rt, ('c', (w & 0xFFFF) << 16)
            elif op == 0x09:
                dst = rt
                if val.get(rs, ('x',))[0] == 'c': v = ('c', (val[rs][1] + imm) & 0xFFFFFFFF)
            elif op == 0x0D:
                dst = rt
                if val.get(rs, ('x',))[0] == 'c': v = ('c', val[rs][1] | (w & 0xFFFF))
            elif op == 0x0B:
                dst = rt; bound = w & 0xFFFF
            elif op == 0 and (w & 63) == 0x21:
                dst = rd
                a1, a2 = val.get(rs, ('x',)), val.get(rt, ('x',))
                if a1[0] == 'c' and a2[0] != 'c': v = ('b', a1[1])
                elif a2[0] == 'c' and a1[0] != 'c': v = ('b', a2[1])
            elif op == 0x23:
                dst = rt
                b = val.get(rs, ('x',))
                if b[0] == 'b': v = ('t', (b[1] + imm) & 0xFFFFFFFF)
            elif op == 0:
                f = w & 63
                if f in (0, 2, 3, 4, 6, 7, 0x0A, 0x0B) or 0x20 <= f <= 0x2F: dst = rd
            elif op in (0x08, 0x0A, 0x0C, 0x0E, 0x20, 0x21, 0x24, 0x25, 0x1F):
                dst = rt
            elif op == 0x11 and ((w >> 21) & 31) in (0, 2):
                dst = rt
            if dst:
                if v: val[dst] = v
                else: val.pop(dst, None)
        t = val.get(reg)
        if not t or t[0] != 't' or not self.elf.has(t[1]):
            return None
        table = t[1]
        targets = []
        n = bound if bound else 1024
        for i in range(min(n, 1024)):
            x = u(table + 4 * i)
            if not self.in_text(x):
                if bound: return None
                break
            targets.append(x)
        if not targets:
            return None
        return table, targets

    # -- recursive descent --------------------------------------------------------
    def explore(self, roots):
        u = self.elf.u32
        work = list(roots)
        seen = set()
        while work:
            a = work.pop()
            while True:
                if a in seen or not self.in_text(a):
                    break
                seen.add(a)
                self.code.add(a)
                w = u(a)
                k = classify(w, a)
                if k is None:
                    a += 4
                    continue
                # delay slot
                self.code.add(a + 4)
                kind = k[0]
                if kind in ('b', 'bal'):
                    work.append(k[1])
                    if kind == 'bal':
                        self.starts.add(k[1])
                    if is_uncond_branch(w) and kind == 'b':
                        break
                    a += 8
                    continue
                if kind == 'j':
                    work.append(k[1])
                    break
                if kind == 'jal':
                    self.jal_targets.add(k[1])
                    if k[1] not in self.stubs:
                        self.starts.add(k[1])
                        work.append(k[1])
                    a += 8
                    continue
                if kind == 'jalr':
                    a += 8
                    continue
                if kind == 'jr':
                    if k[1] == 31:
                        break
                    jt = self.find_jtable(a, k[1])
                    if jt:
                        self.jtables[a] = jt
                        for i, t in enumerate(jt[1]):
                            self.jt_words.add(jt[0] + 4 * i)
                            work.append(t)
                    else:
                        self.dyn_jr.add(a)
                    break
        return seen

    def looks_like_func_start(self, t):
        u = self.elf.u32
        if t in self.starts: return True
        w = u(t)
        if (w & 0xFFFF0000) == 0x27BD0000 and (w & 0x8000):   # addiu sp,sp,-N
            return True
        # preceded by jr ra / j / b + delay slot, maybe followed by nop padding
        p = t - 8
        for _ in range(4):
            if p < self.text_lo: break
            w = u(p)
            if (w & 0xFC1FFFFF) == 0x00000008 or (w >> 26) == 2 or (is_uncond_branch(w) and (w >> 26) == 4):
                return True   # jr <any>, j, b
            if u(p + 4) != 0: break
            p -= 4
        return False

    def scan_pointers(self):
        """function pointers: words in data/rodata and lui+addiu pairs in code"""
        u = self.elf.u32
        found = set()
        # lui/addiu|ori pairs in decoded code (same register, within 8 instrs)
        his = {}
        for a in sorted(self.code):
            w = u(a)
            op = w >> 26
            rs, rt = (w >> 21) & 31, (w >> 16) & 31
            if op == 0x0F:
                his[rt] = (a, (w & 0xFFFF) << 16)
            elif op in (0x09, 0x0D) and rs in his and a - his[rs][0] <= 32:
                v = his[rs][1] + (sx16(w & 0xFFFF) if op == 0x09 else (w & 0xFFFF))
                v &= 0xFFFFFFFF
                if self.in_text(v) and (v not in self.code or self.looks_like_func_start(v)):
                    found.add(v)
        # words outside code
        lo = self.elf.img_base
        hi = lo + len(self.elf.img)
        for a in range(lo, hi, 4):
            if a in self.code or a in self.jt_words: continue
            t = u(a)
            if self.in_text(t) and self.looks_like_func_start(t):
                found.add(t)
        return found

    def run(self):
        e = self.elf
        roots = {e.entry} | self.ctor_roots
        a, sz = e.sec['.rodata.sceResident']
        for p in range(a, a + sz, 4):
            if self.in_text(e.u32(p)): roots.add(e.u32(p))
        self.starts |= roots
        self.explore(roots)
        strong = set(self.starts)   # entry, exports, jal/bal targets
        for it in range(10):
            ptrs = self.scan_pointers() - self.starts
            ptrs = {p for p in ptrs if p not in self.code or self.looks_like_func_start(p)}
            if not ptrs: break
            self.starts |= ptrs
            self.explore(ptrs)
            strong |= {t for t in self.starts if t not in ptrs and t not in strong and self.is_called(t)}
        self.starts = {s for s in self.starts if s not in self.stubs}
        self.prune_weak(strong)
        # code that nothing visibly points to (addresses built at run time): every
        # undecoded stretch of .text that begins like a function becomes one. Added
        # after pruning, so they never displace a start found the usual way.
        for it in range(10):
            orphans = self.orphan_starts()
            if not orphans: break
            self.starts |= orphans
            self.explore(orphans)
        self.notes['orphan starts'] = len(self.orphans_all)

    def orphan_like_start(self, t):
        """a stack-frame setup, or the first word after a jr ra + delay slot (+ nops)"""
        u = self.elf.u32
        w = u(t)
        if (w & 0xFFFF0000) == 0x27BD0000 and (w & 0x8000): return True
        p = t - 8
        while p >= self.text_lo and u(p + 4) == 0 and u(p) == 0: p -= 4
        return p >= self.text_lo and u(p) == 0x03E00008

    orphans_all = ()
    def orphan_starts(self):
        u = self.elf.u32
        found = set()
        a = self.text_lo
        while a < self.text_hi:
            if a in self.code or not u(a):
                a += 4; continue
            b = a
            while b < self.text_hi and b not in self.code: b += 4
            if sum(1 for x in range(a, b, 4) if u(x)) >= 3 and self.orphan_like_start(a):
                found.add(a)
            a = b
        self.orphans_all = set(self.orphans_all) | found
        return found

    def is_called(self, t):
        return t in self.jal_targets

    def prune_weak(self, strong):
        """drop pointer-derived starts that the previous function reaches internally"""
        kept = []
        removed = 0
        for t in sorted(self.starts):
            if t in strong or not kept:
                kept.append(t); continue
            prev = kept[-1]
            self.starts.discard(t)
            if t in self.function_body(prev):
                removed += 1
            else:
                self.starts.add(t)
                kept.append(t)
        self.notes['pruned weak starts'] = removed

    # -- split into functions -------------------------------------------------------
    def function_body(self, s):
        """addresses reachable from s without entering another function start"""
        u = self.elf.u32
        body = set()
        visited = set()
        work = [s]
        while work:
            a = work.pop()
            while True:
                if a in visited: break
                if a != s and a in self.starts: break
                if not self.in_text(a): break
                visited.add(a)
                body.add(a)
                w = u(a)
                k = classify(w, a)
                if k is None:
                    a += 4; continue
                body.add(a + 4)
                kind = k[0]
                if kind in ('b', 'bal'):
                    if kind == 'b': work.append(k[1])
                    if kind == 'b' and is_uncond_branch(w): break
                    a += 8; continue
                if kind == 'j':
                    work.append(k[1]); break
                if kind in ('jal', 'jalr'):
                    a += 8; continue
                if kind == 'jr':
                    if a in self.jtables:
                        work.extend(self.jtables[a][1])
                    break
        return body
