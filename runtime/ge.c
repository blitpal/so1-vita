/* sceGe_user: display lists run asynchronously on a host GE thread, like the PSP's
   GPU runs beside its CPU. The thread walks lists in enqueue order (jumps, calls,
   stalls, signals, finish), feeds commands to gpu.c and raises the game's GE
   callbacks; ListSync/DrawSync wait for it. */
#include "runtime.h"
#include "gpu.h"

void kernel_queue_intr(uint32_t fn, int nargs, const uint32_t *args);

typedef struct { uint32_t signal_func, signal_arg, finish_func, finish_arg; int used; } GeCb;
static GeCb g_cb[16];

typedef struct {
    int used, id, cbid;
    volatile int done;
    uint32_t seq;                              /* enqueue order */
    uint32_t pc, base, offset;
    volatile uint32_t stall;
    uint32_t stack[32];
    int sp;
    uint32_t prims;
    uint32_t pending_finish, pending_signal;   /* survive across stall updates */
    int have_finish, have_signal;
    volatile int spec;                         /* started early by ge_draw_written, not sent yet */
    int started;                               /* read at least once */
} GeList;
static GeList g_lists[64];
static int g_next_id = 1;
static int g_logged_lists;
static uint32_t g_total_lists, g_total_prims;

#include <pthread.h>
#include <stdlib.h>
static pthread_mutex_t g_gm = PTHREAD_MUTEX_INITIALIZER;   /* list table */
static pthread_cond_t g_gcv = PTHREAD_COND_INITIALIZER;     /* new work for the GE thread */
pthread_mutex_t g_render_lock = PTHREAD_MUTEX_INITIALIZER;   /* render targets: drawing vs scan-out */
static uint32_t g_seq;
static int g_ge_idle;
static uint32_t g_early_n, g_early_lists;
static int g_big_frames;                    /* long lists in a row */
static void run_list(GeList *l);
void gpu_list_end(void);
extern volatile int g_exit;
void gpu_list_begin(int again);
const uint32_t *gpu_run(const uint32_t *p, const uint32_t *end, uint32_t *base, uint32_t off, uint32_t *prims);
#ifdef __vita__
#define g_gecheck 0
#define gpu_run_checked gpu_run
#else
const uint32_t *gpu_run_checked(const uint32_t *p, const uint32_t *end, uint32_t *base, uint32_t off, uint32_t *prims);
static int g_gecheck;
#endif

static void *ge_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_gm);
    while (!g_exit) {
        /* the GE works on the oldest unfinished list; a stalled list holds up later ones */
        GeList *l = NULL;
        for (int i = 0; i < 64; i++)
            if (g_lists[i].used && !g_lists[i].done && (!l || g_lists[i].seq < l->seq)) l = &g_lists[i];
        if (!l || (l->stall && ((l->pc ^ l->stall) & 0x0FFFFFFF) == 0)) { g_ge_idle = 1; pthread_cond_wait(&g_gcv, &g_gm); g_ge_idle = 0; continue; }
        pthread_mutex_unlock(&g_gm);
        PHASE(0, 1);
        { extern uint64_t g_perf[8]; uint64_t t0 = host_time_us(); run_list(l); gpu_list_end(); g_perf[0] += host_time_us() - t0; }
        PHASE(0, 0);
        pthread_mutex_lock(&g_gm);
    }
    pthread_mutex_unlock(&g_gm);
    return NULL;
}

void ge_init(void) {
    rb_init();
#ifndef __vita__
    { const char *e = getenv("SO1_GECHECK"); g_gecheck = e && atoi(e); }
#endif
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 256 * 1024);
    pthread_create(&th, &at, ge_thread, NULL);
    pthread_detach(th);
}

static int list_done_check(void *p) { return ((GeList *)p)->done; }
static int all_done_check(void *p) {
    (void)p;
    for (int i = 0; i < 64; i++) if (g_lists[i].used && !g_lists[i].done && !g_lists[i].spec) return 0;
    return 1;
}

static uint32_t rel(GeList *l, uint32_t data) {
    return (l->offset + (((l->base & 0x000F0000u) << 8) | (data & 0xFFFFFFu))) & 0x0FFFFFFFu;
}

static void callback(GeList *l, int finish, uint32_t arg) {
    if (l->cbid < 0 || l->cbid >= 16 || !g_cb[l->cbid].used) return;
    GeCb *cb = &g_cb[l->cbid];
    uint32_t fn = finish ? cb->finish_func : cb->signal_func;
    uint32_t a[2] = { arg & 0xFFFF, finish ? cb->finish_arg : cb->signal_arg };
    static int n;
    if (n++ < 40) LOG("GE list %d %s 0x%X (cb %d fn %08X)\n", l->id, finish ? "FINISH" : "SIGNAL", arg & 0xFFFF, l->cbid, fn);
    if (fn) kernel_queue_intr(fn, 2, a);
}

/* Test mode (SO1_EARLYCHECK=1): everything read before the game sent the list is
   remembered and compared with memory at the list's end, where it was read before. */
static int g_echeck = -1;
static struct { uint32_t a, n, h; } *g_ev;
static uint32_t g_nev, g_ev_lists, g_ev_bad;
#define EVMAX 400000
uint32_t gpu_hash(const void *p, size_t n);
int g_ev_on;
void ge_early_read(uint32_t a, const void *p, uint32_t n) {
    if (g_nev < EVMAX) { g_ev[g_nev].a = a; g_ev[g_nev].n = n; g_ev[g_nev].h = gpu_hash(p, n); g_nev++; }
}
static void early_verify(void) {
    uint32_t bad = 0;
    for (uint32_t i = 0; i < g_nev; i++) if (gpu_hash(MEMP(g_ev[i].a), g_ev[i].n) != g_ev[i].h) {
        if (!bad++ && g_ev_bad < 40) LOG("EARLY: %08X +%u changed after it was read\n", g_ev[i].a, g_ev[i].n);
    }
    g_ev_bad += bad; g_ev_lists++;
    if (g_ev_lists % 300 == 0) LOG("EARLY: %u lists checked, %u reads in this one, %u changed reads so far\n", g_ev_lists, g_nev, g_ev_bad);
    g_nev = 0;
}
static void run_list(GeList *l) {
    int log = g_logged_lists < 6;
    gpu_list_begin(l->started);
    l->started = 1;
    int n = 0, fin = 0;      /* l->done last of all: the game may reuse the slot at once */
    while (!fin) {
        uint32_t stall = __atomic_load_n(&l->stall, __ATOMIC_ACQUIRE);
        if (g_echeck > 0) g_ev_on = l->spec;
        if (stall && ((l->pc ^ stall) & 0x0FFFFFFF) == 0) return;   /* wait for more commands */
        const uint32_t ro = (l->pc & 0x0FFFFFFF) - RAM_BASE;
        if (!log && g_echeck <= 0 && ro < RAM_SIZE && !(ro & 3)) {      /* the common commands, in one go */
            const uint32_t so = (stall & 0x0FFFFFFF) - RAM_BASE;
            uint32_t len = RAM_SIZE - ro;
            if (stall && so > ro && so - ro < len) len = so - ro;
            if (len > 32768) len = 32768;                  /* look at the stall address now and then */
            const uint32_t *p = (const uint32_t *)(const void *)(g_ram + ro);
            const uint32_t k = (uint32_t)((g_gecheck ? gpu_run_checked : gpu_run)(p, p + len / 4, &l->base, l->offset, &l->prims) - p);
            n += (int)k; l->pc += k * 4;
            if (n > 4000000) { LOG("GE list runaway at %08X\n", l->pc); break; }
            if (k) continue;
        }
        uint32_t cmd = RD32(l->pc), op = cmd >> 24, data = cmd & 0xFFFFFF;
        if (log && n < 48) LOG("  GE %08X: %08X\n", l->pc, cmd);
        n++;
        if (g_echeck > 0 && g_ev_on) ge_early_read(l->pc & 0x0FFFFFFF, MEMP(l->pc & 0x0FFFFFFF), 4);
        l->pc += 4;
        gpu_cmd(cmd, rel(l, data));
        switch (op) {
        case 0x04: l->prims++; break;
        case 0x08: l->pc = rel(l, data) & ~3u; break;                                  /* JUMP */
        case 0x0A: if (l->sp < 32) l->stack[l->sp++] = l->pc; l->pc = rel(l, data) & ~3u; break; /* CALL */
        case 0x0B: if (l->sp > 0) l->pc = l->stack[--l->sp]; break;                     /* RET */
        case 0x0E: l->have_signal = 1; l->pending_signal = data; break;                       /* SIGNAL */
        case 0x0F: l->have_finish = 1; l->pending_finish = data; break;                       /* FINISH */
        case 0x0C:                                                                      /* END */
            if (l->have_signal) {
                l->have_signal = 0;
                int type = (l->pending_signal >> 16) & 0xFF;
                if (type >= 1 && type <= 3) callback(l, 0, l->pending_signal);
                else LOG("GE signal type 0x%X not handled\n", type);
                break;  /* continue after signal */
            }
            if (l->have_finish) { callback(l, 1, l->pending_finish); }
            fin = 1;
            break;
        case 0x10: l->base = data << 0; l->base = (cmd & 0x00FF0000u); break;           /* BASE */
        case 0x13: l->offset = data << 8; break;                                        /* OFFSETADDR */
        case 0x14: l->offset = l->pc - 4; break;                                        /* ORIGIN */
        default: break;
        }
        if (n > 4000000) { LOG("GE list runaway at %08X\n", l->pc); fin = 1; }
    }
    {
        if (g_echeck > 0 && g_nev) early_verify();
        g_total_lists++;
        g_total_prims += l->prims;
        if (l->prims >= 300) { if (g_big_frames < 1000) g_big_frames++; }
        else if (l->prims > 20) g_big_frames = 0;
        if (log) { LOG("GE list %d done: %u prims\n", l->id, l->prims); g_logged_lists++; }
        if (g_total_lists % 3000 == 0) gpu_survey_dump();
        if (g_total_lists % 600 == 0) LOG("GE: %u lists, %u prims so far; %u lists started early, in %u steps\n", g_total_lists, g_total_prims, g_early_lists, g_early_n);
        gpu_list_end();
        __atomic_store_n(&l->done, 1, __ATOMIC_RELEASE);
        kernel_wake_check();            /* a guest thread may be in ListSync / DrawSync */
    }
}

/* ---- starting a list early ------------------------------------------------------
   Maps and battles build their scene in one big "send" list and hand it over when the
   frame is complete; the game then waits until the whole list has been read, 6-8 ms on
   the console with its own thread idle. The list's commands are final once written, so
   the GE may start on it: after every few draws the game's draw function (hooks.c)
   tells how far the list has been written, and sending the list takes over the one
   already running. Checked by SO1_EARLYCHECK on the world map and in battles: the only
   data the game still changes after drawing with it are the scrolling texture
   coordinates of water, which then move one frame later. Only done for long lists (3D scenes): in the 2D fields the game
   also writes the framebuffer's depth map while it builds a frame. */
static GeList *g_spec;
static int g_early = -1;
static uint32_t g_spec_start, g_spec_at;
void ge_draw_written(uint32_t start, uint32_t cur) {
    if (g_early < 0) {
        const char *e = getenv("SO1_NOEARLY"), *k = getenv("SO1_EARLYCHECK");
        g_early = !(e && atoi(e));
        g_echeck = k && atoi(k);
        if (g_echeck) g_ev = malloc(EVMAX * sizeof *g_ev);
    }
    start &= 0x0FFFFFFF; cur &= 0x0FFFFFFF;
    if (!g_early || g_big_frames < 3) return;
    if (!g_spec) g_spec_at = start;
    /* about a millisecond of work for the GE at a time: waking it for less costs more than it gains */
    if (cur - g_spec_at < 6144 && cur >= g_spec_at) return;
    pthread_mutex_lock(&g_gm);
    GeList *l = g_spec;
    if (!l) {
        for (int i = 0; i < 64; i++) if (!g_lists[i].used || g_lists[i].done) { l = &g_lists[i]; break; }
        if (!l) { pthread_mutex_unlock(&g_gm); return; }
        memset(l, 0, sizeof *l);
        l->id = -1; l->cbid = -1; l->spec = 1; l->pc = start; l->seq = ++g_seq;
        __atomic_store_n(&l->stall, cur, __ATOMIC_RELEASE);
        l->used = 1;
        g_spec = l; g_spec_start = start;
    } else if (cur < g_spec_at) {               /* the buffer was started over: cannot happen in a frame */
        LOG("GE: early list restarted (%08X after %08X), early start switched off\n", cur, g_spec_at);
        g_early = 0; l->spec = 0; l->done = 1; g_spec = NULL;
        pthread_mutex_unlock(&g_gm);
        return;
    } else __atomic_store_n(&l->stall, cur, __ATOMIC_RELEASE);
    g_spec_at = cur;
    g_early_n++;
    if (g_ge_idle) pthread_cond_signal(&g_gcv);
    pthread_mutex_unlock(&g_gm);
    /* test mode: as early as it can ever be read */
    if (g_echeck > 0) for (int i = 0; i < 20000 && ((*(volatile uint32_t *)&l->pc ^ cur) & 0x0FFFFFFF); i++) host_sleep_us(50);
}

static GeList *find(int id) {
    for (int i = 0; i < 64; i++) if (g_lists[i].used && g_lists[i].id == id) return &g_lists[i];
    return NULL;
}

int hle_ge(Ctx *c, uint32_t nid) {
    switch (nid) {
    case 0xE47E40E4: RET(0x04000000); return 1;                       /* EdramGetAddr */
    case 0xAB49E76A: case 0x1C0D95A6: {                                /* ListEnQueue(Head)(list, stall, cbid, opt) */
        pthread_mutex_lock(&g_gm);
        GeList *l = NULL;
        if (g_spec) {
            l = g_spec;
            if (nid == 0xAB49E76A && !A1 && (A0 & 0x0FFFFFFF) == ((g_spec_start) & 0x0FFFFFFF)) {
                g_spec = NULL;                           /* the list already running is this one */
                l->id = g_next_id++; l->cbid = (int)A2;
                l->spec = 0;
                __atomic_store_n(&l->stall, 0, __ATOMIC_RELEASE);
                g_early_lists++;
                int id = l->id;
                pthread_cond_signal(&g_gcv);
                pthread_mutex_unlock(&g_gm);
                RET((uint32_t)id);
                return 1;
            }
            LOG("GE: list %08X sent while %08X runs early, early start switched off\n", A0, g_spec_start);
            g_early = 0; l->spec = 0; l->done = 1; g_spec = NULL;
            l = NULL;
        }
        for (int i = 0; i < 64; i++) if (!g_lists[i].used || g_lists[i].done) { l = &g_lists[i]; break; }
        if (!l) { pthread_mutex_unlock(&g_gm); RET(0x80000021); return 1; }
        memset(l, 0, sizeof *l);
        l->id = g_next_id++; l->pc = A0 & 0x0FFFFFFF; l->stall = A1 & 0x0FFFFFFF; l->cbid = (int)A2;
        l->seq = nid == 0x1C0D95A6 ? 0 : ++g_seq;           /* EnQueueHead goes first */
        l->used = 1;
        if (g_logged_lists < 6) LOG("GE enqueue list %d at %08X stall %08X cb %d\n", l->id, A0, A1, (int)A2);
        int id = l->id;
        pthread_cond_signal(&g_gcv);
        pthread_mutex_unlock(&g_gm);
        RET((uint32_t)id);
        return 1;
    }
    case 0xE0D68148: {                                                 /* ListUpdateStallAddr(id, stall) */
        pthread_mutex_lock(&g_gm);
        GeList *l = find((int)A0);
        if (l) { l->stall = A1 & 0x0FFFFFFF; pthread_cond_signal(&g_gcv); }
        pthread_mutex_unlock(&g_gm);
        RET(l ? 0 : 0x80000100);
        return 1;
    }
    case 0x03444EB4: {                                                 /* ListSync(id, mode) */
        GeList *l = find((int)A0);
        if (A1 == 1) RET(!l || l->done ? 0 : 2);             /* peek: completed / drawing */
        else { if (l && !l->done) kernel_wait(c, list_done_check, l, -1, 0); RET(0); }
        return 1;
    }
    case 0xB287BD61:                                                   /* DrawSync(mode) */
        if (A0 == 1) RET(all_done_check(NULL) ? 0 : 2);
        else { if (!all_done_check(NULL)) kernel_wait(c, all_done_check, NULL, -1, 0); RET(0); }
        return 1;
    case 0xA4FC06A4: {                                                 /* SetCallback(cbdata) */
        for (int i = 0; i < 16; i++) if (!g_cb[i].used) {
            g_cb[i].used = 1;
            g_cb[i].signal_func = RD32(A0); g_cb[i].signal_arg = RD32(A0 + 4);
            g_cb[i].finish_func = RD32(A0 + 8); g_cb[i].finish_arg = RD32(A0 + 12);
            LOG("GE callback %d: signal %08X finish %08X\n", i, g_cb[i].signal_func, g_cb[i].finish_func);
            RET(i);
            return 1;
        }
        RET(0x80000022);
        return 1;
    }
    case 0x05DB22CE: if (A0 < 16) g_cb[A0].used = 0; RET(0); return 1; /* UnsetCallback */
    }
    return 0;
}
