/* GE front end: keeps the command registers, decodes vertices and textures at PRIM
   time and hands triangles/sprites to the render backend (gpu.h).
   Through-mode (2D) vertices go to the backend as they are; transformed (3D) ones
   are transformed, lit, fogged, clipped at the near plane and culled here first
   (the PSP's fixed-function pipeline, following PPSSPP's software transform). */
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include "runtime.h"
#include "gpu.h"
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <math.h>

uint32_t g_ge[256];
static uint32_t g_vaddr, g_iaddr;
/* matrices, loaded one float at a time after a NUMBER command sets the index */
static float g_world[12], g_view[12], g_proj[16], g_tgen[12], g_bone[96];
static int g_world_i, g_view_i, g_proj_i, g_tgen_i, g_bone_i;
static inline float f24(uint32_t d) { uint32_t b = (d & 0xFFFFFF) << 8; float f; memcpy(&f, &b, 4); return f; }
static int g_present_n, g_trace_frame = -1, g_trace_len = 3;   /* SO1_GETRACE=present, SO1_GETRACELEN=presents */
/* profiling, printed with the kernel's 5 s dump: 0 GE busy us, 1 present us, 2 render-lock wait us,
   3 GPU finish (stall) count, 4 texture uploads, 5 texture decodes, 6 prims */
uint64_t g_perf[8];
static uint8_t g_clut[1024];
static uint32_t g_clut_hash;

/* ---- survey (debug): which features the game uses -------------------------------- */
static uint32_t st_ops[256], st_vtype[64][2], st_nvt, st_prim[8], st_texfmt[16], st_through[2];
static uint32_t st_blend, st_atest, st_ztest, st_ctest, st_clear, st_lights, st_skin, st_morph, st_xfer, st_vramtex;
static uint32_t st_mip[8], st_lvlmode[4], st_tlin3d, st_tlin_min, st_fogeq;
static uint32_t st_fog, st_cull, st_texmap[4], st_ltype[4][4], st_zfunc[8], st_lmode, st_clipped, st_culled;
static void survey_vtype(uint32_t vt) {
    for (uint32_t i = 0; i < st_nvt; i++) if (st_vtype[i][0] == vt) { st_vtype[i][1]++; return; }
    if (st_nvt < 64) { st_vtype[st_nvt][0] = vt; st_vtype[st_nvt][1] = 1; st_nvt++; }
}
void gpu_survey_dump(void) {
    LOG("--- GE survey ---\nprims:");
    for (int i = 0; i < 8; i++) LOG(" %u", st_prim[i]);
    LOG("\nthrough %u, transformed %u; texfmt:", st_through[1], st_through[0]);
    for (int i = 0; i < 16; i++) if (st_texfmt[i]) LOG(" %d:%u", i, st_texfmt[i]);
    LOG("\nblend %u atest %u ztest %u ctest %u clear %u lighting %u skin %u morph %u xfer %u vramtex %u\nvtypes:",
        st_blend, st_atest, st_ztest, st_ctest, st_clear, st_lights, st_skin, st_morph, st_xfer, st_vramtex);
    for (uint32_t i = 0; i < st_nvt; i++) LOG(" %06X:%u", st_vtype[i][0], st_vtype[i][1]);
    LOG("\n3D textures: mip levels 0..7 %u %u %u %u %u %u %u %u; level mode %u/%u/%u; mag linear %u, min linear %u",
        st_mip[0], st_mip[1], st_mip[2], st_mip[3], st_mip[4], st_mip[5], st_mip[6], st_mip[7], st_lvlmode[0], st_lvlmode[1], st_lvlmode[2], st_tlin3d, st_tlin_min);
    LOG("\n3D: fog %u cull %u texmap %u/%u/%u/%u zfunc", st_fog, st_cull, st_texmap[0], st_texmap[1], st_texmap[2], st_texmap[3]);
    for (int i = 0; i < 8; i++) LOG(" %u", st_zfunc[i]);
    LOG(" sepspec %u near-clipped %u culled %u\nlight type/comp:", st_lmode, st_clipped, st_culled);
    for (int t = 0; t < 4; t++) for (int c = 0; c < 4; c++) if (st_ltype[t][c]) LOG(" %d/%d:%u", t, c, st_ltype[t][c]);
    {   /* commands since the last survey, most frequent first */
        static uint32_t last[256];
        uint32_t d[256], tot = 0, prims = 0;
        for (int i = 0; i < 256; i++) { d[i] = st_ops[i] - last[i]; tot += d[i]; last[i] = st_ops[i]; }
        prims = d[4];
        LOG("\ncommands since last survey: %u (%.1f per draw):", tot, prims ? (double)tot / prims : 0.0);
        for (int k = 0; k < 16; k++) {
            int b = -1;
            for (int i = 0; i < 256; i++) if (d[i] && (b < 0 || d[i] > d[b])) b = i;
            if (b < 0) break;
            LOG(" %02X:%u", b, d[b]); d[b] = 0;
        }
    }
    LOG("\n");
}

/* host pointer for guest bytes [a, a+n) when they are contiguous in one region */
extern int g_ev_on;
void ge_early_read(uint32_t a, const void *p, uint32_t n);
static const uint8_t *span_(uint32_t a, size_t n);
extern volatile uint32_t g_vram_lazy;    /* mem.c: pieces that gpu_alpha_write must bring up to date first */
void gpu_alpha_write(void);
static const uint8_t *span(uint32_t a, size_t n) {
    const uint8_t *p = span_(a, n);
    if (__builtin_expect(g_vram_lazy != 0, 0) && ((a >> 24) & 0x1F) == 4) gpu_alpha_write();
    if (g_ev_on && p) ge_early_read(a, p, (uint32_t)n);
    return p;
}
static const uint8_t *span_(uint32_t a, size_t n) {
    uint32_t o = a & 0x1FFFFFFFu;
    if (o - RAM_BASE < RAM_SIZE && (o - RAM_BASE) + n <= RAM_SIZE) return (const uint8_t *)MEMP(a);
    if (o - VRAM_BASE < 0x00800000u && (o & (VRAM_SIZE - 1)) + n <= VRAM_SIZE) return g_vram + (o & (VRAM_SIZE - 1));
    return NULL;
}
extern volatile uint32_t g_vram_dirty_p; /* the same, consumed by gpu_present */
extern volatile uint32_t g_vram_dirty_h; /* the same, consumed by gpu_field_alpha */
extern volatile uint32_t g_vram_dirty;  /* mem.c: 64 KB pieces of VRAM the guest touched (span reads do not count) */
static uint32_t vram_bits(uint32_t a, uint32_t n) {   /* the pieces [a, a+n) covers */
    uint32_t lo = (a & (VRAM_SIZE - 1)) >> 16, hi = ((a & (VRAM_SIZE - 1)) + n - 1) >> 16, m = 0;
    for (uint32_t p = lo; p <= hi && p < 32; p++) m |= 1u << p;
    return m;
}

/* ---- colours ---------------------------------------------------------------------- */
static inline uint32_t c565(uint32_t v) {
    uint32_t r = v & 31, g = (v >> 5) & 63, b = (v >> 11) & 31;
    return ((r << 3) | (r >> 2)) | (((g << 2) | (g >> 4)) << 8) | (((b << 3) | (b >> 2)) << 16) | 0xFF000000u;
}
static inline uint32_t c5551(uint32_t v) {
    uint32_t r = v & 31, g = (v >> 5) & 31, b = (v >> 10) & 31;
    return ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) | ((v & 0x8000) ? 0xFF000000u : 0);
}
static inline uint32_t c4444(uint32_t v) {
    return ((v & 15) * 17) | (((v >> 4) & 15) * 17 << 8) | (((v >> 8) & 15) * 17 << 16) | (((v >> 12) & 15) * 17u << 24);
}
static inline uint32_t conv16(uint32_t v, int fmt) {
    return fmt == 0 ? c565(v) : fmt == 1 ? c5551(v) : c4444(v);
}

/* ---- textures --------------------------------------------------------------------- */
/* four independent lanes over 16-byte blocks: a single multiply chain runs at a
   quarter of the speed on the Vita's in-order-ish Cortex-A9 */
static uint32_t hash_bytes(const uint8_t *p, size_t n) {
    uint32_t h0 = 2166136261u, h1 = 0x9E3779B9u, h2 = 0x85EBCA77u, h3 = 0xC2B2AE3Du;
    size_t i = 0;
#ifdef __ARM_NEON
    {   /* the same four lanes, one vector */
        static const uint32_t init[4] = { 2166136261u, 0x9E3779B9u, 0x85EBCA77u, 0xC2B2AE3Du };
        uint32x4_t h = vld1q_u32(init), pr = vdupq_n_u32(16777619u);
        for (; i + 16 <= n; i += 16) {
            if (!(i & 31)) __builtin_prefetch(p + i + 160);
            h = vmulq_u32(veorq_u32(h, vreinterpretq_u32_u8(vld1q_u8(p + i))), pr);
            h = veorq_u32(h, vshrq_n_u32(h, 15));
        }
        h0 = vgetq_lane_u32(h, 0); h1 = vgetq_lane_u32(h, 1); h2 = vgetq_lane_u32(h, 2); h3 = vgetq_lane_u32(h, 3);
    }
#endif
    for (; i + 16 <= n; i += 16) {
        uint32_t w[4]; memcpy(w, p + i, 16);
        h0 = (h0 ^ w[0]) * 16777619u; h1 = (h1 ^ w[1]) * 16777619u;
        h2 = (h2 ^ w[2]) * 16777619u; h3 = (h3 ^ w[3]) * 16777619u;
        h0 ^= h0 >> 15; h1 ^= h1 >> 15; h2 ^= h2 >> 15; h3 ^= h3 >> 15;
    }
    uint32_t h = h0 ^ (h1 * 3u) ^ (h2 * 5u) ^ (h3 * 7u) ^ (uint32_t)n;
    for (; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}
uint32_t gpu_hash(const void *p, size_t n) { uint32_t h = 2166136261u; const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u; return h; }

/* Decoded textures, keyed by content (data hash, format, size, palette) rather than
   address: the world map keeps identical copies of a texture at several addresses.
   A texture's data is hashed at most once per GE list run (g_list_seq); the palette
   hash covers only the entries the format can reach, since the game reloads small
   palettes per draw and leaves stale bytes in the rest of the CLUT. */
typedef struct {
    uint32_t key, hash, clut;
    int tw, th;
    uint32_t used;
    uint32_t gen;          /* new value each time the slot is (re)decoded */
    uint32_t *px;
    int idx;               /* px is a palette and indices, larger interface art (ui_texture) */
    int pid, hi, pre;      /* a portrait: number + 1; px is the larger picture, twice tw x th; rb_tex_prepare's answer */
} TexEnt;
int portrait_find(const uint8_t *clut, int clen, const uint8_t *px, int w, int h);
uint32_t *portrait_take(int id, int *pre, int *failed);
void portrait_freed(int id);
uint32_t *ui_texture(const uint8_t *src, const uint32_t *pal, int w, int h, int pitch);
static int g_last_idx, g_last_hi, g_last_pre, g_hide;    /* g_hide: a portrait that is not there yet, leave the draw out */
static uint32_t g_tex_gen, g_last_gen;
#define TEXCACHE 2048                       /* power of two */
#define TEXBUDGET (24u << 20)               /* bytes of decoded texels kept */
static TexEnt g_tex[TEXCACHE];
static uint32_t g_tex_clock, g_tex_bytes;
static uint32_t g_list_seq = 1;
/* bumped whenever GE state that draws depend on may have changed: a register taking a
   new value, a matrix or CLUT upload, a block transfer, a new list run. Per-draw setup
   (xf_setup, build_state) is reused while it stays the same. */
static uint32_t g_state_gen = 1;
void gpu_list_begin(int again) { if (!again) g_list_seq++; g_state_gen++; }   /* again: more of the same list */
/* The render lock is held across runs of draws (taking it per draw cost more than
   the draws on the world map). It is dropped before any command that can hand
   control back to the game, whenever the GE thread leaves a list, and whenever the
   present thread asks for it (g_present_waiting): the mutex is not fair, so the GE
   thread then waits until present has taken it. */
extern pthread_mutex_t g_render_lock;
static int g_lock_held;
static int ge_fb_known(uint32_t key);
static uint32_t g_ge_fb[8];                 /* framebuffers the GE has drawn into */
static int g_ge_nfb;
static volatile int g_present_waiting;
static void gpu_drain(void);
static void tex_bury(void *px);
static void q_alpha(uint32_t fb, int stride, int psm, const uint8_t *alpha);
/* A list counts as done once it has been read: its draws carry copies of what they
   need, and present waits for them. */
static void grave_reap(void);
static void q_kick_all(void);
static void run_close(void);
void gpu_list_end(void) {
    run_close();
    q_kick_all();
    grave_reap();
    if (g_lock_held) { g_lock_held = 0; pthread_mutex_unlock(&g_render_lock); }
}
/* data hashes checked during this list run */
static struct { uint32_t addr, total, seq, hash; } g_hq[1024];
/* a map or battle frame uses about 200 KB of textures: two lanes of vectors, reading ahead.
   Every byte is looked at every time. (Checking only a part of each texture per frame was
   tried: sprites that differ elsewhere were then drawn from old data.) */
static uint32_t hash_texture(uint32_t addr, const uint8_t *src, uint32_t total) {
    const unsigned qi = ((addr >> 4) * 2654435761u) >> 22;
    if (g_hq[qi].addr == addr && g_hq[qi].total == total && g_hq[qi].seq == g_list_seq) return g_hq[qi].hash;
    PHASE_SAVE(0, 2);
    uint32_t h = total, i = 0;
#ifdef __ARM_NEON
    static const uint32_t init[4] = { 2166136261u, 0x9E3779B9u, 0x85EBCA77u, 0xC2B2AE3Du };
    uint32x4_t a = vld1q_u32(init), b = vaddq_u32(a, vdupq_n_u32(0x27D4EB2Fu)), pr = vdupq_n_u32(16777619u);
    for (; i + 32 <= total; i += 32) {
        __builtin_prefetch(src + i + 192);
        a = vmulq_u32(veorq_u32(a, vreinterpretq_u32_u8(vld1q_u8(src + i))), pr);
        b = vmulq_u32(veorq_u32(b, vreinterpretq_u32_u8(vld1q_u8(src + i + 16))), pr);
        a = veorq_u32(a, vshrq_n_u32(a, 15)); b = veorq_u32(b, vshrq_n_u32(b, 15));
    }
    uint32_t w[8]; vst1q_u32(w, a); vst1q_u32(w + 4, b);
    for (int k = 0; k < 8; k++) { h = (h ^ w[k]) * 16777619u; h ^= h >> 15; }
#endif
    if (i < total) { h = (h ^ hash_bytes(src + i, total - i)) * 16777619u; h ^= h >> 13; }
    PHASE_RESTORE(0);
    g_hq[qi].addr = addr; g_hq[qi].total = total; g_hq[qi].seq = g_list_seq; g_hq[qi].hash = h;
    return h;
}

static const int bpp_x2[8] = { 4, 4, 4, 8, 1, 2, 4, 8 };   /* bits per pixel / 4 */

static uint32_t clut_lookup(uint32_t idx) {
    uint32_t cm = g_ge[0xC5];
    int fmt = cm & 3, shift = (cm >> 2) & 31;
    uint32_t mask = (cm >> 8) & 0xFF, start = ((cm >> 16) & 31) << 4;
    idx = ((idx >> shift) & mask) | start;
    if (fmt == 3) { uint32_t v; memcpy(&v, g_clut + (idx & 255) * 4, 4); return v; }
    uint16_t v; memcpy(&v, g_clut + (idx & 511) * 2, 2);
    return conv16(v, fmt);
}

/* palette for 4- and 8-bit indices, rebuilt when the CLUT or its mode changes */
static uint32_t g_pal[256], g_pal_hash, g_pal_c5;
static int g_pal_n;                         /* entries valid (0 = stale) */
static void build_pal(int n) {
    if (g_pal_n >= n && g_pal_c5 == g_ge[0xC5]) return;
    g_pal_c5 = g_ge[0xC5];
    for (int i = 0; i < n; i++) g_pal[i] = clut_lookup((uint32_t)i);
    g_pal_n = n;
    g_pal_hash = hash_bytes((const uint8_t *)g_pal, (size_t)n * 4) ^ (uint32_t)n;
}

#define UI_BYTES(w, h) (1024 + (uint32_t)(w) * (uint32_t)(h) * 4)
static void tex_free(TexEnt *t) {
    if (!t->px) return;
    g_tex_bytes -= t->idx ? UI_BYTES(t->tw, t->th) : ((uint32_t)t->tw * (uint32_t)t->th * 4) << (2 * t->hi);
    tex_bury(t->px);
    if (t->pid) portrait_freed(t->pid - 1);
    t->px = NULL; t->pid = t->hi = t->pre = t->idx = 0;
}

/* reads texel (x,y) of a possibly swizzled texture as raw bits */
static const uint32_t *decode_texture(uint32_t addr, int fmt, int tw, int th, int tbw, int swz, uint32_t key) {
    int bits = bpp_x2[fmt & 7] * 4;
    if (fmt >= 8) { static int w; if (w++ < 4) LOG("GE: DXT texture fmt %d not supported\n", fmt); return NULL; }
    uint32_t rowbytes = (uint32_t)tbw * bits / 8;
    size_t total = (size_t)rowbytes * (size_t)th;
    if (swz) total = (size_t)((rowbytes + 15) & ~15u) * (size_t)((th + 7) & ~7);
    const uint8_t *src = span(addr, total);
    if (!src) { static int w; if (w++ < 8) LOG("GE: texture %08X fmt %d %dx%d tbw %d outside memory\n", addr, fmt, tw, th, tbw); return NULL; }
    const uint32_t h = hash_texture(addr, src, (uint32_t)total);
    uint32_t ch = 0;
    if (fmt == 4 || fmt == 5) { build_pal(fmt == 4 ? 16 : 256); ch = g_pal_hash; }
    else if (fmt == 6 || fmt == 7) ch = g_clut_hash ^ g_ge[0xC5] * 2654435761u;

    uint32_t full = key ^ (uint32_t)tw * 0x9E3779B1u ^ (uint32_t)th * 0x85EBCA77u;
    unsigned b = (h ^ ch * 0xC2B2AE3Du ^ full) & (TEXCACHE - 1);
    for (int k = 0; k < 16; k++) {
        TexEnt *t = &g_tex[(b + k) & (TEXCACHE - 1)];
        if (t->px && t->hash == h && t->clut == ch && t->key == key && t->tw == tw && t->th == th) {
            t->used = ++g_tex_clock; g_last_gen = t->gen; g_last_hi = t->hi; g_last_pre = t->pre; g_last_idx = t->idx; return t->px;
        }
    }
    /* one of the game's portraits? then only the larger picture will do */
    uint32_t *big = NULL; int pid = 0, pre = 0;
    if (((fmt == 5 && ((tw >= 256 && th >= 256) || (tw == 64 && th == 64)) && (g_ge[0xC5] & 0xFFFFFC) == 0xFF00) ||     /* 8888 or 16-bit palette */
         (fmt == 4 && ((tw == 128 && th == 16) || (tw == 512 && th == 32)) && (g_ge[0xC5] & 0xFFFFFF) == 0xFF03) ||     /* the words of the main screen */
         (fmt == 3 && tw == 64 && th == 64)) && tbw == tw && !swz) {
        static struct { uint32_t h, ch; int tw, th, id; } memo[32]; static unsigned nm;     /* the md5 takes its time: once each */
        int id = -1, k = 0, failed = 0;
        for (; k < 32; k++) if (memo[k].tw == tw && memo[k].th == th && memo[k].h == h && memo[k].ch == ch) { id = memo[k].id; break; }
        if (k == 32) {
            id = portrait_find(g_clut, fmt == 3 ? 0 : fmt == 4 ? 64 : (g_ge[0xC5] & 3) == 3 ? 1024 : 512, src, tw, th);
            k = nm++ & 31; memo[k].h = h; memo[k].ch = ch; memo[k].tw = tw; memo[k].th = th; memo[k].id = id;
        }
        if (id >= 0) {
            big = portrait_take(id, &pre, &failed);
            if (big) pid = id + 1;
            else if (!failed) { g_hide = 1; return NULL; }
        }
    }
    int idx = 0;
    if (!big && fmt == 4 && tw >= 8 && th >= 8 && tw <= 256 && th <= 256 && tbw >= tw && !swz) { PHASE(0, 3); big = ui_texture(src, g_pal, tw, th, tbw / 2); idx = big != NULL; }
    /* miss: take a free slot in the probe window, else its least recently used one */
    TexEnt *t = NULL;
    for (int k = 0; k < 16; k++) {
        TexEnt *c = &g_tex[(b + k) & (TEXCACHE - 1)];
        if (!c->px) { t = c; break; }
        if (!t || c->used < t->used) t = c;
    }
    tex_free(t);
    uint32_t need = idx ? UI_BYTES(tw, th) : ((uint32_t)tw * (uint32_t)th * 4) << (big ? 2 : 0);
    while (g_tex_bytes + need > TEXBUDGET) {       /* over budget: drop the oldest anywhere */
        TexEnt *o = NULL;
        for (int i = 0; i < TEXCACHE; i++) if (g_tex[i].px && (!o || g_tex[i].used < o->used)) o = &g_tex[i];
        if (!o) break;
        tex_free(o);
    }
    PHASE(0, 3);   /* decoding: back to parsing at the next marker */
    t->px = big ? big : (uint32_t *)malloc(need);
    if (!t->px) return NULL;
    g_tex_bytes += need;
    g_perf[5]++;
    t->pid = pid; t->hi = g_last_hi = big != NULL; t->pre = g_last_pre = pre; t->idx = g_last_idx = idx;
#ifdef SO1_TRACE
    if (fmt == 5 && tw >= 256 && th >= 256) LOG("GE: T8 %dx%d tbw %d swz %d at %08X clut %06X portrait %d\n", tw, th, tbw, swz, addr, g_ge[0xC5] & 0xFFFFFF, t->pid);
#endif
    t->key = key; t->tw = tw; t->th = th; t->hash = h; t->clut = ch; t->used = ++g_tex_clock;
    t->gen = g_last_gen = ++g_tex_gen;
    if (big) return big;

    uint32_t bw = (rowbytes + 15) / 16;             /* swizzle: 16-byte blocks per row */
    if (fmt == 4 || fmt == 5) {                     /* indexed, through the prebuilt palette */
        int bytes = fmt == 4 ? (tw + 1) / 2 : tw;
        for (int y = 0; y < th; y++) {
            uint32_t *dst = t->px + (size_t)y * tw;
            for (int bx = 0; bx < bytes; bx++) {
                uint32_t off = swz ? ((uint32_t)(y >> 3) * bw + ((uint32_t)bx >> 4)) * 128 + (uint32_t)(y & 7) * 16 + ((uint32_t)bx & 15)
                                   : (uint32_t)y * rowbytes + (uint32_t)bx;
                uint8_t v = off < total ? src[off] : 0;
                if (fmt == 5) dst[bx] = g_pal[v];
                else {
                    dst[2 * bx] = g_pal[v & 15];
                    if (2 * bx + 1 < tw) dst[2 * bx + 1] = g_pal[v >> 4];
                }
            }
        }
    } else {
    for (int y = 0; y < th; y++) {
        for (int x = 0; x < tw; x++) {
            uint32_t bitoff = (uint32_t)x * bits;           /* within the row */
            uint32_t boff = bitoff >> 3;
            uint32_t off;
            if (swz) off = ((uint32_t)(y >> 3) * bw + (boff >> 4)) * 128 + (uint32_t)(y & 7) * 16 + (boff & 15);
            else off = (uint32_t)y * rowbytes + boff;
            if (off + (uint32_t)(bits > 8 ? bits / 8 : 1) > total) { t->px[y * tw + x] = 0; continue; }
            const uint8_t *p = src + off;
            uint32_t c;
            switch (fmt) {
            case 0: case 1: case 2: c = conv16((uint32_t)p[0] | (uint32_t)p[1] << 8, fmt); break;
            case 3: memcpy(&c, p, 4); break;
            case 6: c = clut_lookup((uint32_t)p[0] | (uint32_t)p[1] << 8); break;
            default: { uint32_t v; memcpy(&v, p, 4); c = clut_lookup(v); break; }
            }
            t->px[y * tw + x] = c;
        }
    }
    }
#ifdef SO1_TRACE
    {   /* SO1_TEXDUMP=dir (PC): every texture decoded, once each: a line of text, 1024 bytes of palette, the data, RGBA */
        static const char *dir; static int init;
        if (!init) { init = 1; dir = getenv("SO1_TEXDUMP"); }
        if (dir) {
            char fn[400]; snprintf(fn, sizeof fn, "%s/%dx%d_f%d_%08X_%08X.tex", dir, tw, th, fmt, h, ch);
            FILE *f = fopen(fn, "rb");
            if (f) fclose(f);
            else if ((f = fopen(fn, "wb"))) {
                fprintf(f, "%d %d %d %d %d %06X %08X %u %d\n", tw, th, fmt, tbw, swz, g_ge[0xC5] & 0xFFFFFF, addr, (unsigned)total, g_list_seq);
                fwrite(g_clut, 1, 1024, f); fwrite(src, 1, total, f); fwrite(t->px, 4, (size_t)tw * (size_t)th, f); fclose(f);
            }
        }
    }
#endif
    { static uint32_t want = 1; if (want == 1) { const char *e = getenv("SO1_TEXHIST"); want = e ? (uint32_t)strtoul(e, NULL, 16) : 0; }
      if (want && addr == want) {
        int hist[256] = { 0 };
        for (int i = 0; i < tw * th; i++) hist[t->px[i] >> 24]++;
        LOG("TEXHIST %08X fmt %d clut fmt %d tfunc %06X:", addr, fmt, g_ge[0xC5] & 3, g_ge[0xC9] & 0xFFFFFF);
        for (int i = 0; i < 256; i++) if (hist[i]) LOG(" %02X:%d", i, hist[i]);
        LOG("\n  clut C5 %06X B0 %06X B1 %06X alphas:", g_ge[0xC5] & 0xFFFFFF, g_ge[0xB0] & 0xFFFFFF, g_ge[0xB1] & 0xFFFFFF);
        for (int i = 0; i < 256; i++) LOG("%02X", g_clut[i * 4 + 3]);
        LOG("\n");
      }
    }
    return t->px;
}

/* ---- vertices --------------------------------------------------------------------- */
typedef struct { int size, tc, col, pos, nrm, w, nw, idx, morph, through;
                 int o_tc, o_col, o_nrm, o_pos; } VFmt;

static void vfmt(uint32_t vt, VFmt *f) {
    static const int tcs[4] = { 0, 1, 2, 4 }, cols[8] = { 0, 0, 0, 0, 2, 2, 2, 4 }, ws[4] = { 0, 1, 2, 4 };
    memset(f, 0, sizeof *f);
    f->tc = vt & 3; f->col = (vt >> 2) & 7; f->nrm = (vt >> 5) & 3; f->pos = (vt >> 7) & 3;
    f->w = (vt >> 9) & 3; f->idx = (vt >> 11) & 3; f->nw = ((vt >> 14) & 7) + 1;
    f->morph = ((vt >> 18) & 7) + 1; f->through = (vt >> 23) & 1;
    int off = 0, align = 1;
#define FIELD(sz, n, o) do { if (sz) { off = (off + (sz) - 1) & ~((sz) - 1); o = off; off += (sz) * (n); if ((sz) > align) align = (sz); } } while (0)
    int dummy;
    FIELD(ws[f->w], f->w ? f->nw : 0, dummy);
    FIELD(tcs[f->tc], 2, f->o_tc);
    FIELD(cols[f->col], 1, f->o_col);
    FIELD(tcs[f->nrm], 3, f->o_nrm);
    FIELD(tcs[f->pos] ? tcs[f->pos] : 0, 3, f->o_pos);
#undef FIELD
    (void)dummy;
    f->size = (off + align - 1) & ~(align - 1);
}

static float rd_comp(const uint8_t *p, int kind, int i, int through, int is_signed) {
    switch (kind) {
    case 1: return through ? (float)(is_signed ? (int8_t)p[i] : p[i]) : (float)(int8_t)p[i] / 128.0f;
    case 2: { uint16_t v; memcpy(&v, p + i * 2, 2); return through ? (float)(is_signed ? (int16_t)v : v) : (float)(int16_t)v / 32768.0f; }
    case 3: { float v; memcpy(&v, p + i * 4, 4); return v; }
    }
    return 0;
}

static void read_vertex(const VFmt *f, const uint8_t *p, GVert *o, uint32_t matc) {
    o->u = o->v = 0;
    o->w = 1; o->fog = 1;
    if (f->tc) {
        if (f->through) { o->u = rd_comp(p + f->o_tc, f->tc, 0, 1, 0); o->v = rd_comp(p + f->o_tc, f->tc, 1, 1, 0); }
        else {
            /* unsigned normalised in transformed mode */
            if (f->tc == 1) { o->u = p[f->o_tc] / 128.0f; o->v = p[f->o_tc + 1] / 128.0f; }
            else if (f->tc == 2) { uint16_t a, b; memcpy(&a, p + f->o_tc, 2); memcpy(&b, p + f->o_tc + 2, 2); o->u = a / 32768.0f; o->v = b / 32768.0f; }
            else { memcpy(&o->u, p + f->o_tc, 4); memcpy(&o->v, p + f->o_tc + 4, 4); }
        }
    }
    if (f->col) {
        const uint8_t *q = p + f->o_col;
        if (f->col == 7) memcpy(&o->c, q, 4);
        else o->c = conv16((uint32_t)q[0] | (uint32_t)q[1] << 8, f->col - 4);
    } else o->c = matc;   /* material ambient */
    if (f->through) {
        o->x = rd_comp(p + f->o_pos, f->pos, 0, 1, 1);
        o->y = rd_comp(p + f->o_pos, f->pos, 1, 1, 1);
        o->z = rd_comp(p + f->o_pos, f->pos, 2, 1, 0);
    } else {
        o->x = rd_comp(p + f->o_pos, f->pos, 0, 0, 1);
        o->y = rd_comp(p + f->o_pos, f->pos, 1, 0, 1);
        o->z = rd_comp(p + f->o_pos, f->pos, 2, 0, 1);
    }
}


/* ---- 3D: transform, lighting, texture coordinates, fog ---------------------------
   Matrices act on row vectors: a 4x3 matrix's row k is m[3k..3k+2] (row 3 is the
   translation), the projection is 4x4 with row k at m[4k..4k+3]. */
typedef struct { float p[3], n[3], u, v; uint32_t c; int hasn, hasc; } RawV;
typedef struct { float x, y, z, w, u, v, c[4], fog; } TV;       /* clip space */

static void read_raw(const VFmt *f, const uint8_t *p, RawV *o, uint32_t matc) {
    if (f->pos == 3 && (f->tc == 0 || f->tc == 3) && (f->col == 0 || f->col == 7) && (f->nrm == 0 || f->nrm == 3)) {
        memcpy(o->p, p + f->o_pos, 12);                      /* common case: all floats, 8888 colour */
        if (f->tc) { memcpy(&o->u, p + f->o_tc, 4); memcpy(&o->v, p + f->o_tc + 4, 4); } else o->u = o->v = 0;
        if (f->col) memcpy(&o->c, p + f->o_col, 4);
        else o->c = matc;
        o->hasc = f->col != 0; o->hasn = f->nrm != 0;
        if (f->nrm) memcpy(o->n, p + f->o_nrm, 12); else o->n[0] = o->n[1] = o->n[2] = 0;
        return;
    }
    GVert g;
    read_vertex(f, p, &g, matc);
    o->p[0] = g.x; o->p[1] = g.y; o->p[2] = g.z; o->u = g.u; o->v = g.v; o->c = g.c;
    o->hasc = f->col != 0;
    o->hasn = f->nrm != 0;
    o->n[0] = o->n[1] = o->n[2] = 0;
    if (f->nrm) for (int i = 0; i < 3; i++) o->n[i] = rd_comp(p + f->o_nrm, f->nrm, i, 0, 1);
}
static inline void mul43(const float *m, const float *v, float *o) {
    for (int c = 0; c < 3; c++) o[c] = v[0] * m[c] + v[1] * m[3 + c] + v[2] * m[6 + c] + m[9 + c];
}
static inline void mul33(const float *m, const float *v, float *o) {
    for (int c = 0; c < 3; c++) o[c] = v[0] * m[c] + v[1] * m[3 + c] + v[2] * m[6 + c];
}
static inline void unpack(uint32_t c, float *o) {
    for (int i = 0; i < 4; i++) o[i] = (float)((c >> (8 * i)) & 255) * (1.0f / 255);
}
static inline float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static inline float norm3(float *v) {                       /* normalizes v, returns its length */
    float l = sqrtf(dot3(v, v));
    if (l > 0) { v[0] /= l; v[1] /= l; v[2] /= l; }
    return l;
}
static inline float powz(float b, float e) { return b <= 0 ? 0 : e <= 0 ? 1 : powf(b, e); }

/* Everything a draw's vertices share, worked out once per draw (xf_setup):
   combined matrices, material and light terms, texture and viewport scales. */
typedef struct {
    int type, comp;                 /* 0 directional, 1 point, 2 spot; 0 diffuse, 1 +specular, 2 powered */
    float L[3];                     /* directional: unit direction; else position */
    float att[3], sd[3], cutoff, sexp_spot;
    float lac[3], ldc[3], lsc[3];
    float h[3];                     /* directional + specular: the constant half vector */
} XLight;
typedef struct {
    float W[12], WV[12], C[16];     /* world; world x view; world x view x proj */
    int light, nl, reverse, upd, sepspec;
    float mac[4], mdc[3], msc[3], mec[3], gam[4], vd[3], sexp;
    XLight l[4];
    int texmode, tsrc, shl[2];
    float us, vs, uo, vo;
    float tg[12];
    int fog; float fog1, fog2;
    float vxs, vys, vzs, vxc, vyc, vzc, tw, th;
    float shL[4][3]; int shpoint[4];        /* light positions/directions for shade mapping */
} XState;
/* xf_setup works on the GE thread's copy (Xp); each 3D draw carries the matrices, and
   the rest when it changed, to a draw worker, which keeps its own copy */
#define XMAT_BYTES (sizeof(float) * 40)
static XState Xp;
static uint32_t g_xmat_gen = 1, g_xrest_gen = 1;   /* bumped when Xp's matrices / the rest change */

static void mat43_mul(const float *a, const float *b, float *o) {   /* (a then b), both 4x3 */
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 3; c++)
            o[3 * r + c] = a[3 * r] * b[c] + a[3 * r + 1] * b[3 + c] + a[3 * r + 2] * b[6 + c] + (r == 3 ? b[9 + c] : 0);
}

static void xf_setup(float tw, float th) {
    mat43_mul(g_world, g_view, Xp.WV);
    memcpy(Xp.W, g_world, sizeof Xp.W);
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            Xp.C[4 * r + c] = Xp.WV[3 * r] * g_proj[c] + Xp.WV[3 * r + 1] * g_proj[4 + c] + Xp.WV[3 * r + 2] * g_proj[8 + c] + (r == 3 ? g_proj[12 + c] : 0);
    Xp.light = g_ge[0x17] & 1;
    if (Xp.light) {
        Xp.upd = g_ge[0x53] & 7;
        float t[4];
        unpack((g_ge[0x55] & 0xFFFFFF) | (g_ge[0x58] & 0xFF) << 24, Xp.mac);
        unpack(g_ge[0x56], t); memcpy(Xp.mdc, t, 12);
        unpack(g_ge[0x57], t); memcpy(Xp.msc, t, 12);
        unpack(g_ge[0x54], t); memcpy(Xp.mec, t, 12);
        unpack((g_ge[0x5C] & 0xFFFFFF) | (g_ge[0x5D] & 0xFF) << 24, Xp.gam);
        Xp.reverse = g_ge[0x51] & 1;
        Xp.vd[0] = g_view[2]; Xp.vd[1] = g_view[5]; Xp.vd[2] = g_view[8];
        if (norm3(Xp.vd) == 0) { Xp.vd[0] = Xp.vd[1] = 0; Xp.vd[2] = 1; }
        Xp.sexp = f24(g_ge[0x5B]);
        Xp.sepspec = g_ge[0x5E] & 1;
        if (Xp.sepspec) st_lmode++;      /* separate specular: added after texturing on the PSP; added here */
        Xp.nl = 0;
        for (int l = 0; l < 4; l++) {
            if (!(g_ge[0x18 + l] & 1)) continue;
            XLight *q = &Xp.l[Xp.nl++];
            uint32_t lt = g_ge[0x5F + l];
            q->type = (lt >> 8) & 3; q->comp = lt & 3;
            if (q->type > 2) q->type = 2;
            st_ltype[q->type][q->comp]++;
            q->L[0] = f24(g_ge[0x63 + 3 * l]); q->L[1] = f24(g_ge[0x64 + 3 * l]); q->L[2] = f24(g_ge[0x65 + 3 * l]);
            if (q->type == 0) norm3(q->L);
            for (int i = 0; i < 3; i++) q->att[i] = f24(g_ge[0x7B + 3 * l + i]);
            q->sd[0] = f24(g_ge[0x6F + 3 * l]); q->sd[1] = f24(g_ge[0x70 + 3 * l]); q->sd[2] = f24(g_ge[0x71 + 3 * l]);
            norm3(q->sd);
            q->cutoff = f24(g_ge[0x8B + l]); q->sexp_spot = f24(g_ge[0x87 + l]);
            unpack(g_ge[0x8F + 3 * l], t); memcpy(q->lac, t, 12);
            unpack(g_ge[0x90 + 3 * l], t); memcpy(q->ldc, t, 12);
            unpack(g_ge[0x91 + 3 * l], t); memcpy(q->lsc, t, 12);
            if (q->type == 0) {
                for (int i = 0; i < 3; i++) q->h[i] = q->L[i] + Xp.vd[i];
                if (norm3(q->h) == 0) { q->h[0] = q->h[1] = 0; q->h[2] = 1; }
            }
        }
    }
    Xp.texmode = g_ge[0xC0] & 3; Xp.tsrc = (g_ge[0xC0] >> 8) & 3;
    Xp.shl[0] = g_ge[0xC1] & 3; Xp.shl[1] = (g_ge[0xC1] >> 8) & 3;
    Xp.us = f24(g_ge[0x48]); Xp.vs = f24(g_ge[0x49]); Xp.uo = f24(g_ge[0x4A]); Xp.vo = f24(g_ge[0x4B]);
    memcpy(Xp.tg, g_tgen, sizeof Xp.tg);
    Xp.fog = g_ge[0x1F] & 1; Xp.fog1 = f24(g_ge[0xCD]); Xp.fog2 = f24(g_ge[0xCE]);
    Xp.vxs = f24(g_ge[0x42]); Xp.vys = f24(g_ge[0x43]); Xp.vzs = f24(g_ge[0x44]);
    Xp.vxc = f24(g_ge[0x45]) - (float)(g_ge[0x4C] & 0xFFFF) / 16;
    Xp.vyc = f24(g_ge[0x46]) - (float)(g_ge[0x4D] & 0xFFFF) / 16;
    Xp.vzc = f24(g_ge[0x47]);
    Xp.tw = tw; Xp.th = th;
    for (int l = 0; l < 4; l++) {
        Xp.shL[l][0] = f24(g_ge[0x63 + 3 * l]); Xp.shL[l][1] = f24(g_ge[0x64 + 3 * l]); Xp.shL[l][2] = f24(g_ge[0x65 + 3 * l]);
        Xp.shpoint[l] = ((g_ge[0x5F + l] >> 8) & 3) != 0;
    }
    st_texmap[Xp.texmode]++;
}

/* per-vertex lighting (PPSSPP Lighting.cpp): emissive + material ambient x global
   ambient, plus each enabled light's ambient, diffuse and specular terms */
static void light_vertex(const XState *xs, const float *wp, const float *wn, int hasn, const float *vc, int hasc, float *out) {
    uint32_t upd = hasc ? (uint32_t)xs->upd : 0;
    const float *mac = upd & 1 ? vc : xs->mac, *mdc = upd & 2 ? vc : xs->mdc, *msc = upd & 4 ? vc : xs->msc;
    float col[4], spec[3] = { 0, 0, 0 };
    for (int i = 0; i < 3; i++) col[i] = xs->mec[i] + mac[i] * xs->gam[i];
    col[3] = mac[3] * xs->gam[3];
    float n[3] = { wn[0], wn[1], wn[2] };
    float nl = hasn ? norm3(n) : 0;
    if (xs->reverse) { n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2]; }
    for (int l = 0; l < xs->nl; l++) {
        const XLight *q = &xs->l[l];
        float L[3] = { q->L[0], q->L[1], q->L[2] };
        float k = 1;
        if (q->type != 0) {
            for (int i = 0; i < 3; i++) L[i] -= wp[i];
            float d = norm3(L);
            if (d == 0) { L[0] = L[1] = 0; L[2] = 1; }
            float den = q->att[0] + q->att[1] * d + q->att[2] * d * d;
            k = den > 0 ? 1.0f / den : 0;
            if (k > 1) k = 1;
            if (q->type == 2) {
                float raw = dot3(q->sd, L);
                k *= raw >= q->cutoff ? powz(raw, q->sexp_spot) : 0;
            }
        }
        for (int i = 0; i < 3; i++) col[i] += q->lac[i] * mac[i] * k;
        if (nl == 0) continue;                               /* no normal: ambient only */
        float df = dot3(L, n);
        if (q->comp == 2) df = powz(df, xs->sexp);
        if (df > 0) for (int i = 0; i < 3; i++) col[i] += q->ldc[i] * mdc[i] * df * k;
        if (q->comp == 1 && df >= 0) {
            float hh[3];
            if (q->type == 0) memcpy(hh, q->h, sizeof hh);
            else {
                for (int i = 0; i < 3; i++) hh[i] = L[i] + xs->vd[i];
                if (norm3(hh) == 0) { hh[0] = hh[1] = 0; hh[2] = 1; }
            }
            float sf = powz(dot3(hh, n), xs->sexp);
            for (int i = 0; i < 3; i++) spec[i] += q->lsc[i] * msc[i] * sf * k;
        }
    }
    for (int i = 0; i < 3; i++) col[i] += spec[i];
    for (int i = 0; i < 4; i++) out[i] = col[i] < 0 ? 0 : col[i] > 1 ? 1 : col[i];
}

/* environment (shade) mapping: (N.L + 1) / 2 for the light picked per axis */
static float shade_coord(const XState *xs, int l, const float *wp, const float *wn) {
    float L[3] = { xs->shL[l][0], xs->shL[l][1], xs->shL[l][2] };
    if (xs->shpoint[l]) for (int i = 0; i < 3; i++) L[i] -= wp[i];
    norm3(L);
    float n[3] = { wn[0], wn[1], wn[2] };
    norm3(n);
    return (dot3(L, n) + 1) * 0.5f;
}

/* clip-space position only; the rest (xf_attr) is worked out only for vertices of
   triangles that survive culling and lie on screen */
static inline void xf_pos(const XState *xs, const RawV *r, TV *o) {
    const float *p = r->p, *C = xs->C;
    o->x = p[0] * C[0] + p[1] * C[4] + p[2] * C[8] + C[12];
    o->y = p[0] * C[1] + p[1] * C[5] + p[2] * C[9] + C[13];
    o->z = p[0] * C[2] + p[1] * C[6] + p[2] * C[10] + C[14];
    o->w = p[0] * C[3] + p[1] * C[7] + p[2] * C[11] + C[15];
}
static void xf_attr(const XState *xs, const RawV *r, TV *o) {
    const float *p = r->p;
    float vc[4];
    unpack(r->c, vc);
    float wp[3], wn[3];
    int needw = xs->light || xs->texmode == 2;
    if (needw) { mul43(xs->W, p, wp); mul33(xs->W, r->n, wn); }
    if (xs->light) light_vertex(xs, wp, wn, r->hasn, vc, r->hasc, o->c);
    else memcpy(o->c, vc, sizeof vc);
    if (xs->texmode == 0) {
        o->u = r->u * xs->us + xs->uo;
        o->v = r->v * xs->vs + xs->vo;
    } else if (xs->texmode == 1) {                             /* projection mapping through the tgen matrix */
        float in[3] = { p[0], p[1], p[2] }, q[3];
        if (xs->tsrc == 1) { in[0] = r->u; in[1] = r->v; in[2] = 0; }
        else if (xs->tsrc >= 2) { memcpy(in, r->n, sizeof in); if (xs->tsrc == 2) norm3(in); }
        mul43(xs->tg, in, q);
        float iq = q[2] != 0 ? 1.0f / q[2] : 1;
        o->u = q[0] * iq; o->v = q[1] * iq;
    } else if (xs->texmode == 2) {
        o->u = shade_coord(xs, xs->shl[0], wp, wn);
        o->v = shade_coord(xs, xs->shl[1], wp, wn);
    } else { o->u = r->u; o->v = r->v; }
    o->fog = 1;
    if (xs->fog) {
        float vz = p[0] * xs->WV[2] + p[1] * xs->WV[5] + p[2] * xs->WV[8] + xs->WV[11];
        float f = (vz + xs->fog1) * xs->fog2;
        o->fog = f < 0 ? 0 : f > 1 ? 1 : f;
    }
}

static TV lerp_tv(const TV *a, const TV *b, float t) {
    TV r;
    const float *pa = &a->x, *pb = &b->x;
    float *pr = &r.x;
    for (int i = 0; i < (int)(sizeof(TV) / sizeof(float)); i++) pr[i] = pa[i] + (pb[i] - pa[i]) * t;
    return r;
}
/* clip a triangle to the near plane z >= -w; returns the polygon's vertex count */
static int clip_near(const TV *in, TV *out) {
    int m = 0;
    for (int i = 0; i < 3; i++) {
        const TV *a = &in[i], *b = &in[(i + 1) % 3];
        float da = a->z + a->w, db = b->z + b->w;
        if (da >= 0) out[m++] = *a;
        if ((da >= 0) != (db >= 0)) out[m++] = lerp_tv(a, b, da / (da - db));
    }
    return m;
}
static inline void project_pos(const XState *xs, const TV *t, GVert *g) {
    float iw = t->w != 0 ? 1.0f / t->w : 1;
    g->x = t->x * iw * xs->vxs + xs->vxc;
    g->y = t->y * iw * xs->vys + xs->vyc;
    g->z = t->z * iw * xs->vzs + xs->vzc;
    if (g->z < 0) g->z = 0;
    if (g->z > 65535) g->z = 65535;
    g->w = t->w;
}
static void project_attr(const XState *xs, const TV *t, GVert *g) {
    g->fog = t->fog;
    g->u = t->u * xs->tw; g->v = t->v * xs->th;
    g->c = 0;
    for (int i = 0; i < 4; i++) {
        int x = (int)(t->c[i] * 255 + 0.5f);
        g->c |= (uint32_t)(x < 0 ? 0 : x > 255 ? 255 : x) << (8 * i);
    }
}
static void project(const XState *xs, const TV *t, GVert *g) { project_pos(xs, t, g); project_attr(xs, t, g); }

#define MAXV 65536

/* ---- state ------------------------------------------------------------------------ */
static uint32_t fb_key(uint32_t a) {
    a &= 0x0FFFFFFFu;
    if (a >= 0x04000000u && a < 0x04800000u) a = 0x04000000u | (a & 0x001FFFFFu);
    return a;
}

static int build_state(GState *s, int through) {
    memset(s, 0, sizeof *s);
    s->fb_addr = fb_key(0x04000000u | ((g_ge[0x9C] & 0xFFFFFF) | ((g_ge[0x9D] & 0xFF0000) << 8)));
    s->fb_stride = g_ge[0x9D] & 0x7FF;
    if (!s->fb_stride) s->fb_stride = 512;
    s->fb_psm = g_ge[0xD2] & 3;
    s->sx1 = g_ge[0xD4] & 0x3FF; s->sy1 = (g_ge[0xD4] >> 10) & 0x3FF;
    s->sx2 = g_ge[0xD5] & 0x3FF; s->sy2 = (g_ge[0xD5] >> 10) & 0x3FF;
    s->clear = g_ge[0xD3] & 1;
    s->clear_color = (g_ge[0xD3] >> 8) & 1; s->clear_alpha = (g_ge[0xD3] >> 9) & 1;
    s->clear_depth = (g_ge[0xD3] >> 10) & 1;
    s->persp = !through;
    if (s->clear) return 1;
    s->ztest = g_ge[0x23] & 1; s->zfunc = g_ge[0xDE] & 7; s->zwrite = !(g_ge[0xE7] & 1);
    s->fog = !through && (g_ge[0x1F] & 1); s->fog_color = g_ge[0xCF] & 0xFFFFFF;
    s->tex = g_ge[0x1E] & 1;
    if (s->tex) {
        int fmt = g_ge[0xC3] & 15;
        int tw = 1 << (g_ge[0xB8] & 15), th = 1 << ((g_ge[0xB8] >> 8) & 15);
        int tbw = g_ge[0xA8] & 0x7FF;
        if (fmt < 8) {   /* rows are whole blocks of 16 bytes, at least one: the battle's radar marks (16 pixels of 4 bits) rely on it */
            const int blk = 32 / bpp_x2[fmt];
            if (!tbw) tbw = tw;
            tbw &= ~(blk - 1);
            if (!tbw) tbw = blk;
        }
        uint32_t addr = (g_ge[0xA0] & 0xFFFFFF) | ((g_ge[0xA8] & 0x0F0000) << 8);
        if ((addr & 0x0F000000u) == 0x04000000u) st_vramtex++;
        uint32_t key = (uint32_t)fmt | (uint32_t)tbw << 4 | (g_ge[0xC2] & 1) << 20;
        s->tw = tw; s->th = th; s->tpitch = tw; s->tscale = 1;
        int pitch, mw, mh;
        const uint32_t *rt = NULL;
        if ((addr & 0x0F000000u) == 0x04000000u) { gpu_drain(); rt = rb_target_texture(fb_key(addr), fmt, &pitch, &mw, &mh); }
        if (rt) {
            s->texels = rt; s->tpitch = pitch; s->tscale = g_gpu_scale;
            if (s->tw > mw) s->tw = mw;
            if (s->th > mh) s->th = mh;
        }
        else { s->texels = decode_texture(addr, fmt, tw, th, tbw ? tbw : tw, g_ge[0xC2] & 1, key); PHASE(0, 1); }
        if (!s->texels) { s->tex = 0; if (g_hide) { g_hide = 0; return 0; } }
        else if (!rt && g_last_hi) { s->thi = 1; s->tpre = g_last_pre; s->tpal = g_last_idx; s->tpitch = tw * 2; }
        s->tex_key = rt ? 0 : g_last_gen;   /* decoded textures: identifies this exact content */
        s->tfunc = g_ge[0xC9] & 7; s->talpha = (g_ge[0xC9] >> 8) & 1; s->tdouble = (g_ge[0xC9] >> 16) & 1;
        s->tenv = g_ge[0xCA] & 0xFFFFFF;
        /* pixel art: 2D (through-mode) draws always sample nearest so the 2x output stays
           sharp, even where the game asks for linear filtering; 3D keeps the game's choice */
        s->tlinear = through && !rt ? 0 : (g_ge[0xC6] >> 8) & 1;   /* a whole picture (the battle swirl): as the game asks */
        s->clamp_u = g_ge[0xC7] & 1; s->clamp_v = (g_ge[0xC7] >> 8) & 1;
    }
    s->blend = g_ge[0x21] & 1;
    s->bsrc = g_ge[0xDF] & 15; s->bdst = (g_ge[0xDF] >> 4) & 15; s->bop = (g_ge[0xDF] >> 8) & 7;
    s->sfix = g_ge[0xE0] & 0xFFFFFF; s->dfix = g_ge[0xE1] & 0xFFFFFF;
    s->atest = g_ge[0x22] & 1;
    s->afunc = g_ge[0xDB] & 7; s->aref = (g_ge[0xDB] >> 8) & 0xFF; s->amask = (g_ge[0xDB] >> 16) & 0xFF;
    s->stest = g_ge[0x24] & 1;
    s->sfunc = g_ge[0xDC] & 7; s->sref = (g_ge[0xDC] >> 8) & 0xFF; s->smask = (g_ge[0xDC] >> 16) & 0xFF;
    s->sop_fail = g_ge[0xDD] & 7; s->sop_zfail = (g_ge[0xDD] >> 8) & 7; s->sop_zpass = (g_ge[0xDD] >> 16) & 7;
    s->amask_write = g_ge[0xE9] & 0xFF;
    s->cmask_write = g_ge[0xE8] & 0xFFFFFF;
    s->ctest = g_ge[0x27] & 1;
    s->cfunc = g_ge[0xD8] & 3; s->cref = g_ge[0xD9] & 0xFFFFFF; s->cmask = g_ge[0xDA] & 0xFFFFFF;
#ifdef SO1_TRACE
    if (s->fog && !s->clear && (s->blend || s->atest)) {        /* the kinds of fogged draws the game makes */
        static uint32_t seen[64]; static int ns; int i;
        uint32_t k[12] = { s->blend, s->bsrc, s->bdst, s->bop, s->atest, s->afunc, s->aref & s->amask, s->ztest, s->zwrite, s->zfunc, s->tex, s->tfunc << 4 | s->talpha }, h = 0;
        for (i = 0; i < 12; i++) h = (h ^ k[i]) * 16777619u + 1;
        for (i = 0; i < ns && seen[i] != h; i++) ;
        if (i == ns && ns < 64) { seen[ns++] = h; LOG("FOGDRAW blend %d (%d/%d op %d) atest %d func %d ref %02X z test %d write %d func %d tex %d tfunc %X fix %06X/%06X fogcol %06X\n",
            k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8], k[9], k[10], k[11], s->sfix, s->dfix, s->fog_color); }
    }
#endif
    return 1;
}

/* ---- primitives ------------------------------------------------------------------- */
static GVert g_v[MAXV], g_out[MAXV * 3];

uint32_t g_gpu_prims;
/* the game may write framebuffer alpha (the PSP stencil) with the CPU, as the field
   depth maps are; once per frame and target, copy it over when VRAM's alpha changed.
   Only draws that test the stencil read it and only alpha clears write it (draws with
   the test off leave it alone), so the check waits for the first such draw: 3D scenes
   never pay for reading the framebuffer. */
static void sync_alpha_(const GState *s);
static unsigned st_alpha_late;         /* times VRAM had to get the depth map after all */
static void sync_alpha(const GState *s) {
    if (s->fb_psm != 3) return;
    if (s->clear ? !s->clear_alpha : !s->stest) return;
    PHASE_SAVE(0, 4); sync_alpha_(s); PHASE_RESTORE(0);
}
/* The field's depth map, as the game last wrote it into each framebuffer's alpha (the
   hook in hooks.c). The game copies all of it every frame; only rows that changed are
   taken, and the GE side takes the bytes from here, with a version telling whether
   there is anything new, instead of reading and hashing the framebuffer. Nothing else
   normally looks at those bytes, so VRAM gets them only when somebody is about to
   (g_vram_lazy, tested by mem_slow and span): writing every fourth byte of 522 KB
   took the console 4 ms a frame while a room scrolled. */
static struct AlphaPlane { uint32_t fb; volatile uint32_t ver; uint32_t pend; uint8_t px[480 * 272], late[272]; } g_plane[4];
static pthread_mutex_t g_alpha_m = PTHREAD_MUTEX_INITIALIZER;    /* px and late */
void gpu_alpha_write(void) {
    pthread_mutex_lock(&g_alpha_m);
    if (g_vram_lazy) {
        for (int i = 0; i < 4; i++) {
            struct AlphaPlane *p = &g_plane[i];
            if (!p->fb) continue;
            for (int y = 0; y < 272; y++) {
                if (!p->late[y]) continue;
                p->late[y] = 0;
                const uint8_t *q = p->px + y * 480;
                uint8_t *v = g_vram + (p->fb & (VRAM_SIZE - 1)) + (size_t)y * 2048;
#ifdef __ARM_NEON
                for (int x = 0; x < 480; x += 16, v += 64) {
                    __builtin_prefetch(v + 192);
                    uint8x16x4_t px = vld4q_u8(v);
                    px.val[3] = vld1q_u8(q + x);
                    vst4q_u8(v, px);
                }
#else
                for (int x = 0; x < 480; x++) v[x * 4 + 3] = q[x];
#endif
            }
        }
        __atomic_store_n(&g_vram_lazy, 0, __ATOMIC_RELEASE);
        st_alpha_late++;
    }
    pthread_mutex_unlock(&g_alpha_m);
}
static struct AlphaPlane *plane_find(uint32_t fb) {
    for (int i = 0; i < 4; i++) if (g_plane[i].fb == fb) return &g_plane[i];
    return NULL;
}
static int row_same(const uint8_t *a, const uint8_t *b) {     /* 480 bytes */
#ifdef __ARM_NEON
    for (int i = 0; i < 480; i += 96) {
        __builtin_prefetch(a + i + 128); __builtin_prefetch(b + i + 128);
        uint8x16_t d = veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i));
        for (int k = 16; k < 96; k += 16) d = vorrq_u8(d, veorq_u8(vld1q_u8(a + i + k), vld1q_u8(b + i + k)));
        const uint8x8_t h = vorr_u8(vget_low_u8(d), vget_high_u8(d));
        if (vget_lane_u64(vreinterpret_u64_u8(h), 0)) return 0;
    }
    return 1;
#else
    return !memcmp(a, b, 480);
#endif
}
/* game thread: rows of 480 depth bytes into the alpha of the 512-wide framebuffer at fb */
int gpu_field_alpha(uint32_t fb, const uint8_t *src, uint32_t sstride) {
    const uint32_t off = fb & (VRAM_SIZE - 1);
    if (off + 2048u * 272 > VRAM_SIZE) return 0;
    fb = fb_key(fb);
    struct AlphaPlane *p = plane_find(fb);
    int fresh = !p;
    if (!p) {
        static int next;
        if (g_vram_lazy) gpu_alpha_write();            /* the slot's last framebuffer keeps its bytes */
        p = &g_plane[next++ & 3]; p->fb = 0;
    }
    /* someone else may have written this memory since: then write all of it again */
    const uint32_t d = __atomic_exchange_n(&g_vram_dirty_h, 0, __ATOMIC_RELAXED);
    for (int k = 0; k < 4; k++) g_plane[k].pend |= d;
    const uint32_t bits = vram_bits(fb, 2048u * 272);
    if (p->pend & bits) fresh = 1;
    p->pend &= ~bits;
    int changed = 0;
    pthread_mutex_lock(&g_alpha_m);
    for (int y = 0; y < 272; y++, src += sstride) {
        uint8_t *q = p->px + y * 480;
        if (!fresh && row_same(src, q)) continue;
        changed = 1;
        memcpy(q, src, 480);
        p->late[y] = 1;
    }
    if (changed) __atomic_fetch_or(&g_vram_lazy, bits, __ATOMIC_RELEASE);
    __atomic_store_n(&p->fb, fb, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_alpha_m);
    if (changed) __atomic_store_n(&p->ver, p->ver + 1, __ATOMIC_RELEASE);
    return 1;
}
static void sync_alpha_(const GState *s) {
    static struct { uint32_t fb, hash, pend, pver; int frame, quiet; } c[8];
    static int next;
    int i;
    for (i = 0; i < 8; i++) if (c[i].fb == s->fb_addr) break;
    if (i == 8) { i = next++ & 7; c[i].fb = s->fb_addr; c[i].hash = 0; c[i].frame = -1; c[i].quiet = 0; c[i].pend = ~0u; c[i].pver = 0; }
    if (c[i].frame == g_present_n) return;
    c[i].frame = g_present_n;
    /* VRAM only changes through guest accesses and GE transfers, which mark the 64 KB
       pieces they touch. With none in this framebuffer, skip the read; after one, keep
       checking a few frames, as a write may still have been going on during the check
       (the mark comes before the write). */
    uint32_t dirty = __atomic_exchange_n(&g_vram_dirty, 0, __ATOMIC_RELAXED);
    for (int k = 0; k < 8; k++) c[k].pend |= dirty;   /* each target takes its own share */
    uint32_t bits = vram_bits(s->fb_addr, (uint32_t)s->fb_stride * 272 * 4);
    struct AlphaPlane *pl = s->fb_stride == 512 ? plane_find(s->fb_addr) : NULL;
    const uint32_t pv = pl ? __atomic_load_n(&pl->ver, __ATOMIC_ACQUIRE) : 0;
    const int pnew = pl && pv != c[i].pver;
    c[i].pver = pv;
    if (c[i].pend & bits) { c[i].pend &= ~bits; c[i].quiet = 0; }
    else if (pnew) {                    /* only the depth map changed: its bytes are at hand */
        c[i].hash = 0; c[i].quiet = 4;
        q_alpha(s->fb_addr, s->fb_stride, s->fb_psm, pl->px);
        return;
    }
    else if (c[i].quiet >= 4) return;
    else c[i].quiet++;
    const uint8_t *m = span(s->fb_addr, (size_t)s->fb_stride * 272 * 4);
    if (!m) return;
    /* one pass: gather the alpha bytes (packed four to a word) and hash them, four lanes */
    static uint32_t snap[480 * 272 / 4];
    uint32_t h0 = 2166136261u, h1 = 0x9E3779B9u, h2 = 0x85EBCA77u, h3 = 0xC2B2AE3Du;
    uint32_t *d = snap;
#ifdef __ARM_NEON
    {   /* 16 pixels a step: de-interleave, keep the alpha bytes, hash them as four words */
        uint32x4_t hv = vdupq_n_u32(0), pr = vdupq_n_u32(16777619u);
        hv = vsetq_lane_u32(h0, hv, 0); hv = vsetq_lane_u32(h1, hv, 1); hv = vsetq_lane_u32(h2, hv, 2); hv = vsetq_lane_u32(h3, hv, 3);
        for (int y = 0; y < 272; y++) {
            const uint8_t *r = m + (size_t)y * s->fb_stride * 4;
            for (int x = 0; x < 480; x += 16, r += 64, d += 4) {
                uint8x16x4_t px = vld4q_u8(r);
                uint32x4_t w = vreinterpretq_u32_u8(px.val[3]);
                vst1q_u32(d, w);
                hv = vmulq_u32(veorq_u32(hv, w), pr);
            }
        }
        h0 = vgetq_lane_u32(hv, 0); h1 = vgetq_lane_u32(hv, 1); h2 = vgetq_lane_u32(hv, 2); h3 = vgetq_lane_u32(hv, 3);
    }
    if (0)
#endif
    for (int y = 0; y < 272; y++) {
        const uint32_t *r = (const uint32_t *)(m + (size_t)y * s->fb_stride * 4);
        for (int x = 0; x < 480; x += 16, r += 16, d += 4) {
            uint32_t w0 = (r[0] >> 24) | (r[1] >> 24) << 8 | (r[2] >> 24) << 16 | (r[3] >> 24) << 24;
            uint32_t w1 = (r[4] >> 24) | (r[5] >> 24) << 8 | (r[6] >> 24) << 16 | (r[7] >> 24) << 24;
            uint32_t w2 = (r[8] >> 24) | (r[9] >> 24) << 8 | (r[10] >> 24) << 16 | (r[11] >> 24) << 24;
            uint32_t w3 = (r[12] >> 24) | (r[13] >> 24) << 8 | (r[14] >> 24) << 16 | (r[15] >> 24) << 24;
            d[0] = w0; d[1] = w1; d[2] = w2; d[3] = w3;
            h0 = (h0 ^ w0) * 16777619u; h1 = (h1 ^ w1) * 16777619u; h2 = (h2 ^ w2) * 16777619u; h3 = (h3 ^ w3) * 16777619u;
        }
    }
    uint32_t h = h0 ^ (h1 * 3u) ^ (h2 * 5u) ^ (h3 * 7u);
    if (h == c[i].hash) return;
    c[i].hash = h;
    q_alpha(s->fb_addr, s->fb_stride, s->fb_psm, (const uint8_t *)snap);
}


/* ---- the draw workers -----------------------------------------------------------
   3D draws are expensive per vertex (transform, lighting, clipping, culling) and the
   game waits for each frame's list, so the GE thread hands every draw, with all it
   needs, to two worker threads in turn and goes on reading commands. The workers
   compute in parallel and call the renderer strictly in command order (a shared turn
   counter). Each draw job carries copies of its vertices and indices, so a list is
   done as soon as it has been read and the game goes on while the workers draw;
   present waits for them, and anything else that talks to the renderer directly or
   lets the game change memory a queued draw reads drains them first. On by default on Vita; SO1_GEPIPE=0/1 forces it. */
enum { J_WRAP = 1, J_TRIS, J_SPRITES, J_PRIM3D, J_ALPHA, J_PRESENT, J_RUN };
typedef struct { uint32_t kind, size, seq, pad; } JHdr;          /* size includes the header */
typedef struct { GState s; VFmt f; int type, count, flat, cull, trace, xs, kmin;
                 uint32_t ioff, voff, matc; } JPrim;
/* + the transform state when it changed for this worker (xs 1: matrices, 2: all of it),
   then the draw's indices and vertices (from index kmin), copied:
   once a list is read the game may reuse its buffers while the draws are still queued */
/* a run of draws that share every bit of state (the world map's ground is ~3000 strips
   of 4 vertices a frame, 95% of them like the draw before): one job, its vertices back
   to back. + the transform state as above, uint16_t counts[RUN_DRAWS], vertices at voff */
#define RUN_DRAWS 512
#define RUN_BYTES (64u << 10)
#define RUN_VERTS 8192
typedef struct { GState s; VFmt f; int type, cull, flat, fast, xs, ndraw, nv; uint32_t coff, voff, matc; } JRun;
typedef struct { GState s; int n; } JVerts;                      /* + GVert[n] */
typedef struct { uint32_t fb; int stride, psm; } JAlpha;
typedef struct { uint32_t key; int stride, psm; } JPresent;
#define NWORK 2
#define QSIZE (6u << 20)
/* the GE thread stays at most QAHEAD bytes ahead of a worker (about a frame of the
   world map's draws: present waits for the whole backlog) */
#define QAHEAD (3u << 20)
typedef struct {
    uint8_t *q;
    uint32_t w, r;                              /* bytes written / consumed, wrapping */
    int sleep;
    pthread_mutex_t m; pthread_cond_t cv;
    XState X;                                   /* worker's copy */
    uint32_t mat_gen, rest_gen;                 /* generations of Xp last sent to it (GE thread) */
    uint32_t kicked;                            /* w when it was last woken (GE thread) */
    RawV *raw; TV *tv; GVert *v, *out;          /* scratch, MAXV vertices */
    uint8_t *behind, *need, *tflag; int (*tix)[4];
} Worker;
static Worker g_wk[NWORK];
static int g_pipe = -1, g_next_wk;
/* draw workers in use: one by default (two measured the same on the console, and one
   leaves a core to the game), SO1_GEWORKERS=2 for two */
volatile int g_nwork = 1;
static uint32_t g_seq, g_turn;                  /* next job number (GE thread) / next to reach the renderer */
static int g_drainwait;
static pthread_mutex_t g_dm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_dcv = PTHREAD_COND_INITIALIZER;
static struct { void *px; uint32_t seq; } *g_grave;   /* texels freed while queued draws may use them */
static int g_grave_n, g_grave_cap;
#define LD(x) __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define ST(x, v) __atomic_store_n(&(x), (v), __ATOMIC_SEQ_CST)

#ifdef SO1_PROF
/* profiling build: where the GE thread and the draw workers spend their time */
uint64_t g_pq[8];   /* 0 turn-wait us, 1 turn-wait sleeps, 2 q_room wait us, 3 drain wait us, 4 job us, 5 jobs, 6 present wait us, 7 alpha import us */
#define PQ_T0 uint64_t pq_t0 = host_time_us()
#define PQ_ADD(i) __atomic_fetch_add(&g_pq[i], host_time_us() - pq_t0, __ATOMIC_RELAXED)
#define PQ_INC(i) __atomic_fetch_add(&g_pq[i], 1, __ATOMIC_RELAXED)
#else
#define PQ_T0 ((void)0)
#define PQ_ADD(i) ((void)0)
#define PQ_INC(i) ((void)0)
#endif
#ifdef SO1_PROF
/* this thread's phase slot: 1 + worker index, 0 elsewhere (VitaSDK has no working __thread) */
volatile int g_phase[3];
static pthread_t g_wk_th[2]; static int g_wk_th_n;
static int t_wslot_get(void) {
    pthread_t me = pthread_self();
    for (int i = 0; i < g_wk_th_n; i++) if (pthread_equal(me, g_wk_th[i])) return i + 1;
    return 0;
}
#define t_wslot t_wslot_get()
#else
#define t_wslot_get() 0
#endif
static void turn_wait(uint32_t seq) {
#ifdef SO1_PROF
    int ws = t_wslot; if (ws) g_phase[ws] = 2;
#endif
    if (LD(g_turn) != seq) {
        PQ_T0;
        for (int k = 0; LD(g_turn) != seq; k++) if (k > 256) { host_sleep_us(0); PQ_INC(1); }
        PQ_ADD(0);
    }
#ifdef SO1_PROF
    if (ws) g_phase[ws] = 3;
#endif
}
static void turn_next(uint32_t seq) {
#ifdef SO1_PROF
    int ws = t_wslot; if (ws) g_phase[ws] = 1;
#endif
    ST(g_turn, seq + 1);
}

static void w_prim3d(Worker *wk, uint32_t seq, GState s, const VFmt *fp, int type, int count, const uint8_t *vbuf,
                     const uint8_t *ibuf, int kmin, uint32_t matc, int flat, int cull, int trace, int last) {
    const XState *xs = &wk->X;
    RawV *g_raw = wk->raw; TV *g_tv = wk->tv;
    uint8_t *behind = wk->behind, *need = wk->need, *tflag = wk->tflag;
    int (*tix)[4] = wk->tix;
    const VFmt f = *fp;
    if (count <= 0) { if (last) { turn_wait(seq); turn_next(seq); } return; }
    for (int i = 0; i < count; i++) {
        int k = i;
        if (f.idx == 1) k = ibuf[i];
        else if (f.idx == 2) { uint16_t v; memcpy(&v, ibuf + i * 2, 2); k = v; }
        else if (f.idx == 3) { uint32_t v; memcpy(&v, ibuf + i * 4, 4); k = (int)v; }
        const uint8_t *vp = vbuf + (size_t)(k - kmin) * (size_t)f.size * (size_t)f.morph;
        read_raw(&f, vp, &g_raw[i], matc);
        xf_pos(xs, &g_raw[i], &g_tv[i]);
    }
    if (trace) for (int i = 0; i < count && i < 4; i++)
        LOG("    clip %.2f,%.2f,%.2f,%.2f\n", g_tv[i].x, g_tv[i].y, g_tv[i].z, g_tv[i].w);
    int n = 0;
    if (type == 6) {                                    /* sprites: corners transformed, no clipping */
        for (int i = 0; i < count; i++) { xf_attr(xs, &g_raw[i], &g_tv[i]); project(xs, &g_tv[i], &wk->v[i]); }
        turn_wait(seq); rb_sprites(&s, wk->v, count & ~1); if (last) turn_next(seq);
        return;
    }
    memset(need, 0, count > 0 && count <= MAXV ? (size_t)count : 0);
    for (int i = 0; i < count; i++) {
        behind[i] = g_tv[i].z < -g_tv[i].w;
        if (!behind[i]) project_pos(xs, &g_tv[i], &wk->v[i]);
    }
    /* culling: CULL 1 (counter-clockwise in the PSP's y-up space) keeps faces that are
       clockwise on the y-down screen (area > 0 below), CULL 0 the others. Checked on
       the world map, whose ground disappears with the rule the other way round. */
    int ntri = type == 3 ? count / 3 : count - 2;
    if (ntri < 0) ntri = 0;
    float sx0 = (float)s.sx1, sy0 = (float)s.sy1, sx1 = (float)(s.sx2 + 1), sy1 = (float)(s.sy2 + 1);
    /* pass 1: which triangles are drawn (1 = as is, 2 = needs near clipping) */
    for (int t = 0; t < ntri; t++) {
        int i0, i1, i2;
        if (type == 3) { i0 = 3 * t; i1 = i0 + 1; i2 = i0 + 2; }
        else if (type == 4) { i0 = t; i1 = t + 1; i2 = t + 2; if (t & 1) { int x = i0; i0 = i1; i1 = x; } }  /* keep strip winding */
        else { i0 = 0; i1 = t + 1; i2 = t + 2; }
        int pv = type == 4 ? t + 2 : i2;                  /* provoking vertex for flat shading */
        tix[t][0] = i0; tix[t][1] = i1; tix[t][2] = i2; tix[t][3] = pv;
        tflag[t] = 0;
        if (!behind[i0] && !behind[i1] && !behind[i2]) {
            const GVert *a = &wk->v[i0], *b = &wk->v[i1], *c = &wk->v[i2];
            if (cull) {
                float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
                if ((cull == 2 && area < 0) || (cull == 1 && area > 0)) { st_culled++; continue; }
            }
            float mnx = fminf(a->x, fminf(b->x, c->x)), mxx = fmaxf(a->x, fmaxf(b->x, c->x));
            float mny = fminf(a->y, fminf(b->y, c->y)), mxy = fmaxf(a->y, fmaxf(b->y, c->y));
            if (mxx <= sx0 || mnx >= sx1 || mxy <= sy0 || mny >= sy1) continue;      /* off the scissor box */
            tflag[t] = 1;
        } else {
            if (behind[i0] && behind[i1] && behind[i2]) continue;
            tflag[t] = 2;
        }
        need[i0] = need[i1] = need[i2] = 1;
        if (flat) need[pv] = 1;
    }
    /* pass 2: colours, texture coordinates and fog for the vertices still needed */
    for (int i = 0; i < count; i++) {
        if (!need[i]) continue;
        xf_attr(xs, &g_raw[i], &g_tv[i]);
        if (!behind[i]) project_attr(xs, &g_tv[i], &wk->v[i]);
    }
    /* pass 3: emit */
    for (int t = 0; t < ntri; t++) {
        if (!tflag[t]) continue;
        int i0 = tix[t][0], i1 = tix[t][1], i2 = tix[t][2], pv = tix[t][3];
        GVert pg[4];
        int m;
        if (tflag[t] == 1) {
            pg[0] = wk->v[i0]; pg[1] = wk->v[i1]; pg[2] = wk->v[i2];
            if (flat) pg[0].c = pg[1].c = pg[2].c = wk->v[pv].c;
            m = 3;
        } else {
            TV tri[3] = { g_tv[i0], g_tv[i1], g_tv[i2] }, poly[4];
            if (flat) for (int k = 0; k < 3; k++) memcpy(tri[k].c, g_tv[pv].c, sizeof tri[k].c);
            m = clip_near(tri, poly);
            st_clipped++;
            if (m < 3) continue;
            for (int k = 0; k < m; k++) project(xs, &poly[k], &pg[k]);
            if (cull) {
                float area = (pg[1].x - pg[0].x) * (pg[2].y - pg[0].y) - (pg[2].x - pg[0].x) * (pg[1].y - pg[0].y);
                if ((cull == 2 && area < 0) || (cull == 1 && area > 0)) { st_culled++; continue; }
            }
        }
        for (int k = 1; k + 1 < m; k++) {
            if (n + 3 > MAXV * 3) break;
            wk->out[n++] = pg[0]; wk->out[n++] = pg[k]; wk->out[n++] = pg[k + 1];
        }
    }
    turn_wait(seq);
    if (n) rb_triangles(&s, wk->out, n);
    if (last) turn_next(seq);
}

/* ---- runs ------------------------------------------------------------------------
   The common 3D draw: float vertices, at most directional diffuse lights, plain texture
   coordinates. Every vertex is one 4x4 matrix away from what the backend wants, x w,
   y w, w and the fog factor, so nothing is divided and the GPU clips. */
typedef struct {
    float R[4][4];                              /* position (x, y, z, 1) -> x w, y w, w, fog */
    float box[4];                               /* times w: outcode limits -sx0, -sy0, sx1, sy1 */
    int strict;                                 /* the near plane is not at depth 1: the renderer can't clip to it */
    float nk, nb;                               /* behind the near plane: w nk + nb < 0 */
    float us, uo, vs, vo;
    int lit, hasc, vary;                        /* vary: the colour depends on the vertex colour */
    uint32_t cc;                                /* the colour when it does not (no normals) */
    float A[4], B[4];                           /* colour = A + vertex colour B, 0..255 */
    int nl;                                     /* lights, when vertices have normals */
    int hasE;                                   /* some E is not 0 */
    float Nq[3][4];                             /* N, for vector loads */
    float N[3][3], L[4][3], D[4][4], E[4][4];   /* + max(0, N.L) (D + vertex colour E) */
} Fast;

static void fast_setup(const XState *xs, const JRun *r, const RbBatch *b, Fast *o) {
    const GState *s = &r->s;
    for (int k = 0; k < 4; k++) {
        o->R[k][0] = xs->C[4 * k] * xs->vxs + xs->C[4 * k + 3] * xs->vxc;
        o->R[k][1] = xs->C[4 * k + 1] * xs->vys + xs->C[4 * k + 3] * xs->vyc;
        o->R[k][2] = xs->C[4 * k + 3];
        o->R[k][3] = xs->fog ? xs->WV[3 * k + 2] * xs->fog2 : 0;
    }
    o->R[3][3] = xs->fog ? (xs->WV[11] + xs->fog1) * xs->fog2 : 1;
    o->box[0] = -(float)s->sx1; o->box[1] = -(float)s->sy1; o->box[2] = (float)(s->sx2 + 1); o->box[3] = (float)(s->sy2 + 1);
    const float zn = xs->vzc - xs->vzs;         /* depth of the near plane; battles use 57344 */
    o->strict = fabsf(zn - 65535) >= 64;
    o->nk = (o->strict ? zn / 65535 : 1) - s->zA; o->nb = -s->zB;
    o->us = xs->us * xs->tw * b->us; o->uo = xs->uo * xs->tw * b->us + b->uo;
    o->vs = xs->vs * xs->th * b->vs; o->vo = xs->vo * xs->th * b->vs;
    o->lit = xs->light; o->hasc = r->f.col != 0; o->nl = 0; o->hasE = 0;
    memset(o->Nq, 0, sizeof o->Nq);
    o->vary = o->hasc;
    o->cc = r->matc;
    if (!xs->light) return;
    const uint32_t upd = o->hasc ? (uint32_t)xs->upd : 0;
    for (int i = 0; i < 3; i++) {
        float amb = xs->gam[i];
        for (int l = 0; l < xs->nl; l++) amb += xs->l[l].lac[i];
        o->A[i] = 255 * (xs->mec[i] + (upd & 1 ? 0 : xs->mac[i] * amb));
        o->B[i] = upd & 1 ? amb : 0;
    }
    o->A[3] = upd & 1 ? 0 : 255 * xs->mac[3] * xs->gam[3];
    o->B[3] = upd & 1 ? xs->gam[3] : 0;
    o->vary = (upd & 3) != 0;
    if (r->f.nrm) {
        const float sg = xs->reverse ? -1 : 1;
        for (int k = 0; k < 3; k++) for (int c = 0; c < 3; c++) o->Nq[k][c] = o->N[k][c] = xs->W[3 * k + c] * sg;
        o->nl = xs->nl; o->hasE = (upd & 2) != 0;
        for (int l = 0; l < xs->nl; l++) {
            memcpy(o->L[l], xs->l[l].L, 12);
            for (int i = 0; i < 3; i++) {
                o->D[l][i] = upd & 2 ? 0 : 255 * xs->l[l].ldc[i] * xs->mdc[i];
                o->E[l][i] = upd & 2 ? xs->l[l].ldc[i] : 0;
            }
            o->D[l][3] = o->E[l][3] = 0;
        }
    }
    if (!o->vary && !o->nl) {
        o->cc = 0;
        for (int i = 0; i < 4; i++) { float x = o->A[i]; x = x < 0 ? 0 : x > 255 ? 255 : x; o->cc |= (uint32_t)(x + 0.5f) << (8 * i); }
    }
}

static inline uint32_t r_col_(const Fast *o, const VFmt *f, const uint8_t *vp) {
    uint32_t vc = 0xFFFFFFFFu, c = 0;
    if (o->hasc) memcpy(&vc, vp + f->o_col, 4);
    if (!o->lit) return o->hasc ? vc : o->cc;
    if (!o->vary && !o->nl) return o->cc;
    float q[4], b[4];
    for (int i = 0; i < 4; i++) { b[i] = (float)((vc >> (8 * i)) & 255); q[i] = o->A[i] + b[i] * o->B[i]; }
    if (o->nl) {
        float n[3], w[3];
        memcpy(n, vp + f->o_nrm, 12);
        for (int k = 0; k < 3; k++) w[k] = n[0] * o->N[0][k] + n[1] * o->N[1][k] + n[2] * o->N[2][k];
        float l2 = dot3(w, w), il = l2 > 0 ? 1.0f / sqrtf(l2) : 0;
        for (int l = 0; l < o->nl; l++) {
            float d = dot3(w, o->L[l]) * il;
            if (d > 0) for (int i = 0; i < 3; i++) q[i] += d * (o->D[l][i] + b[i] * o->E[l][i]);
        }
    }
    for (int i = 0; i < 4; i++) { float x = q[i] < 0 ? 0 : q[i] > 255 ? 255 : q[i]; c |= (uint32_t)(x + 0.5f) << (8 * i); }
    return c;
}
/* n vertices: positions, colours, fog and outcodes (one bit per plane they lie outside) */
static void fast_verts_c(const Fast *o, const VFmt *f, const uint8_t *vp, int n, RbPos *pos, uint32_t *col, float *fog, uint32_t *oc) {
    for (int i = 0; i < n; i++, vp += f->size) {
        float p[3], t[2] = { 0, 0 }, v[4];
        memcpy(p, vp + f->o_pos, 12);
        if (f->tc) memcpy(t, vp + f->o_tc, 8);
        for (int c = 0; c < 4; c++) v[c] = p[0] * o->R[0][c] + p[1] * o->R[1][c] + p[2] * o->R[2][c] + o->R[3][c];
        pos[i].x = v[0]; pos[i].y = v[1]; pos[i].w = v[2];
        pos[i].u = t[0] * o->us + o->uo; pos[i].v = t[1] * o->vs + o->vo;
        fog[i] = v[3];
        oc[i] = (uint32_t)(v[0] + v[2] * o->box[0] < 0) | (uint32_t)(v[1] + v[2] * o->box[1] < 0) << 1 | (uint32_t)(v[2] * o->box[2] - v[0] < 0) << 2
              | (uint32_t)(v[2] * o->box[3] - v[1] < 0) << 3 | (uint32_t)(v[2] * o->nk + o->nb < 0) << 4;
        uint32_t c = r_col_(o, f, vp);
        col[i] = c;
    }
}
/* The same in two steps, four vertices at a time: positions, fog and outcodes of all,
   then texture coordinates and colours of the draws that show (on the world map more
   than half of the ground's triangles face away or lie outside). SO1_NEONCHECK builds
   compare the result with fast_verts_c. */
#ifdef __ARM_NEON
static inline __attribute__((always_inline)) void load_xyz4(const uint8_t *p, int size, float32x4_t *x, float32x4_t *y, float32x4_t *z) {
    const float32x4x2_t a = vtrnq_f32(vld1q_f32((const float *)p), vld1q_f32((const float *)(p + size)));
    const float32x4x2_t b = vtrnq_f32(vld1q_f32((const float *)(p + 2 * size)), vld1q_f32((const float *)(p + 3 * size)));
    *x = vcombine_f32(vget_low_f32(a.val[0]), vget_low_f32(b.val[0]));
    *y = vcombine_f32(vget_low_f32(a.val[1]), vget_low_f32(b.val[1]));
    *z = vcombine_f32(vget_high_f32(a.val[0]), vget_high_f32(b.val[0]));
}
/* vp: n vertices, readable for 4 bytes more */
static void fast_pos(const Fast *o, const VFmt *f, const uint8_t *vp, int n, RbPos *pos, float *fog, uint32_t *oc) {
    const float32x4_t R0 = vld1q_f32(o->R[0]), R1 = vld1q_f32(o->R[1]), R2 = vld1q_f32(o->R[2]);
    const float32x4_t Tx = vdupq_n_f32(o->R[3][0]), Ty = vdupq_n_f32(o->R[3][1]), Tw = vdupq_n_f32(o->R[3][2]), Tf = vdupq_n_f32(o->R[3][3]);
    const float32x4_t box = vld1q_f32(o->box), nb = vdupq_n_f32(o->nb);
    const float32x2_t nk = vdup_n_f32(o->nk);
    const int size = f->size;
    uint8_t tmp[4 * 64 + 16];
    RbPos tp[4]; float tf[4]; uint32_t to[4];
    vp += f->o_pos;
    for (int i = 0; i < n; i += 4, vp += 4 * size) {
        const uint8_t *q = vp;
        RbPos *d = pos + i;
        float *df = fog + i; uint32_t *dc = oc + i;
        const int part = n - i < 4;
        if (part) {                             /* the last one to three */
            for (int k = 0; k < 4; k++) memcpy(tmp + k * size, vp + (k < n - i ? k : 0) * size, 12);
            q = tmp; d = tp; df = tf; dc = to;
        }
        __builtin_prefetch(q + 4 * size + 64); __builtin_prefetch(q + 4 * size + 96);
        float32x4_t x, y, z;
        load_xyz4(q, size, &x, &y, &z);
        float32x4x3_t v;
        v.val[0] = vmlaq_lane_f32(Tx, x, vget_low_f32(R0), 0);
        v.val[1] = vmlaq_lane_f32(Ty, x, vget_low_f32(R0), 1);
        v.val[2] = vmlaq_lane_f32(Tw, x, vget_high_f32(R0), 0);
        float32x4_t g = vmlaq_lane_f32(Tf, x, vget_high_f32(R0), 1);
        v.val[0] = vmlaq_lane_f32(v.val[0], y, vget_low_f32(R1), 0);
        v.val[1] = vmlaq_lane_f32(v.val[1], y, vget_low_f32(R1), 1);
        v.val[2] = vmlaq_lane_f32(v.val[2], y, vget_high_f32(R1), 0);
        g = vmlaq_lane_f32(g, y, vget_high_f32(R1), 1);
        v.val[0] = vmlaq_lane_f32(v.val[0], z, vget_low_f32(R2), 0);
        v.val[1] = vmlaq_lane_f32(v.val[1], z, vget_low_f32(R2), 1);
        v.val[2] = vmlaq_lane_f32(v.val[2], z, vget_high_f32(R2), 0);
        g = vmlaq_lane_f32(g, z, vget_high_f32(R2), 1);
        const float32x4_t e0 = vmlaq_lane_f32(v.val[0], v.val[2], vget_low_f32(box), 0);
        const float32x4_t e1 = vmlaq_lane_f32(v.val[1], v.val[2], vget_low_f32(box), 1);
        const float32x4_t e2 = vsubq_f32(vmulq_lane_f32(v.val[2], vget_high_f32(box), 0), v.val[0]);
        const float32x4_t e3 = vsubq_f32(vmulq_lane_f32(v.val[2], vget_high_f32(box), 1), v.val[1]);
        const float32x4_t e4 = vmlaq_lane_f32(nb, v.val[2], nk, 0);
        vst1q_f32(df, g);
        vst3q_lane_f32(&d[0].x, v, 0); vst3q_lane_f32(&d[1].x, v, 1);
        vst3q_lane_f32(&d[2].x, v, 2); vst3q_lane_f32(&d[3].x, v, 3);
        uint32x4_t c = vshrq_n_u32(vreinterpretq_u32_f32(e4), 31);
        c = vsliq_n_u32(vshrq_n_u32(vreinterpretq_u32_f32(e3), 31), c, 1);
        c = vsliq_n_u32(vshrq_n_u32(vreinterpretq_u32_f32(e2), 31), c, 1);
        c = vsliq_n_u32(vshrq_n_u32(vreinterpretq_u32_f32(e1), 31), c, 1);
        c = vsliq_n_u32(vshrq_n_u32(vreinterpretq_u32_f32(e0), 31), c, 1);
        vst1q_u32(dc, c);
        if (part) for (int k = 0; k < n - i; k++) { pos[i + k] = tp[k]; fog[i + k] = tf[k]; oc[i + k] = to[k]; }
    }
}
/* texture coordinates and colours; pos gets only its u and v */
static void fast_attr(const Fast *o, const VFmt *f, const uint8_t *vp, int n, RbPos *pos, uint32_t *col) {
    const int size = f->size, on = f->o_nrm, ocl = f->o_col, ot = f->o_tc, nl = o->nl, hasc = o->hasc;
    const float32x2_t ts = { o->us, o->vs }, to = { o->uo, o->vo };
    if (f->tc) {
        const uint8_t *q = vp + ot;
        int i = 0;
        for (; i + 2 <= n; i += 2, q += 2 * size) {
            const float32x4_t t = vmlaq_f32(vcombine_f32(to, to), vcombine_f32(vld1_f32((const float *)q), vld1_f32((const float *)(q + size))), vcombine_f32(ts, ts));
            vst1_f32(&pos[i].u, vget_low_f32(t)); vst1_f32(&pos[i + 1].u, vget_high_f32(t));
        }
        if (i < n) vst1_f32(&pos[i].u, vmla_f32(to, vld1_f32((const float *)q), ts));
    } else for (int i = 0; i < n; i++) vst1_f32(&pos[i].u, to);
    if (!o->lit && hasc) { for (int i = 0; i < n; i++) memcpy(&col[i], vp + i * size + ocl, 4); return; }
    if (!o->lit || (!o->vary && !nl)) { for (int i = 0; i < n; i++) col[i] = o->cc; return; }
    const float32x4_t A = vld1q_f32(o->A), B = vld1q_f32(o->B), top = vdupq_n_f32(255), half = vdupq_n_f32(0.5f), zero = vdupq_n_f32(0);
    const float32x4_t N0 = vld1q_f32(o->Nq[0]), N1 = vld1q_f32(o->Nq[1]), N2 = vld1q_f32(o->Nq[2]);
    const uint32x4_t ff = vdupq_n_u32(255);
    uint8_t tmp[4 * 64 + 16];
    for (int i = 0; i < n; i += 4, vp += 4 * size) {
        const uint8_t *q = vp;
        if (n - i < 4) { for (int k = 0; k < 4; k++) memcpy(tmp + k * size, vp + (k < n - i ? k : 0) * size, (size_t)size); q = tmp; }
        float32x4_t b[4] = { top, top, top, top }, c[4];
        if (hasc) {
            uint32x4_t k = vdupq_n_u32(0);
            k = vld1q_lane_u32((const uint32_t *)(q + ocl), k, 0); k = vld1q_lane_u32((const uint32_t *)(q + size + ocl), k, 1);
            k = vld1q_lane_u32((const uint32_t *)(q + 2 * size + ocl), k, 2); k = vld1q_lane_u32((const uint32_t *)(q + 3 * size + ocl), k, 3);
            b[0] = vcvtq_f32_u32(vandq_u32(k, ff)); b[1] = vcvtq_f32_u32(vandq_u32(vshrq_n_u32(k, 8), ff));
            b[2] = vcvtq_f32_u32(vandq_u32(vshrq_n_u32(k, 16), ff)); b[3] = vcvtq_f32_u32(vshrq_n_u32(k, 24));
        }
        c[0] = vmlaq_lane_f32(vdupq_lane_f32(vget_low_f32(A), 0), b[0], vget_low_f32(B), 0);
        c[1] = vmlaq_lane_f32(vdupq_lane_f32(vget_low_f32(A), 1), b[1], vget_low_f32(B), 1);
        c[2] = vmlaq_lane_f32(vdupq_lane_f32(vget_high_f32(A), 0), b[2], vget_high_f32(B), 0);
        c[3] = vmlaq_lane_f32(vdupq_lane_f32(vget_high_f32(A), 1), b[3], vget_high_f32(B), 1);
        if (nl) {
            float32x4_t x, y, z;
            load_xyz4(q + on, size, &x, &y, &z);
            float32x4_t wx = vmulq_lane_f32(x, vget_low_f32(N0), 0), wy = vmulq_lane_f32(x, vget_low_f32(N0), 1), wz = vmulq_lane_f32(x, vget_high_f32(N0), 0);
            wx = vmlaq_lane_f32(wx, y, vget_low_f32(N1), 0); wy = vmlaq_lane_f32(wy, y, vget_low_f32(N1), 1); wz = vmlaq_lane_f32(wz, y, vget_high_f32(N1), 0);
            wx = vmlaq_lane_f32(wx, z, vget_low_f32(N2), 0); wy = vmlaq_lane_f32(wy, z, vget_low_f32(N2), 1); wz = vmlaq_lane_f32(wz, z, vget_high_f32(N2), 0);
            float32x4_t l2 = vmulq_f32(wx, wx);
            l2 = vmlaq_f32(l2, wy, wy); l2 = vmlaq_f32(l2, wz, wz);
            l2 = vmaxq_f32(l2, vdupq_n_f32(1e-30f));
            float32x4_t il = vrsqrteq_f32(l2);
            il = vmulq_f32(il, vrsqrtsq_f32(vmulq_f32(l2, il), il));
            il = vmulq_f32(il, vrsqrtsq_f32(vmulq_f32(l2, il), il));
            for (int l = 0; l < nl; l++) {
                const float *L = o->L[l], *D = o->D[l], *E = o->E[l];
                float32x4_t d = vmulq_n_f32(wx, L[0]);
                d = vmlaq_n_f32(d, wy, L[1]); d = vmlaq_n_f32(d, wz, L[2]);
                d = vmaxq_f32(vmulq_f32(d, il), zero);
                if (o->hasE) for (int k = 0; k < 3; k++) c[k] = vmlaq_f32(c[k], vmlaq_n_f32(vdupq_n_f32(D[k]), b[k], E[k]), d);
                else { c[0] = vmlaq_n_f32(c[0], d, D[0]); c[1] = vmlaq_n_f32(c[1], d, D[1]); c[2] = vmlaq_n_f32(c[2], d, D[2]); }
            }
        }
        /* (the conversion takes what is below 0 as 0) */
        uint32x4_t r = vcvtq_u32_f32(vaddq_f32(vminq_f32(c[0], top), half)), g = vcvtq_u32_f32(vaddq_f32(vminq_f32(c[1], top), half));
        const uint32x4_t u = vcvtq_u32_f32(vaddq_f32(vminq_f32(c[2], top), half)), w = vcvtq_u32_f32(vaddq_f32(vminq_f32(c[3], top), half));
        r = vsliq_n_u32(r, g, 8); g = vsliq_n_u32(u, w, 8); r = vsliq_n_u32(r, g, 16);
        if (n - i < 4) { uint32_t t[4]; vst1q_u32(t, r); for (int k = 0; k < n - i; k++) col[i + k] = t[k]; }
        else vst1q_u32(col + i, r);
    }
}
#else
static void fast_pos(const Fast *o, const VFmt *f, const uint8_t *vp, int n, RbPos *pos, float *fog, uint32_t *oc) {
    static uint32_t c[RUN_VERTS];
    fast_verts_c(o, f, vp, n, pos, c, fog, oc);
}
static void fast_attr(const Fast *o, const VFmt *f, const uint8_t *vp, int n, RbPos *pos, uint32_t *col) {
    for (int i = 0; i < n; i++, vp += f->size) {
        float t[2] = { 0, 0 };
        if (f->tc) memcpy(t, vp + f->o_tc, 8);
        pos[i].u = t[0] * o->us + o->uo; pos[i].v = t[1] * o->vs + o->vo;
        col[i] = r_col_(o, f, vp);
    }
}
#endif

static void w_run(Worker *wk, uint32_t seq, const JRun *r, const uint16_t *cnt, const uint8_t *vp) {
    const XState *xs = &wk->X;
    RbBatch b;
    const int type = r->type;
    turn_wait(seq);
    if (!r->fast || !rb_batch(&r->s, r->nv, r->nv * 3, &b)) {
    slow:
        for (int d = 0; d < r->ndraw; d++) {
            w_prim3d(wk, seq, r->s, &r->f, type, cnt[d], vp, NULL, 0, r->matc, r->flat, r->cull, 0, 0);
            vp += (size_t)cnt[d] * (size_t)r->f.size;
        }
        turn_next(seq);
        return;
    }
    Fast o;
    fast_setup(xs, r, &b, &o);
    static uint32_t ocb[RUN_VERTS];             /* only touched in turn */
    PHASE(t_wslot_get(), 5);
    fast_pos(&o, &r->f, vp, r->nv, b.pos, b.fog, ocb);
    PHASE(t_wslot_get(), 6);
    static struct { int in, out, n; } keep[RUN_DRAWS];   /* stretches of vertices that stay */
    int nk = 0;
    int in = 0, nv = 0, ni = 0;                 /* vertices read, kept; indices */
    uint16_t *ix = b.idx;
    const int cull = r->cull;
    for (int d = 0; d < r->ndraw; d++) {
        const int c = cnt[d], ntri = type == 3 ? c / 3 : c - 2, ni0 = ni;
        const RbPos *p = b.pos + in;
        const uint32_t *oc = ocb + in, base = b.base + (uint32_t)nv;
        for (int t = 0; t < ntri; t++) {
            int i0, i1, i2;
            if (type == 4) { i0 = t + (t & 1); i1 = t + 1 - (t & 1); i2 = t + 2; }       /* keep strip winding */
            else if (type == 3) { i0 = 3 * t; i1 = i0 + 1; i2 = i0 + 2; }
            else { i0 = 0; i1 = t + 1; i2 = t + 2; }
            if (oc[i0] & oc[i1] & oc[i2]) continue;
            if (o.strict && ((oc[i0] | oc[i1] | oc[i2]) & 16)) goto slow;     /* nothing handed over yet: clip it exactly */
            if (cull) {          /* the sign of the homogeneous determinant is the facing on screen */
                const RbPos *a = p + i0, *e = p + i1, *g = p + i2;
                const float det = a->x * (e->y * g->w - g->y * e->w) - a->y * (e->x * g->w - g->x * e->w) + a->w * (e->x * g->y - g->x * e->y);
                if (cull == 2 ? det < 0 : det > 0) { st_culled++; continue; }
            }
            ix[ni] = (uint16_t)(base + (uint32_t)i0); ix[ni + 1] = (uint16_t)(base + (uint32_t)i1); ix[ni + 2] = (uint16_t)(base + (uint32_t)i2);
            ni += 3;
        }
        if (ni != ni0) {                        /* keep only the vertices of draws that show */
            if (nv != in) {
                RbPos *pd = b.pos + nv; float *fd = b.fog + nv; const float *fs = b.fog + in;
                for (int k = 0; k < c; k++) { pd[k].x = p[k].x; pd[k].y = p[k].y; pd[k].w = p[k].w; fd[k] = fs[k]; }
            }
            if (nk && keep[nk - 1].in + keep[nk - 1].n == in) keep[nk - 1].n += c;
            else { keep[nk].in = in; keep[nk].out = nv; keep[nk].n = c; nk++; }
            nv += c;
        }
        in += c;
    }
    PHASE(t_wslot_get(), 5);
    for (int k = 0; k < nk; k++) fast_attr(&o, &r->f, vp + (size_t)keep[k].in * (size_t)r->f.size, keep[k].n, b.pos + keep[k].out, b.col + keep[k].out);
#ifdef SO1_NEONCHECK
    {   static RbPos cp[RUN_VERTS]; static uint32_t cc[RUN_VERTS], co[RUN_VERTS]; static float cf[RUN_VERTS];
        static unsigned nchk, boc, bcol, nkept, kinds[8]; static float mp, mf;
        fast_verts_c(&o, &r->f, vp, r->nv, cp, cc, cf, co);
        for (int i = 0; i < r->nv; i++) if (co[i] != ocb[i]) boc++;
        kinds[(o.nl > 0) | (o.hasc != 0) << 1 | (o.hasE != 0) << 2]++;
        nchk += (unsigned)r->nv;
        for (int q = 0; q < nk; q++) for (int k = 0; k < keep[q].n; k++) {
            const int i = keep[q].in + k, j = keep[q].out + k;
            for (int z = 0; z < 5; z++) { float x = ((float *)&cp[i])[z], y = ((float *)&b.pos[j])[z], e = fabsf(x - y) / (1 + fabsf(x)); if (!(e <= mp)) mp = e; }
            float e = fabsf(cf[i] - b.fog[j]); if (!(e <= mf)) mf = e;
            for (int z = 0; z < 32; z += 8) { int v = (int)((cc[i] >> z) & 255) - (int)((b.col[j] >> z) & 255); bcol += v > 1 || v < -1; }
            nkept++;
        }
        static unsigned runs;
        if (++runs % 3000 == 0) LOG("NEONCHECK %u verts, %u kept: pos err %g fog err %g outcodes %u colours %u; runs by kind (1 normals 2 colour 4 E): %u %u %u %u %u %u %u %u\n",
            nchk, nkept, mp, mf, boc, bcol, kinds[0], kinds[1], kinds[2], kinds[3], kinds[4], kinds[5], kinds[6], kinds[7]);
    }
#endif
    rb_batch_done(nv, ni);
    turn_next(seq);
}

/* scan-out: the shown target into the display (any thread, in command order) */
static void present_now(uint32_t key, int stride, int psm) {
    int pitch = 0, S = g_gpu_scale;
    uint64_t t0 = host_time_us();
    const uint32_t *px = rb_display(key, stride, psm, &pitch);
    if (px) host_present_rgba(px, pitch, 480 * S, 272 * S);
    g_perf[1] += host_time_us() - t0;
}
static volatile int g_pres_q;   /* presents queued to the workers, not shown yet */
static volatile int g_pres_w;   /* of these, not started yet */
/* finished frames that have not reached the screen (hooks.c paces the game by it) */
int gpu_backlog(void) { return __atomic_load_n(&g_pres_w, __ATOMIC_ACQUIRE) + rb_display_backlog(); }
/* 1: a frame the GE drew is shown from the draw queue, in order after its draws;
   0: present waits for the queue to run empty with the render lock held, which on the
   console starved it whenever the game ran ahead (32 of 226 frames shown). */
volatile int g_qpresent = 1;
static uint32_t g_hw_lo, g_hw_hi;           /* a picture the game copied into VRAM itself (gpu_host_copy) */
static int g_hw_on, g_hw_new;               /* under the render lock */
static int ge_fb_known(uint32_t key) { for (int i = 0; i < g_ge_nfb; i++) if (g_ge_fb[i] == key) return 1; return 0; }
uint64_t g_gpu_wait_us;        /* time frames waited for the GPU to catch up */
/* waits until at most one shown frame is still queued or on the GPU */
void gpu_present_settle(void) {
    uint64_t t0 = host_time_us();
    while (__atomic_load_n(&g_pres_q, __ATOMIC_ACQUIRE) + rb_frames_behind() > 1 && host_time_us() - t0 < 250000) host_sleep_us(200);
    g_gpu_wait_us += host_time_us() - t0;
}
static void q_exec(Worker *wk, const uint8_t *j) {
    const JHdr *h = (const JHdr *)j;
    switch (h->kind) {
    case J_TRIS: case J_SPRITES: {
        const JVerts *v = (const JVerts *)(h + 1);
        const GVert *g = (const GVert *)(v + 1);
        turn_wait(h->seq);
        if (h->kind == J_TRIS) rb_triangles(&v->s, g, v->n); else rb_sprites(&v->s, g, v->n);
        turn_next(h->seq);
        break;
    }
    case J_ALPHA: {
        const JAlpha *a = (const JAlpha *)(h + 1);
        turn_wait(h->seq); { PQ_T0; PHASE(t_wslot_get(), 4); rb_import_alpha(a->fb, a->stride, a->psm, (const uint8_t *)(a + 1)); PQ_ADD(7); } turn_next(h->seq);
        break;
    }
    case J_PRESENT: {
        const JPresent *p = (const JPresent *)(h + 1);
        turn_wait(h->seq);
        __atomic_fetch_sub(&g_pres_w, 1, __ATOMIC_SEQ_CST);
        present_now(p->key, p->stride, p->psm); turn_next(h->seq);
        rb_display_post_async();   /* a flip thread waits for the display queue */
        __atomic_fetch_sub(&g_pres_q, 1, __ATOMIC_SEQ_CST);
        break;
    }
    case J_RUN: {
        const JRun *p = (const JRun *)(h + 1);
        if (p->xs == 2) memcpy(&wk->X, p + 1, sizeof wk->X);
        else if (p->xs == 1) memcpy(&wk->X, p + 1, XMAT_BYTES);
        w_run(wk, h->seq, p, (const uint16_t *)(j + p->coff), j + p->voff);
        break;
    }
    case J_PRIM3D: {
        const JPrim *p = (const JPrim *)(h + 1);
        if (p->xs == 2) memcpy(&wk->X, p + 1, sizeof wk->X);
        else if (p->xs == 1) memcpy(&wk->X, p + 1, XMAT_BYTES);
        w_prim3d(wk, h->seq, p->s, &p->f, p->type, p->count, j + p->voff, j + p->ioff, p->kmin, p->matc, p->flat, p->cull, p->trace, 1);
        break;
    }
    }
}
static void *q_thread(void *arg) {
    Worker *wk = (Worker *)arg;
    uint32_t r = 0;
    for (;;) {
        uint32_t end = LD(wk->w);
        if (end == r) {
            for (int k = 0; k < 64 && end == r; k++) end = LD(wk->w);
            if (end == r) {
                pthread_mutex_lock(&wk->m);
                ST(wk->sleep, 1);
                PHASE(t_wslot_get(), 0);
                while ((end = LD(wk->w)) == r) pthread_cond_wait(&wk->cv, &wk->m);
                ST(wk->sleep, 0);
                pthread_mutex_unlock(&wk->m);
            }
        }
        while (r != end) {
            const JHdr *h = (const JHdr *)(wk->q + (r % QSIZE));
            if (h->kind != J_WRAP) { PHASE(t_wslot_get(), 1); PQ_T0; q_exec(wk, (const uint8_t *)h); PQ_ADD(4); PQ_INC(5); }
            r += h->size;
            ST(wk->r, r);
        }
        if (LD(g_drainwait)) { pthread_mutex_lock(&g_dm); pthread_cond_broadcast(&g_dcv); pthread_mutex_unlock(&g_dm); }
    }
    return NULL;
}
static int wk_alloc(Worker *wk) {
    wk->q = (uint8_t *)malloc(QSIZE + 64);      /* fast_pos reads a little past the last vertex */
    wk->raw = (RawV *)malloc(sizeof(RawV) * MAXV); wk->tv = (TV *)malloc(sizeof(TV) * MAXV);
    wk->v = (GVert *)malloc(sizeof(GVert) * MAXV); wk->out = (GVert *)malloc(sizeof(GVert) * MAXV * 3);
    wk->behind = (uint8_t *)malloc(MAXV); wk->need = (uint8_t *)malloc(MAXV); wk->tflag = (uint8_t *)malloc(MAXV);
    wk->tix = (int (*)[4])malloc(sizeof(int) * 4 * MAXV);
    pthread_mutex_init(&wk->m, NULL); pthread_cond_init(&wk->cv, NULL);
    return wk->q && wk->raw && wk->tv && wk->v && wk->out && wk->behind && wk->need && wk->tflag && wk->tix;
}
static void q_init(void) {
    const char *e = getenv("SO1_GEPIPE");
#ifdef __vita__
    g_pipe = !(e && *e == '0');
#else   /* PC: the soft renderer rasterizes in the renderer calls, which run one at a time anyway */
    g_pipe = e && *e == '1';
#endif
    int nw = g_pipe ? NWORK : 1;
    { const char *w = getenv("SO1_GEWORKERS"); if (w && (*w == '1' || *w == '2')) g_nwork = *w - '0'; }
    for (int i = 0; i < nw; i++) if (!wk_alloc(&g_wk[i])) { LOG("GPU: out of memory for draw workers\n"); g_pipe = 0; }
    if (g_pipe)
        for (int i = 0; i < NWORK; i++) {
            pthread_t th; pthread_attr_t at;
            pthread_attr_init(&at);
            pthread_attr_setstacksize(&at, 256 * 1024);
            pthread_create(&th, &at, q_thread, &g_wk[i]);
#ifdef SO1_PROF
            g_wk_th[i] = th; g_wk_th_n = i + 1;
#endif
            pthread_detach(th);
        }
    LOG("GPU: draw workers %s\n", g_pipe ? "on (2)" : "off");
}
/* the worker for the next job, and room in its queue for `size` bytes (multiple of 8) */
static Worker *q_pick(void) {
    if (g_pipe < 0) q_init();
    int n = g_nwork;
    if (g_next_wk >= n) g_next_wk = 0;
    Worker *wk = &g_wk[g_pipe ? g_next_wk : 0];
    g_next_wk = (g_next_wk + 1) % n;
    return wk;
}
static void q_kick_all(void);
static void q_room(Worker *wk, uint32_t need) {
    if (wk->w + need - LD(wk->r) <= QAHEAD) return;
    q_kick_all();   /* all: this worker may be waiting for its turn behind the other's jobs */
    PHASE_SAVE(0, 6);
    PQ_T0;
    while (wk->w + need - LD(wk->r) > QAHEAD) host_sleep_us(20);
    PQ_ADD(2);
    PHASE_RESTORE(0);
}
static uint8_t *q_reserve(Worker *wk, uint32_t size) {
    if (!g_pipe) return wk->q;
    uint32_t off = wk->w % QSIZE;
    if (off + size > QSIZE) {                     /* no room before the end: skip to the start */
        uint32_t pad = QSIZE - off;
        q_room(wk, pad);
        JHdr *h = (JHdr *)(wk->q + off); h->kind = J_WRAP; h->size = pad;
        ST(wk->w, wk->w + pad);
    }
    q_room(wk, size);
    return wk->q + (wk->w % QSIZE);
}
/* wake a sleeping worker that has work (GE thread); list end and every wait kick */
static void q_kick(Worker *wk) {
    wk->kicked = wk->w;
    if (LD(wk->sleep) && LD(wk->r) != wk->w) { pthread_mutex_lock(&wk->m); pthread_cond_signal(&wk->cv); pthread_mutex_unlock(&wk->m); }
}
static void q_kick_all(void) { if (g_pipe > 0) for (int i = 0; i < NWORK; i++) q_kick(&g_wk[i]); }
static void q_commit(Worker *wk, uint8_t *j, uint32_t kind, uint32_t size) {
    JHdr *h = (JHdr *)j; h->kind = kind; h->size = size; h->seq = g_seq; ST(g_seq, g_seq + 1);
    if (!g_pipe) { q_exec(wk, j); return; }
    ST(wk->w, wk->w + size);
    if (wk->w - wk->kicked >= 16384) q_kick_all();   /* wake them for a batch, not every job (both: turns interleave) */
}
static int q_busy(void) {
    for (int i = 0; i < NWORK; i++) if (LD(g_wk[i].r) != g_wk[i].w) return 1;
    return 0;
}
static void run_close(void);
static void gpu_drain(void) {
    run_close();
    q_kick_all();
    if (g_pipe > 0 && q_busy()) {
        PHASE_SAVE(0, 5);
        PQ_T0;
        pthread_mutex_lock(&g_dm);
        ST(g_drainwait, 1);
        while (q_busy()) pthread_cond_wait(&g_dcv, &g_dm);
        ST(g_drainwait, 0);
        pthread_mutex_unlock(&g_dm);
        PQ_ADD(3);
        PHASE_RESTORE(0);
    }
    for (int i = 0; i < g_grave_n; i++) free(g_grave[i].px);
    g_grave_n = 0;
}
/* free the texels no queued draw can use any more: jobs before seq have been drawn
   (the backend copies texels when it draws) */
static void grave_reap(void) {
    if (!g_grave_n) return;
    uint32_t done = LD(g_turn);
    int i = 0;
    while (i < g_grave_n && (int32_t)(done - g_grave[i].seq) >= 0) free(g_grave[i++].px);
    if (i) { memmove(g_grave, g_grave + i, sizeof *g_grave * (size_t)(g_grave_n - i)); g_grave_n -= i; }
}
static void tex_bury(void *px) {
    run_close();                /* it may be using them */
    if (g_pipe <= 0) { free(px); return; }
    if (g_grave_n == g_grave_cap) {
        g_grave_cap = g_grave_cap ? g_grave_cap * 2 : 256;
        g_grave = realloc(g_grave, sizeof *g_grave * (size_t)g_grave_cap);
    }
    g_grave[g_grave_n].px = px; g_grave[g_grave_n].seq = g_seq; g_grave_n++;
}
#define ALIGN8(x) (((x) + 7u) & ~7u)
static void q_verts(uint32_t kind, const GState *s, const GVert *v, int n) {
    uint32_t size = ALIGN8(sizeof(JHdr) + sizeof(JVerts) + sizeof(GVert) * (uint32_t)n);
    if (size > QAHEAD / 2) {                          /* huge: draw it here, in order */
        gpu_drain();
        if (kind == J_TRIS) rb_triangles(s, v, n); else rb_sprites(s, v, n);
        return;
    }
    Worker *wk = q_pick();
    uint8_t *j = q_reserve(wk, size);
    JVerts *jv = (JVerts *)(j + sizeof(JHdr));
    jv->s = *s; jv->n = n;
    memcpy(jv + 1, v, sizeof(GVert) * (size_t)n);
    q_commit(wk, j, kind, size);
}
/* the job carries its own copy of the alpha bytes, so the game may change VRAM at once */
static void q_alpha(uint32_t fb, int stride, int psm, const uint8_t *alpha) {
    uint32_t size = ALIGN8(sizeof(JHdr) + sizeof(JAlpha) + 480 * 272);
    Worker *wk = q_pick();
    uint8_t *j = q_reserve(wk, size);
    JAlpha *a = (JAlpha *)(j + sizeof(JHdr));
    a->fb = fb; a->stride = stride; a->psm = psm;
    memcpy(a + 1, alpha, 480 * 272);
    q_commit(wk, j, J_ALPHA, size);
}
static void q_prim3d(const GState *s, const VFmt *f, int type, int count, uint32_t vaddr, uint32_t iaddr, uint32_t matc,
                     int flat, int cull, int trace) {
    if (count <= 0) return;
    PHASE(0, 8);
    const uint32_t isz = f->idx == 1 ? 1 : f->idx == 2 ? 2 : f->idx == 3 ? 4 : 0;
    const uint32_t stride = (uint32_t)f->size * (uint32_t)f->morph;
    const uint8_t *ip = NULL;
    int kmin = 0, kmax = count - 1;
    if (isz) {
        ip = span(iaddr, (size_t)count * isz);
        if (!ip) { static int w; if (w++ < 4) LOG("GE: index buffer %08X outside memory\n", iaddr); return; }
        kmin = 0x7FFFFFFF; kmax = -1;
        for (int i = 0; i < count; i++) {
            int k;
            if (isz == 1) k = ip[i];
            else if (isz == 2) { uint16_t v; memcpy(&v, ip + i * 2, 2); k = v; }
            else { uint32_t v; memcpy(&v, ip + i * 4, 4); k = (int)v; }
            if (k < kmin) kmin = k;
            if (k > kmax) kmax = k;
        }
        if (kmin < 0 || kmax - kmin >= 0x100000) { static int w; if (w++ < 4) LOG("GE: indices %d..%d not drawn\n", kmin, kmax); return; }
    }
    const uint32_t vbytes = (uint32_t)(kmax - kmin + 1) * stride - (stride - (uint32_t)f->size);   /* last vertex: one morph frame */
    const uint8_t *vp = span(vaddr + (uint32_t)kmin * stride, vbytes);
    if (!vp) { static int w; if (w++ < 4) LOG("GE: vertices %08X+%u outside memory\n", vaddr, vbytes); return; }
    const uint32_t ib = count * isz;
    Worker *wk = q_pick();
    int xs = wk->rest_gen != g_xrest_gen ? 2 : wk->mat_gen != g_xmat_gen ? 1 : 0;
    uint32_t hdr = ALIGN8(sizeof(JHdr) + sizeof(JPrim) + (xs == 2 ? sizeof(XState) : xs ? XMAT_BYTES : 0));
    uint32_t size = ALIGN8(hdr + ALIGN8(ib) + vbytes);
    uint8_t *tmp = NULL, *j;
    if (size > QAHEAD / 2) {                /* huge: drain and draw it here, on worker 0's scratch */
        gpu_drain();
        wk = &g_wk[0];
        xs = 2; hdr = ALIGN8(sizeof(JHdr) + sizeof(JPrim) + sizeof(XState)); size = ALIGN8(hdr + ALIGN8(ib) + vbytes);
        j = tmp = (uint8_t *)malloc(size);
        if (!j) return;
    } else j = q_reserve(wk, size);
    JPrim *p = (JPrim *)(j + sizeof(JHdr));
    p->s = *s; p->f = *f; p->type = type; p->count = count; p->flat = flat; p->cull = cull; p->trace = trace;
    p->matc = matc; p->xs = xs; p->kmin = kmin; p->ioff = hdr; p->voff = hdr + ALIGN8(ib);
    if (xs) memcpy(p + 1, &Xp, xs == 2 ? sizeof(XState) : XMAT_BYTES);
    wk->mat_gen = g_xmat_gen; wk->rest_gen = g_xrest_gen;
    if (ib) memcpy(j + p->ioff, ip, ib);
    memcpy(j + p->voff, vp, vbytes);
    if (tmp) {
        JHdr *h = (JHdr *)tmp; h->kind = J_PRIM3D; h->size = size; h->seq = g_seq; ST(g_seq, g_seq + 1);
        q_exec(wk, tmp);
        free(tmp);
        return;
    }
    q_commit(wk, j, J_PRIM3D, size);
}

/* the run being gathered (GE thread): its job is reserved at full size in the queue and
   handed over by run_close, before anything else is queued */
static struct { Worker *wk; uint8_t *j; JRun *r; uint16_t *cnt; uint8_t *v, *vend; uint32_t gen, stride; int type, quad, idx; } g_run;
static void run_close(void) {
    if (!g_run.r) return;
    JRun *r = g_run.r;
    uint32_t size = ALIGN8((uint32_t)(g_run.v - g_run.j));
    g_run.r = NULL;
    q_commit(g_run.wk, g_run.j, J_RUN, size);
}
static int run_add(int type, int count) {
    JRun *r = g_run.r;
    if (!r || g_run.gen != g_state_gen || type != g_run.type || (g_run.quad >= 0 && (count == 4) != g_run.quad)) return 0;
    const uint32_t n = (uint32_t)count * g_run.stride;
    if (n > (uint32_t)(g_run.vend - g_run.v) || r->ndraw == RUN_DRAWS || r->nv + count > RUN_VERTS) return 0;
    if (g_run.idx) {     /* indexed draws (battlefields: hundreds of single triangles): put the vertices in order */
        const uint32_t st = g_run.stride, isz = g_run.idx == 1 ? 1 : 2;
        const uint8_t *ip = span(g_iaddr, (size_t)count * isz);
        if (!ip) return 0;
        uint32_t k[64], top = 0;
        if (count > 64) return 0;
        for (int i = 0; i < count; i++) { k[i] = isz == 1 ? ip[i] : (uint32_t)(ip[2 * i] | ip[2 * i + 1] << 8); if (k[i] > top) top = k[i]; }
        const uint8_t *vb = span(g_vaddr, (size_t)(top + 1) * st);
        if (!vb) return 0;
        for (int i = 0; i < count; i++) memcpy(g_run.v + (uint32_t)i * st, vb + k[i] * st, st);
        g_run.v += n; g_run.cnt[r->ndraw++] = (uint16_t)count; r->nv += count;
        g_iaddr += (uint32_t)count * isz;
        return 1;
    }
    const uint8_t *vp = span(g_vaddr, n);
    if (!vp) return 0;
    memcpy(g_run.v, vp, n);
    g_run.v += n; g_run.cnt[r->ndraw++] = (uint16_t)count; r->nv += count;
    g_vaddr += n;
    return 1;
}
/* start a run with this draw's state; run_add then takes the draw */
static void run_open(const GState *s, const VFmt *f, int type, uint32_t matc, int flat, int cull, int quad) {
    Worker *wk = q_pick();
    const int xs = wk->rest_gen != g_xrest_gen ? 2 : wk->mat_gen != g_xmat_gen ? 1 : 0;
    const uint32_t coff = ALIGN8(sizeof(JHdr) + sizeof(JRun) + (xs == 2 ? sizeof(XState) : xs ? XMAT_BYTES : 0));
    const uint32_t voff = coff + RUN_DRAWS * 2;
    uint8_t *j = q_reserve(wk, voff + RUN_BYTES);
    JRun *r = (JRun *)(j + sizeof(JHdr));
    r->s = *s; r->f = *f; r->f.idx = 0; r->type = type; r->cull = cull; r->flat = flat; r->xs = xs; r->ndraw = r->nv = 0;
    r->coff = coff; r->voff = voff; r->matc = matc;
    if (xs) memcpy(r + 1, &Xp, xs == 2 ? sizeof(XState) : XMAT_BYTES);
    wk->mat_gen = g_xmat_gen; wk->rest_gen = g_xrest_gen;
    /* near plane at depth 1 (give or take the offset some draws use) or nearer the middle */
    int fast = !flat && s->zpersp && Xp.vzc - Xp.vzs < 65535 + 64 && Xp.vzc - Xp.vzs > 16384 && Xp.vzs < 0 && Xp.texmode == 0
        && f->pos == 3 && (f->tc == 0 || f->tc == 3) && (f->col == 0 || f->col == 7) && (f->nrm == 0 || f->nrm == 3);
    if (fast && Xp.light) for (int l = 0; l < Xp.nl; l++) if (Xp.l[l].type != 0 || Xp.l[l].comp != 0) fast = 0;
    r->fast = fast;
    g_run.wk = wk; g_run.j = j; g_run.r = r; g_run.cnt = (uint16_t *)(j + coff); g_run.v = j + voff; g_run.vend = j + voff + RUN_BYTES;
    g_run.gen = g_state_gen; g_run.stride = (uint32_t)f->size; g_run.type = type; g_run.quad = quad; g_run.idx = f->idx;
}

/* the game copied a finished frame to other VRAM with the CPU (only f_08924C1C does): asked for
   by the game thread, carried out before the next draw */
static struct { uint32_t dst, src, alpha; int on; } g_copy;
void gpu_copy_frame(uint32_t dst, uint32_t src, uint32_t alpha) {
    g_copy.dst = fb_key(dst); g_copy.src = fb_key(src); g_copy.alpha = alpha;
    __atomic_store_n(&g_copy.on, 1, __ATOMIC_RELEASE);
}
uint32_t g_gpu_copy_at;   /* the vblank of the last one (test pictures) */
static void copy_frame(void) {
    __atomic_store_n(&g_copy.on, 0, __ATOMIC_RELAXED);
    { uint32_t kernel_vcount(void); g_gpu_copy_at = kernel_vcount(); }
    int pitch, mw, mh;
    gpu_drain();
    const uint32_t *rt = rb_target_texture(g_copy.src, 3, &pitch, &mw, &mh);
    LOG("GE: frame %08X copied to %08X%s\n", g_copy.src, g_copy.dst, rt ? "" : ": nothing drawn there");
    if (!rt) return;
    GState s;
    memset(&s, 0, sizeof s);
    s.fb_addr = g_copy.dst; s.fb_stride = 512; s.fb_psm = 3;
    s.sx2 = 479; s.sy2 = 271;
    GVert v[2] = { { .w = 1, .fog = 1 }, { .x = 480, .y = 272, .u = 480, .v = 272, .w = 1, .fog = 1 } };
    v[0].c = v[1].c = g_copy.alpha << 24;
    s.clear = s.clear_color = s.clear_alpha = 1;         /* the alpha */
    q_verts(J_SPRITES, &s, v, 2);
    s.clear = s.clear_color = s.clear_alpha = 0;         /* the colours */
    s.tex = 1; s.texels = rt; s.tpitch = pitch; s.tscale = g_gpu_scale; s.tw = 480; s.th = 272;
    s.tfunc = 3; s.clamp_u = s.clamp_v = 1; s.amask_write = 0xFF;
    v[0].c = v[1].c = 0xFFFFFFFFu;
    q_verts(J_SPRITES, &s, v, 2);
    gpu_drain();
}

static void prim_(uint32_t data);
static void prim(uint32_t data) {
    if (g_run.r && run_add((data >> 16) & 7, data & 0xFFFF)) { g_gpu_prims++; return; }
    PHASE_SAVE(0, 7); run_close(); prim_(data); PHASE_RESTORE(0);
}
static void prim_(uint32_t data) {
    g_gpu_prims++;
    if (__atomic_load_n(&g_copy.on, __ATOMIC_ACQUIRE)) copy_frame();
    int type = (data >> 16) & 7, count = data & 0xFFFF;
    uint32_t vt = g_ge[0x12];
    static VFmt fc; static uint32_t fc_vt = 0xFFFFFFFFu;   /* the layout of the last vertex type */
    if (vt != fc_vt) { vfmt(vt, &fc); fc_vt = vt; }
    VFmt f = fc;
#ifdef __vita__
    if (0)   /* the survey is a PC diagnostic: on Vita it would cost every draw */
#endif
    {
    st_prim[type]++; survey_vtype(vt); st_through[f.through]++;
    if (g_ge[0x1E] & 1) st_texfmt[g_ge[0xC3] & 15]++;
    if ((g_ge[0x1E] & 1) && !((vt >> 23) & 1)) {
        st_mip[(g_ge[0xC2] >> 16) & 7]++; st_lvlmode[g_ge[0xC8] & 3]++;
        if ((g_ge[0xC6] >> 8) & 1) st_tlin3d++;
        if (g_ge[0xC6] & 1) st_tlin_min++;
    }
    if (g_ge[0x21] & 1) st_blend++;
    if (g_ge[0x22] & 1) st_atest++;
    if (g_ge[0x23] & 1) st_ztest++;
    if (g_ge[0x27] & 1) st_ctest++;
    if (g_ge[0xD3] & 1) st_clear++;
    if (g_ge[0x17] & 1 && !f.through) st_lights++;
    if (vt & 0x600) st_skin++;
    if (vt & 0x1C0000) st_morph++;
    if (!f.through) {
        if (g_ge[0x1F] & 1) st_fog++;
        if (g_ge[0x1D] & 1) st_cull++;
        st_zfunc[g_ge[0xDE] & 7]++;
    }
    }

    if (count > MAXV) count = MAXV;
    if (!f.through && (f.w || f.morph > 1)) { static int w; if (w++ < 4) LOG("GE: skinning/morph (vtype %06X) not applied\n", vt); }
    const uint32_t matc = (g_ge[0x55] & 0xFFFFFF) | (g_ge[0x58] & 0xFF) << 24;   /* material ambient */
    const uint32_t vaddr = g_vaddr, iaddr = g_iaddr;
    if (f.through) {   /* 2D: fetch here; 3D vertices are fetched by the draw worker */
        for (int i = 0; i < count; i++) {
            int k = i;
            if (f.idx == 1) k = RD8(g_iaddr + (uint32_t)i);
            else if (f.idx == 2) k = (int)RD16(g_iaddr + (uint32_t)i * 2);
            else if (f.idx == 3) k = (int)RD32(g_iaddr + (uint32_t)i * 4);
            const uint8_t *vp = span(g_vaddr + (uint32_t)k * (uint32_t)f.size * (uint32_t)f.morph, (size_t)f.size);
            if (!vp) { count = i; break; }
            read_vertex(&f, vp, &g_v[i], matc);
        }
    } else {
        static uint32_t xf_gen;
        if (xf_gen != g_state_gen) {
            xf_setup((float)(1 << (g_ge[0xB8] & 15)), (float)(1 << ((g_ge[0xB8] >> 8) & 15)));
            xf_gen = g_state_gen;
            /* what a worker must be sent: generations of the matrices and of the rest */
            static XState last;
            static int have;
            if (!have || memcmp(&last, &Xp, XMAT_BYTES)) g_xmat_gen++;
            if (!have || memcmp((const uint8_t *)&last + XMAT_BYTES, (const uint8_t *)&Xp + XMAT_BYTES, sizeof(XState) - XMAT_BYTES)) g_xrest_gen++;
            last = Xp; have = 1;
        }
    }
    static int norun = -1;
    if (norun < 0) { const char *e = getenv("SO1_NORUN"); norun = e ? atoi(e) : 0; }   /* 1: never merge, 2: every second frame (to compare) */
    if (f.idx) g_iaddr += (uint32_t)count * (f.idx == 1 ? 1 : f.idx == 2 ? 2 : 4);
    else g_vaddr += (uint32_t)count * (uint32_t)f.size * (uint32_t)f.morph;

    GState s;
    {
        static GState cs;
        static uint32_t cs_gen;
        static int cs_through = -1;
        if (cs_gen == g_state_gen && cs_through == f.through) s = cs;
        else {
            PHASE(0, 9);
            if (!build_state(&s, f.through)) return;
            /* a render-target texture's memory can move: never reuse such a state */
            if (!(s.tex && s.tscale > 1)) { cs = s; cs_gen = g_state_gen; cs_through = f.through; }
            else cs_gen = 0;
        }
    }
    PHASE(0, 7);
    /* pixel art in 3D: battle characters and effects are unlit single quads (a 4-vertex
       strip or fan, or a sprite) that the game asks to filter; sample them nearest so
       they stay sharp at 2x. Lit geometry (the ground, models) keeps its filtering. */
    if (!f.through && s.tex && s.tlinear && s.tscale <= 1 && !(g_ge[0x17] & 1) &&
        (type == 6 || ((type == 4 || type == 5) && count == 4)))
        s.tlinear = 0;
    { static int nr = -1; if (nr < 0) nr = getenv("SO1_NORENDER") != NULL; if (nr) return; }   /* profiling: skip rasterizing */
    sync_alpha(&s);
    const int flat = !(g_ge[0x50] & 1);
    if (g_trace_frame > 0 && g_present_n >= g_trace_frame && g_present_n < g_trace_frame + g_trace_len) {
        LOG("  prim t%d n%d vt %06X fb %08X clr %d(%X) tex %d(%08X fmt %d %dx%d sc%d f%d a%d) blend %d(%X/%X fix %06X/%06X op%d) at %d ct %d zt %d(f%d w%d) st %d(DC %06X DD %06X E7 %06X E8 %06X) sc %d,%d-%d,%d\n",
            type, count, vt, s.fb_addr, s.clear, g_ge[0xD3] & 0xFFFF, s.tex, (g_ge[0xA0] & 0xFFFFFF) | ((g_ge[0xA8] & 0x0F0000) << 8), g_ge[0xC3] & 15, s.tw, s.th, s.tscale,
            s.tfunc, s.talpha, s.blend, s.bsrc, s.bdst, s.sfix, s.dfix, s.bop, s.atest, s.ctest, g_ge[0x23] & 1, g_ge[0xDE] & 7, !(g_ge[0xE7] & 1), g_ge[0x24] & 1, g_ge[0xDC], g_ge[0xDD], g_ge[0xE7], g_ge[0xE8], s.sx1, s.sy1, s.sx2, s.sy2);
        for (int i = 0; i < count && i < 4 && f.through; i++)
            LOG("    v %.1f,%.1f,%.1f uv %.1f,%.1f c %08X\n", g_v[i].x, g_v[i].y, g_v[i].z, g_v[i].u, g_v[i].v, g_v[i].c);
    }
    int n = 0;
    if (f.through) {
        switch (type) {
        case 3:   /* triangles */
            for (int i = 0; i + 2 < count; i += 3) { g_out[n++] = g_v[i]; g_out[n++] = g_v[i + 1]; g_out[n++] = g_v[i + 2]; }
            break;
        case 4:   /* strip */
            for (int i = 0; i + 2 < count; i++) { g_out[n++] = g_v[i]; g_out[n++] = g_v[i + 1]; g_out[n++] = g_v[i + 2]; }
            break;
        case 5:   /* fan */
            for (int i = 1; i + 1 < count; i++) { g_out[n++] = g_v[0]; g_out[n++] = g_v[i]; g_out[n++] = g_v[i + 1]; }
            break;
        case 6:   /* sprites */
            q_verts(J_SPRITES, &s, g_v, count & ~1);
            return;
        default: { static int w; if (w++ < 4) LOG("GE: prim type %d not drawn\n", type); return; }
        }
        if (flat) for (int i = 0; i < n; i += 3) g_out[i].c = g_out[i + 1].c = g_out[i + 2].c;
        if (n) q_verts(J_TRIS, &s, g_out, n);
        return;
    }


    if (type != 6 && (type < 3 || type > 5)) { static int w; if (w++ < 4) LOG("GE: 3D prim type %d not drawn\n", type); return; }
    /* depth as a function of w, for GPU backends: z_clip = a w + b when the projection's
       z column is a times its w column plus a constant */
    {
        const float *P = g_proj;
        s.zpersp = 0;
        if (P[11] != 0) {
            float a = P[10] / P[11], b = P[14] - a * P[15];
            if (fabsf(P[2] - a * P[3]) < 1e-6f && fabsf(P[6] - a * P[7]) < 1e-6f) {
                s.zpersp = 1;
                s.zA = (Xp.vzs * a + Xp.vzc) / 65535.0f;
                s.zB = Xp.vzs * b / 65535.0f;
            }
        }
        if (!s.zpersp && (P[3] != 0 || P[7] != 0 || P[11] != 0)) { static int w; if (w++ < 4) LOG("GE: projection without a w-linear z\n"); }
    }
    const int cull = (g_ge[0x1D] & 1) && !s.clear ? 1 + (int)(g_ge[0x9B] & 1) : 0;
    if ((!norun || (norun == 2 && (g_present_n & 1))) && type != 6 && (!f.idx || (f.idx < 3 && count <= 64)) && f.morph == 1 && !f.w && !s.clear && !(s.tex && s.tscale > 1) && !(g_trace_frame > 0 && g_present_n >= g_trace_frame && g_present_n < g_trace_frame + g_trace_len)
        && count >= 3 && count <= RUN_VERTS && (uint32_t)count * (uint32_t)f.size <= RUN_BYTES) {
        /* whether a draw is filtered depends on its shape too (above): keep such runs alike */
        const int quad = s.tex && ((g_ge[0xC6] >> 8) & 1) && !(g_ge[0x17] & 1) && type != 3 ? count == 4 : -1;
        const uint32_t after = g_vaddr, iafter = g_iaddr;
        run_open(&s, &f, type, matc, flat, cull, quad);
        g_vaddr = vaddr; g_iaddr = iaddr;
        if (run_add(type, count)) return;
        g_run.r = NULL;                         /* vertices outside memory: nothing to draw */
        g_run.wk->mat_gen = g_run.wk->rest_gen = 0;   /* the job that carried the matrices is gone */
        g_vaddr = after; g_iaddr = iafter;
    }
    q_prim3d(&s, &f, type, count, vaddr, iaddr, matc, flat, cull, g_trace_frame > 0 && g_present_n >= g_trace_frame && g_present_n < g_trace_frame + g_trace_len);
}

void gpu_cmd(uint32_t cmd, uint32_t reladdr) {
    uint32_t op = cmd >> 24, data = cmd & 0xFFFFFF;
    st_ops[op]++;
    if (op == 0xEA) gpu_drain();                                                /* transfer: memory the draws may read */
    if (op == 0x0C || op == 0x0E || op == 0x0F || op == 0xEA) gpu_list_end();   /* END, SIGNAL, FINISH, transfer */
    if (g_ge[op] != data) {
        g_ge[op] = data;
        /* addresses, flow control and the draw command itself are not draw state */
        static const uint8_t volatile_op[256] = { [0x00] = 1, [0x01] = 1, [0x02] = 1, [0x04] = 1, [0x08] = 1, [0x09] = 1,
            [0x0A] = 1, [0x0B] = 1, [0x0C] = 1, [0x0E] = 1, [0x0F] = 1, [0x10] = 1, [0x14] = 1 };
        if (!volatile_op[op]) g_state_gen++;
    }
    switch (op) {
    case 0x01: g_vaddr = reladdr; break;
    case 0x2A: g_bone_i = (int)(data % 96); break;
    case 0x2B: g_bone[g_bone_i] = f24(data); g_bone_i = (g_bone_i + 1) % 96; g_state_gen++; break;
    case 0x3A: g_world_i = (int)(data % 12); break;
    case 0x3B: g_world[g_world_i] = f24(data); g_world_i = (g_world_i + 1) % 12; g_state_gen++; break;
    case 0x3C: g_view_i = (int)(data % 12); break;
    case 0x3D: g_view[g_view_i] = f24(data); g_view_i = (g_view_i + 1) % 12; g_state_gen++; break;
    case 0x3E: g_proj_i = (int)(data % 16); break;
    case 0x3F: g_proj[g_proj_i] = f24(data); g_proj_i = (g_proj_i + 1) % 16; g_state_gen++; break;
    case 0x40: g_tgen_i = (int)(data % 12); break;
    case 0x41: g_tgen[g_tgen_i] = f24(data); g_tgen_i = (g_tgen_i + 1) % 12; g_state_gen++; break;
    case 0x02: g_iaddr = reladdr; break;
    case 0x04:
        if (g_lock_held && g_present_waiting) {
            gpu_list_end();
            while (g_present_waiting) host_sleep_us(0);
        }
        if (!g_lock_held) {
            uint64_t t0 = host_time_us();
            pthread_mutex_lock(&g_render_lock);
            g_perf[2] += host_time_us() - t0;
            g_lock_held = 1;
        }
        g_perf[6]++;
        {   /* targets drawn since the last present (read by present, under the lock) */
            uint32_t fb = fb_key(0x04000000u | ((g_ge[0x9C] & 0xFFFFFF) | ((g_ge[0x9D] & 0xFF0000) << 8)));
            if (g_hw_on && fb >= g_hw_lo && fb < g_hw_hi) g_hw_on = g_hw_new = 0;
            if (!ge_fb_known(fb)) { g_ge_fb[g_ge_nfb & 7] = fb; if (g_ge_nfb < 8) g_ge_nfb++; }
        }
        prim(data);
        break;
    case 0xC4: {  /* CLUT load: data = number of 32-byte blocks */
        uint32_t a = (g_ge[0xB0] & 0xFFFFFF) | ((g_ge[0xB1] & 0x0F0000) << 8);
        uint32_t n = (data & 0x3F) * 32;
        if (!n) n = 1024;
        if (n > 1024) n = 1024;
        const uint8_t *p = span(a, n);
        if (p) memcpy(g_clut, p, n);
        g_state_gen++;
        g_clut_hash = hash_bytes(g_clut, sizeof g_clut);
        g_pal_n = 0;
        break;
    }
    case 0xEA: {  /* block transfer: copy memory; keep VRAM targets coherent */
        g_state_gen++;
        st_xfer++;
        int bpp = (data & 1) ? 4 : 2;
        uint32_t src = (g_ge[0xB2] & 0xFFFFF0) | ((g_ge[0xB3] & 0xFF0000) << 8);
        uint32_t dst = (g_ge[0xB4] & 0xFFFFF0) | ((g_ge[0xB5] & 0xFF0000) << 8);
        int sw = g_ge[0xB3] & 0xFFFF, dw = g_ge[0xB5] & 0xFFFF;
        int sx = g_ge[0xEB] & 0x3FF, sy = (g_ge[0xEB] >> 10) & 0x3FF;
        int dx = g_ge[0xEC] & 0x3FF, dy = (g_ge[0xEC] >> 10) & 0x3FF;
        int w = (g_ge[0xEE] & 0x3FF) + 1, h = ((g_ge[0xEE] >> 10) & 0x3FF) + 1;
        for (int y = 0; y < h; y++) {
            uint32_t s = src + (uint32_t)(((sy + y) * sw + sx) * bpp), d = dst + (uint32_t)(((dy + y) * dw + dx) * bpp);
            const uint8_t *ps = span(s, (size_t)w * bpp), *pd = span(d, (size_t)w * bpp);
            if (ps && pd) memmove((void *)pd, ps, (size_t)w * bpp);
        }
        if (((dst & 0x1FFFFFFFu) - VRAM_BASE) < 0x00800000u) {
            uint32_t vb = vram_bits(dst + (uint32_t)((dy * dw + dx) * bpp), (uint32_t)(h * dw * bpp));
            __atomic_fetch_or(&g_vram_dirty, vb, __ATOMIC_RELAXED);
            __atomic_fetch_or(&g_vram_dirty_p, vb, __ATOMIC_RELAXED);
            __atomic_fetch_or(&g_vram_dirty_h, vb, __ATOMIC_RELAXED);
        }
        static int lg; if (lg++ < 8) LOG("GE: transfer %08X -> %08X %dx%d bpp %d\n", src, dst, w, h, bpp);
        break;
    }
    }
}

/* ---- the fast list reader ---------------------------------------------------------
   Most of a 3D scene is thousands of tiny meshes, each written as VTYPE, BASE, IADDR,
   BASE, VADDR and one PRIM of a few vertices. gpu_run reads such stretches in one loop
   and leaves everything unusual to gpu_cmd; commands that steer the list itself (jumps,
   signals, the end) are left to the caller. SO1_GECHECK=1 (PC) compares it with gpu_cmd. */
#define RUN_PAD 16
static inline void copy_vert(uint8_t *d, const uint8_t *s, uint32_t st) {   /* may write up to 15 bytes more */
#ifdef __ARM_NEON
    for (uint32_t i = 0; i < st; i += 16) vst1q_u8(d + i, vld1q_u8(s + i));
#else
    memcpy(d, s, st);
#endif
}
static inline int run_add_fast(uint32_t data) {
    JRun *r = g_run.r;
    const int type = (int)((data >> 16) & 7);
    const uint32_t count = data & 0xFFFF;
    if (!r || g_run.gen != g_state_gen || type != g_run.type || (g_run.quad >= 0 && (count == 4) != g_run.quad)) return 0;
    const uint32_t st = g_run.stride, n = count * st;
    if (count - 1 > 63 || n + RUN_PAD > (uint32_t)(g_run.vend - g_run.v) || r->ndraw == RUN_DRAWS || r->nv + (int)count > RUN_VERTS) return 0;
    const uint32_t vo = (g_vaddr & 0x1FFFFFFFu) - RAM_BASE;
    uint8_t *d = g_run.v;
    if (g_run.idx) {
        const uint32_t io = (g_iaddr & 0x1FFFFFFFu) - RAM_BASE, isz = g_run.idx == 1 ? 1 : 2;
        /* 65536 vertices of 64 bytes at most: inside the memory block whatever the numbers are */
        if (io > RAM_SIZE - 128 || vo > RAM_SIZE - (4u << 20) - 64 || st > 64) return 0;
        const uint8_t *ip = g_ram + io, *vb = g_ram + vo;
        if (isz == 1) for (uint32_t i = 0; i < count; i++, d += st) copy_vert(d, vb + ip[i] * st, st);
        else for (uint32_t i = 0; i < count; i++, d += st) copy_vert(d, vb + (uint32_t)(ip[2 * i] | ip[2 * i + 1] << 8) * st, st);
        g_iaddr += count * isz;
    } else {
        if (vo > RAM_SIZE - n - 16) return 0;
        copy_vert(d, g_ram + vo, n);
        g_vaddr += n;
    }
    g_run.v += n; g_run.cnt[r->ndraw++] = (uint16_t)count; r->nv += (int)count;
    return 1;
}
#define GADDR(b, d) ((off + (((b) & 0x000F0000u) << 8 | ((d) & 0x00FFFFFFu))) & 0x0FFFFFFFu)
/* a run of matrix values; only a value that is really new makes the draw state new */
static const uint32_t *run_matrix(const uint32_t *p, const uint32_t *end, uint32_t op, float *m, int *ip, int size) {
    int i = *ip;
    uint32_t diff = 0;
    for (; p < end && *p >> 24 == op; p++) {
        uint32_t b = *p << 8, o;
        memcpy(&o, &m[i], 4);
        diff |= b ^ o;
        memcpy(&m[i], &b, 4);
        if (++i == size) i = 0;
    }
    *ip = i;
    if (diff) g_state_gen++;
    return p;
}
/* what gpu_run does with a command: 0 draw state, 1 its own case, 2 nothing, 3 gpu_cmd, 4 leave to the caller */
static const uint8_t run_op[256] = {
    [0x00] = 2, [0x01] = 1, [0x02] = 1, [0x08] = 4, [0x09] = 2, [0x0A] = 4, [0x0B] = 4, [0x0C] = 4, [0x0D] = 4,
    [0x0E] = 4, [0x0F] = 4, [0x10] = 1, [0x13] = 4, [0x14] = 4, [0x2A] = 3, [0x2B] = 3, [0x3A] = 1, [0x3B] = 1, [0x3C] = 1,
    [0x3D] = 1, [0x3E] = 1, [0x3F] = 1, [0x40] = 3, [0x41] = 3, [0xC4] = 3, [0xEA] = 3 };
const uint32_t *gpu_run(const uint32_t *p, const uint32_t *end, uint32_t *base, uint32_t off, uint32_t *prims) {
    uint32_t b = *base, np = 0, fast = 0;
    while (p < end) {
        const uint32_t cmd = *p, op = cmd >> 24, data = cmd & 0x00FFFFFFu;
        if (op == 0x12 && end - p >= 24 && p[1] >> 24 == 0x10 && p[2] >> 24 == 0x02 && p[3] >> 24 == 0x10 && p[4] >> 24 == 0x01 && p[5] >> 24 == 0x04) {
            /* a small mesh; meanwhile fetch what the next ones need into the cache */
            __builtin_prefetch(p + 24);
            if (p[14] >> 24 == 0x02) {
                const uint32_t a = (GADDR(p[13], p[14]) & 0x1FFFFFFFu) - RAM_BASE;
                if (a < RAM_SIZE) __builtin_prefetch(g_ram + a);
            }
            if (p[8] >> 24 == 0x02 && p[10] >> 24 == 0x01 && g_run.idx) {
                const uint32_t ia = (GADDR(p[7], p[8]) & 0x1FFFFFFFu) - RAM_BASE, va = (GADDR(p[9], p[10]) & 0x1FFFFFFFu) - RAM_BASE;
                if (ia < RAM_SIZE - 16 && va < RAM_SIZE - (5u << 20) && g_run.stride <= 64) {
                    const uint8_t *ip = g_ram + ia, *vb = g_ram + va;
                    const uint32_t st = g_run.stride;
                    if (g_run.idx == 1) { __builtin_prefetch(vb + ip[0] * st); __builtin_prefetch(vb + ip[1] * st); __builtin_prefetch(vb + ip[2] * st); }
                    else { uint16_t k[3]; memcpy(k, ip, 6); __builtin_prefetch(vb + k[0] * st); __builtin_prefetch(vb + k[1] * st); __builtin_prefetch(vb + k[2] * st); }
                }
            }
            if (g_ge[0x12] != (int)data) { g_ge[0x12] = (int)data; g_state_gen++; }
            g_iaddr = GADDR(p[1], p[2]);
            b = p[3] & 0x00FF0000u;
            g_vaddr = GADDR(b, p[4]);
            p += 5;                             /* the PRIM comes next */
            goto prim;
        }
        if (op == 0x04) {
        prim:
            np++;
            if (__builtin_expect(g_present_waiting, 0) || !run_add_fast(*p & 0x00FFFFFFu)) gpu_cmd(*p, 0); else fast++;
            p++;
            continue;
        }
        switch (run_op[op]) {
        case 0:
            if (g_ge[op] != (int)data) { g_ge[op] = (int)data; g_state_gen++; }
            p++;
            break;
        case 1:
            switch (op) {
            case 0x10: b = cmd & 0x00FF0000u; p++; break;
            case 0x01: g_vaddr = GADDR(b, data); p++; break;
            case 0x02: g_iaddr = GADDR(b, data); p++; break;
            case 0x3A: g_world_i = (int)(data % 12); p++; break;
            case 0x3C: g_view_i = (int)(data % 12); p++; break;
            case 0x3E: g_proj_i = (int)(data % 16); p++; break;
            case 0x3B: p = run_matrix(p, end, op, g_world, &g_world_i, 12); break;
            case 0x3D: p = run_matrix(p, end, op, g_view, &g_view_i, 12); break;
            case 0x3F: p = run_matrix(p, end, op, g_proj, &g_proj_i, 16); break;
            }
            break;
        case 2: p++; break;
        case 3: gpu_cmd(cmd, GADDR(b, data)); p++; break;
        default: goto out;
        }
    }
out:
    g_gpu_prims += fast; g_perf[6] += fast;
    *prims += np; *base = b;
    return p;
}
#ifndef __vita__
/* test mode: follow the same words with gpu_cmd's rules on copies and compare what is left */
const uint32_t *gpu_run_checked(const uint32_t *p, const uint32_t *end, uint32_t *base, uint32_t off, uint32_t *prims) {
    static uint32_t rnd = 1, bad, words, calls;
    rnd = rnd * 1103515245u + 12345u;
    uint32_t max = 1 + (rnd >> 16) % 200;
    if ((uint32_t)(end - p) > max) end = p + max;
    static uint32_t ge[256]; float w[12], v[12], pr[16]; int wi = g_world_i, vi = g_view_i, pi = g_proj_i;
    memcpy(ge, g_ge, sizeof ge); memcpy(w, g_world, 48); memcpy(v, g_view, 48); memcpy(pr, g_proj, 64);
    uint32_t b = *base, va = g_vaddr, ia = g_iaddr, np = *prims, gp = g_gpu_prims;
    const uint32_t *s = p, *q = gpu_run(p, end, base, off, prims);
    for (; p < q; p++) {
        uint32_t op = *p >> 24, d = *p & 0xFFFFFF, n = d & 0xFFFF;
        ge[op] = d;
        switch (op) {
        case 0x01: va = GADDR(b, d); break;
        case 0x02: ia = GADDR(b, d); break;
        case 0x10: b = d & 0xFF0000; break;
        case 0x3A: wi = d % 12; break;  case 0x3B: w[wi] = f24(d); wi = (wi + 1) % 12; break;
        case 0x3C: vi = d % 12; break;  case 0x3D: v[vi] = f24(d); vi = (vi + 1) % 12; break;
        case 0x3E: pi = d % 16; break;  case 0x3F: pr[pi] = f24(d); pi = (pi + 1) % 16; break;
        case 0x04: {
            VFmt f; vfmt(ge[0x12], &f); np++; gp++;
            if (f.idx) ia += n * (f.idx == 1 ? 1 : f.idx == 2 ? 2 : 4); else va += n * (uint32_t)f.size * (uint32_t)f.morph;
            break; }
        }
    }
    int e = 0;
    for (int i = 0x11; i < 256; i++) if (i != 0x14 && !(i >= 0x3A && i <= 0x3F) && ge[i] != (uint32_t)g_ge[i]) e |= 1;
    if (memcmp(w, g_world, 48) || memcmp(v, g_view, 48) || memcmp(pr, g_proj, 64)) e |= 2;
    if (wi != g_world_i || vi != g_view_i || pi != g_proj_i) e |= 4;
    if (va != g_vaddr || ia != g_iaddr || b != *base) e |= 8;
    if (np != *prims || gp != g_gpu_prims) e |= 16;
    if (e && bad++ < 20) LOG("GECHECK: difference %X after %d words at %p (va %08X/%08X ia %08X/%08X base %08X/%08X)\n", e, (int)(q - s), (void *)s, va, g_vaddr, ia, g_iaddr, b, *base);
    words += (uint32_t)(q - s);
    if (++calls % 200000 == 0) LOG("GECHECK: %u stretches, %u words, %u different\n", calls, words, bad);
    return q;
}
#endif

void present_committed(void);               /* hle.c: the frame's place in the draw order is fixed */
/* ---- display ---------------------------------------------------------------------- */
/* Pictures the game copies into the framebuffer itself (movies). A target the GE has drawn
   into is otherwise never read back from the game's memory, so note where one went: it is
   shown from there until the GE draws into that buffer again, and read once per picture. */
void gpu_host_copy(void *p) {
    const uint32_t *j = (const uint32_t *)p;
    pthread_mutex_lock(&g_render_lock);
    memmove(MEMP(j[0]), MEMP(j[1]), j[2]);
    g_hw_lo = fb_key(j[0]); g_hw_hi = g_hw_lo + j[2];
    g_hw_on = g_hw_new = 1;
    pthread_mutex_unlock(&g_render_lock);
}
void gpu_present(uint32_t fb_addr, int stride, int psm) {
    int S = g_gpu_scale, pitch = 0;
    if (g_trace_frame < 0) { const char *e = getenv("SO1_GETRACE"), *n = getenv("SO1_GETRACELEN"); g_trace_frame = e ? atoi(e) : 0; if (n) g_trace_len = atoi(n); }
    g_present_n++;
    static uint32_t lastp; extern uint32_t g_gpu_prims; 
    if (g_present_n < 100 && g_present_n % 10 == 0) LOG("GPU: present %d, %u prims since last log\n", g_present_n, g_gpu_prims - lastp), lastp = g_gpu_prims;
    if (g_trace_frame > 0 && g_present_n >= g_trace_frame && g_present_n < g_trace_frame + g_trace_len) LOG("--- trace frame %d (present %08X) ---\n", g_present_n, fb_addr);
    static int np; if (np++ < 4 || (np & (np - 1)) == 0) LOG("GPU: present #%d %08X stride %d psm %d\n", np, fb_addr, stride, psm);
    (void)S; (void)pitch;
    g_present_waiting = 1;
    pthread_mutex_lock(&g_render_lock);
    g_present_waiting = 0;
    uint32_t key = fb_key(fb_addr);
    /* a target the GE has drawn into is never read back from the game's memory (see
       rb_display), so only frames the game writes itself need the lock while shown */
    if (g_hw_on && key >= g_hw_lo && key < g_hw_hi) {
        if (g_hw_new) {
            static uint32_t n;
            g_hw_new = 0;
            if (!(n++ & 255)) LOG("GPU: %u pictures shown from the game's own copies\n", n);
            while (g_pipe > 0 && q_busy()) host_sleep_us(100);
            rb_host_frame(key);
            present_now(key, stride, psm);
        }
        pthread_mutex_unlock(&g_render_lock);
        present_committed();
        rb_display_post();
        return;
    }
    int host_dialog_active(void);           /* a system dialog is drawn from this thread */
    if (g_pipe > 0 && ge_fb_known(key) && g_qpresent && !host_dialog_active()) {
        /* a frame the GE drew: show it from the draw queue, after its draws, so neither
           the game nor the GE thread waits for the worker to finish them; the game may
           get one present ahead (the queue keeps it in order) */
        uint32_t size = ALIGN8(sizeof(JHdr) + sizeof(JPresent));
        Worker *wk = q_pick();
        uint8_t *j = q_reserve(wk, size);
        JPresent *p = (JPresent *)(j + sizeof(JHdr));
        p->key = key; p->stride = stride; p->psm = psm;
        __atomic_fetch_add(&g_pres_q, 1, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&g_pres_w, 1, __ATOMIC_SEQ_CST);
        q_commit(wk, j, J_PRESENT, size);
        q_kick_all();
        pthread_mutex_unlock(&g_render_lock);
        present_committed();
        PQ_T0; gpu_present_settle(); PQ_ADD(6);
        return;
    }
    /* drawn by the game itself (movies) or no draw workers: show it now, once the
       queued draws are done; the lock keeps the game from changing it meanwhile */
    PQ_T0; while (g_pipe > 0 && q_busy()) host_sleep_us(100); PQ_ADD(6);
    present_now(key, stride, psm);
    pthread_mutex_unlock(&g_render_lock);
    present_committed();
    rb_display_post();
}
