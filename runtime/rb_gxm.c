/* GXM render backend (Vita): draws GE triangles and sprites on the Vita GPU into
   render targets kept at 2x the PSP resolution (960x544 on screen), with the same
   interface and target model as rb_soft.c (the reference).

   Shading uses one precompiled shader pair from vitaGL (third_party/vitagl_shaders,
   LGPL-3.0): position + texcoord + vertex colour, a texture environment (modulate,
   decal, blend, replace) and an alpha test. Untextured draws sample a white texel.
   Blending is GXM fixed function, one fragment program per blend state. Scissoring
   is done by clipping geometry on the CPU, so it is exact.

   Every call here runs under g_render_lock (GE thread draws, present thread scans
   out), so the GXM context is never used by two threads at once. */
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include "runtime.h"
#include "gpu.h"
#include <pthread.h>
#include <psp2/io/fcntl.h>
#include <psp2/gxm.h>
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../third_party/vitagl_shaders/texture2d_rgba_v.h"
#include "../third_party/vitagl_shaders/texture2d_rgba_f.h"
#include "../third_party/vitagl_shaders/rgba_f.h"

int g_gpu_scale = 2;
#define SC 2                      /* fixed scale on Vita */
#define TW 512                    /* logical target size, as rb_soft.c */
#define TH 512
#define PW (TW * SC)
#define PH (TH * SC)
#define MAXT 12
#define DW 960
#define DH 544
#define NDISP 4
#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

/* ---- GPU memory --------------------------------------------------------------- */
static void *gpu_alloc(SceKernelMemBlockType type, unsigned size, SceGxmMemoryAttribFlags attr) {
    size = type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW ? ALIGN(size, 256 * 1024) : ALIGN(size, 4096);
    SceUID uid = sceKernelAllocMemBlock("so1_gpu", type, size, NULL);
    if (uid < 0) { LOG("GXM: alloc %u bytes (type %X) failed %08X\n", size, type, uid); return NULL; }
    void *p = NULL;
    sceKernelGetMemBlockBase(uid, &p);
    int r = sceGxmMapMemory(p, size, attr);
    if (r < 0) { LOG("GXM: map failed %08X\n", r); sceKernelFreeMemBlock(uid); return NULL; }
    return p;
}
static void *usse_alloc(unsigned size, unsigned *off, int frag) {
    size = ALIGN(size, 4096);
    SceUID uid = sceKernelAllocMemBlock("so1_usse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, NULL);
    if (uid < 0) return NULL;
    void *p = NULL;
    sceKernelGetMemBlockBase(uid, &p);
    if (frag) sceGxmMapFragmentUsseMemory(p, size, off); else sceGxmMapVertexUsseMemory(p, size, off);
    return p;
}
static void *ph_alloc(void *ud, SceSize size) { (void)ud; return malloc(size); }
static void ph_free(void *ud, void *mem) { (void)ud; free(mem); }

/* ---- state -------------------------------------------------------------------- */
typedef struct {
    uint32_t key; int used, ge_drawn, stride, psm;
    uint32_t seq;                  /* bumped by every change the GE or an import makes */
    uint32_t *px;                 /* PW x PH, CPU- and GPU-visible */
    int wide;                      /* something was drawn past the 960x544 of the screen */
    SceGxmColorSurface surf, surf_scr;   /* all of it; the screen's part (same memory) */
    SceGxmDepthStencilSurface ss;  /* depth = the GE z buffer; 8-bit stencil = the PSP's framebuffer alpha; kept across scenes */
} Target;
static Target g_t[MAXT];

typedef struct { float x, y, z, u, v; uint32_t c; } GV;   /* 24 bytes, as the vertex stream */

static SceGxmContext *ctx;
static SceGxmShaderPatcher *patcher;
/* Fragment programs. P_ANY does every texture function and alpha test by testing
   uniforms for each pixel (about 30 instructions) and may discard, which also keeps the
   GPU from skipping hidden pixels: at 960x544 it is too slow on the console. The others
   are the few cases the game really uses, see small_programs(). */
enum { P_ANY, P_COL, P_MOD, P_MODK, P_FOG, P_BITK, P_MODN, P_FOGK, P_FOGN, NPROG };
static SceGxmShaderPatcherId g_pid[NPROG];
static int g_small;                       /* the small programs are in use */
static uint32_t g_ndraw[NPROG], g_nimp, g_nimpbits, g_nimpblk;
static SceGxmRenderTarget *rt_big, *rt_scr, *rt_disp;
static SceGxmDepthStencilSurface ds;
static SceGxmVertexProgram *vprog, *vprog2;   /* interleaved (GV); positions and colours in two streams (batches) */
static const SceGxmProgram *vgxp, *fgxp;
static SceGxmShaderPatcherId fid;
static const SceGxmProgramParameter *p_wvp, *p_cut, *p_op, *p_env, *p_envc;
static uint16_t *g_idx;           /* 0,1,2,... */
#define MAXIDX 63000              /* 16-bit indices must stay below 64000 */
static Target *g_scene;           /* target with an open scene, if any */
static int g_ok;

static uint32_t *g_disp[NDISP];
static SceGxmColorSurface g_dsurf[NDISP];
static SceGxmSyncObject *g_dsync[NDISP];
static int g_dcur;

/* Rings of vertex data and texture copies. Space is handed out in a running
   ("virtual") offset; a byte is reused once the frame that used it has finished on
   the GPU, which the display scene's notification reports. Only a frame larger than
   a whole ring has to stop and wait for the GPU in the middle: breaking a scene
   costs a GPU sync, and Vita3K does not bring depth back exactly afterwards. */
#define VRING (24u << 20)
#define TPOOL (32u << 20)
#define NMARK 16
typedef struct {
    uint8_t *base;
    uint32_t size;
    uint64_t v;                           /* next free virtual offset */
    uint64_t done;                        /* everything below this is no longer read */
    uint64_t mark_v[NMARK];               /* where each submitted frame's data ends */
    uint32_t mark_f[NMARK];
    int nmark;
} Ring;
static Ring g_vr, g_tr;
static volatile uint32_t *g_notif;        /* frame number of the last display scene done */
static uint32_t g_frame_no;               /* display scenes submitted */

typedef struct { uint32_t key; int w, h; void *data; uint64_t v; int opaque; } TexUp;
static int g_tex_opaque;                  /* the texture tex_upload returned last has alpha 255 everywhere */
#define NTEX 512
static TexUp g_tc[NTEX];
static uint32_t *g_white;

typedef struct { uint32_t key; SceGxmFragmentProgram *fp; } FpEnt;
static FpEnt g_fp[64];
static int g_nfp;

typedef struct { const void *addr; uint32_t frame; int dialog; } DispData;
static uint32_t g_disp_sent, g_disp_done;
int rb_display_backlog(void) { return (int)(__atomic_load_n(&g_disp_sent, __ATOMIC_ACQUIRE) - __atomic_load_n(&g_disp_done, __ATOMIC_ACQUIRE)); }
/* ---- scenes ------------------------------------------------------------------- */
static void scene_end(void) {
    if (!g_scene) return;
    sceGxmEndScene(ctx, NULL, NULL);
    g_scene = NULL;
}
static void scene_state(float w, float h) {
    sceGxmSetViewport(ctx, w / 2, w / 2, h / 2, -h / 2, 0.0f, 1.0f);     /* depth = clip z / w, 0..1 */
    sceGxmSetCullMode(ctx, SCE_GXM_CULL_NONE);
    sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                              SCE_GXM_STENCIL_OP_KEEP, 0xFF, 0);
    sceGxmSetVertexProgram(ctx, vprog);
    sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_NONE, 0, 0, 0, 0);
}
/* A scene reads its colour, depth and stencil from memory and writes them back for every tile
   of the render target, so only the part that is drawn to is worth a tile: 960x544 is half of
   1024x1024. A target that gets a draw past that goes on with all of it. */
static int g_scenes_frame, g_scenes_max, g_disp_n;
static int g_noload;                      /* the next scene starts with a clear of everything */
static uint32_t g_nscene, g_nnoload;
static void scene_begin(Target *t) {
    const int noload = g_noload;
    g_noload = 0;
    if (g_scene == t) return;
    scene_end();
    sceGxmDepthStencilSurfaceSetForceLoadMode(&t->ss, noload ? SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED : SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
    g_nscene++; g_nnoload += (uint32_t)noload;
    sceGxmBeginScene(ctx, 0, t->wide ? rt_big : rt_scr, NULL, NULL, NULL, t->wide ? &t->surf : &t->surf_scr, &t->ss);
    scene_state(PW, PH);
    g_scene = t;
    g_scenes_frame++;
}
/* wait for all GPU work (CPU is about to touch memory the GPU may use) */
static void gpu_idle(void) {
    extern uint64_t g_perf[8]; g_perf[3]++;
    scene_end();
    sceGxmFinish(ctx);
}

static uint64_t g_ring_waits, g_ring_breaks;
int rb_frames_behind(void) { return g_notif ? (int)(g_frame_no - *g_notif) : 0; }   /* frames the GPU has not finished */
void rb_draw_stats(void) {
    static uint32_t l[NPROG], li, lb, lk;
    static uint32_t ls, ln;
    LOG("  GPU scenes: %u, %u of them without reading the old depth\n", g_nscene - ls, g_nnoload - ln);
    ls = g_nscene; ln = g_nnoload;
    LOG("  GPU draws: colour %u, texture %u, texture+cut %u, fog %u, general %u; alpha imports %u with %u bit passes (%u full screens)\n",
        g_ndraw[P_COL] - l[P_COL], g_ndraw[P_MOD] - l[P_MOD], g_ndraw[P_MODK] + g_ndraw[P_MODN] - l[P_MODK] - l[P_MODN],
        g_ndraw[P_FOG] + g_ndraw[P_FOGK] + g_ndraw[P_FOGN] - l[P_FOG] - l[P_FOGK] - l[P_FOGN],
        g_ndraw[P_ANY] - l[P_ANY], g_nimp - li, g_nimpbits - lb, (g_nimpblk - lk + 127) / 255);
    memcpy(l, g_ndraw, sizeof l); li = g_nimp; lb = g_nimpbits; lk = g_nimpblk;
}
static int frame_done(uint32_t f) { return (int32_t)(*g_notif - f) >= 0; }
static void *ring_alloc(Ring *r, uint32_t size, int *broke) {
    uint64_t v = r->v;
    uint32_t off = (uint32_t)(v % r->size);
    if (off + size > r->size) v += r->size - off;           /* no wrapping inside one block */
    uint64_t need = v + size > r->size ? v + size - r->size : 0;   /* must be free below this */
    if (need > r->done) {
        int i = 0;
        while (i < r->nmark && r->mark_v[i] < need) i++;
        if (i < r->nmark) {                                  /* an earlier frame: wait for it */
            uint32_t f = r->mark_f[i];
            if (!frame_done(f)) {
                g_ring_waits++;
                for (int t = 0; !frame_done(f) && t < 4000; t++) sceKernelDelayThread(50);
                if (!frame_done(f)) { LOG("GXM: frame %u never reported done\n", f); sceGxmFinish(ctx); }
            }
            r->done = r->mark_v[i];
            memmove(r->mark_v, r->mark_v + i + 1, (size_t)(r->nmark - i - 1) * sizeof r->mark_v[0]);
            memmove(r->mark_f, r->mark_f + i + 1, (size_t)(r->nmark - i - 1) * sizeof r->mark_f[0]);
            r->nmark -= i + 1;
        } else {                                             /* this frame's own data: stop the GPU */
            Target *t = g_scene;
            g_ring_breaks++;
            gpu_idle();
            r->done = r->v;
            r->nmark = 0;
            if (t) scene_begin(t);
            if (broke) *broke = 1;
        }
    }
    r->v = v + size;
    return r->base + (uint32_t)(v % r->size);
}
static void ring_mark(Ring *r, uint32_t f) {
    if (r->nmark == NMARK) {                                 /* keep the newest marks */
        memmove(r->mark_v, r->mark_v + 1, (NMARK - 1) * sizeof r->mark_v[0]);
        memmove(r->mark_f, r->mark_f + 1, (NMARK - 1) * sizeof r->mark_f[0]);
        r->nmark--;
    }
    r->mark_v[r->nmark] = r->v; r->mark_f[r->nmark] = f; r->nmark++;
}
static void *vring_alloc(uint32_t size) { return ring_alloc(&g_vr, ALIGN(size, 16), NULL); }

/* ---- small fragment programs ---------------------------------------------------
   Built from texture2d_rgba_f by replacing its code only: interpolants (pa0-3 = vertex
   colour, pa4-7 = texel), uniforms (sa0 = alphaCut) and literals stay as compiled, and
   each instruction below is one the official compiler emits for the same job. A program
   with a discard has two phases: test, then output. No shader compiler is needed. */
static const uint32_t c_mod[] = {           /* texel * colour */
    0x00000000, 0xFA440700,                 /* PHAS (the only phase) */
    0x00000000, 0xF8000940,                 /* NOP, no rescheduling while i0 is in use */
    0xAF998206, 0x40C00DBC,                 /* i0 = pa4..7 */
    0x8F04003C, 0x08A44F84,                 /* i0 = pa0..3 * i0 */
    0x10046F00, 0x08A50186,                 /* pa0.xy = max(i0.xy, 0) */
    0x104D6F00, 0x08810182,                 /* pa2.xy = max(i0.zw, 0) */
    0xA0198002, 0x40800D7E };               /* output half4(pa0..3) */
static const uint32_t c_modk[] = {          /* texel * colour, kept where alpha > alphaCut */
    0x00000000, 0xFA440100,                 /* PHAS 1 */
    0x00000000, 0xF8000940,
    0xAF998206, 0x40C00DBC,
    0x8F04003C, 0x08A44F84,
    0x10046F00, 0x08A50186,
    0x104D6F00, 0x08810182,
    0xB0038080, 0x4888CA95,                 /* p1 = pa2.y > sa0 */
    0xF0000408, 0xF9300406,                 /* discard unless p1 */
    0x00000000, 0xF8040140,                 /* end of phase 1 */
    0x00000000, 0xFA440700,                 /* PHAS 2 (instruction 9) */
    0xA0198002, 0x40800D7E };
static const uint32_t c_fog[] = {           /* colour.rgb, texel.a * colour.a */
    0x00000000, 0xFA440700,
    0x00000000, 0xF8000940,
    0xAF998002, 0x40C00DBC,                 /* i0 = pa0..3 */
    0x804D8043, 0x18E18102,                 /* pa2.y = i0.w * pa6.y */
    0xA0198002, 0x40800D7E };
/* the test of c_modk before either output: KEEP_GT alpha > alphaCut, KEEP_LE alpha <= alphaCut */
#define KEEP_GT 0x4888CA95
#define KEEP_LE 0x4888C515
static const uint32_t c_modn[] = {          /* texel * colour, kept where alpha <= alphaCut */
    0x00000000, 0xFA440100,
    0x00000000, 0xF8000940,
    0xAF998206, 0x40C00DBC,
    0x8F04003C, 0x08A44F84,
    0x10046F00, 0x08A50186,
    0x104D6F00, 0x08810182,
    0xB0038080, KEEP_LE,
    0xF0000408, 0xF9300406,
    0x00000000, 0xF8040140,
    0x00000000, 0xFA440700,
    0xA0198002, 0x40800D7E };
#define C_FOGT(name, keep) static const uint32_t name[] = {     /* c_fog, kept where its alpha passes */ \
    0x00000000, 0xFA440100,                 \
    0x00000000, 0xF8000940,                 \
    0xAF998002, 0x40C00DBC,                 \
    0x804D8043, 0x18E18102,                 \
    0xB0038080, keep,                       \
    0xF0000408, 0xF9300406,                 \
    0x00000000, 0xF8040140,                 \
    0x00000000, 0xFA440700,                 /* instruction 7 */ \
    0xA0198002, 0x40800D7E };
C_FOGT(c_fogk, KEEP_GT)
C_FOGT(c_fogn, KEEP_LE)
static const uint32_t c_bitk[] = {          /* colour, kept where texel alpha > alphaCut */
    0x00000000, 0xFA440100,
    0xB0038180, 0x4888CA95,                 /* p1 = pa6.y > sa0 */
    0xF0000408, 0xF9300406,
    0x00000000, 0xF8040140,
    0x00000000, 0xFA440700,                 /* instruction 4 */
    0xA0198002, 0x40800D7E };
static int small_program(int id, const uint32_t *code, unsigned bytes, unsigned phase2) {
    enum { CODE = 196 };
    static uint32_t mem[NPROG][(sizeof texture2d_rgba_f + 3) / 4];
    uint32_t *w = mem[id];
    memcpy(w, texture2d_rgba_f, sizeof texture2d_rgba_f);
    /* the layout these offsets rely on */
    if (w[0] != 0x00505847 || w[5] != 0x00001809 || w[14] != 0x00020000 || w[15] != 55 || w[16] != CODE - 64 || w[48] != 53) return -1;
    w[3] ^= 0x5E000000u + (uint32_t)id; w[4] ^= 0x5E000000u + (uint32_t)id;      /* its own identity */
    if (!phase2) { w[5] = 0x00001801; w[14] = 0x00010000; }                      /* one phase, no discard */
    w[13] = 0;                              /* no temporaries */
    w[15] = bytes / 8;
    w[48] = phase2;                         /* where the last phase starts */
    memcpy((uint8_t *)w + CODE, code, bytes);
    if (sceGxmProgramCheck((const SceGxmProgram *)w) < 0) return -1;
    return sceGxmShaderPatcherRegisterProgram(patcher, (const SceGxmProgram *)w, &g_pid[id]);
}
static void small_programs(void) {
    const char *e = getenv("SO1_BIGSHADER");                                     /* 1: the one big program, to compare */
    if (e && atoi(e)) { LOG("GXM: using the big fragment program only\n"); return; }
    int r = sceGxmShaderPatcherRegisterProgram(patcher, (const SceGxmProgram *)rgba_f, &g_pid[P_COL]);
    if (r >= 0) r = small_program(P_MOD, c_mod, sizeof c_mod, 0);
    if (r >= 0) r = small_program(P_MODK, c_modk, sizeof c_modk, 9);
    if (r >= 0) r = small_program(P_FOG, c_fog, sizeof c_fog, 0);
    if (r >= 0) r = small_program(P_BITK, c_bitk, sizeof c_bitk, 4);
    if (r >= 0) r = small_program(P_MODN, c_modn, sizeof c_modn, 9);
    if (r >= 0) r = small_program(P_FOGK, c_fogk, sizeof c_fogk, 7);
    if (r >= 0) r = small_program(P_FOGN, c_fogn, sizeof c_fogn, 7);
    g_small = r >= 0;
    if (!g_small) LOG("GXM: small fragment programs not available (%08X)\n", r);
}

static void disp_cb(const void *data) { (void)data; }
/* ---- init --------------------------------------------------------------------- */
void rb_init(void) {
    SceGxmInitializeParams ip;
    memset(&ip, 0, sizeof ip);
    ip.displayQueueMaxPendingCount = 1;                  /* not used, see flip_main */
    ip.displayQueueCallback = disp_cb;
    ip.displayQueueCallbackDataSize = sizeof(DispData);
    ip.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    int r = sceGxmInitialize(&ip);
    if (r < 0) { LOG("GXM: initialize failed %08X\n", r); return; }

    SceGxmContextParams cp;
    memset(&cp, 0, sizeof cp);
    cp.hostMem = malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    cp.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    cp.vdmRingBufferMem = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE, SCE_GXM_MEMORY_ATTRIB_READ);
    cp.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    cp.vertexRingBufferMem = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE, SCE_GXM_MEMORY_ATTRIB_READ);
    cp.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
    cp.fragmentRingBufferMem = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE, SCE_GXM_MEMORY_ATTRIB_READ);
    cp.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    unsigned fuo = 0;
    cp.fragmentUsseRingBufferMem = usse_alloc(SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE, &fuo, 1);
    cp.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    cp.fragmentUsseRingBufferOffset = fuo;
    r = sceGxmCreateContext(&cp, &ctx);
    if (r < 0) { LOG("GXM: context failed %08X\n", r); return; }

    SceGxmRenderTargetParams rp;
    memset(&rp, 0, sizeof rp);
    rp.width = PW; rp.height = PH; rp.scenesPerFrame = 8;
    rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE; rp.driverMemBlock = -1;
    if ((r = sceGxmCreateRenderTarget(&rp, &rt_big)) < 0) { LOG("GXM: render target failed %08X\n", r); return; }
    rp.width = DW; rp.height = DH;
    if ((r = sceGxmCreateRenderTarget(&rp, &rt_scr)) < 0) { LOG("GXM: screen target failed %08X\n", r); return; }
    rp.scenesPerFrame = 1;
    if ((r = sceGxmCreateRenderTarget(&rp, &rt_disp)) < 0) { LOG("GXM: display target failed %08X\n", r); return; }

    /* depth/stencil is never tested or stored, but a scene needs one */
    void *dmem = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4 * ALIGN(PW, 32) * ALIGN(PH, 32), SCE_GXM_MEMORY_ATTRIB_RW);
    sceGxmDepthStencilSurfaceInit(&ds, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, ALIGN(PW, 32), dmem, NULL);

    for (int i = 0; i < NDISP; i++) {
        g_disp[i] = (uint32_t *)gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, DW * DH * 4, SCE_GXM_MEMORY_ATTRIB_RW);
        if (!g_disp[i]) return;
        memset(g_disp[i], 0, DW * DH * 4);
        sceGxmColorSurfaceInit(&g_dsurf[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                               SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, DW, DH, DW, g_disp[i]);
        sceGxmSyncObjectCreate(&g_dsync[i]);
    }

    /* shader patcher and the one program pair */
    const unsigned pbs = 64 * 1024, vus = 64 * 1024, fus = 64 * 1024;
    unsigned vuo = 0, fuo2 = 0;
    SceGxmShaderPatcherParams pp;
    memset(&pp, 0, sizeof pp);
    pp.hostAllocCallback = ph_alloc; pp.hostFreeCallback = ph_free;
    pp.bufferMem = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, pbs, SCE_GXM_MEMORY_ATTRIB_READ);
    pp.bufferMemSize = pbs;
    pp.vertexUsseMem = usse_alloc(vus, &vuo, 0); pp.vertexUsseMemSize = vus; pp.vertexUsseOffset = vuo;
    pp.fragmentUsseMem = usse_alloc(fus, &fuo2, 1); pp.fragmentUsseMemSize = fus; pp.fragmentUsseOffset = fuo2;
    if ((r = sceGxmShaderPatcherCreate(&pp, &patcher)) < 0) { LOG("GXM: patcher failed %08X\n", r); return; }

    vgxp = (const SceGxmProgram *)texture2d_rgba_v;
    fgxp = (const SceGxmProgram *)texture2d_rgba_f;
    if (sceGxmProgramCheck(vgxp) < 0 || sceGxmProgramCheck(fgxp) < 0) { LOG("GXM: shader check failed\n"); return; }
    SceGxmShaderPatcherId vid;
    sceGxmShaderPatcherRegisterProgram(patcher, vgxp, &vid);
    sceGxmShaderPatcherRegisterProgram(patcher, fgxp, &fid);
    g_pid[P_ANY] = fid;
    small_programs();
    const SceGxmProgramParameter *pa = sceGxmProgramFindParameterByName(vgxp, "position");
    const SceGxmProgramParameter *pt = sceGxmProgramFindParameterByName(vgxp, "texcoord");
    const SceGxmProgramParameter *pc = sceGxmProgramFindParameterByName(vgxp, "color");
    p_wvp = sceGxmProgramFindParameterByName(vgxp, "wvp");
    p_cut = sceGxmProgramFindParameterByName(fgxp, "alphaCut");
    p_op = sceGxmProgramFindParameterByName(fgxp, "alphaOp");
    p_env = sceGxmProgramFindParameterByName(fgxp, "texEnv");
    p_envc = sceGxmProgramFindParameterByName(fgxp, "texEnvColor");
    if (!pa || !pt || !pc || !p_wvp || !p_cut || !p_op || !p_env || !p_envc) { LOG("GXM: shader parameters missing\n"); return; }
    SceGxmVertexAttribute at[3];
    at[0].streamIndex = 0; at[0].offset = 0;  at[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; at[0].componentCount = 3;
    at[0].regIndex = (uint16_t)sceGxmProgramParameterGetResourceIndex(pa);
    at[1].streamIndex = 0; at[1].offset = 12; at[1].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; at[1].componentCount = 2;
    at[1].regIndex = (uint16_t)sceGxmProgramParameterGetResourceIndex(pt);
    at[2].streamIndex = 0; at[2].offset = 20; at[2].format = SCE_GXM_ATTRIBUTE_FORMAT_U8N; at[2].componentCount = 4;
    at[2].regIndex = (uint16_t)sceGxmProgramParameterGetResourceIndex(pc);
    SceGxmVertexStream st = { sizeof(GV), SCE_GXM_INDEX_SOURCE_INDEX_16BIT };
    if ((r = sceGxmShaderPatcherCreateVertexProgram(patcher, vid, at, 3, &st, 1, &vprog)) < 0) { LOG("GXM: vertex program failed %08X\n", r); return; }

    at[2].streamIndex = 1; at[2].offset = 0;
    SceGxmVertexStream st2[2] = { { sizeof(RbPos), SCE_GXM_INDEX_SOURCE_INDEX_16BIT }, { 4, SCE_GXM_INDEX_SOURCE_INDEX_16BIT } };
    if ((r = sceGxmShaderPatcherCreateVertexProgram(patcher, vid, at, 3, st2, 2, &vprog2)) < 0) { LOG("GXM: vertex program 2 failed %08X\n", r); return; }

    g_idx = (uint16_t *)gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, MAXIDX * 2, SCE_GXM_MEMORY_ATTRIB_READ);
    for (int i = 0; i < MAXIDX; i++) g_idx[i] = (uint16_t)i;
    g_vr.base = (uint8_t *)gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, VRING, SCE_GXM_MEMORY_ATTRIB_READ);
    g_vr.size = VRING;
    /* textures in video memory: the GPU reads it faster, and the CPU does not compete for it */
    g_tr.base = (uint8_t *)gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, TPOOL, SCE_GXM_MEMORY_ATTRIB_READ);
    if (!g_tr.base) g_tr.base = (uint8_t *)gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, TPOOL, SCE_GXM_MEMORY_ATTRIB_READ);
    g_tr.size = TPOOL;
    g_notif = sceGxmGetNotificationRegion() + 7;
    *g_notif = 0;
    g_white = (uint32_t *)gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4096, SCE_GXM_MEMORY_ATTRIB_READ);
    if (!g_idx || !g_vr.base || !g_tr.base || !g_white) return;
    for (int i = 0; i < 64; i++) g_white[i] = 0xFFFFFFFFu;
    g_ok = 1;
    LOG("GXM: ready (%dx%d targets, %d display buffers)\n", PW, PH, NDISP);
}

/* ---- targets ------------------------------------------------------------------ */
static uint32_t from_fb(const uint8_t *p, int psm) {
    if (psm == 3) { uint32_t v; memcpy(&v, p, 4); return v; }
    uint32_t v = (uint32_t)p[0] | (uint32_t)p[1] << 8, r, g, b, a;
    if (psm == 0) { r = (v & 31) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = (v >> 11) * 255 / 31; a = 255; }
    else if (psm == 1) { r = (v & 31) * 255 / 31; g = ((v >> 5) & 31) * 255 / 31; b = ((v >> 10) & 31) * 255 / 31; a = v >> 15 ? 255 : 0; }
    else { r = (v & 15) * 17; g = ((v >> 4) & 15) * 17; b = ((v >> 8) & 15) * 17; a = (v >> 12) * 17; }
    return r | g << 8 | b << 16 | a << 24;
}

static void import_vram(Target *t) {
    gpu_idle();
    int bpp = t->psm == 3 ? 4 : 2;
    /* build each doubled row in cached memory and only write the target: reading the
       target back (it is GPU memory) costs ~25 ms a frame on the Vita */
    static uint32_t row[480 * SC];
    for (int y = 0; y < 272; y++) {
        uint32_t *d0 = t->px + (size_t)y * SC * PW;
        uint32_t a0 = t->key + (uint32_t)(y * t->stride * bpp);
        if (mem_valid(a0) && mem_valid(a0 + 480u * (uint32_t)bpp - 1)) {
            const uint8_t *src = (const uint8_t *)MEMP(a0);
            if (t->psm == 3) for (int x = 0; x < 480; x++) { uint32_t c; memcpy(&c, src + x * 4, 4); row[x * 2] = row[x * 2 + 1] = c; }
            else for (int x = 0; x < 480; x++) { uint32_t c = from_fb(src + x * 2, t->psm); row[x * 2] = row[x * 2 + 1] = c; }
        } else
            for (int x = 0; x < 480; x++) {
                uint32_t a = a0 + (uint32_t)(x * bpp);
                uint32_t c = mem_valid(a) ? from_fb((const uint8_t *)MEMP(a), t->psm) : 0;
                row[x * 2] = row[x * 2 + 1] = c;
            }
        memcpy(d0, row, sizeof row);
        memcpy(d0 + PW, row, sizeof row);
    }
}

static Target *target(uint32_t key, int stride, int psm, int create) {
    for (int i = 0; i < MAXT; i++) if (g_t[i].used && g_t[i].key == key) {
        g_t[i].stride = stride; g_t[i].psm = psm; return &g_t[i];
    }
    if (!create || !g_ok) return NULL;
    for (int i = 0; i < MAXT; i++) if (!g_t[i].used) {
        Target *t = &g_t[i];
        if (!t->px) {
            t->px = (uint32_t *)gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, PW * PH * 4, SCE_GXM_MEMORY_ATTRIB_RW);
            if (!t->px) return NULL;
            sceGxmColorSurfaceInit(&t->surf, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                                   SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, PW, PH, PW, t->px);
            sceGxmColorSurfaceInit(&t->surf_scr, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                                   SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, DW, DH, PW, t->px);
            unsigned dsz = 4u * ALIGN(PW, 32) * ALIGN(PH, 32);
            void *dm = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, dsz, SCE_GXM_MEMORY_ATTRIB_RW);
            if (!dm) return NULL;
            memset(dm, 0, dsz);
            sceGxmDepthStencilSurfaceInit(&t->ss, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                          ALIGN(PW, 32), dm, NULL);
            sceGxmDepthStencilSurfaceSetForceLoadMode(&t->ss, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
            sceGxmDepthStencilSurfaceSetForceStoreMode(&t->ss, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
        }
        t->used = 1; t->key = key; t->stride = stride; t->psm = psm; t->ge_drawn = 0; t->wide = 0;
        memset(t->px, 0, (size_t)PW * PH * 4);
        import_vram(t);
        LOG("GPU: new render target %08X stride %d psm %d\n", key, stride, psm);
        return t;
    }
    return NULL;
}

static void batch_flush(void);
const uint32_t *rb_target_texture(uint32_t addr, int psm_tex, int *pitch, int *maxw, int *maxh) {
    batch_flush();
    if (psm_tex > 3) return NULL;
    for (int i = 0; i < MAXT; i++) {
        Target *t = &g_t[i];
        if (!t->used || !t->ge_drawn || addr < t->key) continue;
        uint32_t bpp = t->psm == 3 ? 4 : 2, off = addr - t->key;
        if (off >= (uint32_t)t->stride * 272 * bpp) continue;   /* past the screen is another picture's memory */
        uint32_t y = off / (t->stride * bpp), x = (off % (t->stride * bpp)) / bpp;
        *pitch = PW; *maxw = TW - (int)x; *maxh = TH - (int)y;
        return t->px + (size_t)y * SC * PW + x * SC;
    }
    return NULL;
}

/* ---- textures ----------------------------------------------------------------- */
/* Textures go up swizzled (Z order, y in the lowest bit): the ground and the trees of the world
   map are drawn at every angle and much reduced, where the texture cache gets little out of
   whole rows. Only powers of two from 8 up have that layout. */
static int tex_swizzled(int w, int h) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("SO1_LINEARTEX"); off = e && atoi(e); }            /* to compare */
    return !off && w >= 8 && h >= 8 && !(w & (w - 1)) && !(h & (h - 1));
}
static unsigned even_bits(unsigned v) {                  /* bits 0, 2, 4 ... of v, packed */
    v &= 0x55555555u; v = (v | v >> 1) & 0x33333333u; v = (v | v >> 2) & 0x0F0F0F0Fu;
    v = (v | v >> 4) & 0x00FF00FFu; return (v | v >> 8) & 0xFFFFu;
}
static void tex_swizzle(uint32_t *d, const uint32_t *src, int pitch, int w, int h) {
    /* squares of the shorter side, one after the other; inside them 4x4 blocks in Z order.
       Written front to back, as the destination is not cached */
    const int m = w < h ? w : h, nb = m * m / 16;
    for (int sq = 0; sq < (w > h ? w : h) / m; sq++) {
        const uint32_t *o = w > h ? src + sq * m : src + (size_t)sq * m * pitch;
        for (int b = 0; b < nb; b++, d += 16) {
            const uint32_t *a0 = o + (size_t)even_bits((unsigned)b) * 4 * pitch + even_bits((unsigned)b >> 1) * 4,
                           *a1 = a0 + pitch, *a2 = a1 + pitch, *a3 = a2 + pitch;
            d[0] = a0[0]; d[1] = a1[0]; d[2] = a0[1]; d[3] = a1[1]; d[4] = a2[0]; d[5] = a3[0]; d[6] = a2[1]; d[7] = a3[1];
            d[8] = a0[2]; d[9] = a1[2]; d[10] = a0[3]; d[11] = a1[3]; d[12] = a2[2]; d[13] = a3[2]; d[14] = a2[3]; d[15] = a3[3];
        }
    }
}
int rb_tex_zorder(int w, int h) { return tex_swizzled(w, h); }
#define PALROOM 1024                      /* a palette of 256 colours goes in front of its indices */
/* Both must start at a multiple of 1024 bytes. The Vita's GPU drops the lower bits of the address of
   8-bit textures in Z order, and does not carry past such a boundary inside a palette (seen on the console
   2026-12-20: pixels from 960 bytes too early, colours from 16 up wrong). Vita3K takes any address. */
#define PALALIGN 1024
int rb_tex_prepare(uint32_t *out, const uint32_t *px, int w, int h) {
    if (!tex_swizzled(w, h)) return 0;
    uint32_t all = 0xFFFFFFFFu;
    tex_swizzle(out, px, w, w, h);
    for (size_t i = 0; i < (size_t)w * (size_t)h && all >> 24 == 0xFF; i++) all &= out[i];
    return all >> 24 == 0xFF ? 3 : 1;
}
static void *tex_upload(const GState *s) {
    const int tw = s->tw << s->thi, th = s->th << s->thi;
    uint32_t key = s->tex_key;
    unsigned h = (key * 2654435761u) >> 23;            /* NTEX = 512 */
    for (int k = 0; k < 8; k++) {
        TexUp *e = &g_tc[(h + k) & (NTEX - 1)];
        if (e->data && e->key == key && e->w == tw && e->h == th) {
            /* reuse only recent uploads: a reuse does not protect the ring space from being
               written again before the GPU has drawn this frame, so keep half the ring
               (16 MB of uploads) between them; older ones are uploaded again */
            if (g_tr.v <= e->v + TPOOL / 2) { g_tex_opaque = e->opaque; return e->data; }
            e->data = NULL;
        }
    }
    int stride = ALIGN(tw, 8);
    uint32_t size = s->tpal ? PALROOM + (uint32_t)ALIGN(tw * th, 64) + PALALIGN - 64 : (uint32_t)ALIGN(stride * th * 4, 64);
    { extern uint64_t g_perf[8]; g_perf[4]++; }
    uint32_t *d = (uint32_t *)ring_alloc(&g_tr, size, NULL);
    uint64_t dv = g_tr.v - size;
    if (s->tpal) d = (uint32_t *)ALIGN((uintptr_t)d, PALALIGN);          /* the buffer's blocks start at multiples of 64 */
    uint32_t all = 0xFFFFFFFFu;
    const uint64_t t0 = s->thi ? host_time_us() : 0;
    const int swz = tex_swizzled(tw, th);
    if (s->tpal) { memcpy(d, s->texels, PALROOM + (size_t)(tw * th)); all = 0; }
    else if (s->tpre) { memcpy(d, s->texels, size); if (s->tpre == 1) all = 0; }
    else if (swz) tex_swizzle(d, s->texels, s->tpitch, tw, th);
    if (!s->tpre && !s->tpal) for (int y = 0; y < th; y++) {
        const uint32_t *src = s->texels + (size_t)y * s->tpitch;
        if (swz && all >> 24 != 0xFF) break;
        if (all >> 24 == 0xFF) for (int x = 0; x < tw; x++) all &= src[x];
        if (!swz) memcpy(d + (size_t)y * stride, src, (size_t)tw * 4);
    }
    if (s->thi) { static int n; if (n++ < 200) LOG("GXM: %dx%d %s sent to the GPU in %u us, at %08X (buffer +%llu)\n", tw, th, s->tpal ? "interface art" : "portrait", (unsigned)(host_time_us() - t0), (unsigned)(uintptr_t)d, (unsigned long long)(dv % 1024)); }
    TexUp *e = &g_tc[h & (NTEX - 1)];
    for (int k = 0; k < 8; k++) if (!g_tc[(h + k) & (NTEX - 1)].data) { e = &g_tc[(h + k) & (NTEX - 1)]; break; }
    e->key = key; e->w = tw; e->h = th; e->data = d; e->v = dv;
    e->opaque = g_tex_opaque = all >> 24 == 0xFF;
    return d;
}

/* ---- fragment programs (one per blend state) ---------------------------------- */
static int gxm_factor(int f, int is_src, uint32_t fix) {
    switch (f) {
    case 0: return is_src ? SCE_GXM_BLEND_FACTOR_DST_COLOR : SCE_GXM_BLEND_FACTOR_SRC_COLOR;
    case 1: return is_src ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR : SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 2: case 6: return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;          /* 2x factors approximated */
    case 3: case 7: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 4: case 8: return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
    case 5: case 9: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    default: {                                                       /* FIX: nearest of 0 / 1 */
        uint32_t sum = (fix & 255) + ((fix >> 8) & 255) + ((fix >> 16) & 255);
        if (fix != 0 && fix != 0xFFFFFF) { static int w; if (w++ < 8) LOG("GXM: fixed blend factor %06X approximated\n", fix); }
        return sum >= 384 ? SCE_GXM_BLEND_FACTOR_ONE : SCE_GXM_BLEND_FACTOR_ZERO;
    }
    }
}

static SceGxmFragmentProgram *frag_prog(const GState *s, int prog) {
    SceGxmBlendInfo bi;
    memset(&bi, 0, sizeof bi);
    if (s->clear) {
        bi.colorMask = (s->clear_color ? (SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B) : 0) |
                       (s->clear_alpha ? SCE_GXM_COLOR_MASK_A : 0);
        bi.colorFunc = bi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
        bi.colorSrc = bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
        bi.colorDst = bi.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
    } else {
        /* alpha is the PSP stencil, which ordinary draws leave alone (it lives in t->ss) */
        bi.colorMask = SCE_GXM_COLOR_MASK_R | SCE_GXM_COLOR_MASK_G | SCE_GXM_COLOR_MASK_B;
        if (s->blend) {
            static const int ops[8] = { SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FUNC_SUBTRACT, SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT,
                                        SCE_GXM_BLEND_FUNC_MIN, SCE_GXM_BLEND_FUNC_MAX, SCE_GXM_BLEND_FUNC_ADD,
                                        SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FUNC_ADD };
            bi.colorFunc = (uint8_t)ops[s->bop & 7];
            bi.colorSrc = (uint8_t)gxm_factor(s->bsrc, 1, s->sfix);
            bi.colorDst = (uint8_t)gxm_factor(s->bdst, 0, s->dfix);
            bi.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;          /* alpha is replaced, not blended */
            bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
            bi.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
        } else {
            bi.colorFunc = bi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
            bi.colorSrc = bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
            bi.colorDst = bi.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
        }
    }
    uint32_t key;
    memcpy(&key, &bi, 4);
    key ^= (uint32_t)prog << 4;              /* bits 4-7 of the colour mask are unused */
    for (int i = 0; i < g_nfp; i++) if (g_fp[i].key == key) return g_fp[i].fp;
    SceGxmFragmentProgram *fp = NULL;
    int r = sceGxmShaderPatcherCreateFragmentProgram(patcher, g_pid[prog], SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                     SCE_GXM_MULTISAMPLE_NONE, &bi, vgxp, &fp);
    if (r < 0) { LOG("GXM: fragment program %d failed %08X\n", prog, r); return NULL; }
    if (g_nfp < 64) { g_fp[g_nfp].key = key; g_fp[g_nfp].fp = fp; g_nfp++; }
    return fp;
}

/* ---- drawing ------------------------------------------------------------------ */
/* Positions reach the shader as (X, Y, Z) and leave as wvp * (X, Y, Z, 1); row i of
   these arrays makes output component i. Flat draws: X, Y in logical target pixels
   (0..512, y down), Z the depth 0..1, w = 1. */
static const float g_wvp[16] = {
    1.0f / 256, 0, 0, -1,
    0, -1.0f / 256, 0, 1,
    0, 0, 1, 0,
    0, 0, 0, 1 };
/* perspective draws: X = x w, Y = y w, Z = w, so the GPU interpolates with the real w;
   depth = zA + zB / w (see GState) comes out as clip z = zA w + zB */
static void persp_wvp(const GState *s, float *m) {
    static const float base[16] = {
        1.0f / 256, 0, -1, 0,
        0, -1.0f / 256, 1, 0,
        0, 0, 0, 0,
        0, 0, 1, 0 };
    memcpy(m, base, sizeof base);
    m[10] = s->zA; m[11] = s->zB;
}

static const int g_zfn[8] = { SCE_GXM_DEPTH_FUNC_NEVER, SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_FUNC_EQUAL,
                              SCE_GXM_DEPTH_FUNC_NOT_EQUAL, SCE_GXM_DEPTH_FUNC_LESS, SCE_GXM_DEPTH_FUNC_LESS_EQUAL,
                              SCE_GXM_DEPTH_FUNC_GREATER, SCE_GXM_DEPTH_FUNC_GREATER_EQUAL };

/* fogpass: the same geometry again for the fog.
   1: opaque draws: the fog colour over what was drawn, vertex alpha 1 - fog;
   2, 3: translucent draws, whose own colour was scaled by fog in the first pass (see
      batch_flush): vertex colour = fog colour x (1 - fog), alpha = the draw's own, added
      with that alpha (2) or as it is (3). Because the alpha is the draw's own, its alpha
      test holds here too: the map's strips of grass over the seams are drawn in two halves,
      alpha > 96h and alpha <= 96h, and each must only fog its own pixels. */
typedef struct { SceGxmFragmentProgram *fp; int prog; SceGxmTexture tex; float wvp[16], env, op, cut, envc[4], us, vs, uo; } DrawSt;
static void submit(const DrawSt *d, const uint16_t *idx, unsigned cnt) {   /* streams and vertex program already set */
    sceGxmSetFragmentProgram(ctx, d->fp);
    void *vu, *fu;
    sceGxmReserveVertexDefaultUniformBuffer(ctx, &vu);
    sceGxmSetUniformDataF(vu, p_wvp, 0, 16, d->wvp);
    if (d->prog != P_COL) {                  /* which has no uniforms and no texture */
        sceGxmReserveFragmentDefaultUniformBuffer(ctx, &fu);
        sceGxmSetUniformDataF(fu, p_cut, 0, 1, &d->cut);
        if (d->prog == P_ANY) {
            sceGxmSetUniformDataF(fu, p_op, 0, 1, &d->op);
            sceGxmSetUniformDataF(fu, p_env, 0, 1, &d->env);
            sceGxmSetUniformDataF(fu, p_envc, 0, 4, d->envc);
        }
        sceGxmSetFragmentTexture(ctx, 0, &d->tex);
    }
    g_ndraw[d->prog]++;
    sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, idx, cnt);
}
/* texture coordinates in texels -> what the sampler takes */
static void tex_scale(const GState *s, float *us, float *vs, float *uo) {
    *us = *vs = 1; *uo = 0;
    if (s->clear || !s->tex) { *us = *vs = 0; return; }
    if (s->tscale > 1) {
        uintptr_t p = (uintptr_t)s->texels, pa = p & ~(uintptr_t)15;
        int du = (int)((p - pa) / 4), w = s->tw * SC + du, h = s->th * SC;
        *us = (float)SC / w; *vs = (float)SC / h; *uo = (float)du / w;
    } else { *us = 1.0f / s->tw; *vs = 1.0f / s->th; }
}
/* all the state of a draw except its vertices; clear_c: the vertex colour of a clear */
/* opaque: every vertex colour has alpha 255 */
static int draw_state(const GState *s0, int persp, int fogpass, uint32_t clear_c, int opaque, DrawSt *ds) {
    GState fs;
    const GState *s = s0;
    if (fogpass) {
        fs = *s0;
        fs.blend = 1; fs.bsrc = 2; fs.bop = 0; fs.bdst = 3;
        if (fogpass >= 2) { fs.bdst = 10; fs.dfix = 0xFFFFFF; }
        if (fogpass == 3) { fs.bsrc = 10; fs.sfix = 0xFFFFFF; }
        fs.sop_fail = fs.sop_zfail = fs.sop_zpass = 0;
        s = &fs;
    }
    /* depth: the GE writes z only with its test on */
    if (s->clear) {
        sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(ctx, s->clear_depth ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
    } else if (s->ztest) {
        sceGxmSetFrontDepthFunc(ctx, fogpass && s->zwrite ? SCE_GXM_DEPTH_FUNC_EQUAL : g_zfn[s->zfunc & 7]);
        sceGxmSetFrontDepthWriteEnable(ctx, s->zwrite && !fogpass ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
    } else {
        sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    }
    float wvp[16];
    if (persp) persp_wvp(s, wvp); else memcpy(wvp, g_wvp, sizeof wvp);
    /* texture */
    SceGxmTexture tex;
    float env = 0, op = 7, cut = 0, envc[4] = { 0, 0, 0, 1 };
    float us = 1, vs = 1, uo = 0;
    int textured = 0, topaque = 1;           /* a texture is sampled; its alpha is 1 everywhere */
    if (!s->clear && s->tex) {
        textured = 1; topaque = !s->talpha;
        SceGxmTextureFormat fmt = s->talpha ? SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR : SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1BGR;
        if (s->tscale > 1) {                                 /* render target: sample in place */
            uintptr_t p = (uintptr_t)s->texels, pa = p & ~(uintptr_t)15;
            int du = (int)((p - pa) / 4);
            int w = s->tw * SC + du, h = s->th * SC;
            sceGxmTextureInitLinearStrided(&tex, (const void *)pa, fmt, (unsigned)w, (unsigned)h, PW * 4);
            us = (float)SC / w; vs = (float)SC / h; uo = (float)du / w;
            sceGxmTextureSetUAddrMode(&tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
            sceGxmTextureSetVAddrMode(&tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        } else {
            void *d = tex_upload(s);
            if (g_tex_opaque) topaque = 1;
            const unsigned w = (unsigned)s->tw << s->thi, h = (unsigned)s->th << s->thi;
            if (s->tpal) {
                const SceGxmTextureFormat pf = s->talpha ? SCE_GXM_TEXTURE_FORMAT_P8_ABGR : SCE_GXM_TEXTURE_FORMAT_P8_1BGR;
                if (tex_swizzled((int)w, (int)h)) sceGxmTextureInitSwizzled(&tex, (uint8_t *)d + PALROOM, pf, w, h, 0);
                else sceGxmTextureInitLinear(&tex, (uint8_t *)d + PALROOM, pf, w, h, 0);
                sceGxmTextureSetPalette(&tex, d);
            } else if (tex_swizzled((int)w, (int)h)) sceGxmTextureInitSwizzled(&tex, d, fmt, w, h, 0);
            else sceGxmTextureInitLinear(&tex, d, fmt, w, h, 0);
            us = 1.0f / s->tw; vs = 1.0f / s->th;
            sceGxmTextureSetUAddrMode(&tex, s->clamp_u ? SCE_GXM_TEXTURE_ADDR_CLAMP : SCE_GXM_TEXTURE_ADDR_REPEAT);
            sceGxmTextureSetVAddrMode(&tex, s->clamp_v ? SCE_GXM_TEXTURE_ADDR_CLAMP : SCE_GXM_TEXTURE_ADDR_REPEAT);
        }
        SceGxmTextureFilter f = s->tlinear ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT;
        sceGxmTextureSetMinFilter(&tex, f);
        sceGxmTextureSetMagFilter(&tex, f);
        switch (s->tfunc) {
        case 0: env = 0; break;
        case 1: env = 1; break;
        case 2: env = 2; break;
        case 3: env = 3; break;
        default: { static int w; if (w++ < 4) LOG("GXM: texture function %d approximated\n", s->tfunc); env = 0; break; }
        }
        envc[0] = (s->tenv & 255) / 255.0f; envc[1] = ((s->tenv >> 8) & 255) / 255.0f; envc[2] = ((s->tenv >> 16) & 255) / 255.0f;
    } else {
        sceGxmTextureInitLinear(&tex, g_white, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 8, 8, 0);
        us = vs = 0;
        env = 0;
    }
    if (!s->clear && s->atest) {
        /* PSP pass condition -> the shader's discard condition */
        static const int map[8] = { 6, 7, 3, 2, 5, 4, 1, 0 };
        op = (float)map[s->afunc & 7];
        cut = (s->aref & s->amask) / 255.0f;
    }
    if (fogpass) env = 0;
    if (!s->clear && s->ctest) { static int w; if (w++ < 4) LOG("GXM: colour test not supported\n"); }

    /* stencil (PSP framebuffer alpha): the GE compares ref against stored, as GXM does */
    unsigned wmask = ~s->amask_write & 0xFFu;
    if (s->clear) {
        if (s->clear_alpha)
            sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                                      SCE_GXM_STENCIL_OP_REPLACE, 0xFF, 0xFF);
        else
            sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                      SCE_GXM_STENCIL_OP_KEEP, 0xFF, 0);
        sceGxmSetFrontStencilRef(ctx, clear_c >> 24);
    } else if (s->stest) {
        static const int fn[8] = { SCE_GXM_STENCIL_FUNC_NEVER, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_FUNC_EQUAL,
                                   SCE_GXM_STENCIL_FUNC_NOT_EQUAL, SCE_GXM_STENCIL_FUNC_LESS, SCE_GXM_STENCIL_FUNC_LESS_EQUAL,
                                   SCE_GXM_STENCIL_FUNC_GREATER, SCE_GXM_STENCIL_FUNC_GREATER_EQUAL };
        static const int sop[8] = { SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_ZERO, SCE_GXM_STENCIL_OP_REPLACE,
                                    SCE_GXM_STENCIL_OP_INVERT, SCE_GXM_STENCIL_OP_INCR, SCE_GXM_STENCIL_OP_DECR,
                                    SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP };
        sceGxmSetFrontStencilFunc(ctx, fn[s->sfunc & 7], sop[s->sop_fail & 7], sop[s->sop_zpass & 7], sop[s->sop_zpass & 7],
                                  (unsigned char)s->smask, (unsigned char)wmask);
        sceGxmSetFrontStencilRef(ctx, (unsigned)s->sref);
    } else {
        /* with the test off the GE leaves the stencil alone */
        sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                  SCE_GXM_STENCIL_OP_KEEP, 0xFF, 0);
    }

    int prog = P_ANY;
    if (env == 0 && opaque && topaque && !s->clear && fogpass != 1 && op < 7) {   /* alpha is 1 for every pixel */
        const float a1 = 1.0f;
        const int drop = op == 0 ? a1 < cut : op == 1 ? a1 <= cut : op == 2 ? a1 == cut : op == 3 ? a1 != cut
                       : op == 4 ? a1 > cut : op == 5 ? a1 >= cut : 1;
        if (drop) return 0;                                       /* nothing passes: nothing is written */
        op = 7;
    }
    if (g_small) {
        /* alpha is a multiple of 1/255 on the GE: test half a step off */
        if (op == 0 || op == 5) { cut -= 0.5f / 255; op = op ? 4 : 1; }           /* >= cut; < cut */
        else if (op == 1 || op == 4) cut += 0.5f / 255;
        if (fogpass == 1) prog = topaque || op != 1 || (s->ztest && s->zwrite) ? P_COL : P_BITK;   /* with z written, only what was drawn has equal depth */
        else if (fogpass) prog = op == 1 ? P_FOGK : op == 4 ? P_FOGN : topaque ? P_COL : P_FOG;
        else if (env == 0) {
            if (opaque && topaque && !s->clear) {
                /* blending with alpha 1 is no blending, and lets the GPU skip what is behind */
                if (s->blend && (s->bop & 7) == 0 && s->bsrc == 2 && s->bdst == 3) { fs = *s; fs.blend = 0; s = &fs; }
            }
            if (op == 7) prog = textured ? P_MOD : P_COL;
            else if (op == 1) prog = P_MODK;
            else if (op == 4) prog = P_MODN;
        }
    }
    if (g_small && prog == P_ANY) {
        static uint32_t seen[16]; static int ns; int i;
        const uint32_t k = (uint32_t)env << 4 | (uint32_t)op;
        for (i = 0; i < ns && seen[i] != k; i++) ;
        if (i == ns && ns < 16) { seen[ns++] = k; LOG("GXM: general fragment program for texture function %d, test %d (cut %.3f)\n", (int)env, (int)op, cut); }
    }
    SceGxmFragmentProgram *fp = frag_prog(s, prog);
    if (!fp) return 0;
    ds->fp = fp; ds->prog = prog; ds->tex = tex;
    memcpy(ds->wvp, wvp, sizeof wvp); memcpy(ds->envc, envc, sizeof envc);
    ds->env = env; ds->op = op; ds->cut = cut; ds->us = us; ds->vs = vs; ds->uo = uo;
    return 1;
}
static void stencil_fill(const GState *s, const GV *v, int n, int persp);
static void draw(const GState *s0, const GV *v, int n, int persp, int fogpass) {
    if (!fogpass) stencil_fill(s0, v, n, persp);
    DrawSt ds;
    uint32_t all = 0xFFFFFFFFu;
    for (int i = 0; i < n && all >> 24 == 0xFF; i++) all &= v[i].c;
    if (!draw_state(s0, persp, fogpass, n ? v[0].c : 0, all >> 24 == 0xFF, &ds)) return;
    for (int base = 0; base < n; base += MAXIDX) {
        int cnt = n - base > MAXIDX ? MAXIDX : n - base;
        GV *dst = (GV *)vring_alloc((uint32_t)cnt * sizeof(GV));
        for (int i = 0; i < cnt; i++) {
            dst[i] = v[base + i];
            dst[i].u = v[base + i].u * ds.us + ds.uo;
            dst[i].v = v[base + i].v * ds.vs;
        }
        sceGxmSetVertexStream(ctx, 0, dst);
        submit(&ds, g_idx, (unsigned)cnt);
    }
}

/* ---- scissor clipping on the CPU ----------------------------------------------
   Clipping happens on screen, where z, 1/w and every attribute divided by w vary
   linearly; so CV holds q = 1/w and attributes times q, and to_gv divides back. */
typedef struct { float x, y, z, q, u, v, c[4], fog; } CV;
static CV lerp_cv(const CV *a, const CV *b, float t) {
    CV r;
    const float *pa = &a->x, *pb = &b->x;
    float *pr = &r.x;
    for (int i = 0; i < (int)(sizeof(CV) / sizeof(float)); i++) pr[i] = pa[i] + (pb[i] - pa[i]) * t;
    return r;
}
/* keep the side where sign * (coord - lim) >= 0; axis 0 = x, 1 = y */
static int clip_plane(const CV *in, int n, CV *out, int axis, float lim, float sign) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        const CV *a = &in[i], *b = &in[(i + 1) % n];
        float da = sign * ((axis ? a->y : a->x) - lim), db = sign * ((axis ? b->y : b->x) - lim);
        if (da >= 0) out[m++] = *a;
        if ((da >= 0) != (db >= 0)) out[m++] = lerp_cv(a, b, da / (da - db));
    }
    return m;
}
static CV to_cv(const GVert *p) {
    CV c;
    float q = 1.0f / p->w;
    c.x = p->x; c.y = p->y; c.z = p->z; c.q = q; c.u = p->u * q; c.v = p->v * q; c.fog = p->fog * q;
    for (int j = 0; j < 4; j++) c.c[j] = (float)((p->c >> (8 * j)) & 255) * q;
    return c;
}
/* persp: position as (x w, y w, w); else (x, y, depth 0..1) */
static GV to_gv(const CV *c, int persp, float *fog) {
    GV g;
    float w = 1.0f / c->q;
    if (persp) { g.x = c->x * w; g.y = c->y * w; g.z = w; }
    else { g.x = c->x; g.y = c->y; g.z = c->z * (1.0f / 65535); }
    g.u = c->u * w; g.v = c->v * w;
    g.c = 0;
    for (int k = 0; k < 4; k++) {
        int x = (int)(c->c[k] * w + 0.5f);
        g.c |= (uint32_t)(x < 0 ? 0 : x > 255 ? 255 : x) << (8 * k);
    }
    *fog = c->fog * w;
    return g;
}

static GV *g_buf, *g_fbuf;
static float *g_fog;
static int g_bufcap;
static GV *buf(int n) {
    if (n > g_bufcap) {
        free(g_buf); free(g_fbuf); free(g_fog);
        g_bufcap = n + 1024;
        g_buf = (GV *)malloc((size_t)g_bufcap * sizeof(GV));
        g_fbuf = (GV *)malloc((size_t)g_bufcap * sizeof(GV));
        g_fog = (float *)malloc((size_t)g_bufcap * sizeof(float));
    }
    return g_buf;
}

static Target *draw_target(const GState *s) {
    if (!g_ok) return NULL;
    Target *t = target(s->fb_addr, s->fb_stride, s->fb_psm, 1);
    if (!t) return NULL;
    t->ge_drawn = 1;
    t->seq++;
    if (!t->wide && (s->sx2 * SC >= DW || s->sy2 * SC >= DH)) {
        t->wide = 1;
        if (g_scene == t) scene_end();
        LOG("GPU: render target %08X is drawn up to %d,%d\n", t->key, s->sx2, s->sy2);
    }
    scene_begin(t);
    return t;
}

/* ---- batching -------------------------------------------------------------------
   The world map issues ~3000 draws of ~3 triangles per frame; consecutive triangle
   draws with identical state are merged into one GXM draw (and one fog pass). The
   batch is flushed before anything else touches the GPU or the state changes. */
#define BMAX 60000
static GState g_bs;
static GV *g_bv, *g_bfv;
static float *g_bfog;
static int g_bn, g_bp;
/* Indexed batches (rb_batch): the front end writes homogeneous positions, so the GPU
   clips: the near plane by depth, the scissor by region clip (32-pixel tiles, so only
   rectangles that fall on them: the whole screen does). One ring block holds positions,
   colours, the fog pass's colours and the indices. */
#define IMAX 60000
static GState g_is;
static RbPos *g_ip; static uint32_t *g_ic, *g_ifc; static float *g_if; static uint16_t *g_ii, *g_ii2;
static int g_in, g_ini;                  /* vertices, indices so far */
static int is_clip_ok(const GState *s) {
    int x1 = s->sx2 + 1, y1 = s->sy2 + 1;
    if (x1 > TW) x1 = TW;
    if (y1 > TH) y1 = TH;
    return s->sx1 < x1 && s->sy1 < y1 && !((s->sx1 | s->sy1 | x1 | y1) & (32 / SC - 1));
}
static void submit_idx(const DrawSt *d, const uint16_t *ix, int ni) {
    for (int i = 0; i < ni; i += MAXIDX) submit(d, ix + i, (unsigned)(ni - i > MAXIDX ? MAXIDX : ni - i));   /* MAXIDX % 3 == 0 */
}
static void ibatch_flush_(void);
static void ibatch_flush(void) {
    if (!g_ini) { g_in = 0; return; }
    PHASE_SAVE(1, 7); ibatch_flush_(); PHASE_RESTORE(1);
}
static void ibatch_flush_(void) {
    const GState *s = &g_is;
    const int n = g_in, ni = g_ini;
    g_in = g_ini = 0;
    int fogmode = 0, n2 = 0;
    if (s->fog) {
        fogmode = 1;
        if (s->blend) {                  /* as batch_flush */
            int src_a = s->bsrc == 2 || s->bsrc == 6, src_one = s->bsrc == 10 && (s->sfix & 0xFFFFFF) == 0xFFFFFF;
            if ((s->bop & 7) == 0 && (src_a || src_one) && (!s->tex || s->tfunc == 0)) fogmode = src_a ? 2 : 3;
            else { fogmode = 0; static int w; if (w++ < 8) LOG("GXM: fog on blend %d/%d op %d texfunc %d not applied\n", s->bsrc, s->bdst, s->bop, s->tfunc); }
        }
    }
    if (fogmode) {
        const uint32_t fc = s->fog_color & 0xFFFFFF;
        uint32_t any = 0;
        int i = 0;
#ifdef __ARM_NEON
        if (fogmode == 1) {              /* the common case: alpha = 1 - fog, four at a time */
            uint32x4_t an = vdupq_n_u32(0);
            const uint32x4_t fcv = vdupq_n_u32(fc);
            const float32x4_t one = vdupq_n_f32(1), zero = vdupq_n_f32(0), k = vdupq_n_f32(255), half = vdupq_n_f32(0.5f);
            for (; i + 4 <= n; i += 4) {
                const float32x4_t f = vmaxq_f32(vminq_f32(vsubq_f32(one, vld1q_f32(g_if + i)), one), zero);
                const uint32x4_t a = vshlq_n_u32(vcvtq_u32_f32(vmlaq_f32(half, f, k)), 24);
                an = vorrq_u32(an, a);
                vst1q_u32(g_ifc + i, vorrq_u32(a, fcv));
            }
            any = vgetq_lane_u32(an, 0) | vgetq_lane_u32(an, 1) | vgetq_lane_u32(an, 2) | vgetq_lane_u32(an, 3);
        }
#endif
        for (; i < n; i++) {
            float f = g_if[i];
            uint32_t a;
            f = f < 0 ? 0 : f > 1 ? 1 : f;
            if (fogmode == 1) a = (uint32_t)((1 - f) * 255 + 0.5f);
            else {
                uint32_t c = g_ic[i];
                const float k = 1 - f;
                a = (uint32_t)((fc & 255) * k + 0.5f) | (uint32_t)(((fc >> 8) & 255) * k + 0.5f) << 8 | (uint32_t)((fc >> 16) * k + 0.5f) << 16;
                g_ifc[i] = a | (c & 0xFF000000u);
                g_ic[i] = (c & 0xFF000000u) | (uint32_t)((c & 255) * f + 0.5f) | (uint32_t)(((c >> 8) & 255) * f + 0.5f) << 8
                        | (uint32_t)(((c >> 16) & 255) * f + 0.5f) << 16;
            }
            any |= a;
            if (fogmode == 1) g_ifc[i] = fc | a << 24;
        }
        /* the fog pass only needs the triangles that have any fog */
        const uint32_t fm = fogmode == 1 ? 0xFF000000u : 0xFFFFFFu;
        if (any) for (int i = 0; i < ni; i += 3) {
            const uint16_t *q = g_ii + i;
            if ((g_ifc[q[0]] | g_ifc[q[1]] | g_ifc[q[2]]) & fm) { g_ii2[n2] = q[0]; g_ii2[n2 + 1] = q[1]; g_ii2[n2 + 2] = q[2]; n2 += 3; }
        }
    }
    const uint32_t bp = ALIGN((uint32_t)n * sizeof(RbPos), 16), bc = ALIGN((uint32_t)n * 4, 16), bi = ALIGN((uint32_t)ni * 2, 16);
    uint8_t *m = (uint8_t *)vring_alloc(bp + bc + bi + (n2 ? bc + ALIGN((uint32_t)n2 * 2, 16) : 0));
    memcpy(m, g_ip, (size_t)n * sizeof(RbPos));
    memcpy(m + bp, g_ic, (size_t)n * 4);
    memcpy(m + bp + bc, g_ii, (size_t)ni * 2);
    int x1 = s->sx2 + 1 > TW ? TW : s->sx2 + 1, y1 = s->sy2 + 1 > TH ? TH : s->sy2 + 1;
    stencil_fill(s, NULL, 0, 0);
    sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_OUTSIDE, (unsigned)(s->sx1 * SC), (unsigned)(s->sy1 * SC), (unsigned)(x1 * SC - 1), (unsigned)(y1 * SC - 1));
    sceGxmSetVertexProgram(ctx, vprog2);
    PHASE(1, 8);
    DrawSt ds;
    uint32_t all = 0xFFFFFFFFu;
    for (int i = 0; i < n && all >> 24 == 0xFF; i++) all &= g_ic[i];
    if (draw_state(s, 1, 0, 0, all >> 24 == 0xFF, &ds)) {
        sceGxmSetVertexStream(ctx, 0, m);
        sceGxmSetVertexStream(ctx, 1, m + bp);
        submit_idx(&ds, (const uint16_t *)(m + bp + bc), ni);
    }
    if (n2 && draw_state(s, 1, fogmode, 0, all >> 24 == 0xFF, &ds)) {
        uint8_t *m2 = m + bp + bc + bi;
        memcpy(m2, g_ifc, (size_t)n * 4);
        memcpy(m2 + bc, g_ii2, (size_t)n2 * 2);
        sceGxmSetVertexStream(ctx, 0, m);
        sceGxmSetVertexStream(ctx, 1, m2);
        submit_idx(&ds, (const uint16_t *)(m2 + bc), n2);
    }
    sceGxmSetVertexProgram(ctx, vprog);
    sceGxmSetRegionClip(ctx, SCE_GXM_REGION_CLIP_NONE, 0, 0, 0, 0);
}
static Target *draw_target(const GState *s);
static void batch_flush(void);
int rb_batch(const GState *s, int nv, int ni, RbBatch *b) {
    if (!g_ok || nv > IMAX || ni > IMAX * 3 || !is_clip_ok(s)) return 0;
    if (!g_ip) {
        g_ip = (RbPos *)malloc(IMAX * sizeof(RbPos)); g_ic = (uint32_t *)malloc(IMAX * 4); g_ifc = (uint32_t *)malloc(IMAX * 4);
        g_if = (float *)malloc(IMAX * sizeof(float)); g_ii = (uint16_t *)malloc(IMAX * 6); g_ii2 = (uint16_t *)malloc(IMAX * 6);
        if (!g_ip || !g_ic || !g_ifc || !g_if || !g_ii || !g_ii2) fatal("out of memory for draw batches\n");
    }
    /* fogged translucent draws of one kind share a batch, all of them drawn before all of their
       fog; fogging each run at once costs a third more draws on the map and looks the same */
    if (!g_in || g_in + nv > IMAX || g_ini + ni > IMAX * 3 || memcmp(s, &g_is, sizeof *s) != 0) {
        batch_flush();
        if (!draw_target(s)) return 0;
        g_is = *s;
        if (s->tex && s->tscale <= 1) tex_upload(s);       /* the CPU copy may go before the flush */
    } else if (!draw_target(s)) return 0;
    b->pos = g_ip + g_in; b->col = g_ic + g_in; b->fog = g_if + g_in; b->idx = g_ii + g_ini; b->base = (uint32_t)g_in;
    tex_scale(s, &b->us, &b->vs, &b->uo);
    return 1;
}
void rb_batch_done(int nv, int ni) { g_in += nv; g_ini += ni; }

/* A frame of the game starts with a clear of the colour alone and then one of colour, depth
   and stencil, all of the screen. The first is held back: when the second follows, it need not
   be drawn, and the scene need not read the old depth and stencil from memory. Whatever else
   comes instead draws it first. */
static struct { int n; GState s; GVert v[64]; } g_held;
static void sprites_draw(const GState *s, const GVert *v, int n);
static void held_flush(void) {
    if (!g_held.n) return;
    const int n = g_held.n;
    g_held.n = 0;
    sprites_draw(&g_held.s, g_held.v, n);
}
/* the sprites are columns that cover the screen from left to right */
static int covers_screen(const GState *s, const GVert *v, int n) {
    float x = 0;
    if (s->sx1 > 0 || s->sy1 > 0 || s->sx2 < DW / SC - 1 || s->sy2 < DH / SC - 1) return 0;
    for (int i = 0; i + 1 < n; i += 2) {
        if (v[i].x > x || v[i].y > 0 || v[i + 1].y < DH / SC || v[i + 1].x < v[i].x) return 0;
        if (v[i + 1].x > x) x = v[i + 1].x;
    }
    return x >= DW / SC;
}
static void batch_flush(void) {
    held_flush();
    ibatch_flush();
    if (!g_bn) return;
    int n = g_bn;
    g_bn = 0;
    if (g_bs.fog && !g_bs.clear && g_bs.blend) {
        /* translucent: the GE fogs the colour before blending, out = blend(lerp(F, C, f), A).
           With a source factor of A (or 1) that is the draw with C x f, plus A (1 - f) F added */
        int src_a = g_bs.bsrc == 2 || g_bs.bsrc == 6, src_one = g_bs.bsrc == 10 && (g_bs.sfix & 0xFFFFFF) == 0xFFFFFF;
        if ((g_bs.bop & 7) == 0 && (src_a || src_one) && (!g_bs.tex || g_bs.tfunc == 0)) {
            GV *fv = g_bfv;
            uint32_t fc = g_bs.fog_color & 0xFFFFFF;
            for (int i = 0; i < n; i++) {
                float f = g_bfog[i];
                f = f < 0 ? 0 : f > 1 ? 1 : f;
                uint32_t c = g_bv[i].c;
                const float k = 1 - f;
                fv[i] = g_bv[i];
                fv[i].c = (c & 0xFF000000u) | (uint32_t)((fc & 255) * k + 0.5f) | (uint32_t)(((fc >> 8) & 255) * k + 0.5f) << 8
                        | (uint32_t)((fc >> 16) * k + 0.5f) << 16;
                uint32_t r = (uint32_t)((c & 255) * f + 0.5f), g = (uint32_t)(((c >> 8) & 255) * f + 0.5f),
                         b = (uint32_t)(((c >> 16) & 255) * f + 0.5f);
                g_bv[i].c = (c & 0xFF000000u) | r | g << 8 | b << 16;
            }
            draw(&g_bs, g_bv, n, g_bp, 0);
            draw(&g_bs, fv, n, g_bp, src_a ? 2 : 3);
        } else {
            static int w;
            if (w++ < 8) LOG("GXM: fog on blend %d/%d op %d texfunc %d not applied\n", g_bs.bsrc, g_bs.bdst, g_bs.bop, g_bs.tfunc);
            draw(&g_bs, g_bv, n, g_bp, 0);
        }
        return;
    }
    draw(&g_bs, g_bv, n, g_bp, 0);
    if (g_bs.fog && !g_bs.clear) {          /* second pass: fog colour, alpha = 1 - fog */
        GV *fv = g_bfv;
        uint32_t fc = g_bs.fog_color & 0xFFFFFF;
        for (int i = 0; i < n; i++) {
            float f = 1 - g_bfog[i];
            int a = (int)(f * 255 + 0.5f);
            fv[i] = g_bv[i];
            fv[i].c = fc | (uint32_t)(a < 0 ? 0 : a > 255 ? 255 : a) << 24;
        }
        draw(&g_bs, fv, n, g_bp, 1);
    }
}

void rb_sprites(const GState *s, const GVert *v, int n) {
    if (g_held.n && s->clear && s->clear_color && s->clear_alpha && s->clear_depth && s->fb_addr == g_held.s.fb_addr &&
        s->fb_stride == g_held.s.fb_stride && s->fb_psm == g_held.s.fb_psm && covers_screen(s, v, n)) g_held.n = 0;
    batch_flush();
    Target *t = g_ok && s->clear && s->clear_color ? target(s->fb_addr, s->fb_stride, s->fb_psm, 1) : NULL;
    if (t && t != g_scene && !t->wide && s->sx2 < DW / SC && s->sy2 < DH / SC) {      /* starts a scene */
        if (s->clear_alpha && s->clear_depth) g_noload = covers_screen(s, v, n);
        else if (!s->clear_alpha && !s->clear_depth && n <= 64 && covers_screen(s, v, n)) {
            t->ge_drawn = 1; t->seq++;
            g_held.s = *s; memcpy(g_held.v, v, (size_t)n * sizeof *v); g_held.n = n;
            return;
        }
    }
    sprites_draw(s, v, n);
}
static void sprites_draw(const GState *s, const GVert *v, int n) {
    if (!draw_target(s)) return;
    float cx0 = (float)s->sx1, cy0 = (float)s->sy1, cx1 = (float)(s->sx2 + 1), cy1 = (float)(s->sy2 + 1);
    if (cx1 > TW) cx1 = TW;
    if (cy1 > TH) cy1 = TH;
    GV *o = buf(n * 3);
    int m = 0;
    for (int i = 0; i + 1 < n; i += 2) {
        const GVert *a = &v[i], *b = &v[i + 1];
        if (a->x == b->x || a->y == b->y) continue;
        float x0 = a->x, x1 = b->x, y0 = a->y, y1 = b->y, u0 = a->u, u1 = b->u, v0 = a->v, v1 = b->v;
        if (x0 > x1) { float t = x0; x0 = x1; x1 = t; t = u0; u0 = u1; u1 = t; }
        if (y0 > y1) { float t = y0; y0 = y1; y1 = t; t = v0; v0 = v1; v1 = t; }
        float du = (u1 - u0) / (x1 - x0), dv = (v1 - v0) / (y1 - y0);
        if (x0 < cx0) { u0 += (cx0 - x0) * du; x0 = cx0; }
        if (x1 > cx1) { u1 -= (x1 - cx1) * du; x1 = cx1; }
        if (y0 < cy0) { v0 += (cy0 - y0) * dv; y0 = cy0; }
        if (y1 > cy1) { v1 -= (y1 - cy1) * dv; y1 = cy1; }
        if (x0 >= x1 || y0 >= y1) continue;
        float z = b->z * (1.0f / 65535);
        GV q[4] = { { x0, y0, z, u0, v0, b->c }, { x1, y0, z, u1, v0, b->c },
                    { x0, y1, z, u0, v1, b->c }, { x1, y1, z, u1, v1, b->c } };
        o[m++] = q[0]; o[m++] = q[1]; o[m++] = q[2];
        o[m++] = q[1]; o[m++] = q[3]; o[m++] = q[2];
    }
    if (m) draw(s, o, m, 0, 0);
}

void rb_triangles(const GState *s, const GVert *v, int n) {
    int persp0 = s->persp && s->zpersp;
    if (g_in || g_held.n) batch_flush();
    if (g_bn && (g_bp != persp0 || memcmp(s, &g_bs, sizeof *s) != 0)) batch_flush();
    if (!draw_target(s)) return;
    float cx0 = (float)s->sx1, cy0 = (float)s->sy1, cx1 = (float)(s->sx2 + 1), cy1 = (float)(s->sy2 + 1);
    if (cx1 > TW) cx1 = TW;
    if (cy1 > TH) cy1 = TH;
    int persp = s->persp && s->zpersp;
    GV *o = buf(n * 5);
    int m = 0;
    for (int i = 0; i + 2 < n; i += 3) {
        const GVert *p = &v[i];
        float minx = fminf(p[0].x, fminf(p[1].x, p[2].x)), maxx = fmaxf(p[0].x, fmaxf(p[1].x, p[2].x));
        float miny = fminf(p[0].y, fminf(p[1].y, p[2].y)), maxy = fmaxf(p[0].y, fmaxf(p[1].y, p[2].y));
        if (maxx <= cx0 || minx >= cx1 || maxy <= cy0 || miny >= cy1) continue;
        if (minx >= cx0 && maxx <= cx1 && miny >= cy0 && maxy <= cy1) {    /* inside: no clipping */
            for (int k = 0; k < 3; k++) {
                GV *g = &o[m];
                if (persp) { g->x = p[k].x * p[k].w; g->y = p[k].y * p[k].w; g->z = p[k].w; }
                else { g->x = p[k].x; g->y = p[k].y; g->z = p[k].z * (1.0f / 65535); }
                g->u = p[k].u; g->v = p[k].v; g->c = p[k].c;
                g_fog[m++] = p[k].fog;
            }
            continue;
        }
        CV a[9], b[9];
        for (int k = 0; k < 3; k++) a[k] = to_cv(&p[k]);
        int c = 3;
        {
            c = clip_plane(a, c, b, 0, cx0, 1);
            c = clip_plane(b, c, a, 0, cx1, -1);
            c = clip_plane(a, c, b, 1, cy0, 1);
            c = clip_plane(b, c, a, 1, cy1, -1);
        }
        for (int k = 1; k + 1 < c; k++) {
            o[m] = to_gv(&a[0], persp, &g_fog[m]); m++;
            o[m] = to_gv(&a[k], persp, &g_fog[m]); m++;
            o[m] = to_gv(&a[k + 1], persp, &g_fog[m]); m++;
        }
    }
    if (!m) return;
    if (!g_bv) {
        g_bv = (GV *)malloc(BMAX * sizeof(GV)); g_bfv = (GV *)malloc(BMAX * sizeof(GV));
        g_bfog = (float *)malloc(BMAX * sizeof(float));
    }
    if (g_bn + m > BMAX) batch_flush();
    if (!g_bn) {
        g_bs = *s; g_bp = persp;
        if (s->tex && !s->clear && s->tscale <= 1) tex_upload(s);    /* the CPU copy may go before the flush */
    }
    for (int i = 0; i < m; ) {
        int k = m - i;
        if (k > BMAX - g_bn) k = BMAX - g_bn;
        memcpy(g_bv + g_bn, o + i, (size_t)k * sizeof(GV));
        memcpy(g_bfog + g_bn, g_fog + i, (size_t)k * sizeof(float));
        g_bn += k; i += k;
        if (i < m) { batch_flush(); g_bs = *s; g_bp = persp; }
    }
}

/* ---- CPU-written stencil --------------------------------------------------------
   The game can write framebuffer alpha (the PSP stencil) with the CPU: the field
   maps keep a per-pixel depth map there that each sprite's stencil ref is tested
   against, and rewrite it whenever the camera scrolls. Copy it into the target with
   GPU passes, without waiting for the GPU: a texture of the values writes the colour
   surface's alpha, and the S8 stencil surface is filled one bit per pass (a texture
   of that bit, alpha-tested, writes 0xFF through a one-bit write mask). The textures
   are 32-bit (Vita3K samples U8_000R as alpha 0) and live in a ring of slots that the
   GPU is long done with on reuse. */
#define IMP_SLOTS 6
#define IMP_PLANE (480 * 272)
static uint32_t *g_imp;
static int g_imp_next;

static SceGxmFragmentProgram *mask_prog(int mask, int prog) {
    static SceGxmFragmentProgram *fps[NPROG][16], **fp;
    fp = fps[prog];
    if (fp[mask]) return fp[mask];
    SceGxmBlendInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.colorMask = (uint8_t)mask;
    bi.colorFunc = bi.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
    bi.colorSrc = bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    bi.colorDst = bi.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
    if (sceGxmShaderPatcherCreateFragmentProgram(patcher, g_pid[prog], SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                 SCE_GXM_MULTISAMPLE_NONE, &bi, vgxp, &fp[mask]) < 0) fp[mask] = NULL;
    return fp[mask];
}

/* blocks of the plane, each with the stencil bits a pass has to look at */
enum { BW = 32, BH = 16, BX = 480 / BW, BY = 272 / BH };
static uint8_t g_blk[BY][BX];               /* for import_pass */
/* A bit pass over the whole screen for each of the eight bits is far too much for the
   GPU while the field scrolls (a new depth map every frame), and only a few characters
   are ever tested against it: the bits still missing in each block of a target wait
   here, and are set when a draw that uses the stencil covers the block. */
typedef struct { Target *t; uint32_t key; int slot; uint8_t blk[BY][BX]; } Pend;
static Pend g_pend[4];
static uint32_t g_slot_f[IMP_SLOTS];        /* the last frame that reads each slot */
static uint32_t *g_imp_pal;
static Pend *pend_of(const Target *t) {
    for (int i = 0; i < 4; i++) if (g_pend[i].t == t && g_pend[i].key == t->key) return &g_pend[i];
    return NULL;
}
/* the target, or with bit only the blocks holding it, sampling a plane (or white when NULL) */
/* plane: alpha bytes, w x h, read as A8 or, with pal, as palette indices; NULL = opaque white */
static void import_pass(const uint8_t *plane, const uint32_t *pal, int w, int h, int cmask, int wbits, unsigned ref, float op, float cut, int bit) {
    SceGxmFragmentProgram *fp = mask_prog(cmask, !g_small ? P_ANY : op == 7 ? P_MOD : P_BITK);
    if (!fp) return;
    sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    SceGxmTexture tex;
    if (plane && pal) { sceGxmTextureInitLinear(&tex, plane, SCE_GXM_TEXTURE_FORMAT_P8_ABGR, w, h, 0); sceGxmTextureSetPalette(&tex, pal); }
    else if (plane) sceGxmTextureInitLinear(&tex, plane, SCE_GXM_TEXTURE_FORMAT_A8, w, h, 0);
    else sceGxmTextureInitLinear(&tex, g_white, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 8, 8, 0);
    sceGxmTextureSetMinFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
    if (wbits)
        sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_REPLACE, SCE_GXM_STENCIL_OP_REPLACE,
                                  SCE_GXM_STENCIL_OP_REPLACE, 0xFF, (unsigned char)wbits);
    else
        sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                                  SCE_GXM_STENCIL_OP_KEEP, 0xFF, 0);
    sceGxmSetFrontStencilRef(ctx, ref);
    /* runs of blocks, row by row; equal runs in successive rows become one quad */
    struct { short x0, x1, y0, y1; } r[BY * (BX / 2 + 1)];
    int nr = 0, p0 = 0;                     /* p0: first quad that may grow */
    if (bit < 0) { r[0].x0 = r[0].y0 = 0; r[0].x1 = BX; r[0].y1 = BY; nr = 1; }
    else for (int y = 0; y < BY; y++) {
        const int first = nr;
        for (int x = 0; x < BX; ) {
            if (!(g_blk[y][x] & bit)) { x++; continue; }
            int e = x + 1, i;
            while (e < BX && (g_blk[y][e] & bit)) e++;
            for (i = p0; i < first; i++) if (r[i].y1 == y && r[i].x0 == x && r[i].x1 == e) break;
            if (i < first) r[i].y1 = (short)(y + 1);
            else { r[nr].x0 = (short)x; r[nr].x1 = (short)e; r[nr].y0 = (short)y; r[nr].y1 = (short)(y + 1); nr++; }
            g_nimpblk += (uint32_t)(e - x);
            x = e;
        }
        while (p0 < nr && r[p0].y1 <= y) p0++;
    }
    if (!nr) return;
    GV *q = (GV *)vring_alloc((uint32_t)nr * 6 * sizeof(GV)), *qv = q;
    for (int i = 0; i < nr; i++, qv += 6) {
        const float X0 = r[i].x0 * BW, X1 = r[i].x1 * BW, Y0 = r[i].y0 * BH, Y1 = r[i].y1 * BH;
        const float U0 = X0 / 480, U1 = X1 / 480, V0 = Y0 / 272, V1 = Y1 / 272;
        const GV c[4] = { { X0, Y0, 0, U0, V0, 0xFFFFFFFFu }, { X1, Y0, 0, U1, V0, 0xFFFFFFFFu },
                          { X0, Y1, 0, U0, V1, 0xFFFFFFFFu }, { X1, Y1, 0, U1, V1, 0xFFFFFFFFu } };
        qv[0] = c[0]; qv[1] = c[1]; qv[2] = c[2]; qv[3] = c[1]; qv[4] = c[3]; qv[5] = c[2];
    }
    if (op != 7) cut = 0.5f;
    float env = 3, envc[4] = { 0, 0, 0, 1 };
    sceGxmSetFragmentProgram(ctx, fp);
    void *vu, *fu;
    sceGxmReserveVertexDefaultUniformBuffer(ctx, &vu);
    sceGxmSetUniformDataF(vu, p_wvp, 0, 16, g_wvp);
    sceGxmReserveFragmentDefaultUniformBuffer(ctx, &fu);
    sceGxmSetUniformDataF(fu, p_cut, 0, 1, &cut);
    sceGxmSetUniformDataF(fu, p_op, 0, 1, &op);
    sceGxmSetUniformDataF(fu, p_env, 0, 1, &env);
    sceGxmSetUniformDataF(fu, p_envc, 0, 4, envc);
    sceGxmSetFragmentTexture(ctx, 0, &tex);
    sceGxmSetVertexStream(ctx, 0, q);
    sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, g_idx, (unsigned)nr * 6);
}

/* sets the missing bits under a draw (v: its triangles; NULL: anywhere) */
static void stencil_fill(const GState *s, const GV *v, int n, int persp) {
    if (s->clear ? !s->clear_alpha : !s->stest) return;
    if (!s->clear && (s->sfunc & 7) <= 1 && !s->sop_fail && !s->sop_zfail && !s->sop_zpass) return;   /* neither reads nor writes it */
    Pend *p = g_scene ? pend_of(g_scene) : NULL;
    if (!p) return;
    int bits = 0;
    memset(g_blk, 0, sizeof g_blk);
    for (int i = 0; i == 0 || i + 2 < n; i += 3) {
        float x0 = 0, x1 = 479, y0 = 0, y1 = 271;
        if (v) {
            x0 = y0 = 1e9f; x1 = y1 = -1e9f;
            for (int k = 0; k < 3 && i + k < n; k++) {
                const GV *g = &v[i + k];
                const float w = persp ? 1.0f / g->z : 1.0f, x = g->x * w, y = g->y * w;
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
            if (!(x1 >= 0 && y1 >= 0 && x0 < 480 && y0 < 272)) continue;
            x0 = x0 < 1 ? 0 : x0 - 1; y0 = y0 < 1 ? 0 : y0 - 1;
            x1 = x1 > 478 ? 479 : x1 + 1; y1 = y1 > 270 ? 271 : y1 + 1;
        }
        for (int y = (int)y0 / BH; y <= (int)y1 / BH; y++)
            for (int x = (int)x0 / BW; x <= (int)x1 / BW; x++) { bits |= p->blk[y][x]; g_blk[y][x] |= p->blk[y][x]; p->blk[y][x] = 0; }
    }
    if (!bits) return;
    const uint8_t *val = (const uint8_t *)g_imp + (size_t)p->slot * IMP_PLANE;
    for (int k = 0; k < 8; k++)
        if (bits >> k & 1) g_nimpbits++, import_pass(val, g_imp_pal + k * 256, 480, 272, SCE_GXM_COLOR_MASK_NONE, 1 << k, 0xFF, 0, 0.5f, 1 << k);
    g_slot_f[p->slot] = g_frame_no + 1;
}

void rb_import_alpha(uint32_t key, int stride, int psm, const uint8_t *sa) {
    batch_flush();
    if (!g_ok || psm != 3) return;
    Target *t = target(key, stride, psm, 1);
    if (!t) return;
    if (!g_imp) {
        g_imp = (uint32_t *)gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, IMP_SLOTS * IMP_PLANE, SCE_GXM_MEMORY_ATTRIB_READ);
        if (!g_imp) return;
    }
    /* the slot holds the alpha bytes. The GPU reads uncached memory, which is slow to
       write piecemeal: gather them in cached memory and copy them in one go. Stencil bit k
       is then set by drawing those bytes as palette indices with a fixed palette whose
       entry v is opaque where bit k of v is 1, so no per-bit image is uploaded */
    uint32_t *pal = g_imp_pal;
    if (!pal) {
        pal = g_imp_pal = (uint32_t *)gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 8 * 256 * 4, SCE_GXM_MEMORY_ATTRIB_READ);
        if (!pal) return;
        for (int k = 0; k < 8; k++) for (int v = 0; v < 256; v++) pal[k * 256 + v] = (v >> k & 1) ? 0xFF000000u : 0;
    }
    /* a slot that the GPU has finished with and no other target still waits for */
    Pend *p = pend_of(t);
    if (!p) {
        static int next;
        for (int i = 0; i < 4 && !p; i++) if (!g_pend[i].t || g_pend[i].t->key != g_pend[i].key) p = &g_pend[i];
        if (!p) {                                                       /* give up the oldest, completing nothing */
            p = &g_pend[next++ & 3];
            static int w; if (w++ < 4) LOG("GXM: more than 4 targets with an imported stencil\n");
        }
        p->t = t; p->key = t->key;
    }
    memset(p->blk, 0, sizeof p->blk);
    p->slot = -1;
    int slot = -1;
    for (int pass = 0; pass < 2 && slot < 0; pass++)
        for (int i = 0; i < IMP_SLOTS && slot < 0; i++) {
            const int c = (g_imp_next + i) % IMP_SLOTS;
            int held = 0;
            for (int j = 0; j < 4; j++) held |= g_pend[j].t && g_pend[j].slot == c;
            if (!held && (pass || !g_slot_f[c] || frame_done(g_slot_f[c]))) slot = c;
        }
    g_imp_next = slot + 1;
    p->slot = slot;
    g_slot_f[slot] = g_frame_no + 1;
    uint8_t *val = (uint8_t *)g_imp + (size_t)slot * IMP_PLANE;
    uint32_t all = 0xFFFFFFFFu, any = 0;            /* bits set everywhere / anywhere */
    memset(g_blk, 0, sizeof g_blk);
    for (int y = 0; y < 272; y++) {
        const uint32_t *w = (const uint32_t *)(const void *)(sa + y * 480);
        for (int x = 0; x < BX; x++, w += BW / 4) {
            const uint32_t o = w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7];
            all &= w[0] & w[1] & w[2] & w[3] & w[4] & w[5] & w[6] & w[7];
            any |= o;
            g_blk[y / BH][x] |= (uint8_t)(o | o >> 8 | o >> 16 | o >> 24);
        }
    }
    all &= all >> 16; all &= all >> 8; all &= 0xFF;
    any |= any >> 16; any |= any >> 8; any &= 0xFF;
    scene_begin(t);
    int vw = 480, vh = 272;
    if (all == any) {                                                   /* one alpha everywhere */
        memset(val, (int)all, 64);
        vw = vh = 8;
    } else memcpy(val, sa, IMP_PLANE);
    /* colour alpha = value, and the stencil = the bits set everywhere */
    import_pass(val, NULL, vw, vh, SCE_GXM_COLOR_MASK_A, 0xFF, all, 7, 0, -1);
    g_nimp++;
    for (int y = 0; y < BY; y++) for (int x = 0; x < BX; x++) p->blk[y][x] = g_blk[y][x] & (uint8_t)~all;   /* the rest when needed */
    sceGxmSetFrontStencilFunc(ctx, SCE_GXM_STENCIL_FUNC_ALWAYS, SCE_GXM_STENCIL_OP_KEEP, SCE_GXM_STENCIL_OP_KEEP,
                              SCE_GXM_STENCIL_OP_KEEP, 0xFF, 0);
    extern uint64_t g_perf[8]; g_perf[7]++;
}

/* ---- scan-out ----------------------------------------------------------------- */
/* draws the displayed target into the next display buffer and queues the flip;
   returns NULL so gpu_present does no CPU copy */
/* Frames go to the screen from a thread of its own: it waits until the GPU has finished the
   frame, hands it to the display and waits for the vblank that shows it. GXM's display queue
   did this before, but when the console woke up from sleep it never moved again (GPU idle,
   no flip) and everything waiting for it stood still. Every wait here has an end, so whatever
   got lost in a sleep costs a frame, not the game.
   Flip number n uses buffer n % NDISP; a buffer may be drawn into again once the flip after
   the one that showed it has reached the screen. */
static int g_disp_pending;
static DispData g_disp_dd;
#define NFLIP 8
static DispData g_flip[NFLIP];
static uint32_t g_flip_w, g_flip_r;                  /* under g_flip_m */
static pthread_mutex_t g_flip_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_flip_cv = PTHREAD_COND_INITIALIZER;
static void *flip_main(void *arg) {
    (void)arg;
    void host_vblank_wait(void);
    sceKernelChangeThreadPriority(0, 0x41);              /* it does almost nothing, but on time */
    for (;;) {
        pthread_mutex_lock(&g_flip_m);
        while (g_flip_r == g_flip_w) pthread_cond_wait(&g_flip_cv, &g_flip_m);
        const DispData d = g_flip[g_flip_r % NFLIP];
        pthread_mutex_unlock(&g_flip_m);
        int t = 0;
        while (!frame_done(d.frame) && t++ < 2500) sceKernelDelayThread(200);
        if (t >= 2500) { static int w; if (w++ < 8) LOG("GXM: frame %u: the GPU never reported it done\n", d.frame); }
        if (d.dialog) sceKernelDelayThread(8000);     /* the system drew on it after us, without a report */
        SceDisplayFrameBuf fb = { sizeof fb, (void *)d.addr, DW, SCE_DISPLAY_PIXELFORMAT_A8B8G8R8, DW, DH };
        sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
        host_vblank_wait();
        __atomic_fetch_add(&g_disp_done, 1, __ATOMIC_RELEASE);
        {   void pace_note(int which, uint32_t d);
            static uint32_t lv; uint32_t v = (uint32_t)sceDisplayGetVcount(); pace_note(1, v - lv); lv = v; }
        pthread_mutex_lock(&g_flip_m);
        g_flip_r++;
        pthread_cond_broadcast(&g_flip_cv);
        pthread_mutex_unlock(&g_flip_m);
    }
    return NULL;
}
void rb_display_post(void) {
    if (!g_disp_pending) return;
    g_disp_pending = 0;
    static int up;
    if (!up) {
        pthread_t th; pthread_attr_t at;
        pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64 * 1024);
        if (pthread_create(&th, &at, flip_main, NULL)) fatal("no flip thread\n");
        pthread_detach(th); up = 1;
    }
    pthread_mutex_lock(&g_flip_m);                /* never full: see disp_buffer_wait */
    while (g_flip_w - g_flip_r >= NFLIP) pthread_cond_wait(&g_flip_cv, &g_flip_m);
    g_flip[g_flip_w++ % NFLIP] = g_disp_dd;
    pthread_cond_broadcast(&g_flip_cv);
    pthread_mutex_unlock(&g_flip_m);
}
void rb_display_post_async(void) { rb_display_post(); }
/* until the next display buffer is off the screen */
static void disp_buffer_wait(void) {
    for (int t = 0; rb_display_backlog() > NDISP - 2 && t < 1000; t++) sceKernelDelayThread(200);
}

void rb_host_frame(uint32_t key) {
    batch_flush();
    for (int i = 0; i < MAXT; i++) if (g_t[i].used && g_t[i].key == key) { g_t[i].ge_drawn = 0; g_t[i].seq++; }
}
const uint32_t *rb_display(uint32_t key, int stride, int psm, int *pitch) {
    batch_flush();
    (void)pitch;
    if (!g_ok) return NULL;
    Target *t = target(key, stride, psm, 1);
    if (!t) return NULL;
    /* nothing new drawn into the shown target since the last present: the display
       already holds this image (the world map draws at 30 fps, presents run at 60) */
    {
        int host_dialog_active(void);
        static Target *last_t;
        static uint32_t last_seq, last_stride;
        if (t->ge_drawn && t == last_t && t->seq == last_seq && (uint32_t)stride == last_stride && !host_dialog_active()) return NULL;
        last_t = t; last_seq = t->seq; last_stride = (uint32_t)stride;
    }
    if (!t->ge_drawn) import_vram(t);
    scene_end();

    int nb = (g_dcur + 1) % NDISP;
    disp_buffer_wait();
    if (g_scenes_frame > g_scenes_max) g_scenes_max = g_scenes_frame;
    if (++g_disp_n % 150 == 0) {
        LOG("GXM: up to %d scenes per displayed frame; rings: vertex lap %llu, texture lap %llu, waits %llu, mid-frame GPU stops %llu\n",
            g_scenes_max, (unsigned long long)(g_vr.v / VRING), (unsigned long long)(g_tr.v / TPOOL),
            (unsigned long long)g_ring_waits, (unsigned long long)g_ring_breaks);
        g_scenes_max = 0;
    }
    g_scenes_frame = 0;
    sceGxmBeginScene(ctx, 0, rt_disp, NULL, NULL, g_dsync[nb], &g_dsurf[nb], &ds);
    scene_state(DW, DH);
    GState s;
    memset(&s, 0, sizeof s);
    s.tex = 1; s.tfunc = 3; s.talpha = 1; s.tscale = SC; s.texels = t->px; s.tw = 480; s.th = 272;
    s.tpitch = PW;
    /* the display scene is DW x DH: map logical 0..480 x 0..272 onto it */
    SceGxmFragmentProgram *fp = frag_prog(&s, g_small ? P_MOD : P_ANY);      /* the quad is white */
    SceGxmTexture tex;
    sceGxmTextureInitLinearStrided(&tex, t->px, SCE_GXM_TEXTURE_FORMAT_X8U8U8U8_1BGR, DW, DH, PW * 4);
    sceGxmTextureSetMinFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&tex, SCE_GXM_TEXTURE_FILTER_POINT);
    GV *q = (GV *)vring_alloc(6 * sizeof(GV));
    GV c[4] = { { 0, 0, 0, 0, 0, 0xFFFFFFFFu }, { 480, 0, 0, 1, 0, 0xFFFFFFFFu },
                { 0, 272, 0, 0, 1, 0xFFFFFFFFu }, { 480, 272, 0, 1, 1, 0xFFFFFFFFu } };
    q[0] = c[0]; q[1] = c[1]; q[2] = c[2]; q[3] = c[1]; q[4] = c[3]; q[5] = c[2];
    static const float wvp[16] = { 1.0f / 240, 0, 0, -1, 0, -1.0f / 136, 0, 1, 0, 0, 0, 0.5f, 0, 0, 0, 1 };
    float env = 3, op = 7, cut = 0, envc[4] = { 0, 0, 0, 1 };
    if (fp) {
        sceGxmSetFragmentProgram(ctx, fp);
        void *vu, *fu;
        sceGxmReserveVertexDefaultUniformBuffer(ctx, &vu);
        sceGxmSetUniformDataF(vu, p_wvp, 0, 16, wvp);
        sceGxmReserveFragmentDefaultUniformBuffer(ctx, &fu);
        sceGxmSetUniformDataF(fu, p_cut, 0, 1, &cut);
        sceGxmSetUniformDataF(fu, p_op, 0, 1, &op);
        sceGxmSetUniformDataF(fu, p_env, 0, 1, &env);
        sceGxmSetUniformDataF(fu, p_envc, 0, 4, envc);
        sceGxmSetFragmentTexture(ctx, 0, &tex);
        sceGxmSetVertexStream(ctx, 0, q);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, g_idx, 6);
    }
    {   /* the GPU writes the frame number when this scene (and so every earlier one) is done */
        SceGxmNotification nf;
        nf.address = g_notif; nf.value = ++g_frame_no;
        sceGxmEndScene(ctx, NULL, &nf);
        ring_mark(&g_vr, g_frame_no);
        ring_mark(&g_tr, g_frame_no);
    }
    {   /* the system's save/load dialog draws over the finished frame */
        int host_dialog_active(void);
        void host_dialog_frame(void *color, void *depth, void *sync);
        static void *dlg_depth;
        if (host_dialog_active()) {
            if (!dlg_depth) dlg_depth = gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4 * ALIGN(DW, 32) * ALIGN(DH, 32), SCE_GXM_MEMORY_ATTRIB_RW);
            host_dialog_frame(g_disp[nb], dlg_depth, g_dsync[nb]);
        }
    }
#ifdef SO1_PROF
    {   /* test runs: SO1_SHOT=v1,v2,... saves the picture shown at those vblanks (raw RGBA) */
        static const char *s; static int init;
        uint32_t kernel_vcount(void);
        if (!init) { init = 1; s = getenv("SO1_SHOT"); }
        { extern char g_live_shots[256]; if (*g_live_shots && (!s || !*s)) { static char b[256]; memcpy(b, g_live_shots, 256); *g_live_shots = 0; s = b; } }
        extern uint32_t g_gpu_copy_at;       /* SO1_SHOT=+v1,v2,...: counted from the screen copy of the battle swirl */
        const int rel = s && *s == '+';
        if (rel && g_gpu_copy_at) { static char b[512]; int n = 0; for (const char *q = s + 1; *q && n < 490;) {
            n += snprintf(b + n, sizeof b - (size_t)n, "%u,", g_gpu_copy_at + (unsigned)atoi(q)); while (*q && *q != ',') q++; if (*q) q++; } s = b; }
        if (s && *s && *s != '+' && kernel_vcount() >= (uint32_t)atoi(s)) {
            char p[96]; snprintf(p, sizeof p, "%s/shot_%05u.raw", host_save_dir(), (unsigned)atoi(s));
            sceGxmFinish(ctx);
            SceUID f = sceIoOpen(p, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
            if (f >= 0) { static uint32_t *cp; if (!cp) cp = (uint32_t *)malloc(DW * DH * 4); int wr = 0; if (cp) { memcpy(cp, g_disp[nb], DW * DH * 4); wr = sceIoWrite(f, cp, DW * DH * 4); } LOG("shot %s: %d bytes\n", p, wr); sceIoClose(f); }
            while (*s && *s != ',' && *s != '+') s++;
            if (*s == ',') s++;
        }
    }
#endif
    int host_dialog_active(void);
    g_disp_dd.addr = g_disp[nb]; g_disp_dd.frame = g_frame_no; g_disp_dd.dialog = host_dialog_active();
    g_disp_pending = 1;
    __atomic_fetch_add(&g_disp_sent, 1, __ATOMIC_RELEASE);
    g_dcur = nb;
    return NULL;
}
