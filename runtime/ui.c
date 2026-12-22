/* Interface art at twice the size: Camp menu icons, window frames, button and cursor pictures, taken
   from Second Evolution's (data/uiart.bin, made by tools/make_ui_art.py). The game keeps them in
   256x256 textures of 4 bits a pixel, draws those with several palettes, and puts other things into
   the same memory. So they are known by their content, in squares of 8x8 pixels: a square that is
   exactly as in the sheet becomes the larger drawing, any other is only doubled. The result stays
   palette indices: every palette and fade of the game applies to it, and it is as big (256 KB) as the
   game's own texture was in 32 bits.
   Pictures that fill a texture of their own (the arrow of the dialogue box, the button prompts, the
   Private Action sign, the battle's icons and signs, the hand of the main screen) are known whole, by palette and pixels, and bring their own colours. */
#include "runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXS 8
#define MAXPIC 64
#define FEW 12                               /* fewer squares than this are chance, not a sheet */
static struct { int rows; uint8_t *small, *big, *used; } g_s[MAXS];     /* rows of 32 squares: 4 bytes x 8 lines; 128 bytes in Z order */
static int g_ns, g_np;
static struct { uint32_t w, h; uint8_t *d; } g_pic[MAXPIC];     /* w, h: of the game's; its 16 colours and pixels, then 256 colours and w*2 x h*2 indices */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
int rb_tex_zorder(int w, int h);             /* 1: the renderer wants textures of this size in Z order (y in the lowest bit) */

static void init(void) {
    const char *e = getenv("SO1_PORTRAITS");
    if (e && !atoi(e)) return;               /* the game's own art */
    char fn[512], m[4]; uint32_t n = 0, np = 0;
#ifdef __vita__
    snprintf(fn, sizeof fn, "app0:uiart.bin");
#else
    snprintf(fn, sizeof fn, "%s/uiart.bin", host_data_dir());
#endif
    FILE *f = fopen(fn, "rb");
    if (!f) { LOG("ui: no %s, showing the game's own\n", fn); return; }
    setvbuf(f, NULL, _IONBF, 0);
    int ok = fread(m, 1, 4, f) == 4 && !memcmp(m, "SOU1", 4) && fread(&n, 4, 1, f) == 1 && n && n <= MAXS && fread(&np, 4, 1, f) == 1 && np <= MAXPIC;
    for (uint32_t i = 0; ok && i < n; i++) {
        uint32_t rows = 0;
        ok = fread(&rows, 4, 1, f) == 1 && rows && rows <= 32;
        if (!ok) break;
        const size_t sq = rows * 32, sz = sq * (32 + 128 + 1);
        uint8_t *d = (uint8_t *)malloc(sz);
        ok = d && fread(d, 1, sq * 160, f) == sq * 160;
        if (!ok) { free(d); break; }
        g_s[i].rows = (int)rows; g_s[i].small = d; g_s[i].big = d + sq * 32; g_s[i].used = d + sq * 160;
        for (size_t k = 0; k < sq; k++) { uint8_t any = 0; for (int b = 0; b < 32; b++) any |= d[k * 32 + b]; g_s[i].used[k] = any != 0; }
    }
    for (uint32_t i = 0; ok && i < np; i++) {
        uint32_t wh[2] = { 0, 0 };
        ok = fread(wh, 4, 2, f) == 2 && wh[0] >= 8 && wh[0] <= 256 && wh[1] >= 8 && wh[1] <= 256;
        if (!ok) break;
        const size_t sz = 64 + wh[0] * wh[1] / 2 + 1024 + wh[0] * wh[1] * 4;
        uint8_t *d = (uint8_t *)malloc(sz);
        ok = d && fread(d, 1, sz, f) == sz;
        if (!ok) { free(d); break; }
        g_pic[i].w = wh[0]; g_pic[i].h = wh[1]; g_pic[i].d = d;
    }
    fclose(f);
    if (!ok) { LOG("ui: %s is damaged, showing the game's own\n", fn); return; }
    g_ns = (int)n; g_np = (int)np;
    LOG("ui: %d sheets and %d pictures of larger art\n", g_ns, g_np);
}

static inline unsigned spread8(unsigned v) { v = (v | v << 8) & 0x00FF00FF; v = (v | v << 4) & 0x0F0F0F0F; v = (v | v << 2) & 0x33333333; return (v | v << 1) & 0x55555555; }
static inline unsigned spread(unsigned v) { v = (v | v << 4) & 0x0F0F; v = (v | v << 2) & 0x3333; return (v | v << 1) & 0x5555; }

static uint32_t *picture(const uint8_t *src, const uint32_t *pal, uint32_t w, uint32_t h, uint32_t pitch) {
    const size_t n = w * h / 2;
    int other = -1;
    for (int i = 0; i < g_np; i++) {
        const uint8_t *d = g_pic[i].d;
        if (g_pic[i].w != w || g_pic[i].h != h ) continue;
        uint32_t y = 0;
        while (y < h && !memcmp(src + y * pitch, d + 64 + y * (w / 2), w / 2)) y++;
        if (y < h) continue;
        if (memcmp(pal, d, 64)) { other = i; continue; }     /* the same drawing may be there in other colours too */
        uint32_t *r = (uint32_t *)malloc(1024 + n * 8);
        if (!r) return NULL;
        d += 64 + n;
        memcpy(r, d, 1024); d += 1024;
        uint8_t *o = (uint8_t *)(r + 256);
        if (!rb_tex_zorder((int)w * 2, (int)h * 2)) memcpy(o, d, n * 8);
        else {                               /* squares of the shorter side, one after the other */
            const unsigned W = w * 2, m = 2 * (w < h ? w : h), sq = m * m;
            for (unsigned y = 0; y < 2 * h; y++) for (unsigned x = 0; x < W; x++)
                o[(w > h ? x / m : y / m) * sq + (spread8(y % m) | spread8(x % m) << 1)] = d[y * W + x];
        }
        { static int l; if (l++ < 60) LOG("ui: larger picture %d\n", i); }
        return r;
    }
    if (other >= 0) { static int l; if (l++ < 20) LOG("ui: picture %d with another palette, left as it is\n", other); }
    return NULL;
}

/* src: w x h pixels of 4 bits, not swizzled, rows pitch bytes apart. If larger art is in it: 256 colours (pal: the 16 of the game) and
   an index for each of w*2 x h*2 pixels, in the order the renderer wants, to be freed by the caller; else NULL (GE thread) */
uint32_t *ui_texture(const uint8_t *src, const uint32_t *pal, int w, int h, int pitch) {
    pthread_once(&g_once, init);
    if (!g_ns) return NULL;
    if (w != 256 || h != 256) return picture(src, pal, (uint32_t)w, (uint32_t)h, (uint32_t)pitch);
    if (pitch != 128) return NULL;
    static uint8_t from[1024];               /* sheet + 1 of each square, 0: none */
    int n = 0;
    memset(from, 0, sizeof from);
    for (int s = 0; s < g_ns; s++) for (int k = 0; k < g_s[s].rows * 32; k++) {
        if (from[k] || !g_s[s].used[k]) continue;
        const uint8_t *p = src + (k >> 5) * 1024 + (k & 31) * 4, *q = g_s[s].small + k * 32;
        int y = 0;
        while (y < 8 && !memcmp(p + y * 128, q + y * 4, 4)) y++;
        if (y == 8) { from[k] = (uint8_t)(s + 1); n++; }
    }
    if (n < FEW) return NULL;
    uint32_t *r = (uint32_t *)malloc(1024 + 512 * 512);
    if (!r) return NULL;
    memcpy(r, pal, 64); memset(r + 16, 0, 1024 - 64);
    uint8_t *px = (uint8_t *)(r + 256);
    const int z = rb_tex_zorder(512, 512);
    for (int k = 0; k < 1024; k++) {
        const int tx = k & 31, ty = k >> 5;
        uint8_t t[256];                      /* 16x16 in Z order */
        if (from[k]) {
            const uint8_t *q = g_s[from[k] - 1].big + k * 128;
            for (int i = 0; i < 128; i++) { t[2 * i] = q[i] & 15; t[2 * i + 1] = q[i] >> 4; }
        } else {
            const uint8_t *p = src + ty * 1024 + tx * 4;
            for (unsigned i = 0; i < 64; i++) {
                const unsigned y = (i & 1) | (i >> 1 & 2) | (i >> 2 & 4), x = (i >> 1 & 1) | (i >> 2 & 2) | (i >> 3 & 4);
                memset(t + i * 4, p[y * 128 + (x >> 1)] >> (x & 1) * 4 & 15, 4);
            }
        }
        if (z) memcpy(px + (spread((unsigned)ty) | spread((unsigned)tx) << 1) * 256, t, 256);
        else for (unsigned i = 0; i < 256; i++) {
            const unsigned y = (i & 1) | (i >> 1 & 2) | (i >> 2 & 4) | (i >> 3 & 8), x = (i >> 1 & 1) | (i >> 2 & 2) | (i >> 3 & 4) | (i >> 4 & 8);
            px[((unsigned)ty * 16 + y) * 512 + (unsigned)tx * 16 + x] = t[i];
        }
    }
    { static int l; if (l++ < 60) LOG("ui: larger art in %d squares of a texture\n", n); }
    return r;
}
