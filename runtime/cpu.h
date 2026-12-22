/* CPU state and helpers used by the recompiled code in gen/. */
#pragma once
#include <stdint.h>
#include <math.h>
#include <string.h>

typedef union { float f; uint32_t u; } FReg;

typedef struct Ctx {
    uint32_t r[32];
    uint32_t hi, lo;
    FReg f[32];
    uint32_t fcr31;
    uint32_t fcc;
    float v[128];           /* VFPU registers, PPSSPP layout: mtx*4 + col + row*32 */
    uint32_t vc[16];        /* VFPU control: 0 S prefix, 1 T prefix, 2 D prefix, 3 CC */
    struct GThread *th;     /* owning guest thread */
#ifdef SO1_PROF
    uint32_t pstack[64];    /* profiling build: guest functions entered (shadow call stack) */
    unsigned pdepth;
    uint32_t phle;          /* NID of the HLE call in progress, 0 if none */
    unsigned phle_d;        /* pdepth when it started: deeper means guest code it runs (interrupts) */
#endif
} Ctx;

typedef void (*GuestFn)(Ctx *c);

#define R(n) (c->r[n])

/* debug trace: shadow call stack of guest functions on this host thread */
#ifdef SO1_TRACE
extern __thread uint32_t trace_stack[256];
extern __thread unsigned trace_depth;
extern uint32_t g_hit_lo, g_hit_hi;
struct Ctx;
void hit_log(void *c, uint32_t a);
#define TRACE(a) MEMBASE; do { trace_stack[trace_depth++ & 255] = (a); if ((uint32_t)(a) - g_hit_lo < g_hit_hi - g_hit_lo) hit_log(c, a); } while (0)
#define LEAVE do { trace_depth--; return; } while (0)
#elif defined(SO1_PROF)
/* profiling build (make vitaprof): a shadow call stack per guest thread, which the
   sampler in kernel.c reads */
#define TRACE(a) MEMBASE; (c->pstack[c->pdepth++ & 63] = (a))
#define LEAVE do { c->pdepth--; return; } while (0)
#else
#define TRACE(a) MEMBASE
#define LEAVE return
#endif

/* ---- guest memory ---------------------------------------------------------- */
#define RAM_BASE 0x08000000u
#define RAM_SIZE 0x02000000u   /* 0x08000000..0x0A000000 */

extern uint8_t *g_ram;
void *mem_slow(uint32_t a);

typedef uint32_t __attribute__((may_alias, aligned(1))) u32a;
typedef uint16_t __attribute__((may_alias, aligned(1))) u16a;

static inline void *MEMP(uint32_t a) {
    uint32_t o = (a & 0x1FFFFFFFu) - RAM_BASE;
    if (__builtin_expect(o < RAM_SIZE, 1)) return g_ram + o;
    return mem_slow(a);
}
static inline uint32_t RD32(uint32_t a) { return *(u32a *)MEMP(a); }
static inline uint32_t RD16(uint32_t a) { return *(u16a *)MEMP(a); }
static inline uint32_t RD8(uint32_t a) { return *(uint8_t *)MEMP(a); }
#ifdef SO1_WATCH
void watch_hit(uint32_t a, uint32_t v);
extern uint32_t watch_lo, watch_hi;
static inline void WR32(uint32_t a, uint32_t v) { if ((a & 0x1FFFFFFFu) - watch_lo < watch_hi - watch_lo) watch_hit(a, v); *(u32a *)MEMP(a) = v; }
#else
static inline void WR32(uint32_t a, uint32_t v) { *(u32a *)MEMP(a) = v; }
#endif
#ifdef SO1_WATCH
static inline void WR16(uint32_t a, uint32_t v) { if ((a & 0x1FFFFFFFu) - watch_lo < watch_hi - watch_lo) watch_hit(a, v | 0x16000000); *(u16a *)MEMP(a) = (uint16_t)v; }
static inline void WR8(uint32_t a, uint32_t v) { if ((a & 0x1FFFFFFFu) - watch_lo < watch_hi - watch_lo) watch_hit(a, v | 0x08000000); *(uint8_t *)MEMP(a) = (uint8_t)v; }
#else
static inline void WR16(uint32_t a, uint32_t v) { *(u16a *)MEMP(a) = (uint16_t)v; }
static inline void WR8(uint32_t a, uint32_t v) { *(uint8_t *)MEMP(a) = (uint8_t)v; }
#endif

static inline uint32_t LWL(uint32_t rt, uint32_t a) {
    uint32_t sh = (a & 3) * 8, w = RD32(a & ~3u);
    return (rt & (0x00FFFFFFu >> sh)) | (w << (24 - sh));
}
static inline uint32_t LWR(uint32_t rt, uint32_t a) {
    uint32_t sh = (a & 3) * 8, w = RD32(a & ~3u);
    return (rt & ~(0xFFFFFFFFu >> sh)) | (w >> sh);
}
static inline void SWL(uint32_t a, uint32_t rt) {
    uint32_t sh = (a & 3) * 8, w = RD32(a & ~3u);
    WR32(a & ~3u, (w & ~(0xFFFFFFFFu >> (24 - sh))) | (rt >> (24 - sh)));
}
static inline void SWR(uint32_t a, uint32_t rt) {
    uint32_t sh = (a & 3) * 8, w = RD32(a & ~3u);
    WR32(a & ~3u, (w & ~(0xFFFFFFFFu << sh)) | (rt << sh));
}

/* float registers held in C locals (recomp/localize.py): loads and stores straight to
   and from the FPU, bit moves and integer conversions without a detour over memory */
typedef float __attribute__((may_alias, aligned(4))) f32a;
static inline uint32_t F2U(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float U2F(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
#ifdef SO1_WATCH
static inline float RDF(uint32_t a) { return U2F(RD32(a)); }
static inline void WRF(uint32_t a, float f) { WR32(a, F2U(f)); }
#else
static inline float RDF(uint32_t a) { return __builtin_expect(a & 3, 0) ? U2F(RD32(a)) : *(f32a *)MEMP(a); }
static inline void WRF(uint32_t a, float f) { if (__builtin_expect(a & 3, 0)) WR32(a, F2U(f)); else *(f32a *)MEMP(a) = f; }
#endif

/* ---- accesses of the recompiled code --------------------------------------------
   mem.c lays the guest's memory out so that (address & GMASK) is the offset from g_ram
   for main RAM (cached and uncached mirrors) and for VRAM, 64 MB further on. The ...X
   accesses take base register and offset apart and check nothing, so everything that
   goes through one unchanged register shares one host pointer. They must not be used
   for the pictures in VRAM, whose accesses are tracked (mem_slow): the functions that
   touch them are in recomp/vram.txt and keep the checked accesses. (The game also keeps
   plain data in VRAM, above the pictures; that needs no tracking.) The PC build checks all of this on
   every access and logs each function that breaks it ("FASTMEM:"). */
#define GMASK 0x07FFFFFFu
#ifdef SO1_TRACE
#define MEMBASE ((void)0)
void fast_bad(uint32_t b, uint32_t o, uint32_t size);
static inline uint32_t FCHK(uint32_t b, uint32_t o, uint32_t size) {
    const uint32_t a = b + o;
    if (__builtin_expect((a & 0x1FFFFFFFu) - RAM_BASE >= RAM_SIZE || (b & GMASK) + o != (a & GMASK) || (a & (size - 1)), 0)) fast_bad(b, o, size);
    return a;
}
#define RD32X(b, o) RD32(FCHK(b, o, 4))
#define RD16X(b, o) RD16(FCHK(b, o, 2))
#define RD8X(b, o) RD8(FCHK(b, o, 1))
#define RDFX(b, o) RDF(FCHK(b, o, 4))
#define WR32X(b, o, v) WR32(FCHK(b, o, 4), v)
#define WR16X(b, o, v) WR16(FCHK(b, o, 2), v)
#define WR8X(b, o, v) WR8(FCHK(b, o, 1), v)
#define WRFX(b, o, v) WRF(FCHK(b, o, 4), v)
#else
#define MEMBASE uint8_t *const MB = g_ram
typedef uint32_t __attribute__((may_alias)) u32m;
typedef uint16_t __attribute__((may_alias)) u16m;
#define HOSTP(b, o) (MB + ((b) & GMASK) + (int32_t)(o))
#define RD32X(b, o) (*(const u32m *)HOSTP(b, o))
#define RD16X(b, o) ((uint32_t)*(const u16m *)HOSTP(b, o))
#define RD8X(b, o) ((uint32_t)*(const uint8_t *)HOSTP(b, o))
#define RDFX(b, o) (*(const f32a *)HOSTP(b, o))
#define WR32X(b, o, v) (*(u32m *)HOSTP(b, o) = (v))
#define WR16X(b, o, v) (*(u16m *)HOSTP(b, o) = (uint16_t)(v))
#define WR8X(b, o, v) (*(uint8_t *)HOSTP(b, o) = (uint8_t)(v))
#define WRFX(b, o, v) (*(f32a *)HOSTP(b, o) = (v))
#endif
#define LWLX(rt, b, o) ({ const uint32_t a_ = (b) + (o), s_ = (a_ & 3) * 8, w_ = RD32X(a_ & ~3u, 0); ((rt) & (0x00FFFFFFu >> s_)) | (w_ << (24 - s_)); })
#define LWRX(rt, b, o) ({ const uint32_t a_ = (b) + (o), s_ = (a_ & 3) * 8, w_ = RD32X(a_ & ~3u, 0); ((rt) & ~(0xFFFFFFFFu >> s_)) | (w_ >> s_); })
#define SWLX(b, o, rt) do { const uint32_t a_ = (b) + (o), s_ = (a_ & 3) * 8, w_ = RD32X(a_ & ~3u, 0); \
    WR32X(a_ & ~3u, 0, (w_ & ~(0xFFFFFFFFu >> (24 - s_))) | ((rt) >> (24 - s_))); } while (0)
#define SWRX(b, o, rt) do { const uint32_t a_ = (b) + (o), s_ = (a_ & 3) * 8, w_ = RD32X(a_ & ~3u, 0); \
    WR32X(a_ & ~3u, 0, (w_ & ~(0xFFFFFFFFu << s_)) | ((rt) << s_)); } while (0)
#if defined(__arm__) && defined(__ARM_NEON)
static inline float CVTSW(float f) { __asm__("vcvt.f32.s32 %0, %0" : "+t"(f)); return f; }
#else
static inline float CVTSW(float f) { return (float)(int32_t)F2U(f); }
#endif

/* recomp.py --check: a register that a call must leave alone */
void rt_abi_bad(Ctx *c, const char *fn, int line, const char *reg);
#define ABICHK(a, b, n) do { if (memcmp(&(a), &(b), 4)) rt_abi_bad(c, __func__, __LINE__, n); } while (0)

/* recomp.py --poison: garbage in a register nobody should read */
#define POISON(s) do { const uint32_t p_ = 0x7BADBAD1u; memcpy(&(s), &p_, 4); } while (0)
#define F2U_(s) ({ uint32_t v_; memcpy(&v_, &(s), 4); v_; })

/* ---- integer helpers ---------------------------------------------------------- */
static inline uint32_t ROTR(uint32_t v, uint32_t s) { s &= 31; return s ? (v >> s) | (v << (32 - s)) : v; }
static inline uint32_t CLZ(uint32_t v) { return v ? (uint32_t)__builtin_clz(v) : 32; }
static inline uint32_t WSBH(uint32_t v) { return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu); }
static inline uint32_t WSBW(uint32_t v) { return __builtin_bswap32(v); }
static inline uint32_t BITREV(uint32_t v) {
    uint32_t r = 0;
    for (int i = 0; i < 32; i++) r |= ((v >> i) & 1u) << (31 - i);
    return r;
}
#define MAXI(a, b) ((a) > (b) ? (a) : (b))
#define MINI(a, b) ((a) < (b) ? (a) : (b))
#define HILO() (((uint64_t)c->hi << 32) | c->lo)
#define SETHILO(x) do { uint64_t _x = (x); c->lo = (uint32_t)_x; c->hi = (uint32_t)(_x >> 32); } while (0)
#define MULT(a, b) SETHILO((uint64_t)((int64_t)(int32_t)(a) * (int64_t)(int32_t)(b)))
#define MULTU(a, b) SETHILO((uint64_t)(a) * (uint64_t)(b))
#define MADD(a, b) SETHILO(HILO() + (uint64_t)((int64_t)(int32_t)(a) * (int64_t)(int32_t)(b)))
#define MADDU(a, b) SETHILO(HILO() + (uint64_t)(a) * (uint64_t)(b))
#define MSUB(a, b) SETHILO(HILO() - (uint64_t)((int64_t)(int32_t)(a) * (int64_t)(int32_t)(b)))
#define MSUBU(a, b) SETHILO(HILO() - (uint64_t)(a) * (uint64_t)(b))

/* ---- FPU helpers -------------------------------------------------------------- */
static inline int32_t f2i_sat(double d) {
    if (d != d || d >= 2147483648.0 || d < -2147483648.0) return 0x7FFFFFFF;
    return (int32_t)d;
}
#define F2I_ROUND(x) f2i_sat(rint((double)(x)))
static inline int32_t F2I_TRUNC(float x) {
    if (__builtin_expect(fabsf(x) < 2147483648.0f, 1)) return (int32_t)x;
    return x == -2147483648.0f ? (int32_t)0x80000000 : 0x7FFFFFFF;
}
#define F2I_CEIL(x) f2i_sat(ceil((double)(x)))
#define F2I_FLOOR(x) f2i_sat(floor((double)(x)))
/* cond is a constant: bit 0 unordered, bit 1 equal, bit 2 less */
static inline __attribute__((always_inline)) uint32_t FCMP(float a, float b, int cond) {
    switch (cond & 7) {
    case 0: return 0;
    case 1: return __builtin_isunordered(a, b);
    case 2: return a == b;
    case 3: return !__builtin_islessgreater(a, b);
    case 4: return __builtin_isless(a, b);
    case 5: return !__builtin_isgreaterequal(a, b);
    case 6: return __builtin_islessequal(a, b);
    default: return !__builtin_isgreater(a, b);
    }
}
#define VFPU_CC(n) ((c->vc[3] >> (n)) & 1)

/* ---- runtime entry points ------------------------------------------------------ */
/* cooperative preemption: a host timer sets g_preempt; loop heads check it */
extern volatile int g_preempt;
void rt_preempt(Ctx *c);
#define PREEMPT_CHECK() do { if (__builtin_expect(g_preempt, 0)) rt_preempt(c); } while (0)
void rt_call(Ctx *c, uint32_t addr);          /* call guest function by address */
void rt_jump(Ctx *c, uint32_t addr);          /* tail-jump by address (then caller returns) */
void rt_bad_return(Ctx *c, uint32_t at, uint32_t ra, uint32_t ra_in);
void rt_unimpl(Ctx *c, uint32_t w, uint32_t at);
void rt_break(Ctx *c, uint32_t at);
void rt_syscall(Ctx *c, uint32_t at, uint32_t code);
void rt_div(Ctx *c, uint32_t a, uint32_t b);
void rt_divu(Ctx *c, uint32_t a, uint32_t b);
uint32_t rt_cfc1(Ctx *c, int r);
void rt_ctc1(Ctx *c, int r, uint32_t v);
int32_t rt_cvtws(Ctx *c, float f);
void vfpu_exec(Ctx *c, uint32_t w, uint32_t at);
#ifndef SO1_VFPU_OUTOFLINE
#include "vfpu_impl.h"
#define vfpu_exec(c, w, at) vfpu_op(c, w, at)   /* constant words fold at compile time */
#endif
void hle_call(Ctx *c, int idx);
