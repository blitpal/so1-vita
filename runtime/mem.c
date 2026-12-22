/* Guest memory: 32 MB main RAM window, 2 MB VRAM, 16 KB scratchpad,
   the ELF image and a simple user-partition allocator. */
#include "runtime.h"
#include <stdlib.h>

uint8_t *g_ram;
uint8_t *g_vram;
static uint8_t g_scratch[0x4000];
static uint8_t g_dummy[0x40000];   /* absorbs host bulk copies to bad addresses */

#define USER_LO 0x08800000u
#define USER_HI 0x0A000000u

/* one bit per 64 KB of VRAM, set on every guest access there (game code and HLE get
   their pointers here); the GPU side reads VRAM without setting it, and checks a
   framebuffer's alpha only after its bits were set (gpu.c sync_alpha) */
volatile uint32_t g_vram_dirty, g_vram_dirty_p, g_vram_dirty_h;   /* _p, _h: the same, for gpu_present and gpu_field_alpha */
/* pieces whose alpha bytes are still only in gpu.c's copy of the field depth map */
volatile uint32_t g_vram_lazy;
void gpu_alpha_write(void);
void *mem_slow(uint32_t a) {
    uint32_t o = a & 0x1FFFFFFFu;
    if (o - VRAM_BASE < 0x00800000u) {
        const uint32_t b = 1u << ((o >> 16) & 31);
        if (__builtin_expect(g_vram_lazy & b, 0)) gpu_alpha_write();
        g_vram_dirty |= b; g_vram_dirty_p |= b; g_vram_dirty_h |= b;
        return g_vram + (o & (VRAM_SIZE - 1));
    }
    if (o - 0x10000u < 0x4000u) return g_scratch + (o - 0x10000u);
    static int warned;
    if (warned++ < 32) LOG("bad memory access 0x%08X\n", a);
    memset(g_dummy, 0, 64);
    return g_dummy;
}

/* ---- allocator: sorted list of blocks inside [heap_lo, USER_HI) ------------------ */
typedef struct Block { uint32_t addr, size; char name[32]; struct Block *next; } Block;
static Block *g_blocks;
static uint32_t heap_lo;

void mem_init(void) {
    /* one block: main RAM at (address & GMASK), VRAM at its own place in it, see cpu.h */
    g_ram = (uint8_t *)host_guest_memory(GMEM_SIZE);
    if (!g_ram) fatal("out of host memory\n");
    g_vram = g_ram + (VRAM_BASE & GMASK);
}
#ifdef SO1_TRACE
/* a recompiled function used an unchecked access for something else than aligned RAM */
void fast_bad(uint32_t b, uint32_t o, uint32_t size) {
    static uint32_t seen[512]; static int n; static unsigned total;
    const uint32_t a = b + o, p = a & 0x1FFFFFFFu, f = trace_stack[(trace_depth - 1) & 255];
    if (p - VRAM_BASE >= VRAM_TRACKED && p - VRAM_BASE < VRAM_SIZE && (b & GMASK) + o == (a & GMASK) && !(a & (size - 1))) return;   /* plain data */
    const int kind = (a & (size - 1)) ? 1 : p - VRAM_BASE < 0x00800000u ? 2 : p - RAM_BASE < RAM_SIZE ? 3 : 4;
    total++;
    for (int i = 0; i < n; i++) if (seen[i] == (f ^ (uint32_t)kind << 28)) return;
    if (n < 512) seen[n++] = f ^ (uint32_t)kind << 28;
    LOG("FASTMEM: f_%08X %s %08X (%08X + %08X) size %u, total %u\n", f, kind == 1 ? "misaligned" : kind == 2 ? "vram" : kind == 3 ? "base" : "outside", a, b, o, size, total);
}
#endif

int mem_load_elf(const char *path, uint32_t *gp_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = (uint8_t *)malloc(n);
    if (fread(d, 1, n, f) != (size_t)n) { fclose(f); free(d); return -2; }
    fclose(f);
    uint32_t phoff = *(uint32_t *)(d + 28);
    uint16_t phsz = *(uint16_t *)(d + 42), phn = *(uint16_t *)(d + 44);
    uint32_t top = 0;
    for (int i = 0; i < phn; i++) {
        uint32_t *p = (uint32_t *)(d + phoff + i * phsz);
        if (p[0] != 1) continue;
        uint32_t vaddr = p[2], off = p[1], fsz = p[4], msz = p[5];
        memcpy(MEMP(vaddr), d + off, fsz);
        memset((uint8_t *)MEMP(vaddr) + fsz, 0, msz - fsz);
        if (vaddr + msz > top) top = vaddr + msz;
        /* sceModuleInfo is at the start of the second-to-last part; find gp via section */
    }
    /* module info: find the "sopsp" name in .rodata.sceModuleInfo (attr(2) ver(2) name[28] gp) */
    uint32_t gp = 0;
    for (long o = 0; o + 0x34 <= n; o += 4) {
        if (memcmp(d + o + 4, "sopsp", 6) == 0) { gp = *(uint32_t *)(d + o + 32); break; }
    }
    free(d);
    heap_lo = (top + 0xFFFF) & ~0xFFFFu;
    *gp_out = gp;
    LOG("ELF loaded, image end 0x%08X, gp 0x%08X, heap 0x%08X-0x%08X\n", top, gp, heap_lo, USER_HI);
    return 0;
}

uint32_t mem_alloc(uint32_t size, int high, const char *name) {
    size = (size + 0xFF) & ~0xFFu;
    if (!size) size = 0x100;
    /* collect gaps */
    uint32_t best = 0;
    uint32_t prev_end = heap_lo;
    Block *b = g_blocks;
    for (;;) {
        uint32_t gap_end = b ? b->addr : USER_HI;
        if (gap_end - prev_end >= size) {
            uint32_t cand = high ? gap_end - size : prev_end;
            if (!best || (high ? cand > best : 0)) best = cand;
            if (!high) break;
        }
        if (!b) break;
        prev_end = b->addr + b->size;
        b = b->next;
    }
    if (!best) return 0;
    Block *nb = (Block *)calloc(1, sizeof *nb);
    nb->addr = best; nb->size = size;
    snprintf(nb->name, sizeof nb->name, "%s", name ? name : "");
    Block **pp = &g_blocks;
    while (*pp && (*pp)->addr < best) pp = &(*pp)->next;
    nb->next = *pp; *pp = nb;
    return best;
}

int mem_free(uint32_t addr) {
    for (Block **pp = &g_blocks; *pp; pp = &(*pp)->next) {
        if ((*pp)->addr == addr) { Block *b = *pp; *pp = b->next; free(b); return 0; }
    }
    return -1;
}

uint32_t mem_block_size(uint32_t addr) {
    for (Block *b = g_blocks; b; b = b->next) if (b->addr == addr) return b->size;
    return 0;
}

uint32_t mem_free_total(void) {
    uint32_t used = 0;
    for (Block *b = g_blocks; b; b = b->next) used += b->size;
    return USER_HI - heap_lo - used;
}
