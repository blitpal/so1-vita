/* Software render backend: rasterizes GE triangles and sprites into RGBA8888
   render targets kept at g_gpu_scale times the PSP resolution (2 -> 960x544).
   It is the reference for the GXM backend and a fallback on Vita. */
#include "runtime.h"
#include "gpu.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

int g_gpu_scale = 2;

typedef struct {
    uint32_t key; int used, ge_drawn, stride, psm;
    uint32_t *px;          /* TW*S x TH*S */
    uint16_t *z;           /* depth, same size */
} Target;
#define TW 512
#define TH 512
#define MAXT 16
static Target g_t[MAXT];

void rb_init(void) {
    const char *e = getenv("SO1_SCALE");
    if (e && atoi(e) >= 1 && atoi(e) <= GPU_SCALE_MAX) g_gpu_scale = atoi(e);
}

static uint32_t from_fb(const uint8_t *p, int psm) {
    if (psm == 3) { uint32_t v; memcpy(&v, p, 4); return v; }
    uint32_t v = (uint32_t)p[0] | (uint32_t)p[1] << 8, r, g, b, a;
    if (psm == 0) { r = (v & 31) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = (v >> 11) * 255 / 31; a = 255; }
    else if (psm == 1) { r = (v & 31) * 255 / 31; g = ((v >> 5) & 31) * 255 / 31; b = ((v >> 10) & 31) * 255 / 31; a = v >> 15 ? 255 : 0; }
    else { r = (v & 15) * 17; g = ((v >> 4) & 15) * 17; b = ((v >> 8) & 15) * 17; a = (v >> 12) * 17; }
    return r | g << 8 | b << 16 | a << 24;
}

static void import_vram(Target *t) {
    int S = g_gpu_scale, P = TW * S, bpp = t->psm == 3 ? 4 : 2;
    uint32_t base = t->key;
    for (int y = 0; y < 272; y++)
        for (int x = 0; x < 480; x++) {
            uint32_t a = base + (uint32_t)((y * t->stride + x) * bpp);
            uint32_t c = mem_valid(a) ? from_fb((const uint8_t *)MEMP(a), t->psm) : 0;
            for (int j = 0; j < S; j++) for (int i = 0; i < S; i++) t->px[(y * S + j) * P + x * S + i] = c;
        }
}

static Target *target(uint32_t key, int stride, int psm, int create) {
    for (int i = 0; i < MAXT; i++) if (g_t[i].used && g_t[i].key == key) {
        g_t[i].stride = stride; g_t[i].psm = psm; return &g_t[i];
    }
    if (!create) return NULL;
    for (int i = 0; i < MAXT; i++) if (!g_t[i].used) {
        Target *t = &g_t[i];
        int S = g_gpu_scale;
        t->used = 1; t->key = key; t->stride = stride; t->psm = psm; t->ge_drawn = 0;
        t->px = (uint32_t *)calloc((size_t)TW * S * TH * S, 4);
        t->z = (uint16_t *)calloc((size_t)TW * S * TH * S, 2);
        import_vram(t);
        LOG("GPU: new render target %08X stride %d psm %d\n", key, stride, psm);
        return t;
    }
    return NULL;
}

const uint32_t *rb_target_texture(uint32_t addr, int psm_tex, int *pitch, int *maxw, int *maxh) {
    if (psm_tex > 3) return NULL;
    int S = g_gpu_scale;
    for (int i = 0; i < MAXT; i++) {
        Target *t = &g_t[i];
        if (!t->used || !t->ge_drawn || addr < t->key) continue;
        uint32_t bpp = t->psm == 3 ? 4 : 2, off = addr - t->key;
        if (off >= (uint32_t)t->stride * 272 * bpp) continue;   /* past the screen is another picture's memory */
        uint32_t y = off / (t->stride * bpp), x = (off % (t->stride * bpp)) / bpp;
        *pitch = TW * S; *maxw = TW - (int)x; *maxh = TH - (int)y;
        return t->px + (size_t)y * S * TW * S + x * S;
    }
    return NULL;
}

/* the CPU wrote framebuffer alpha (the PSP stencil) in VRAM, e.g. a field depth map */
void rb_import_alpha(uint32_t key, int stride, int psm, const uint8_t *alpha) {
    if (psm != 3) return;
    { extern uint64_t g_perf[8]; g_perf[7]++; }
    Target *t = target(key, stride, psm, 1);
    if (!t) return;
    int S = g_gpu_scale, P = TW * S;
    for (int y = 0; y < 272; y++)
        for (int x = 0; x < 480; x++) {
            uint32_t a = alpha[y * 480 + x];
            for (int j = 0; j < S; j++) for (int i = 0; i < S; i++) {
                uint32_t *p = &t->px[(y * S + j) * P + x * S + i];
                *p = (*p & 0x00FFFFFFu) | a << 24;
            }
        }
}

/* pixels to show for a displayed framebuffer: what the GE drew there, or else
   VRAM as the CPU left it (re-imported every frame) */
void rb_display_post(void) {}
void rb_display_post_async(void) {}
int rb_frames_behind(void) { return 0; }
int rb_display_backlog(void) { return 0; }
void rb_draw_stats(void) {}

void rb_host_frame(uint32_t key) { for (int i = 0; i < MAXT; i++) if (g_t[i].used && g_t[i].key == key) g_t[i].ge_drawn = 0; }
const uint32_t *rb_display(uint32_t key, int stride, int psm, int *pitch) {
    Target *t = target(key, stride, psm, 1);
    if (!t) return NULL;
    if (!t->ge_drawn) import_vram(t);
    *pitch = TW * g_gpu_scale;
    return t->px;
}

/* ---- fragment pipeline ------------------------------------------------------------ */
static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static inline int wrap(int x, int n, int clamp) {
    if (clamp) return x < 0 ? 0 : x >= n ? n - 1 : x;
    x %= n; return x < 0 ? x + n : x;
}
static inline uint32_t texel(const GState *s, int o) { return s->tpal ? s->texels[((const uint8_t *)(s->texels + 256))[o]] : s->texels[o]; }
static inline uint32_t sample(const GState *s, float u, float v) {
    int K = s->tscale << s->thi, tw = s->tw * K, th = s->th * K, P = s->tpitch;
    u *= K; v *= K;
    if (!s->tlinear) {
        int x = wrap((int)floorf(u), tw, s->clamp_u), y = wrap((int)floorf(v), th, s->clamp_v);
        return texel(s, y * P + x);
    }
    u -= 0.5f; v -= 0.5f;
    int x0 = (int)floorf(u), y0 = (int)floorf(v);
    int fu = (int)((u - x0) * 256), fv = (int)((v - y0) * 256);
    int xa = wrap(x0, tw, s->clamp_u), xb = wrap(x0 + 1, tw, s->clamp_u);
    int ya = wrap(y0, th, s->clamp_v), yb = wrap(y0 + 1, th, s->clamp_v);
    uint32_t c00 = texel(s, ya * P + xa), c10 = texel(s, ya * P + xb);
    uint32_t c01 = texel(s, yb * P + xa), c11 = texel(s, yb * P + xb);
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        int a = (c00 >> sh) & 255, b = (c10 >> sh) & 255, c = (c01 >> sh) & 255, d = (c11 >> sh) & 255;
        int top = a * (256 - fu) + b * fu, bot = c * (256 - fu) + d * fu;
        out |= (uint32_t)((top * (256 - fv) + bot * fv) >> 16) << sh;
    }
    return out;
}

static inline int factor(int f, int other_c, int sa, int da, int fix_c, int ch_src_or_dst) {
    (void)ch_src_or_dst;
    switch (f) {
    case 0: return other_c;
    case 1: return 255 - other_c;
    case 2: return sa;
    case 3: return 255 - sa;
    case 4: return da;
    case 5: return 255 - da;
    case 6: return 2 * sa;
    case 7: return 255 - 2 * sa;
    case 8: return 2 * da;
    case 9: return 255 - 2 * da;
    default: return fix_c;
    }
}

/* the GE compares the reference against the stored value: LEQUAL passes if
   (ref & mask) <= (stencil & mask). The field maps rely on it: the game writes a
   depth map into framebuffer alpha with the CPU and each sprite's ref is its depth */
static inline int stencil_pass(const GState *s, int st) {
    int a = s->sref & s->smask, b = st & s->smask;
    switch (s->sfunc) {
    case 0: return 0; case 1: return 1;
    case 2: return a == b; case 3: return a != b;
    case 4: return a < b; case 5: return a <= b;
    case 6: return a > b; default: return a >= b;
    }
}
static inline int stencil_op(int op, int st, int ref) {
    switch (op) {
    case 1: return 0; case 2: return ref; case 3: return 255 - st;
    case 4: return st < 255 ? st + 1 : 255; case 5: return st > 0 ? st - 1 : 0;
    default: return st;
    }
}

static inline int zpass(int f, int z, int stored) {
    switch (f) {
    case 0: return 0; case 1: return 1;
    case 2: return z == stored; case 3: return z != stored;
    case 4: return z < stored; case 5: return z <= stored;
    case 6: return z > stored; default: return z >= stored;
    }
}
static inline void fragment(const GState *s, uint32_t *dst, uint16_t *zb, int z, float fog, uint32_t col, float u, float v) {
    if (s->clear) {
        uint32_t m = (s->clear_color ? 0x00FFFFFFu : 0) | (s->clear_alpha ? 0xFF000000u : 0);
        *dst = (*dst & ~m) | (col & m);
        if (s->clear_depth) *zb = (uint16_t)z;
        return;
    }
    int r = col & 255, g = (col >> 8) & 255, b = (col >> 16) & 255, a = col >> 24;
    if (s->tex) {
        uint32_t t = sample(s, u, v);
        int tr = t & 255, tg = (t >> 8) & 255, tb = (t >> 16) & 255, ta = t >> 24;
        switch (s->tfunc) {
        case 0: r = r * tr / 255; g = g * tg / 255; b = b * tb / 255; if (s->talpha) a = a * ta / 255; break;
        case 1: if (s->talpha) { r = (tr * ta + r * (255 - ta)) / 255; g = (tg * ta + g * (255 - ta)) / 255; b = (tb * ta + b * (255 - ta)) / 255; }
                else { r = tr; g = tg; b = tb; } break;
        case 2: {
            int er = s->tenv & 255, eg = (s->tenv >> 8) & 255, eb = (s->tenv >> 16) & 255;
            r = (r * (255 - tr) + er * tr) / 255; g = (g * (255 - tg) + eg * tg) / 255; b = (b * (255 - tb) + eb * tb) / 255;
            if (s->talpha) a = a * ta / 255; break;
        }
        case 3: r = tr; g = tg; b = tb; if (s->talpha) a = ta; break;
        default: r += tr; g += tg; b += tb; if (s->talpha) a = a * ta / 255; break;
        }
        if (s->tdouble) { r *= 2; g *= 2; b *= 2; }
        r = clamp255(r); g = clamp255(g); b = clamp255(b);
    }
    if (s->fog && fog < 1) {
        int k = (int)(fog * 256), fr = s->fog_color & 255, fg = (s->fog_color >> 8) & 255, fb = (s->fog_color >> 16) & 255;
        r = (r * k + fr * (256 - k)) >> 8; g = (g * k + fg * (256 - k)) >> 8; b = (b * k + fb * (256 - k)) >> 8;
    }
    if (s->ctest) {
        uint32_t c = (uint32_t)(r | g << 8 | b << 16);
        int eq = ((c ^ s->cref) & s->cmask) == 0;
        if (s->cfunc == 0 || (s->cfunc == 2 && !eq) || (s->cfunc == 3 && eq)) return;
    }
    if (s->atest) {
        int av = a & s->amask, ref = s->aref & s->amask, pass;
        switch (s->afunc) {
        case 0: pass = 0; break; case 1: pass = 1; break;
        case 2: pass = av == ref; break; case 3: pass = av != ref; break;
        case 4: pass = av < ref; break; case 5: pass = av <= ref; break;
        case 6: pass = av > ref; break; default: pass = av >= ref; break;
        }
        if (!pass) return;
    }
    uint32_t d = *dst;
    int out_a = (int)(d >> 24);
    if (s->stest) {
        int st = (int)(d >> 24);
        if (!stencil_pass(s, st)) {
            int na = stencil_op(s->sop_fail, st, s->sref);
            *dst = (d & 0x00FFFFFFu) | (uint32_t)na << 24;
            return;
        }
        if (s->ztest && !zpass(s->zfunc, z, *zb)) {
            int na = stencil_op(s->sop_zfail, st, s->sref);
            na = (na & ~(int)s->amask_write) | (st & (int)s->amask_write);
            *dst = (d & 0x00FFFFFFu) | (uint32_t)na << 24;
            return;
        }
        out_a = stencil_op(s->sop_zpass, st, s->sref);
    } else if (s->ztest && !zpass(s->zfunc, z, *zb)) return;
    /* with the stencil test off the GE leaves the stencil (alpha) alone */
    if (s->ztest && s->zwrite) *zb = (uint16_t)z;
    out_a = (out_a & ~(int)s->amask_write) | ((int)(d >> 24) & (int)s->amask_write);
    if (s->blend) {
        int dr = d & 255, dg = (d >> 8) & 255, db = (d >> 16) & 255, da = d >> 24;
        int sc[3] = { r, g, b }, dc[3] = { dr, dg, db }, o[3];
        for (int i = 0; i < 3; i++) {
            int fa = factor(s->bsrc, dc[i], a, da, (s->sfix >> (8 * i)) & 255, 0);
            int fb = factor(s->bdst, sc[i], a, da, (s->dfix >> (8 * i)) & 255, 1);
            if (fa < 0) fa = 0; if (fb < 0) fb = 0;
            int x = sc[i] * fa / 255, y = dc[i] * fb / 255;
            switch (s->bop) {
            case 0: o[i] = x + y; break;
            case 1: o[i] = x - y; break;
            case 2: o[i] = y - x; break;
            case 3: o[i] = sc[i] < dc[i] ? sc[i] : dc[i]; break;
            case 4: o[i] = sc[i] > dc[i] ? sc[i] : dc[i]; break;
            default: o[i] = abs(sc[i] - dc[i]); break;
            }
        }
        r = clamp255(o[0]); g = clamp255(o[1]); b = clamp255(o[2]);
    }
    uint32_t rgb = (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16;
    if (s->cmask_write) rgb = (rgb & ~s->cmask_write) | (d & s->cmask_write);
    *dst = (uint32_t)out_a << 24 | rgb;
}

/* ---- primitives ------------------------------------------------------------------- */
static void clip_rect(const GState *s, int *x0, int *y0, int *x1, int *y1) {
    int S = g_gpu_scale;
    int cx0 = s->sx1 * S, cy0 = s->sy1 * S, cx1 = (s->sx2 + 1) * S, cy1 = (s->sy2 + 1) * S;
    if (cx1 > TW * S) cx1 = TW * S;
    if (cy1 > TH * S) cy1 = TH * S;
    if (*x0 < cx0) *x0 = cx0;
    if (*y0 < cy0) *y0 = cy0;
    if (*x1 > cx1) *x1 = cx1;
    if (*y1 > cy1) *y1 = cy1;
}

void rb_sprites(const GState *s, const GVert *v, int n) {
    Target *t = target(s->fb_addr, s->fb_stride, s->fb_psm, 1);
    if (!t) return;
    t->ge_drawn = 1;
    int S = g_gpu_scale, P = TW * S;
    for (int i = 0; i + 1 < n; i += 2) {
        const GVert *a = &v[i], *b = &v[i + 1];
        float ax = a->x, bx = b->x, ay = a->y, by = b->y;
        if (ax == bx || ay == by) continue;
        float lx = ax < bx ? ax : bx, hx = ax < bx ? bx : ax, ly = ay < by ? ay : by, hy = ay < by ? by : ay;
        /* scaled pixel i covers centre (i+0.5)/S; inside if lx <= c < hx */
        int x0 = (int)ceilf(lx * S - 0.5f), x1 = (int)ceilf(hx * S - 0.5f);
        int y0 = (int)ceilf(ly * S - 0.5f), y1 = (int)ceilf(hy * S - 0.5f);
        clip_rect(s, &x0, &y0, &x1, &y1);
        float du = (b->u - a->u) / (bx - ax), dv = (b->v - a->v) / (by - ay);
        int z = (int)b->z;
        for (int y = y0; y < y1; y++) {
            float cy = (y + 0.5f) / S, vv = a->v + (cy - ay) * dv;
            uint32_t *row = t->px + (size_t)y * P;
            uint16_t *zr = t->z + (size_t)y * P;
            for (int x = x0; x < x1; x++) {
                float cx = (x + 0.5f) / S;
                fragment(s, row + x, zr + x, z, b->fog, b->c, a->u + (cx - ax) * du, vv);
            }
        }
    }
}

void rb_triangles(const GState *s, const GVert *v, int n) {
    Target *t = target(s->fb_addr, s->fb_stride, s->fb_psm, 1);
    if (!t) return;
    t->ge_drawn = 1;
    int S = g_gpu_scale, P = TW * S;
    for (int i = 0; i + 2 < n; i += 3) {
        const GVert *p0 = &v[i], *p1 = &v[i + 1], *p2 = &v[i + 2];
        float x0 = p0->x * S, y0 = p0->y * S, x1 = p1->x * S, y1 = p1->y * S, x2 = p2->x * S, y2 = p2->y * S;
        float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
        if (area == 0) continue;
        if (area < 0) {   /* make counter-clockwise in y-down space consistent */
            const GVert *tp = p1; p1 = p2; p2 = tp;
            float tx = x1; x1 = x2; x2 = tx; float ty = y1; y1 = y2; y2 = ty;
            area = -area;
        }
        int bx0 = (int)floorf(fminf(x0, fminf(x1, x2))), bx1 = (int)ceilf(fmaxf(x0, fmaxf(x1, x2)));
        int by0 = (int)floorf(fminf(y0, fminf(y1, y2))), by1 = (int)ceilf(fmaxf(y0, fmaxf(y1, y2)));
        clip_rect(s, &bx0, &by0, &bx1, &by1);
        float inv = 1.0f / area;
        /* edge functions; top-left rule via a tiny bias on non-top-left edges */
        float ex[3][3] = { { x1, y1, 0 }, { x2, y2, 0 }, { x0, y0, 0 } };
        float sx[3] = { x2, x0, x1 }, sy[3] = { y2, y0, y1 };
        float bias[3];
        for (int k = 0; k < 3; k++) {
            float dx = sx[k] - ex[k][0], dy = sy[k] - ex[k][1];
            int topleft = (dy < 0) || (dy == 0 && dx > 0);
            bias[k] = topleft ? 0 : -1e-4f;
        }
        /* z is linear on screen; texture coordinates, colour and fog are
           perspective-correct (weighted by 1/w) */
        float q0 = 1.0f / p0->w, q1 = 1.0f / p1->w, q2 = 1.0f / p2->w;
        for (int y = by0; y < by1; y++) {
            float py = y + 0.5f;
            uint32_t *row = t->px + (size_t)y * P;
            uint16_t *zr = t->z + (size_t)y * P;
            for (int x = bx0; x < bx1; x++) {
                float px = x + 0.5f;
                float w0 = (x2 - x1) * (py - y1) - (y2 - y1) * (px - x1);
                float w1 = (x0 - x2) * (py - y2) - (y0 - y2) * (px - x2);
                float w2 = (x1 - x0) * (py - y0) - (y1 - y0) * (px - x0);
                if (w0 + bias[0] < 0 || w1 + bias[1] < 0 || w2 + bias[2] < 0) continue;
                w0 *= inv; w1 *= inv; w2 *= inv;
                float zf = p0->z * w0 + p1->z * w1 + p2->z * w2;
                if (s->persp) {
                    float a0 = w0 * q0, a1 = w1 * q1, a2 = w2 * q2, k = 1.0f / (a0 + a1 + a2);
                    w0 = a0 * k; w1 = a1 * k; w2 = a2 * k;
                }
                float u = p0->u * w0 + p1->u * w1 + p2->u * w2;
                float vv = p0->v * w0 + p1->v * w1 + p2->v * w2;
                float fog = p0->fog * w0 + p1->fog * w1 + p2->fog * w2;
                uint32_t c = 0;
                for (int sh = 0; sh < 32; sh += 8) {
                    float f = ((p0->c >> sh) & 255) * w0 + ((p1->c >> sh) & 255) * w1 + ((p2->c >> sh) & 255) * w2;
                    c |= (uint32_t)clamp255((int)(f + 0.5f)) << sh;
                }
                int z = (int)(zf + 0.5f);
                fragment(s, row + x, zr + x, z < 0 ? 0 : z > 65535 ? 65535 : z, fog, c, u, vv);
            }
        }
    }
}

/* ---- homogeneous batches (see gpu.h): drawn at once ------------------------------- */
#define SBV 65536
static RbPos sb_pos[SBV]; static uint32_t sb_col[SBV]; static float sb_fog[SBV]; static uint16_t sb_idx[SBV * 3];
static GState sb_s;
int rb_batch(const GState *s, int nv, int ni, RbBatch *b) {
    if (nv > SBV || ni > SBV * 3) return 0;
    sb_s = *s;
    b->pos = sb_pos; b->col = sb_col; b->fog = sb_fog; b->idx = sb_idx; b->base = 0;
    b->us = b->vs = 1; b->uo = 0;
    return 1;
}
typedef struct { float x, y, w, u, v, c[4], f; } SB;
void rb_batch_done(int nv, int ni) {
    (void)nv;
    const GState *s = &sb_s;
    for (int t = 0; t + 2 < ni; t += 3) {
        SB in[3], o[4];
        int m = 0;
        for (int k = 0; k < 3; k++) {
            int i = sb_idx[t + k];
            in[k].x = sb_pos[i].x; in[k].y = sb_pos[i].y; in[k].w = sb_pos[i].w; in[k].u = sb_pos[i].u; in[k].v = sb_pos[i].v;
            for (int c = 0; c < 4; c++) in[k].c[c] = (float)((sb_col[i] >> (8 * c)) & 255);
            in[k].f = sb_fog[i];
        }
        for (int k = 0; k < 3; k++) {            /* near plane: depth <= 1, with w > 0 */
            const SB *a = &in[k], *b = &in[(k + 1) % 3];
            float da = a->w * (1 - s->zA) - s->zB, db = b->w * (1 - s->zA) - s->zB;
            if (da >= 0) o[m++] = *a;
            if ((da >= 0) != (db >= 0)) {
                float q = da / (da - db);
                for (int j = 0; j < (int)(sizeof(SB) / 4); j++) ((float *)&o[m])[j] = ((const float *)a)[j] + (((const float *)b)[j] - ((const float *)a)[j]) * q;
                m++;
            }
        }
        GVert g[4];
        for (int k = 0; k < m; k++) {
            float iw = 1.0f / o[k].w, z = (s->zA + s->zB * iw) * 65535;
            g[k].x = o[k].x * iw; g[k].y = o[k].y * iw; g[k].w = o[k].w; g[k].z = z < 0 ? 0 : z > 65535 ? 65535 : z;
            g[k].u = o[k].u; g[k].v = o[k].v; g[k].fog = o[k].f; g[k].c = 0;
            for (int c = 0; c < 4; c++) g[k].c |= (uint32_t)(o[k].c[c] + 0.5f) << (8 * c);
        }
        for (int k = 1; k + 1 < m; k++) { GVert q[3] = { g[0], g[k], g[k + 1] }; rb_triangles(s, q, 3); }
    }
}
int rb_tex_zorder(int w, int h) { (void)w; (void)h; return 0; }
int rb_tex_prepare(uint32_t *out, const uint32_t *px, int w, int h) { (void)out; (void)px; (void)w; (void)h; return 0; }
