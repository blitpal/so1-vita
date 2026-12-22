/* Larger portraits (dialogue, Status screen, name entry), title logo, words of the main screen and item pictures. The game's have a palette, stored thousands
   of times over in so1pack.bin, so that file stays as it is: when one is used as a texture it is known
   by its md5, and a picture twice its size from portraits.bin is drawn (made by tools/make_portraits.py).
   The game's own is never drawn, only if that file is missing or damaged.
   A thread of its own reads and unpacks them, before they are needed:
   - dialogue: a scene's portraits are all unpacked by the game when the scene loads, long before the
     first line (portrait_soon)
   - menus: each is a file of its own; the game's read of it ends when the larger one is there as well
     (portrait_read, portrait_wait)
   - items: the game unpacks the one picture of the item the cursor is on (portrait_item)
   One that comes late all the same is left out of the frame until it is there. */
#include "runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#include <malloc.h>
static unsigned heap_kb(void) { return (unsigned)mallinfo().uordblks >> 10; }
#else
static unsigned heap_kb(void) { return 0; }
#endif

#define MAXP 768
static struct { uint8_t md5[16]; uint32_t off, size; uint16_t w, h; uint32_t sector, quick; } g_dir[MAXP];   /* w, h: of the game's texture */
#define NPX(i) ((size_t)g_dir[i].w * g_dir[i].h * 4)
static int g_n;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static FILE *g_f;
static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
enum { P_NONE, P_SOON, P_WANTED, P_LOADING, P_READY, P_FAILED };
/* order: the place among the scene's portraits, scene: which scene. held: the renderer has it */
static struct { uint8_t state, pre; int held; uint32_t scene, order; uint32_t *px; } g_p[MAXP];
static uint32_t g_scene, g_order;
static uint64_t g_soon_t;
#define AHEAD (16u << 20)                    /* bytes of unpacked pictures waiting to be shown: 16 portraits */
/* copies of what the game unpacked, to be recognised by the loader */
typedef struct Seen { struct Seen *next; uint32_t scene; int clen, side; uint8_t d[]; } Seen;     /* palette, side x side pixels */
#define ITEMS 16                             /* item pictures waiting to be shown, 64 KB each */
static uint32_t g_items;
static Seen *g_seen, **g_seen_end = &g_seen;
int rb_tex_prepare(uint32_t *out, const uint32_t *px, int w, int h);

/* ---- md5 (RFC 1321) ---- */
static void md5_block(uint32_t *h, const uint8_t *p) {
    static const uint8_t rot[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
    uint32_t w[16], a = h[0], b = h[1], c = h[2], d = h[3];
    memcpy(w, p, 64);
    for (int i = 0; i < 64; i++) {
        uint32_t f; int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (b | ~d); g = (7 * i) & 15; }
        const int r = rot[(i >> 4) * 4 + (i & 3)];
        f += a + K[i] + w[g];
        a = d; d = c; c = b; b += f << r | f >> (32 - r);
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
}
/* lengths that are multiples of 64, as here */
static void md5(const uint8_t *a, size_t na, const uint8_t *b, size_t nb, uint8_t *out) {
    uint32_t h[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
    for (size_t i = 0; i < na; i += 64) md5_block(h, a + i);
    for (size_t i = 0; i < nb; i += 64) md5_block(h, b + i);
    uint8_t end[64] = { 0x80 };
    const uint64_t bits = (uint64_t)(na + nb) * 8;
    memcpy(end + 56, &bits, 8);
    md5_block(h, end);
    memcpy(out, h, 16);
}

/* QOI chunks, without header and end mark; 0 if the data does not come out even */
static int unpack(const uint8_t *s, size_t n, uint32_t *out, int npx) {
    const uint8_t *e = s + n;
    uint32_t seen[64] = { 0 };
    uint32_t r = 0, g = 0, b = 0, a = 255;
    for (int i = 0; i < npx;) {
        if (s >= e) return 0;
        const uint32_t op = *s++;
        int run = 1;
        if (op == 0xFE || op == 0xFF) {
            if (e - s < 3 + (op & 1)) return 0;
            r = *s++; g = *s++; b = *s++;
            if (op == 0xFF) a = *s++;
        } else if (op < 0x40) { const uint32_t v = seen[op]; r = v & 255; g = v >> 8 & 255; b = v >> 16 & 255; a = v >> 24; }
        else if (op < 0x80) { r = (r + (op >> 4 & 3) - 2) & 255; g = (g + (op >> 2 & 3) - 2) & 255; b = (b + (op & 3) - 2) & 255; }
        else if (op < 0xC0) {
            if (s >= e) return 0;
            const uint32_t q = *s++, dg = (op & 63) - 32;
            r = (r + dg + (q >> 4) - 8) & 255; g = (g + dg) & 255; b = (b + dg + (q & 15) - 8) & 255;
        } else run = (int)(op & 63) + 1;
        const uint32_t v = r | g << 8 | b << 16 | a << 24;
        seen[(r * 3 + g * 5 + b * 7 + a * 11) & 63] = v;
        if (run > npx - i) return 0;
        while (run--) out[i++] = v;
    }
    return 1;
}

/* bytes of w x h pixels: clen 0 is no palette and 32 bits each, 64 a palette of 16 colours and 4 bits each */
static size_t npix(size_t clen, int w, int h) { const size_t n = (size_t)w * (size_t)h; return !clen ? n * 4 : clen == 64 ? n / 2 : n; }
static int find(const uint8_t *clut, size_t clen, const uint8_t *px, int w, int h) {
    uint8_t d[16];
    md5(clut, clen, px, npix(clen, w, h), d);
    for (int i = 0; i < g_n; i++) if (g_dir[i].w == w && g_dir[i].h == h && !memcmp(g_dir[i].md5, d, 16)) return i;
    return -1;
}

static void drop(int id) { free(g_p[id].px); g_p[id].px = NULL; g_p[id].state = P_NONE; }
/* make room for `need` bytes more: pictures of earlier scenes go first, then the ones needed last.
   ahead: only the former (what is loaded ahead does not push out what is needed sooner) */
static int make_room(size_t need, int ahead) {
    for (;;) {
        size_t kept = 0; int old = -1;
        for (int i = 0; i < g_n; i++) if (g_p[i].state == P_READY) {
            kept += NPX(i) * 4;
            if (old < 0 || (g_p[i].scene != g_p[old].scene ? (int32_t)(g_p[i].scene - g_p[old].scene) < 0 : g_p[i].order > g_p[old].order)) old = i;
        }
        if (kept + need <= AHEAD || old < 0) return 1;
        if (ahead && g_p[old].scene == g_scene) return 0;
        drop(old);
    }
}

/* items belong to no scene (0), so they are the first to go for a portrait; a newer one has a lower order */
static void room_for_item(void) {
    int n = 0, old = -1;
    for (int i = 0; i < g_n; i++) if (g_p[i].state == P_READY && g_dir[i].w == 64) { n++; if (old < 0 || g_p[i].order > g_p[old].order) old = i; }
    if (n >= ITEMS) drop(old);
}

static void *loader(void *arg) {
    (void)arg;
#ifdef __vita__
    sceKernelChangeThreadPriority(0, 0x10000100 + 16);       /* below the game: only idle time */
#endif
    pthread_mutex_lock(&g_m);
    for (;;) {
        int id = -1;
        for (int i = 0; i < g_n; i++) if (g_p[i].state == P_WANTED) { id = i; break; }
        if (id < 0 && g_seen) {                  /* which one did the game unpack? */
            Seen *q = g_seen;
            if (!(g_seen = q->next)) g_seen_end = &g_seen;
            pthread_mutex_unlock(&g_m);
            const int k = find(q->d, (size_t)q->clen, q->d + q->clen, q->side, q->side);
            pthread_mutex_lock(&g_m);
            if (q->side == 64) {
                if (k >= 0 && !g_p[k].held) {
                    if (g_p[k].state == P_NONE) { room_for_item(); g_p[k].state = P_WANTED; }
                    g_p[k].scene = 0; g_p[k].order = ~g_items++;
                }
            } else if (k >= 0 && q->scene == g_scene) {
                if (g_p[k].state == P_NONE && !g_p[k].held) g_p[k].state = P_SOON;
                if (g_p[k].scene != g_scene || g_p[k].state == P_SOON) { g_p[k].scene = g_scene; g_p[k].order = ++g_order; }
            }
            free(q);
            continue;
        }
        const int ahead = id < 0;
        if (ahead) for (int i = 0; i < g_n; i++) if (g_p[i].state == P_SOON && (id < 0 || g_p[i].order < g_p[id].order)) id = i;
        if (id < 0 || !make_room(NPX(id) * 4, ahead)) { pthread_cond_wait(&g_cv, &g_m); continue; }
        g_p[id].state = P_LOADING;
        pthread_mutex_unlock(&g_m);
        const uint64_t t0 = host_time_us();
        uint64_t t1 = t0;
        uint32_t *px = (uint32_t *)malloc(NPX(id) * 4);
        uint8_t *d = (uint8_t *)malloc(g_dir[id].size);
        int ok = px && d && !fseek(g_f, (long)g_dir[id].off, SEEK_SET) && fread(d, 1, g_dir[id].size, g_f) == g_dir[id].size, pre = 0;
        if (ok) { t1 = host_time_us(); ok = unpack(d, g_dir[id].size, px, (int)NPX(id)); }
#ifndef __vita__
        {   /* tests: SO1_PORTRAITTEST=ms makes each take that long, -1 makes them fail */
            const char *e = getenv("SO1_PORTRAITTEST");
            if (e && atoi(e) < 0) ok = 0; else if (e) host_sleep_us((uint64_t)atoi(e) * 1000);
        }
#endif
        free(d);
        const uint64_t t2 = host_time_us();
        if (ok) {                                /* in the order the GPU wants, so that drawing only copies it */
            uint32_t *o = (uint32_t *)malloc(NPX(id) * 4);
            if (o) pre = rb_tex_prepare(o, px, g_dir[id].w * 2, g_dir[id].h * 2);
            if (pre) { free(px); px = o; } else free(o);
        }
        if (!ok) { free(px); px = NULL; }
        LOG("portrait %d: %s%s in %u us (read %u, unpack %u), %dx%d, heap %u KB\n", id, ok ? "loaded" : "NOT loaded", ahead ? " ahead" : "", (unsigned)(host_time_us() - t0),
            (unsigned)(t1 - t0), (unsigned)(t2 - t1), g_dir[id].w * 2, g_dir[id].h * 2, heap_kb());
        pthread_mutex_lock(&g_m);
        g_p[id].px = px; g_p[id].pre = (uint8_t)pre; g_p[id].state = ok ? P_READY : P_FAILED;
    }
    return NULL;
}

static void init(void) {
    const char *e = getenv("SO1_PORTRAITS");
    if (e && !atoi(e)) return;               /* SO1_PORTRAITS=0: the game's own */
    char fn[512]; uint32_t n = 0; char m[4];
#ifdef __vita__
    snprintf(fn, sizeof fn, "app0:portraits.bin");           /* part of the vpk */
#else
    snprintf(fn, sizeof fn, "%s/portraits.bin", host_data_dir());
#endif
    g_f = fopen(fn, "rb");
    if (!g_f) { LOG("portraits: no %s, showing the game's own\n", fn); return; }
    setvbuf(g_f, NULL, _IONBF, 0);           /* each read in one piece: VitaSDK's stdio would go 1 KB at a time */
    if (fread(m, 1, 4, g_f) != 4 || memcmp(m, "SOP4", 4) || fread(&n, 4, 1, g_f) != 1 || n > MAXP || fread(g_dir, sizeof g_dir[0], n, g_f) != n) { LOG("portraits: %s is damaged\n", fn); return; }
    for (uint32_t i = 0; i < n; i++) if (!g_dir[i].w || g_dir[i].w > 512 || !g_dir[i].h || g_dir[i].h > 512 || g_dir[i].size > NPX(i) * 5) { LOG("portraits: %s is damaged\n", fn); return; }
    g_n = (int)n;
    pthread_t th;
    if (pthread_create(&th, NULL, loader, NULL)) { g_n = 0; return; }
    pthread_detach(th);
    LOG("portraits: %u larger ones\n", n);
}

static unsigned g_chk_n, g_chk_us, g_chk_skip;
static int on(void) { pthread_once(&g_once, init); return g_n > 0; }

/* which portrait a w x h texture with this palette (clen bytes, see npix) is, or -1 (GE thread) */
int portrait_find(const uint8_t *clut, int clen, const uint8_t *px, int w, int h) {
    int any = 0;
    if (!on()) return -1;
    for (int i = 0; i < g_n && !any; i++) any = g_dir[i].w == w && g_dir[i].h == h;
    if (!any) return -1;
    if (w * h < 65536) { /* maps and battles have many textures of this size: most are ruled out by a few pixels */
        const size_t n = npix((size_t)clen, w, h), from = n >= 4096 ? 2048 : n / 2;
        uint32_t q = 2166136261u;
        for (size_t i = from; i < from + 64; i++) q = (q ^ px[i]) * 16777619u;
        any = 0;
        for (int i = 0; i < g_n && !any; i++) any = g_dir[i].quick == q && g_dir[i].w == w;
        if (!any) { g_chk_skip++; return -1; }
    }
    const uint64_t t0 = host_time_us();
    const int id = find(clut, (size_t)clen, px, w, h);
    const unsigned us = (unsigned)(host_time_us() - t0);
    if (w * h < 65536) { g_chk_n++; g_chk_us += us; }  /* every 64x64 texture comes here, items are only a few of them */
    if (w > 64 || id >= 0) { static int n; if (n++ < 400) LOG("portrait %d: %dx%d checked in %u us\n", id, w, h, us); }
    return id;
}
/* with the statistics every few seconds */
void portrait_stats(void) {
    if (g_chk_n || g_chk_skip) LOG("  small textures: %u ruled out, %u checked for being an item in %u us\n", g_chk_skip, g_chk_n, g_chk_us);
    g_chk_n = g_chk_us = g_chk_skip = 0;
}
/* its RGBA pixels, twice as wide and high, to be freed by the caller; *pre: what rb_tex_prepare said.
   NULL: not there yet, ask again; or *failed: it never will be (GE thread) */
uint32_t *portrait_take(int id, int *pre, int *failed) {
    uint32_t *px = NULL;
    pthread_mutex_lock(&g_m);
    *failed = g_p[id].state == P_FAILED;
    if (g_p[id].state == P_READY) {
        px = g_p[id].px; *pre = g_p[id].pre; g_p[id].px = NULL; g_p[id].state = P_NONE; g_p[id].held++;
        pthread_cond_signal(&g_cv);              /* there is room for the next one */
    } else if (g_p[id].state < P_WANTED) {
        g_p[id].state = P_WANTED; pthread_cond_signal(&g_cv);
    }
    {   /* how long one was missing from the picture */
        static int late = -1; static uint64_t t;
        if (!px && !*failed) { if (late != id) { late = id; t = host_time_us(); } }
        else if (late == id) { LOG("portrait %d: came %u us late\n", id, (unsigned)(host_time_us() - t)); late = -1; }
    }
    pthread_mutex_unlock(&g_m);
    return px;
}
void portrait_freed(int id) { pthread_mutex_lock(&g_m); g_p[id].held--; pthread_mutex_unlock(&g_m); }

/* the game has unpacked 1024 + 65536 bytes: a palette and 256x256 pixels, as dialogue portraits are */
void portrait_soon(const uint8_t *d) {
    if (!on()) return;
    Seen *q = (Seen *)malloc(sizeof *q + 1024 + 65536);
    if (!q) return;
    memcpy(q->d, d, 1024 + 65536); q->next = NULL; q->clen = 1024; q->side = 256;
    const uint64_t t = host_time_us();
    pthread_mutex_lock(&g_m);
    if (!g_scene || t - g_soon_t > 2000000) {    /* another scene: what the last one still wanted is void */
        g_scene++; g_order = 0;
        for (int i = 0; i < g_n; i++) if (g_p[i].state == P_SOON) g_p[i].state = P_NONE;
    }
    g_soon_t = t; q->scene = g_scene;
    *g_seen_end = q; g_seen_end = &q->next;
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_m);
}

/* the game has unpacked a GIM file, n bytes of memory from there on: is it one of an item? Those have
   64x64 pixels at 128 and a palette of 8888 or 16-bit colours at 4304, where the file ends;
   one has 32-bit pixels and no palette */
void portrait_item(const uint8_t *d, uint32_t n) {
    uint32_t size;
    if (n < 4304 + 512 || memcmp(d, "MIG.00.1PSP", 12)) return;
    memcpy(&size, d + 20, 4); size += 16;
    const int clen = size == 4304 + 1024 ? 1024 : size == 4304 + 512 ? 512 : 0;
    const size_t npx = clen ? 4096 : 16384;
    if ((!clen && size != 128 + 16384) || n < size || !on()) return;
    Seen *q = (Seen *)malloc(sizeof *q + (size_t)clen + npx);
    if (!q) return;
    memcpy(q->d, d + 4304, (size_t)clen); memcpy(q->d + clen, d + 128, npx);
    q->next = NULL; q->clen = clen; q->side = 64; q->scene = 0;
    pthread_mutex_lock(&g_m);
    *g_seen_end = q; g_seen_end = &q->next;
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_m);
}

/* the game reads so1pack.bin from this byte on: if that is a portrait's file, get the larger one
   and return its number, else -1 (the title's file has several: get them all) */
int portrait_read(uint64_t pos) {
    if (!pos || pos % 2048 || !on()) return -1;
    int r = -1;
    for (int i = 0; i < g_n; i++) if (g_dir[i].sector == pos / 2048) {
        pthread_mutex_lock(&g_m);
        if (!g_p[i].held) {                      /* else still there from the last time */
            if (g_p[i].state < P_WANTED) { g_p[i].state = P_WANTED; pthread_cond_signal(&g_cv); }
            g_p[i].scene = g_scene; g_p[i].order = 0;
            if (r < 0) r = i;
        }
        pthread_mutex_unlock(&g_m);
    }
    return r;
}
/* until it and the others of its file are there, a second at most (on a thread that may wait) */
void portrait_wait(int id) {
#ifndef __vita__
    if (getenv("SO1_PORTRAITTEST")) return;      /* tests: let them come late */
#endif
    for (int i = 0; i < 500; i++) {
        pthread_mutex_lock(&g_m);
        int wait = 0;
        for (int k = id; k < g_n; k++) if (g_dir[k].sector == g_dir[id].sector) wait |= g_p[k].state == P_WANTED || g_p[k].state == P_LOADING;
        pthread_mutex_unlock(&g_m);
        if (!wait) return;
        host_sleep_us(2000);
    }
    LOG("portrait %d: not there after a second\n", id);
}
