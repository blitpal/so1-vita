/* VFPU interpreter, as always-inline code. The game uses ~450 VFPU instructions;
   the recompiled code calls vfpu_exec(c, word, addr) with a constant word, so with
   this header included the compiler folds each call's decode, register mapping and
   buffers down to the few float operations it performs. vfpu.c keeps an out-of-line
   copy. Register layout and semantics follow PPSSPP's interpreter
   (Core/MIPS/MIPSIntVFPU.cpp). */
#pragma once
#include <math.h>
#include <string.h>
void fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));


enum { V_S = 0, V_P = 1, V_T = 2, V_Q = 3 };

static inline __attribute__((always_inline)) int vsize(uint32_t w) { return (int)(((w >> 7) & 1) | (((w >> 15) & 1) << 1)); }
static inline __attribute__((always_inline)) int vn(int sz) { return sz + 1; }

static inline __attribute__((always_inline)) void vregs(int *regs, int sz, int reg) {
    int mtx = (reg >> 2) & 7, col = reg & 3, row = 0, len = 1, tr = (reg >> 5) & 1;
    switch (sz) {
    case V_S: tr = 0; row = (reg >> 5) & 3; len = 1; break;
    case V_P: row = (reg >> 5) & 2; len = 2; break;
    case V_T: row = (reg >> 6) & 1; len = 3; break;
    case V_Q: row = (reg >> 5) & 2; len = 4; break;
    }
    for (int i = 0; i < len; i++) {
        int idx = mtx * 4;
        if (tr) idx += ((row + i) & 3) + col * 32;
        else idx += col + ((row + i) & 3) * 32;
        regs[i] = idx;
    }
}

static inline __attribute__((always_inline)) void mregs(int *regs, int sz, int reg) {
    int mtx = (reg >> 2) & 7, col = reg & 3, row = 0, side = 4, tr = (reg >> 5) & 1;
    switch (sz) {
    case V_P: row = (reg >> 5) & 2; side = 2; break;
    case V_T: row = (reg >> 6) & 1; side = 3; break;
    case V_Q: row = (reg >> 5) & 2; side = 4; break;
    default: side = 1; break;
    }
    for (int i = 0; i < side; i++)
        for (int j = 0; j < side; j++) {
            int idx = mtx * 4;
            if (tr) idx += ((row + i) & 3) + ((col + j) & 3) * 32;
            else idx += ((col + j) & 3) + ((row + i) & 3) * 32;
            regs[j * 4 + i] = idx;
        }
}

static inline __attribute__((always_inline)) void rd_vec(Ctx *c, float *d, int sz, int reg) {
    int r[4]; vregs(r, sz, reg);
    for (int i = 0; i < vn(sz); i++) d[i] = c->v[r[i]];
}
static inline __attribute__((always_inline)) void wr_vec_raw(Ctx *c, const float *d, int sz, int reg) {
    int r[4]; vregs(r, sz, reg);
    for (int i = 0; i < vn(sz); i++) c->v[r[i]] = d[i];
}
static inline __attribute__((always_inline)) void rd_mtx(Ctx *c, float *d, int sz, int reg) {
    int r[16]; mregs(r, sz, reg);
    int n = vn(sz);
    for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) d[j * 4 + i] = c->v[r[j * 4 + i]];
}
static inline __attribute__((always_inline)) void wr_mtx(Ctx *c, const float *d, int sz, int reg) {
    int r[16]; mregs(r, sz, reg);
    int n = vn(sz);
    uint32_t pd = c->vc[2];
    for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) {
        if (((pd >> (8 + j)) & 1) && j < 4) continue; /* write mask applies per column lane */
        c->v[r[j * 4 + i]] = d[j * 4 + i];
    }
}

static const float pfx_const[8] = { 0.0f, 1.0f, 2.0f, 0.5f, 3.0f, 1.0f / 3.0f, 0.25f, 1.0f / 6.0f };

static inline __attribute__((always_inline)) void apply_pfx_st(float *v, int n, uint32_t pfx) {
    if (pfx == 0xE4) return;
    float o[4] = { v[0], v[1], v[2], v[3] };
    for (int i = 0; i < n; i++) {
        int sw = (pfx >> (i * 2)) & 3, ab = (pfx >> (8 + i)) & 1, cn = (pfx >> (12 + i)) & 1, ng = (pfx >> (16 + i)) & 1;
        float x;
        if (cn) x = pfx_const[sw + (ab << 2)];
        else { x = o[sw]; if (ab) x = fabsf(x); }
        if (ng) x = -x;
        v[i] = x;
    }
}

static inline __attribute__((always_inline)) void rd_s(Ctx *c, float *d, int sz, int reg) { d[1] = d[2] = d[3] = 0; rd_vec(c, d, sz, reg); apply_pfx_st(d, vn(sz), c->vc[0]); }
static inline __attribute__((always_inline)) void rd_t(Ctx *c, float *d, int sz, int reg) { d[1] = d[2] = d[3] = 0; rd_vec(c, d, sz, reg); apply_pfx_st(d, vn(sz), c->vc[1]); }

static inline __attribute__((always_inline)) void wr_d(Ctx *c, float *d, int sz, int reg) {
    uint32_t pd = c->vc[2];
    int r[4]; vregs(r, sz, reg);
    for (int i = 0; i < vn(sz); i++) {
        int sat = (pd >> (i * 2)) & 3, mask = (pd >> (8 + i)) & 1;
        float x = d[i];
        if (sat == 1) x = x != x ? x : (x < 0 ? 0 : (x > 1 ? 1 : x));
        else if (sat == 3) x = x != x ? x : (x < -1 ? -1 : (x > 1 ? 1 : x));
        if (!mask) c->v[r[i]] = x;
    }
}
static inline __attribute__((always_inline)) void wr_d_int(Ctx *c, const uint32_t *d, int sz, int reg) {
    uint32_t pd = c->vc[2];
    int r[4]; vregs(r, sz, reg);
    for (int i = 0; i < vn(sz); i++) if (!((pd >> (8 + i)) & 1)) memcpy(&c->v[r[i]], &d[i], 4);
}

static inline __attribute__((always_inline)) void pfx_reset(Ctx *c) { c->vc[0] = 0xE4; c->vc[1] = 0xE4; c->vc[2] = 0; }

#define VFPU_VD (w & 127)
#define VFPU_VS ((w >> 8) & 127)
#define VFPU_VT ((w >> 16) & 127)

static inline __attribute__((always_inline)) float qsin(float x) { return (float)sin((double)x * M_PI / 2.0); }
static inline __attribute__((always_inline)) float qcos(float x) { return (float)cos((double)x * M_PI / 2.0); }

static __attribute__((noinline, cold, unused)) void vfpu_bad(uint32_t w, uint32_t at) { fatal("unimplemented VFPU op %08X at 0x%08X\n", w, at); }

static inline __attribute__((always_inline)) uint32_t f2i(float f, int mode, int scale) {
    double d = ldexp((double)f, scale);
    if (d != d) return 0x7FFFFFFF;
    switch (mode) {
    case 0: d = rint(d); break;
    case 1: d = trunc(d); break;
    case 2: d = ceil(d); break;
    default: d = floor(d); break;
    }
    if (d >= 2147483647.0) return 0x7FFFFFFF;
    if (d <= -2147483648.0) return 0x80000000u;
    return (uint32_t)(int32_t)d;
}

static inline __attribute__((always_inline)) int vcmp_one(int cond, float s, float t) {
    switch (cond) {
    case 0: return 0;
    case 1: return s == t;
    case 2: return s < t;
    case 3: return s <= t;
    case 4: return 1;
    case 5: return s != t;
    case 6: return s >= t;
    case 7: return s > t;
    case 8: return s == 0.0f;
    case 9: return s != s;
    case 10: return isinf(s);
    case 11: return s != s || isinf(s);
    case 12: return s != 0.0f;
    case 13: return !(s != s);
    case 14: return !isinf(s);
    default: return !(s != s || isinf(s));
    }
}

static const float cst_table[32] = {
    0.0f, 3.402823466e38f, 1.41421356f, 0.70710678f, 1.12837917f, 0.63661977f, 0.31830989f, 0.78539816f,
    1.57079633f, 3.14159265f, 2.71828183f, 1.44269504f, 0.43429448f, 0.69314718f, 2.30258509f, 6.28318531f,
    0.52359878f, 0.30103000f, 3.32192809f, 0.86602540f,
};

static inline __attribute__((always_inline)) void vfpu_op(Ctx *c, uint32_t w, uint32_t at) {
    uint32_t op = w >> 26;
    int sz = vsize(w), n = vn(sz);
    float s[16] = { 0 }, t[16] = { 0 }, d[16] = { 0 };
    int i, j, k;

    switch (op) {
    case 0x32: case 0x3A: { /* lv.s / sv.s */
        int reg = ((w >> 16) & 31) | ((w & 3) << 5);
        uint32_t a = R((w >> 21) & 31) + (uint32_t)(int32_t)(int16_t)(w & 0xFFFC);
        int r[4]; vregs(r, V_S, reg);
        if (op == 0x32) { uint32_t x = RD32(a); memcpy(&c->v[r[0]], &x, 4); }
        else { uint32_t x; memcpy(&x, &c->v[r[0]], 4); WR32(a, x); }
        return;
    }
    case 0x36: case 0x3E: { /* lv.q / sv.q */
        int reg = ((w >> 16) & 31) | ((w & 1) << 5);
        uint32_t a = R((w >> 21) & 31) + (uint32_t)(int32_t)(int16_t)(w & 0xFFFC);
        int r[4]; vregs(r, V_Q, reg);
        for (i = 0; i < 4; i++) {
            if (op == 0x36) { uint32_t x = RD32(a + 4 * i); memcpy(&c->v[r[i]], &x, 4); }
            else { uint32_t x; memcpy(&x, &c->v[r[i]], 4); WR32(a + 4 * i, x); }
        }
        return;
    }
    case 0x35: case 0x3D: { /* lvl.q/lvr.q, svl.q/svr.q */
        int reg = ((w >> 16) & 31) | ((w & 1) << 5);
        uint32_t a = R((w >> 21) & 31) + (uint32_t)(int32_t)(int16_t)(w & 0xFFFC);
        int r[4]; vregs(r, V_Q, reg);
        int off = (a >> 2) & 3;
        int right = (w >> 1) & 1;
        if (!right) { /* lvl/svl: words from aligned base up to a, into the top lanes */
            for (i = 0; i <= off; i++) {
                uint32_t ea = (a & ~15u) + 4 * i;
                int lane = 3 - off + i;
                if (op == 0x35) { uint32_t x = RD32(ea); memcpy(&c->v[r[lane]], &x, 4); }
                else { uint32_t x; memcpy(&x, &c->v[r[lane]], 4); WR32(ea, x); }
            }
        } else {
            for (i = off; i < 4; i++) {
                uint32_t ea = (a & ~15u) + 4 * i;
                int lane = i - off;
                if (op == 0x35) { uint32_t x = RD32(ea); memcpy(&c->v[r[lane]], &x, 4); }
                else { uint32_t x; memcpy(&x, &c->v[r[lane]], 4); WR32(ea, x); }
            }
        }
        return;
    }
    case 0x12: { /* COP2 moves */
        int rs = (w >> 21) & 31, rt = (w >> 16) & 31;
        int imm = w & 0xFF;
        if (rs == 3) {
            if (imm < 128) { int r[4]; vregs(r, V_S, imm); uint32_t x; memcpy(&x, &c->v[r[0]], 4); if (rt) R(rt) = x; }
            else if (imm - 128 < 16) { if (rt) R(rt) = c->vc[imm - 128]; }
            return;
        }
        if (rs == 7) {
            if (imm < 128) { int r[4]; vregs(r, V_S, imm); uint32_t x = R(rt); memcpy(&c->v[r[0]], &x, 4); }
            else if (imm - 128 < 16) c->vc[imm - 128] = R(rt);
            return;
        }
        vfpu_bad(w, at);
        return;
    }
    case 0x37: { /* prefixes, viim, vfim */
        int g = (w >> 24) & 3;
        if (g < 3) { c->vc[g] = w & 0xFFFFF; return; }
        int rt = (w >> 16) & 127;
        if (!((w >> 23) & 1)) d[0] = (float)(int16_t)(w & 0xFFFF);
        else { /* vfim: half float */
            uint32_t hf = w & 0xFFFF, sgn = hf >> 15, ex = (hf >> 10) & 31, man = hf & 0x3FF;
            float f;
            if (ex == 0) f = ldexpf((float)man, -24);
            else if (ex == 31) f = man ? NAN : INFINITY;
            else f = ldexpf((float)(man | 0x400), (int)ex - 25);
            d[0] = sgn ? -f : f;
        }
        wr_d(c, d, V_S, rt);
        pfx_reset(c);
        return;
    }
    case 0x3F: /* vnop / vsync / vflush */
        return;
    case 0x18: { /* vadd vsub vsbn vdiv */
        int sub = (w >> 23) & 7;
        rd_s(c, s, sz, VFPU_VS); rd_t(c, t, sz, VFPU_VT);
        for (i = 0; i < n; i++) {
            switch (sub) {
            case 0: d[i] = s[i] + t[i]; break;
            case 1: d[i] = s[i] - t[i]; break;
            case 2: { uint32_t ti; memcpy(&ti, &t[i], 4); d[i] = ldexpf(s[i], (int32_t)ti); break; }
            case 7: d[i] = s[i] / t[i]; break;
            default: vfpu_bad(w, at);
            }
        }
        wr_d(c, d, sz, VFPU_VD);
        break;
    }
    case 0x19: { /* vmul vdot vscl vhdp vcrs vdet */
        int sub = (w >> 23) & 7;
        rd_s(c, s, sz, VFPU_VS); rd_t(c, t, sz, VFPU_VT);
        switch (sub) {
        case 0: for (i = 0; i < n; i++) d[i] = s[i] * t[i]; wr_d(c, d, sz, VFPU_VD); break;
        case 1: { float sum = 0; for (i = 0; i < n; i++) sum += s[i] * t[i]; d[0] = sum; wr_d(c, d, V_S, VFPU_VD); break; }
        case 2: { float sc = t[0]; for (i = 0; i < n; i++) d[i] = s[i] * sc; wr_d(c, d, sz, VFPU_VD); break; }
        case 4: { float sum = 0; for (i = 0; i < n - 1; i++) sum += s[i] * t[i]; sum += t[n - 1]; d[0] = sum; wr_d(c, d, V_S, VFPU_VD); break; }
        case 5: d[0] = s[1] * t[2]; d[1] = s[2] * t[0]; d[2] = s[0] * t[1]; wr_d(c, d, V_T, VFPU_VD); break;
        case 6: d[0] = s[0] * t[1] - s[1] * t[0]; wr_d(c, d, V_S, VFPU_VD); break;
        default: vfpu_bad(w, at);
        }
        break;
    }
    case 0x1B: { /* vcmp vmin vmax vscmp vsge vslt */
        int sub = (w >> 23) & 7;
        rd_s(c, s, sz, VFPU_VS); rd_t(c, t, sz, VFPU_VT);
        if (sub == 0) {
            int cond = w & 15, any = 0, all = 1;
            uint32_t cc = c->vc[3] & ~0x3Fu;
            for (i = 0; i < n; i++) {
                int b = vcmp_one(cond, s[i], t[i]);
                cc |= (uint32_t)b << i;
                any |= b; all &= b;
            }
            cc |= (uint32_t)any << 4 | (uint32_t)all << 5;
            c->vc[3] = cc;
            pfx_reset(c);
            return;
        }
        for (i = 0; i < n; i++) {
            switch (sub) {
            case 2: d[i] = s[i] < t[i] ? s[i] : t[i]; break;
            case 3: d[i] = s[i] > t[i] ? s[i] : t[i]; break;
            case 5: d[i] = s[i] < t[i] ? -1.0f : (s[i] > t[i] ? 1.0f : 0.0f); break;
            case 6: d[i] = s[i] >= t[i] ? 1.0f : 0.0f; break;
            case 7: d[i] = s[i] < t[i] ? 1.0f : 0.0f; break;
            default: vfpu_bad(w, at);
            }
        }
        wr_d(c, d, sz, VFPU_VD);
        break;
    }
    case 0x34: {
        int g = (w >> 21) & 31, sub = (w >> 16) & 31;
        if (g == 0) {
            rd_s(c, s, sz, VFPU_VS);
            for (i = 0; i < n; i++) {
                float x = s[i];
                switch (sub) {
                case 0x00: d[i] = x; break;
                case 0x01: d[i] = fabsf(x); break;
                case 0x02: d[i] = -x; break;
                case 0x03: d[i] = (i == (int)(VFPU_VD & 3) % (n == 2 ? 2 : 4)) ? 1.0f : 0.0f; break;
                case 0x04: d[i] = x != x ? x : (x < 0 ? 0 : (x > 1 ? 1 : x)); break;
                case 0x05: d[i] = x != x ? x : (x < -1 ? -1 : (x > 1 ? 1 : x)); break;
                case 0x06: d[i] = 0.0f; break;
                case 0x07: d[i] = 1.0f; break;
                case 0x10: d[i] = 1.0f / x; break;
                case 0x11: d[i] = 1.0f / sqrtf(x); break;
                case 0x12: d[i] = qsin(x); break;
                case 0x13: d[i] = qcos(x); break;
                case 0x14: d[i] = exp2f(x); break;
                case 0x15: d[i] = log2f(x); break;
                case 0x16: d[i] = sqrtf(fabsf(x)); break;
                case 0x17: d[i] = (float)(asin((double)x) * 2.0 / M_PI); break;
                case 0x18: d[i] = -1.0f / x; break;
                case 0x1A: d[i] = -qsin(x); break;
                case 0x1C: d[i] = 1.0f / exp2f(x); break;
                default: vfpu_bad(w, at);
                }
            }
            if (sub == 0x03 && n == 2) { d[0] = (VFPU_VD & 1) == 0; d[1] = (VFPU_VD & 1) == 1; }
            wr_d(c, d, sz, VFPU_VD);
            break;
        }
        if (g == 1) {
            if (sub >= 0x1C) { /* vi2uc vi2c vi2us vi2s */
                uint32_t si[4]; int r[4];
                vregs(r, sz, VFPU_VS);
                for (i = 0; i < n; i++) memcpy(&si[i], &c->v[r[i]], 4);
                uint32_t o[4] = { 0 };
                if (sub == 0x1C || sub == 0x1D) {
                    uint32_t v = 0;
                    for (i = 0; i < 4; i++) {
                        int32_t x = (int32_t)si[i];
                        uint32_t b = sub == 0x1C ? (x < 0 ? 0 : (uint32_t)x >> 23) : ((uint32_t)x >> 24);
                        v |= (b & 0xFF) << (8 * i);
                    }
                    o[0] = v;
                    wr_d_int(c, o, V_S, VFPU_VD);
                } else {
                    for (i = 0; i < n / 2; i++) {
                        int32_t a = (int32_t)si[2 * i], b = (int32_t)si[2 * i + 1];
                        uint32_t lo = sub == 0x1E ? (a < 0 ? 0 : (uint32_t)a >> 15) : ((uint32_t)a >> 16);
                        uint32_t hi = sub == 0x1E ? (b < 0 ? 0 : (uint32_t)b >> 15) : ((uint32_t)b >> 16);
                        o[i] = (lo & 0xFFFF) | (hi << 16);
                    }
                    wr_d_int(c, o, sz == V_Q ? V_P : V_S, VFPU_VD);
                }
                break;
            }
            vfpu_bad(w, at);
        }
        if (g == 2) {
            rd_s(c, s, sz, VFPU_VS);
            switch (sub) {
            case 0x04: for (i = 0; i < n; i++) d[i] = 1.0f - s[i]; wr_d(c, d, sz, VFPU_VD); break;
            case 0x06: { float sum = 0; for (i = 0; i < n; i++) sum += s[i]; d[0] = sum; wr_d(c, d, V_S, VFPU_VD); break; }
            case 0x07: { float sum = 0; for (i = 0; i < n; i++) sum += s[i]; d[0] = sum / n; wr_d(c, d, V_S, VFPU_VD); break; }
            case 0x0A: for (i = 0; i < n; i++) d[i] = s[i] > 0 ? 1.0f : (s[i] < 0 ? -1.0f : 0.0f); wr_d(c, d, sz, VFPU_VD); break;
            default: vfpu_bad(w, at);
            }
            break;
        }
        if (g == 3) { /* vcst */
            for (i = 0; i < n; i++) d[i] = cst_table[sub];
            wr_d(c, d, sz, VFPU_VD);
            break;
        }
        if (g >= 0x10 && g <= 0x13) { /* vf2in/iz/iu/id */
            uint32_t o[4];
            rd_s(c, s, sz, VFPU_VS);
            for (i = 0; i < n; i++) o[i] = f2i(s[i], g - 0x10, sub);
            wr_d_int(c, o, sz, VFPU_VD);
            break;
        }
        if (g == 0x14) { /* vi2f */
            int r[4]; vregs(r, sz, VFPU_VS);
            for (i = 0; i < n; i++) { int32_t x; memcpy(&x, &c->v[r[i]], 4); d[i] = ldexpf((float)x, -sub); }
            wr_d(c, d, sz, VFPU_VD);
            break;
        }
        if (g == 0x15) { /* vcmovt / vcmovf */
            int tf = (w >> 19) & 1, imm3 = (w >> 16) & 7;
            rd_s(c, s, sz, VFPU_VS);
            rd_vec(c, d, sz, VFPU_VD);
            uint32_t cc = c->vc[3];
            if (imm3 < 6) {
                if (((cc >> imm3) & 1) == (uint32_t)!tf) for (i = 0; i < n; i++) d[i] = s[i];
            } else if (imm3 == 6) {
                for (i = 0; i < n; i++) if (((cc >> i) & 1) == (uint32_t)!tf) d[i] = s[i];
            }
            wr_d(c, d, sz, VFPU_VD);
            break;
        }
        vfpu_bad(w, at);
        break;
    }
    case 0x3C: {
        int sub = (w >> 23) & 7;
        switch (sub) {
        case 0: /* vmmul */
            rd_mtx(c, s, sz, VFPU_VS); rd_mtx(c, t, sz, VFPU_VT);
            for (i = 0; i < n; i++) for (j = 0; j < n; j++) {
                float sum = 0;
                for (k = 0; k < n; k++) sum += s[j * 4 + k] * t[i * 4 + k];
                d[i * 4 + j] = sum;
            }
            wr_mtx(c, d, sz, VFPU_VD);
            break;
        case 1: case 2: case 3: { /* vtfm / vhtfm */
            int ins = sub, m = n;
            int homog = 0;
            if (m == ins) { m++; homog = 1; }
            rd_mtx(c, s, m - 1, VFPU_VS);
            rd_vec(c, t, m - 1 - homog, VFPU_VT);
            apply_pfx_st(t, m - homog, c->vc[1]);
            if (homog) t[m - 1] = 1.0f;
            for (i = 0; i < m; i++) { float sum = 0; for (k = 0; k < m; k++) sum += s[i * 4 + k] * t[k]; d[i] = sum; }
            wr_d(c, d, m - 1, VFPU_VD);
            break;
        }
        case 4: { /* vmscl */
            rd_mtx(c, s, sz, VFPU_VS);
            rd_t(c, t, V_S, VFPU_VT);
            for (i = 0; i < 16; i++) d[i] = s[i] * t[0];
            wr_mtx(c, d, sz, VFPU_VD);
            break;
        }
        case 5: /* vcrsp.t / vqmul.q */
            rd_s(c, s, sz, VFPU_VS); rd_t(c, t, sz, VFPU_VT);
            if (sz == V_T) {
                d[0] = s[1] * t[2] - s[2] * t[1];
                d[1] = s[2] * t[0] - s[0] * t[2];
                d[2] = s[0] * t[1] - s[1] * t[0];
            } else {
                d[0] = s[0] * t[3] + s[1] * t[2] - s[2] * t[1] + s[3] * t[0];
                d[1] = -s[0] * t[2] + s[1] * t[3] + s[2] * t[0] + s[3] * t[1];
                d[2] = s[0] * t[1] - s[1] * t[0] + s[2] * t[3] + s[3] * t[2];
                d[3] = -s[0] * t[0] - s[1] * t[1] - s[2] * t[2] + s[3] * t[3];
            }
            wr_d(c, d, sz, VFPU_VD);
            break;
        case 7:
            if ((w >> 21) & 1) { /* vrot */
                int imm = (w >> 16) & 31;
                rd_s(c, s, V_S, VFPU_VS);
                float sn = qsin(s[0]), cs = qcos(s[0]);
                if (imm & 0x10) sn = -sn;
                int si = (imm >> 2) & 3, ci = imm & 3;
                if (si == ci) for (i = 0; i < 4; i++) d[i] = sn;
                else for (i = 0; i < 4; i++) d[i] = 0;
                d[si] = sn; d[ci] = cs;
                wr_d(c, d, sz, VFPU_VD);
                break;
            }
            switch ((w >> 16) & 15) {
            case 0: rd_mtx(c, s, sz, VFPU_VS); wr_mtx(c, s, sz, VFPU_VD); break;
            case 3: for (i = 0; i < 16; i++) d[i] = (i / 4 == i % 4) ? 1.0f : 0.0f; wr_mtx(c, d, sz, VFPU_VD); break;
            case 6: wr_mtx(c, d, sz, VFPU_VD); break;
            case 7: for (i = 0; i < 16; i++) d[i] = 1.0f; wr_mtx(c, d, sz, VFPU_VD); break;
            default: vfpu_bad(w, at);
            }
            break;
        default: vfpu_bad(w, at);
        }
        break;
    }
    default:
        vfpu_bad(w, at);
    }
    pfx_reset(c);
}

#undef VFPU_VD
#undef VFPU_VS
#undef VFPU_VT
