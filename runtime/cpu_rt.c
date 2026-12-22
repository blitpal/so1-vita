/* Runtime support for recompiled code: dispatch by address, traps, FPU control, logging. */
#include "runtime.h"
#include <stdlib.h>
#include <pthread.h>

/* ---- logging -------------------------------------------------------------------- */
/* Lines collect in memory and a background thread writes them out twice a second:
   on the Vita each flushed write to the memory card costs about a millisecond, which
   at boot (thousands of lines, some logged with the scheduler lock held) slowed every
   system call down. fatal() writes out what is pending before exiting. */
static FILE *g_logf;
static pthread_mutex_t g_logm = PTHREAD_MUTEX_INITIALIZER;   /* the buffer */
static pthread_mutex_t g_logw = PTHREAD_MUTEX_INITIALIZER;   /* the file */
#define LOGCAP (1u << 20)
static char *g_lbuf, *g_lspare;
static size_t g_llen;
int g_log_hle = 1;

static void log_flush(void) {
    pthread_mutex_lock(&g_logw);
    pthread_mutex_lock(&g_logm);
    char *b = g_lbuf; size_t n = g_llen;
    g_lbuf = g_lspare; g_lspare = b; g_llen = 0;
    pthread_mutex_unlock(&g_logm);
    if (n && g_logf) { fwrite(b, 1, n, g_logf); fflush(g_logf); }
    pthread_mutex_unlock(&g_logw);
}
static void *log_main(void *p) {
    (void)p;
    for (;;) { host_sleep_us(500000); log_flush(); }
    return NULL;
}

void log_init(const char *path) {
    /* the last run's log stays as log_prev.txt: a problem is often noticed only after a restart */
    char prev[600];
    snprintf(prev, sizeof prev, "%.*s_prev.txt", (int)(strlen(path) > 4 ? strlen(path) - 4 : 0), path);
    remove(prev);
    rename(path, prev);
    remove(path);   /* Vita3K ignores O_TRUNC */
    g_logf = fopen(path, "w");
    g_lbuf = (char *)malloc(LOGCAP); g_lspare = (char *)malloc(LOGCAP);
    pthread_t th;
    if (g_lbuf && g_lspare && !pthread_create(&th, NULL, log_main, NULL)) pthread_detach(th);
    else { free(g_lbuf); free(g_lspare); g_lbuf = g_lspare = NULL; }
}

void logf_(const char *fmt, ...) {
    va_list ap;
    char line[2048];
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof line) n = sizeof line - 1;
#ifndef __vita__
    fwrite(line, 1, (size_t)n, stderr);
#endif
    if (!g_lbuf) {                                   /* no writer thread: write through */
        pthread_mutex_lock(&g_logm);
        if (g_logf) { fwrite(line, 1, (size_t)n, g_logf); fflush(g_logf); }
        pthread_mutex_unlock(&g_logm);
        return;
    }
    for (;;) {
        pthread_mutex_lock(&g_logm);
        if (g_llen + (size_t)n <= LOGCAP) { memcpy(g_lbuf + g_llen, line, (size_t)n); g_llen += (size_t)n; pthread_mutex_unlock(&g_logm); return; }
        pthread_mutex_unlock(&g_logm);
        log_flush();                                 /* full: write it out now */
    }
}

#ifdef SO1_TRACE
__thread uint32_t trace_stack[256];
__thread unsigned trace_depth;
#endif

void fatal(const char *fmt, ...) {
    va_list ap;
    char buf[512];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    LOG("FATAL: %s", buf);
    if (g_lbuf) log_flush();
#ifdef SO1_TRACE
    LOG("guest call stack (outermost first, depth %u):\n", trace_depth);
    for (unsigned i = trace_depth > 256 ? trace_depth - 256 : 0; i < trace_depth; i++)
        LOG("  %08X\n", trace_stack[i & 255]);
#endif
    exit(1);
}

/* ---- dispatch -------------------------------------------------------------------- */
GuestFn rt_lookup(uint32_t addr) {
    int lo = 0, hi = func_table_count - 1;
    addr &= 0x3FFFFFFFu;  /* kernel/uncached mirrors of code addresses */
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        uint32_t a = func_table[mid].addr;
        if (a == addr) return func_table[mid].fn;
        if (a < addr) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

void rt_call(Ctx *c, uint32_t addr) {
    GuestFn f = rt_lookup(addr);
    if (!f && addr == 0) {
        /* Null call (unconstructed object): skip it and return 0. */
        static int n;
        if (n++ < 16) {
            LOG("WARN: null call skipped (ra 0x%08X) stack:", c->r[31]);
#ifdef SO1_TRACE
            for (unsigned i = trace_depth > 12 ? trace_depth - 12 : 0; i < trace_depth; i++) LOG(" %08X", trace_stack[i & 255]);
#endif
            LOG("\n");
        }
        c->r[2] = 0;
        return;
    }
    if (!f) fatal("call to unknown address 0x%08X (ra 0x%08X)\n", addr, c->r[31]);
    f(c);
}

void rt_jump(Ctx *c, uint32_t addr) {
    GuestFn f = rt_lookup(addr);
    if (!f) fatal("jump to unknown address 0x%08X (ra 0x%08X)\n", addr, c->r[31]);
    f(c);
}

void rt_abi_bad(Ctx *c, const char *fn, int line, const char *reg) {
    static int n;
    if (n++ < 200) LOG("ABI: %s line %d: %s changed by a call (ra %08X)\n", fn, line, reg, c->r[31]);
}

void rt_bad_return(Ctx *c, uint32_t at, uint32_t ra, uint32_t ra_in) {
    (void)c;
    fatal("jr ra at 0x%08X returns to 0x%08X, but the function was entered with ra 0x%08X\n", at, ra, ra_in);
}

void rt_unimpl(Ctx *c, uint32_t w, uint32_t at) {
    (void)c;
    fatal("unimplemented instruction %08X at 0x%08X\n", w, at);
}

void rt_break(Ctx *c, uint32_t at) {
    (void)c;
    fatal("break at 0x%08X\n", at);
}

void rt_syscall(Ctx *c, uint32_t at, uint32_t code) {
    (void)c;
    fatal("raw syscall 0x%X at 0x%08X\n", code, at);
}

/* Allegrex division results, including division by zero */
void rt_div(Ctx *c, uint32_t a, uint32_t b) {
    int32_t x = (int32_t)a, y = (int32_t)b;
    if (y == 0) { c->hi = a; c->lo = x < 0 ? 1 : 0xFFFFFFFFu; return; }
    if (x == (int32_t)0x80000000 && y == -1) { c->lo = 0x80000000u; c->hi = 0; return; }
    c->lo = (uint32_t)(x / y);
    c->hi = (uint32_t)(x % y);
}

void rt_divu(Ctx *c, uint32_t a, uint32_t b) {
    if (b == 0) { c->hi = a; c->lo = a > 0xFFFF ? 0xFFFFFFFFu : 0xFFFFu; return; }
    c->lo = a / b;
    c->hi = a % b;
}

uint32_t rt_cfc1(Ctx *c, int r) {
    if (r == 31) return (c->fcr31 & ~(1u << 23)) | ((c->fcc & 1) << 23);
    if (r == 0) return 0x00003351;
    return 0;
}

void rt_ctc1(Ctx *c, int r, uint32_t v) {
    if (r == 31) { c->fcr31 = v & 0x0181FFFF; c->fcc = (v >> 23) & 1; }
}

int32_t rt_cvtws(Ctx *c, float f) {
    switch (c->fcr31 & 3) {
    case 0: return F2I_ROUND(f);
    case 1: return F2I_TRUNC(f);
    case 2: return F2I_CEIL(f);
    default: return F2I_FLOOR(f);
    }
}

#ifdef SO1_WATCH
uint32_t watch_lo = 0xFFFFFFFF, watch_hi = 0xFFFFFFFF;
static int watch_n;
void watch_hit(uint32_t a, uint32_t v) {
    { extern uint32_t kernel_vcount(void); static int from = -1; if (from < 0) { const char *e = getenv("SO1_WATCHFROM"); from = e ? atoi(e) : 0; }
      if ((int)kernel_vcount() < from) return; }          /* SO1_WATCHFROM=vblank */
    if (watch_n++ > 40) return;
    LOG("WATCH write %08X = %08X, stack:", a, v);
#ifdef SO1_TRACE
    for (unsigned i = trace_depth > 8 ? trace_depth - 8 : 0; i < trace_depth; i++) LOG(" %08X", trace_stack[i & 255]);
#endif
    LOG("\n");
}
#endif

/* debug switches, read after host_init so command-line settings apply */
void debug_env_init(void) {
    const char *e;
#ifdef SO1_WATCH
    if ((e = getenv("SO1_WATCH"))) sscanf(e, "%x-%x", &watch_lo, &watch_hi);
#endif
#ifdef SO1_TRACE
    extern uint32_t g_hit_lo, g_hit_hi;
    if ((e = getenv("SO1_HIT"))) sscanf(e, "%x-%x", &g_hit_lo, &g_hit_hi);
#endif
    (void)e;
}

#ifdef SO1_TRACE
/* SO1_HIT=lo-hi: log calls into guest functions in [lo, hi) with the caller chain */
uint32_t g_hit_lo, g_hit_hi;
void hit_log(void *cv, uint32_t a) {
    Ctx *c = (Ctx *)cv;
    static uint32_t seen[512]; static int cnt[512], n;
    int i;
    for (i = 0; i < n; i++) if (seen[i] == a) break;
    if (i == n) { if (n == 512) return; seen[n++] = a; }
    if (cnt[i]++ >= 8 && (cnt[i] & (cnt[i] - 1))) return;
    LOG("HIT %08X #%d thr %X:", a, cnt[i], kernel_current_id());
    for (int k = 2; k <= 6 && k <= (int)trace_depth; k++) LOG(" %08X", trace_stack[(trace_depth - k) & 255]);
    LOG(" | a0 %08X a1 %08X a2 %08X a3 %08X\n", R(4), R(5), R(6), R(7));
    for (int r = 4; r <= 5; r++) if (mem_valid(R(r)) && mem_valid(R(r) + 15)) {
        LOG("    [a%d]", r - 4);
        for (int k = 0; k < 16; k++) LOG(" %02X", RD8(R(r) + k));
        LOG("\n");
    }
}
#endif
