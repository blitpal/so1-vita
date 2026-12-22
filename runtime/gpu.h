/* GE front end (gpu.c) and the render backend interface it draws through.
   gpu.c decodes GE state, vertices and textures; a backend (rb_soft.c, later GXM)
   rasterizes into render targets kept at SCALE times the PSP resolution. */
#pragma once
#include <stdint.h>

extern uint32_t g_ge[256];
void gpu_cmd(uint32_t cmd, uint32_t reladdr);   /* reladdr: data resolved against BASE/OFFSET */
void gpu_survey_dump(void);
void gpu_present(uint32_t fb_addr, int stride, int psm);   /* sceDisplay frame */

/* one vertex as the backend sees it: x,y in PSP framebuffer pixels, z the GE depth
   (0..65535), u,v in texels. w is the clip-space w (1 for 2D draws): texture
   coordinates and colours are interpolated perspective-correctly with 1/w. fog is
   the fog factor (1 = no fog, 0 = all fog colour). */
typedef struct { float x, y, z, u, v; uint32_t c; float w, fog; } GVert;   /* c = 0xAABBGGRR */

typedef struct {
    uint32_t fb_addr; int fb_stride, fb_psm;
    int sx1, sy1, sx2, sy2;                     /* scissor, inclusive */
    int clear, clear_color, clear_alpha;        /* clear mode: write vertex colour */
    int tex;                                    /* texturing on */
    const uint32_t *texels; int tw, th;         /* decoded RGBA8888 */
    int thi;                                    /* 1: the texels are twice tw x th (larger portraits) */
    int tpal;                                   /* 1: (with thi) the texels are 16 colours, then a byte of index for each pixel, in rb_tex_zorder's order */
    int tpre;                                   /* 1: the texels are as rb_tex_prepare left them; 3: and all opaque */
    int tpitch, tscale;                         /* row pitch in pixels; scale (render-target textures) */
    uint32_t tex_key;                           /* changes when the texture changes */
    int tfunc, talpha, tdouble; uint32_t tenv;
    int tlinear, clamp_u, clamp_v;
    int blend, bsrc, bdst, bop; uint32_t sfix, dfix;
    int atest, afunc, aref, amask;
    int ctest, cfunc; uint32_t cref, cmask;
    int dither;
    /* PSP stencil lives in framebuffer alpha: with the test off, draws write their
       fragment alpha there; with it on, ops update it (0 keep 1 zero 2 replace 3 invert 4 incr 5 decr) */
    int stest, sfunc, sref, smask, sop_fail, sop_zfail, sop_zpass;
    uint32_t amask_write;                       /* 0xE9 bits set: alpha bits not written */
    uint32_t cmask_write;                       /* 0xE8 bits set: colour bits not written */
    /* depth: the target's depth buffer (16-bit GE z) */
    int ztest, zfunc, zwrite, clear_depth;
    int fog; uint32_t fog_color;                /* fog on: colour = lerp(fog_color, colour, vertex fog) */
    int persp;                                  /* vertices carry a real w (3D draw) */
    /* for GPU backends: when zpersp is set, the GE depth of every vertex of this draw
       is exactly (zA + zB / w) * 65535 (the projection's z is linear in w), so depth
       can be produced from w on the GPU and stay perspective-correct */
    int zpersp; float zA, zB;
} GState;

/* backend */
#define GPU_SCALE_MAX 4
extern int g_gpu_scale;                         /* 2 -> 960x544 */
void rb_init(void);
/* put a w x h picture into the order the backend uploads; 0: not needed, nothing done; 1: done, 3: done, all opaque */
int rb_tex_prepare(uint32_t *out, const uint32_t *px, int w, int h);
void rb_triangles(const GState *s, const GVert *v, int n);   /* n % 3 == 0 */
void rb_sprites(const GState *s, const GVert *v, int n);     /* pairs of opposite corners */
/* Indexed triangles with homogeneous positions, written straight into the backend's
   batch: x, y are logical pixels times w. The backend clips (scissor, near plane) and
   does not cull. Only for perspective draws with s->zpersp set. */
typedef struct { float x, y, w, u, v; } RbPos;
typedef struct {
    RbPos *pos; uint32_t *col; float *fog;      /* room for nv vertices */
    uint16_t *idx; uint32_t base;               /* room for ni indices; a vertex's index is base + its place */
    float us, uo, vs;                           /* u, v to store: texels * us + uo, texels * vs */
} RbBatch;
int rb_batch(const GState *s, int nv, int ni, RbBatch *b);   /* 0: not possible, use rb_triangles */
void rb_batch_done(int nv, int ni);                          /* what was really written */
/* pixels for display, RGBA8888 at (480*scale) x (272*scale) */
/* a GE-drawn target used as a texture at guest address addr: pixels at its (u,v)=(0,0) */
const uint32_t *rb_target_texture(uint32_t addr, int psm_tex, int *pitch, int *maxw, int *maxh);
void rb_import_alpha(uint32_t fb_addr, int stride, int psm, const uint8_t *alpha);   /* CPU wrote VRAM alpha: 480x272 bytes */
const uint32_t *rb_display(uint32_t fb_addr, int stride, int psm, int *pitch);
void rb_host_frame(uint32_t key);                                /* the game wrote this framebuffer itself: read it again */
int rb_display_backlog(void);                                   /* frames handed to the display and not on screen yet */
int rb_frames_behind(void);                                     /* shown frames the GPU has not finished */
void rb_draw_stats(void);
void rb_display_post(void);                                    /* after the render lock is released */
void rb_display_post_async(void);                              /* the same, without waiting for the display queue */
