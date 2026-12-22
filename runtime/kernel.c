/* PSP kernel emulation: threads, scheduling, semaphores, event flags, message
   pipes, fixed pools, callbacks, alarms, interrupts (vblank) and time.

   Every guest thread runs recompiled code on its own host thread, but only the
   thread in `cur` may run guest code; the others sleep on their condition
   variable. Switches happen only inside HLE calls, like the PSP's single-core
   priority scheduler (lower number = higher priority). The kernel lock K is
   held while kernel state is touched and is released while guest code runs. */
#include "runtime.h"
#include <stddef.h>
#include <stdlib.h>
#include <pthread.h>
#include <setjmp.h>
#include <time.h>

enum { TS_DORMANT, TS_READY, TS_RUNNING, TS_WAITING, TS_DEAD };

typedef struct GThread {
    int id;
    char name[32];
    int prio, status;
    uint32_t entry, stack, stack_size, attr, gp;
    uint32_t exit_status;
    Ctx ctx;
    pthread_t host;
    pthread_cond_t cv;
    int host_started, die, restart, reborn;
    jmp_buf base;
    uint32_t start_argsize, start_a1, start_k0, start_sp;
    /* waiting */
    WaitCheck wcheck;
    void *warg;
    uint64_t wdeadline;  /* 0 = none */
    int wresult, wcb, woke_cb;
    uint64_t seq;
    uint32_t last_nid, last_ra;
    int movie;                  /* created while a movie was open (movie player thread) */
    uint64_t run_us;            /* host time spent holding the guest CPU (profiling) */
    uint32_t *tstack; unsigned *tdepth;
} GThread;

#define MAXT 64
static GThread *T[MAXT];
static pthread_mutex_t K = PTHREAD_MUTEX_INITIALIZER;
static GThread *cur;
static uint64_t seq_ctr;
static uint32_t g_gp;
static uint64_t t0;
static int g_in_intr;
static int g_intr_off;   /* sceKernelCpuSuspendIntr: hold back interrupt handlers */
volatile int g_exit;   /* set when the game exits; host threads stop */

#define VBLANK_US 16683
extern uint32_t g_pace_late;
static uint64_t next_vblank;
static uint32_t vcount;

static uint64_t now_us(void) { return host_time_us() - t0; }

/* ---- objects -------------------------------------------------------------------- */
typedef enum { O_NONE, O_SEMA, O_EVF, O_MPP, O_FPL, O_CB, O_ALARM } OType;
typedef struct Obj {
    OType type;
    int id;
    char name[32];
    uint32_t attr;
    /* sema */ int count, max;
    /* evf */ uint32_t pattern;
    /* mpp */ uint8_t *buf; uint32_t size, used, rd;
    /* fpl */ uint32_t base, bsize, nblocks; uint8_t *busy;
    /* callback */ uint32_t func, arg; int owner, notify_count; uint32_t notify_arg;
    /* alarm */ uint32_t handler, common; uint64_t when;
} Obj;
#define MAXO 256
static Obj *O[MAXO];

static int obj_new(OType t, const char *name) {
    for (int i = 1; i < MAXO; i++) if (!O[i]) {
        O[i] = (Obj *)calloc(1, sizeof(Obj));
        O[i]->type = t;
        O[i]->id = 0x1000 + i;
        snprintf(O[i]->name, sizeof O[i]->name, "%s", name ? name : "");
        return O[i]->id;
    }
    fatal("out of kernel objects\n");
}
static Obj *obj_get(int id, OType t) {
    int i = id - 0x1000;
    if (i <= 0 || i >= MAXO || !O[i] || O[i]->type != t) return NULL;
    return O[i];
}
static void obj_del(int id) {
    int i = id - 0x1000;
    if (i > 0 && i < MAXO && O[i]) { free(O[i]->buf); free(O[i]->busy); free(O[i]); O[i] = NULL; }
}

static GThread *th_get(int id) {
    if (id == 0) return cur;
    int i = id - 0x100;
    if (i < 0 || i >= MAXT) return NULL;
    return T[i];
}

/* ---- interrupts ------------------------------------------------------------------ */
typedef struct { uint32_t handler, arg; int enabled; } SubIntr;
static SubIntr g_vblank_sub[16];
static Ctx g_intr_ctx;
#ifdef SO1_PROF
static uint64_t g_ppoll_lock_us, g_ppoll_ev_us, g_ppoll_n, g_pintr_us, g_pintr_n;
#endif
static uint32_t g_intr_stack;

/* run guest function fn(args) on this host thread, in interrupt context (K released) */
static uint32_t run_intr(uint32_t fn, int nargs, const uint32_t *args) {
    Ctx *c = &g_intr_ctx;
    memset(c->r, 0, sizeof c->r);
    for (int i = 0; i < nargs && i < 8; i++) c->r[4 + i] = args[i];
    c->r[28] = g_gp;
    c->r[29] = g_intr_stack;
    c->r[26] = g_intr_stack + 0x40 - 0x100 + 0x40;
    c->r[31] = 0;
    c->th = cur;
#ifdef SO1_PROF
    c->pdepth = 0; c->phle = 0;
    uint64_t it0 = host_time_us();
#endif
    g_in_intr = 1;
    pthread_mutex_unlock(&K);
    rt_call(c, fn);
    pthread_mutex_lock(&K);
    g_in_intr = 0;
#ifdef SO1_PROF
    g_pintr_us += host_time_us() - it0; g_pintr_n++;
#endif
    return c->r[2];
}

/* queued interrupt-context calls (GE callbacks etc.) */
typedef struct { uint32_t fn; int nargs; uint32_t args[4]; } QIntr;
static QIntr g_q[64];
static int g_qn;

/* the scheduler's idle wait; host threads (GE, ...) that may have unblocked a guest
   thread signal it, so the wake-up does not wait for the next idle poll. K held. */
static pthread_cond_t g_idle_cv = PTHREAD_COND_INITIALIZER;
static int g_kick;
static void kick_locked(void) { g_kick = 1; g_preempt = 1; pthread_cond_signal(&g_idle_cv); }

void kernel_queue_intr(uint32_t fn, int nargs, const uint32_t *args) {
    pthread_mutex_lock(&K);
    if (g_qn < 64) {
        g_q[g_qn].fn = fn; g_q[g_qn].nargs = nargs;
        for (int i = 0; i < nargs; i++) g_q[g_qn].args[i] = args[i];
        g_qn++;
    }
    kick_locked();
    pthread_mutex_unlock(&K);
}

static void wake_check_locked(void);

/* timers, vblank, queued interrupts: K held */
static int g_vblank_pending;
void hle_display_vblank(void);

static void process_events(void) {
    if (g_in_intr) return;
    uint64_t now = now_us();
    while (now >= next_vblank) {
        vcount++;
        next_vblank += VBLANK_US;
        if (vcount % 600 == 0) {
            LOG("--- thread dump at vcount %u ---\n", vcount);
            for (int i = 0; i < MAXT; i++) if (T[i])
                LOG("  %X %-24s prio %02X status %d last %08X ra %08X pc-ra %08X\n", T[i]->id, T[i]->name, T[i]->prio,
                    T[i]->status, T[i]->last_nid, T[i]->last_ra, T[i]->ctx.r[31]);
        }
        g_vblank_pending = 1;
    }
    /* after a long stall, resume from now instead of replaying every missed vblank.
       (Signed: right after a vblank next_vblank is ahead of now.) */
    if ((int64_t)(now - next_vblank) > 1000000) next_vblank = now + VBLANK_US;
    if (g_intr_off) { if (g_vblank_pending || g_qn) g_preempt = 1; wake_check_locked(); return; }   /* looked at again when they are back on */
    if (g_vblank_pending) {
        g_vblank_pending = 0;
        hle_display_vblank();
        for (int i = 0; i < 16; i++) {
            if (g_vblank_sub[i].handler && g_vblank_sub[i].enabled) {
                uint32_t a[2] = { (uint32_t)i, g_vblank_sub[i].arg };
                run_intr(g_vblank_sub[i].handler, 2, a);
            }
        }
    }
    while (g_qn) {
        QIntr q = g_q[0];
        memmove(g_q, g_q + 1, sizeof(QIntr) * (size_t)--g_qn);
        static int nq;
        if (nq++ < 20) LOG("intr: run %08X(%08X, %08X)\n", q.fn, q.args[0], q.args[1]);
        run_intr(q.fn, q.nargs, q.args);
    }
    for (int i = 1; i < MAXO; i++) {
        Obj *o = O[i];
        if (o && o->type == O_ALARM && o->when && now >= o->when) {
            o->when = 0;
            uint32_t a[1] = { o->common };
            uint32_t next = run_intr(o->handler, 1, a);
            if (O[i] == o) {
                if (next) o->when = now_us() + next;
                else obj_del(o->id);
            }
        }
    }
    wake_check_locked();
}

/* The host display's own vertical blank, from a thread that waits for it. The emulated
   one is steered to come just after it: running freely, the two drift through each
   other, and while they are close frames get shown twice or not at all. */
#define VBLANK_LAG_US 500
static uint32_t g_vbl_locked; static int32_t g_vbl_err;   /* last phase error, for the log */
void kernel_host_vblank(void) {
    pthread_mutex_lock(&K);
    if (next_vblank) {
        int64_t e = (int64_t)(next_vblank - (now_us() + VBLANK_LAG_US)) % VBLANK_US;
        if (e > VBLANK_US / 2) e -= VBLANK_US;
        if (e < -VBLANK_US / 2) e += VBLANK_US;
        g_vbl_err = (int32_t)e;
        g_vbl_locked++;
        int64_t step = e / 4;                /* e > 0: the emulated vblank is late */
        if (step > 300) step = 300;
        if (step < -300) step = -300;
        next_vblank -= (uint64_t)step;
    }
    pthread_mutex_unlock(&K);
}

static uint64_t next_event_time(void) {
    uint64_t t = next_vblank;
    for (int i = 0; i < MAXT; i++) if (T[i] && T[i]->status == TS_WAITING && T[i]->wdeadline && T[i]->wdeadline < t) t = T[i]->wdeadline;
    for (int i = 1; i < MAXO; i++) if (O[i] && O[i]->type == O_ALARM && O[i]->when && O[i]->when < t) t = O[i]->when;
    return t;
}

/* ---- scheduling ------------------------------------------------------------------ */
static void make_ready(GThread *t, int front) {
    t->status = TS_READY;
    t->seq = front ? 0 : ++seq_ctr;
}

static int has_pending_cb(GThread *t) {
    for (int i = 1; i < MAXO; i++)
        if (O[i] && O[i]->type == O_CB && O[i]->owner == t->id && O[i]->notify_count) return 1;
    return 0;
}

static void wake_check_locked(void) {
    /* runs on every system call: gather the waiting threads in priority order (slot order
       among equals), instead of scanning every slot for every priority */
    GThread *w[MAXT]; int n = 0;
    for (int i = 0; i < MAXT; i++) {
        GThread *t = T[i];
        if (!t || t->status != TS_WAITING) continue;
        int k = n++;
        while (k > 0 && w[k - 1]->prio > t->prio) { w[k] = w[k - 1]; k--; }
        w[k] = t;
    }
    if (!n) return;
    uint64_t now = now_us();
    for (int k = 0; k < n; k++) {
        GThread *t = w[k];
        if (t->status != TS_WAITING) continue;
        if (t->wcheck && t->wcheck(t->warg)) { t->wresult = 0; make_ready(t, 0); continue; }
        if (t->wdeadline && now >= t->wdeadline) {
            t->wresult = t->wcheck ? (int)SCE_KERNEL_ERROR_WAIT_TIMEOUT : 0;
            make_ready(t, 0);
            continue;
        }
        if (t->wcb && has_pending_cb(t)) { t->woke_cb = 1; make_ready(t, 0); }
    }
}

void kernel_wake_check(void) {
    pthread_mutex_lock(&K);
    wake_check_locked();
    kick_locked();
    pthread_mutex_unlock(&K);
}

static GThread *pick(GThread *self) {
    GThread *best = NULL;
    for (int i = 0; i < MAXT; i++) {
        GThread *t = T[i];
        if (!t || (t->status != TS_READY && t->status != TS_RUNNING)) continue;
        if (!best || t->prio < best->prio) { best = t; continue; }
        if (t->prio == best->prio) {
            /* the running thread keeps the CPU among equals */
            if (t == self && t->status == TS_RUNNING) best = t;
            else if (!(best == self && best->status == TS_RUNNING) && t->seq < best->seq) best = t;
        }
    }
    return best;
}

static void *thread_main(void *p);
static uint64_t g_idle_us, g_since;   /* since: when cur's CPU time last started counting */

static void wait_for_cpu(GThread *self) {
    while (cur != self) {
        if (self->die) longjmp(self->base, 2);
        pthread_cond_wait(&self->cv, &K);
    }
    if (self->die) longjmp(self->base, 2);
    self->status = TS_RUNNING;
    if (self->restart) { self->restart = 0; longjmp(self->base, 3); }  /* terminated, then started again */
}

/* K held. Give the CPU to the best thread; returns when self runs again. */
static void reschedule(GThread *self) {
    for (;;) {
        process_events();
        if (g_exit) { pthread_mutex_unlock(&K); for (;;) host_sleep_us(1000000); }
        GThread *t = pick(self);
        if (t) {
            if (t == self) { self->status = TS_RUNNING; return; }
            if (self && self->status == TS_RUNNING) make_ready(self, 1);
            { uint64_t n = now_us(); if (cur && g_since) cur->run_us += n - g_since; g_since = n; }
            cur = t;
            t->status = TS_RUNNING;
            if (!t->host_started) {
                t->host_started = 1;
                pthread_attr_t at;
                pthread_attr_init(&at);
                pthread_attr_setstacksize(&at, 2 * 1024 * 1024);
                if (pthread_create(&t->host, &at, thread_main, t)) fatal("pthread_create failed\n");
                pthread_detach(t->host);
                pthread_attr_destroy(&at);
            } else {
                pthread_cond_signal(&t->cv);
            }
            if (!self) return;
            wait_for_cpu(self);
            return;
        }
        /* nothing runnable: idle until the next timed event */
        uint64_t nt = next_event_time(), now = now_us();
        if (nt > now) {
            if (cur && g_since) cur->run_us += now - g_since;   /* idle time is nobody's */
            if (!g_kick) {
                uint64_t w = nt - now > 2000 ? 2000 : nt - now;
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                uint64_t ns = (uint64_t)ts.tv_nsec + w * 1000;
                ts.tv_sec += (time_t)(ns / 1000000000u); ts.tv_nsec = (long)(ns % 1000000000u);
                pthread_cond_timedwait(&g_idle_cv, &K, &ts);
            }
            g_kick = 0;
            g_since = now_us();
            g_idle_us += g_since - now;
        }
    }
}

static void run_callbacks_locked(GThread *self) {
    for (int i = 1; i < MAXO; i++) {
        Obj *o = O[i];
        if (!o || o->type != O_CB || o->owner != self->id || !o->notify_count) continue;
        uint32_t a[3] = { (uint32_t)o->notify_count, o->notify_arg, o->arg };
        o->notify_count = 0;
        uint32_t fn = o->func;
        Ctx save = self->ctx;     /* callbacks run on the thread's own stack */
        Ctx *c = &self->ctx;
        c->r[4] = a[0]; c->r[5] = a[1]; c->r[6] = a[2];
        c->r[29] -= 0x40;
        c->r[31] = 0;
        pthread_mutex_unlock(&K);
        rt_call(c, fn);
        pthread_mutex_lock(&K);
        uint32_t keep = c->r[2];
        self->ctx = save;
        if (keep && O[i] == o) obj_del(o->id);
    }
}

/* Block the current thread until check(arg) succeeds, timeout_us passes (-1 = never),
   or (cb) a callback arrives. Called with K NOT held. */
int kernel_wait(Ctx *c, WaitCheck check, void *arg, int64_t timeout_us, int cb) {
    (void)c;
    pthread_mutex_lock(&K);
    GThread *self = cur;
    if (g_in_intr) { pthread_mutex_unlock(&K); return (int)SCE_KERNEL_ERROR_WAIT_CANCEL; }
    if (cb && has_pending_cb(self)) run_callbacks_locked(self);
    if (check && check(arg)) { pthread_mutex_unlock(&K); return 0; }
    for (;;) {
        self->wcheck = check;
        self->warg = arg;
        self->wdeadline = timeout_us >= 0 ? now_us() + (uint64_t)timeout_us : 0;
        if (!check && timeout_us < 0 && !cb) fatal("wait forever with nothing to wait for\n");
        self->wcb = cb;
        self->woke_cb = 0;
        self->status = TS_WAITING;
        reschedule(self);
        self->wcheck = NULL;
        if (self->woke_cb) {
            run_callbacks_locked(self);
            if (check && check(arg)) { self->wresult = 0; break; }
            /* keep waiting with the remaining time */
            if (timeout_us >= 0) {
                int64_t left = (int64_t)self->wdeadline - (int64_t)now_us();
                if (left <= 0) { self->wresult = check ? (int)SCE_KERNEL_ERROR_WAIT_TIMEOUT : 0; break; }
                timeout_us = left;
            }
            continue;
        }
        break;
    }
    int r = self->wresult;
    pthread_mutex_unlock(&K);
    return r;
}

/* ---- blocking work on helper threads ------------------------------------------ */
typedef struct BJob { void (*fn)(void *); void *arg; volatile int done; struct BJob *next; } BJob;
static pthread_mutex_t g_bm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_bcv = PTHREAD_COND_INITIALIZER;
static BJob *g_bhead, *g_btail;
static int g_bidle, g_bthreads;
static void *bworker_main(void *p) {
    (void)p;
    pthread_mutex_lock(&g_bm);
    for (;;) {
        while (!g_bhead) { g_bidle++; pthread_cond_wait(&g_bcv, &g_bm); g_bidle--; }
        BJob *j = g_bhead;
        g_bhead = j->next; if (!g_bhead) g_btail = NULL;
        pthread_mutex_unlock(&g_bm);
        j->fn(j->arg);
        __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
        kernel_wake_check();
        pthread_mutex_lock(&g_bm);
    }
    return NULL;
}
static int bjob_done(void *p) { return __atomic_load_n(&((BJob *)p)->done, __ATOMIC_ACQUIRE); }
void kernel_block(Ctx *c, void (*fn)(void *), void *arg) {
    if (g_in_intr) { fn(arg); return; }
    BJob j = { fn, arg, 0, NULL };
    pthread_mutex_lock(&g_bm);
    if (g_btail) g_btail->next = &j; else g_bhead = &j;
    g_btail = &j;
    if (!g_bidle && g_bthreads < 4) {
        pthread_t th; pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 512 * 1024);
        if (!pthread_create(&th, &at, bworker_main, NULL)) { pthread_detach(th); g_bthreads++; }
        pthread_attr_destroy(&at);
    }
    pthread_cond_signal(&g_bcv);
    pthread_mutex_unlock(&g_bm);
    if (!g_bthreads) fatal("no helper thread\n");
    kernel_wait(c, bjob_done, &j, -1, 0);
}

/* HLE entry hook: events and preemption by higher-priority threads */
#ifdef SO1_PROF
uint32_t g_pcall_n[256]; uint64_t g_pcall_us[256];
#endif
void kernel_poll(Ctx *c) {
    (void)c;
    if (g_in_intr) return;
#ifdef SO1_PROF
    uint64_t pt0 = host_time_us();
    pthread_mutex_lock(&K);
    uint64_t pt1 = host_time_us();
    process_events();
    g_ppoll_lock_us += pt1 - pt0; g_ppoll_ev_us += host_time_us() - pt1; g_ppoll_n++;
#else
    pthread_mutex_lock(&K);
    process_events();
#endif
    GThread *self = cur;
    GThread *t = pick(self);
    if (t && t != self) reschedule(self);
    pthread_mutex_unlock(&K);
}

/* yield to threads made ready by a signal (after K-held state changes) */
static void maybe_preempt(void) {
    if (g_in_intr) return;
    GThread *self = cur;
    GThread *t = pick(self);
    if (t && t != self && t->prio < self->prio) reschedule(self);
}

/* ---- thread bodies ------------------------------------------------------------- */
/* Deleted threads keep their host thread for the next CreateThread: the world map
   decodes every map piece on a new thread (thousands per session), and host threads
   are a limited resource on the Vita (and slow to create). K held. */
static GThread *g_pool[MAXT];
static int g_npool;
static int pool_park(GThread *self) {
    if (g_npool >= MAXT) return 0;
    self->status = TS_DEAD;
    self->die = 0; self->restart = 0; self->reborn = 0;
    g_pool[g_npool++] = self;
    while (!self->reborn) pthread_cond_wait(&self->cv, &K);
    self->reborn = 0;
#ifdef SO1_TRACE
    self->tstack = trace_stack; self->tdepth = &trace_depth;   /* reset by pool_take */
#endif
    return 1;
}
static GThread *pool_take(void) {
    return g_npool ? g_pool[--g_npool] : NULL;
}

static void *thread_main(void *p) {
    GThread *self = (GThread *)p;
    pthread_mutex_lock(&K);
#ifdef SO1_TRACE
    self->tstack = trace_stack; self->tdepth = &trace_depth;
#endif
    for (;;) {
        int j = setjmp(self->base);
#ifdef SO1_PROF
        self->ctx.pdepth = 0; self->ctx.phle = 0;
#endif
        if (j == 2 || self->die) {           /* deleted: wait to be reused for a new thread */
            if (pool_park(self)) continue;
            break;
        }
        if (j == 1) {                        /* exited / terminated: go dormant */
            self->status = TS_DORMANT;
            wake_check_locked();
            reschedule(NULL);
            while (cur != self) { if (self->die) longjmp(self->base, 2); pthread_cond_wait(&self->cv, &K); }
            self->status = TS_RUNNING;
        }
        wait_for_cpu(self);
        /* start */
        Ctx *c = &self->ctx;
        memset(c, 0, sizeof *c);
        c->th = self;
        c->vc[0] = c->vc[1] = 0xE4;
        c->r[26] = self->start_k0;
        c->r[5] = self->start_a1;
        uint32_t sp = self->start_sp;
        c->r[4] = self->start_argsize;
        c->r[29] = sp;
        c->r[28] = self->gp;
        c->r[31] = 0;
        LOG("thread %s (0x%X) starts at 0x%08X\n", self->name, self->id, self->entry);
        pthread_mutex_unlock(&K);
        rt_call(c, self->entry);
        pthread_mutex_lock(&K);
        self->exit_status = c->r[2];
        LOG("thread %s returned 0x%X\n", self->name, self->exit_status);
        longjmp(self->base, 1);
    }
    self->status = TS_DEAD;
    pthread_mutex_unlock(&K);
    return NULL;
}

static int thread_create(const char *name, uint32_t entry, int prio, uint32_t stacksize, uint32_t attr) {
    for (int i = 0; i < MAXT; i++) if (!T[i]) {
        GThread *t = pool_take();
        if (t) {   /* a parked host thread: reset everything but its host side */
            /* (host, cv and base untouched: the parked host thread is waiting on cv) */
            memset(t, 0, offsetof(GThread, host));
            memset((char *)t + offsetof(GThread, host_started), 0, offsetof(GThread, base) - offsetof(GThread, host_started));
            memset((char *)t + offsetof(GThread, base) + sizeof(jmp_buf), 0, sizeof *t - offsetof(GThread, base) - sizeof(jmp_buf));
            t->host_started = 1;
            t->reborn = 1;   /* lets it leave pool_park once K is released */
            { static unsigned nr; if (nr++ < 3 || (nr & (nr - 1)) == 0) LOG("thread: host thread reused (%u so far)\n", nr); }
        } else t = (GThread *)calloc(1, sizeof(GThread));
        if (!t) return (int)SCE_KERNEL_ERROR_NO_MEMORY;
        int pooled = t->host_started;
        t->id = 0x100 + i;
        snprintf(t->name, sizeof t->name, "%s", name ? name : "");
        t->entry = entry;
        t->prio = prio;
        t->stack_size = (stacksize + 0xFF) & ~0xFFu;
        t->stack = mem_alloc(t->stack_size, 1, name);
        if (!t->stack) {
            if (pooled) { t->reborn = 0; g_pool[g_npool++] = t; } else free(t);
            return (int)SCE_KERNEL_ERROR_NO_MEMORY;
        }
        memset(MEMP(t->stack), 0xFF, t->stack_size);
        t->attr = attr;
        t->gp = g_gp;
        t->status = TS_DORMANT;
        if (pooled) pthread_cond_signal(&t->cv);
        else pthread_cond_init(&t->cv, NULL);
        T[i] = t;
        return t->id;
    }
    return (int)SCE_KERNEL_ERROR_NO_MEMORY;
}

static void thread_start(GThread *t, uint32_t argsize, uint32_t argp) {
    /* k0 points at a 0x100-byte block at the stack top, as the PSP kernel sets it up;
       libc keeps its per-thread reent pointer at k0+4. Arguments are copied now,
       below that block, like sceKernelStartThread does. */
    uint32_t k0 = t->stack + t->stack_size - 0x100;
    memset(MEMP(k0), 0, 0x100);
    WR32(k0 + 0xC0, (uint32_t)t->id);
    WR32(k0 + 0xC8, t->stack);
    WR32(k0 + 0xF8, 0xFFFFFFFF);
    WR32(k0 + 0xFC, 0xFFFFFFFF);
    uint32_t sp = k0;
    t->start_a1 = 0;
    if (argsize && argp) {
        sp -= (argsize + 0xF) & ~0xFu;
        memmove(MEMP(sp), MEMP(argp), argsize);
        t->start_a1 = sp;
    }
    t->start_argsize = argsize;
    t->start_k0 = k0;
    t->start_sp = sp - 0x40;
    if (t->status != TS_DORMANT) LOG("StartThread on a thread that is not dormant (0x%X)\n", t->id);
    make_ready(t, 0);
}

/* ---- public ------------------------------------------------------------------------ */
void kernel_init(uint32_t gp) {
    g_gp = gp;
    t0 = host_time_us();
    next_vblank = VBLANK_US;
    g_intr_stack = mem_alloc(0x10000, 1, "intr stack") + 0x10000 - 0x40;
    g_intr_ctx.vc[0] = g_intr_ctx.vc[1] = 0xE4;
    void kernel_start_ticker(void);
    kernel_start_ticker();
#ifdef __vita__
    void host_vblank_start(void);
    host_vblank_start();
#endif
}

void kernel_run_main(uint32_t entry, const char *argstr) {
    pthread_mutex_lock(&K);
    int id = thread_create("user_main", entry, 0x20, 0x40000, 0x80000000);
    uint32_t argp = mem_alloc(0x100, 0, "args");
    strcpy((char *)MEMP(argp), argstr);
    thread_start(th_get(id), (uint32_t)strlen(argstr) + 1, argp);
    reschedule(NULL);
    int ticks = 0;
    while (!g_exit) {
        pthread_mutex_unlock(&K);
        host_sleep_us(100000);
#ifdef SO1_TRACE
        if (++ticks % 50 == 0) {   /* every 5 s: who holds the CPU, and where */
            GThread *t = cur;
            LOG("--- watchdog t=%us vcount %u in_intr %d cur %X ---\n", ticks / 10, vcount, g_in_intr, t ? t->id : 0);
            { const char *pk = getenv("SO1_PEEK");    /* SO1_PEEK=addr: print the object there and its vtable */
              if (pk) { uint32_t a = (uint32_t)strtoul(pk, NULL, 16), o = RD32(a), vt = o ? RD32(o) : 0;
                LOG("  peek %08X -> obj %08X vtable %08X:", a, o, vt);
                for (int k = 0; vt && k < 16; k++) LOG(" %08X", RD32(vt + 4 * k));
                LOG("\n  obj words:");
                for (int k = 0; o && k < 16; k++) LOG(" %08X", RD32(o + 4 * k));
                LOG("\n"); } }
            for (int i = 0; i < MAXT; i++) if (T[i] && T[i]->tstack) {
                GThread *u = T[i];
                unsigned d = *u->tdepth;
                LOG("  %X %-20s st %d cpu %5llums last %08X:", u->id, u->name, u->status, (unsigned long long)(u->run_us / 1000), u->last_nid);
                for (unsigned k = d > 10 ? d - 10 : 0; k < d; k++) LOG(" %08X", u->tstack[k & 255]);
                LOG("\n");
            }
        }
#endif
        pthread_mutex_lock(&K);
    }
    pthread_mutex_unlock(&K);
}

int kernel_exiting(void) { return g_exit; }
int kernel_current_id(void) { return cur ? cur->id : 0; }
int kernel_current_is_movie(void) { return cur ? cur->movie : 0; }
uint32_t kernel_vcount(void) { return vcount; }

static uint32_t vb_target;
static int vb_check(void *arg) { (void)arg; return (int32_t)(vcount - vb_target) >= 0; }
void kernel_vblank_wait(Ctx *c, int cb) {
    pthread_mutex_lock(&K);
    uint32_t target = vcount + 1;
    pthread_mutex_unlock(&K);
    /* every waiter waits for the same next vblank, so one shared target is fine */
    vb_target = target;
    kernel_wait(c, vb_check, NULL, -1, cb);
}

void kernel_notify_callback(int id, uint32_t arg) {
    pthread_mutex_lock(&K);
    Obj *o = obj_get(id, O_CB);
    if (o) { o->notify_count++; o->notify_arg = arg; wake_check_locked(); }
    pthread_mutex_unlock(&K);
}

/* ---- wait predicates ----------------------------------------------------------------- */
typedef struct { Obj *o; int need; } SemaWait;
static int sema_check(void *p) {
    SemaWait *w = (SemaWait *)p;
    if (!w->o) return 1;
    if (w->o->count >= w->need) { w->o->count -= w->need; return 1; }
    return 0;
}

typedef struct { Obj *o; uint32_t bits, mode, out; } EvfWait;
static int evf_test(Obj *o, uint32_t bits, uint32_t mode) {
    return (mode & 1) ? (o->pattern & bits) != 0 : (o->pattern & bits) == bits;
}
static int evf_check(void *p) {
    EvfWait *w = (EvfWait *)p;
    if (!w->o) return 1;
    if (!evf_test(w->o, w->bits, w->mode)) return 0;
    if (w->out) WR32(w->out, w->o->pattern);
    if (w->mode & 0x10) w->o->pattern = 0;
    if (w->mode & 0x20) w->o->pattern &= ~w->bits;
    return 1;
}

typedef struct { int thid; } EndWait;
static int end_check(void *p) {
    GThread *t = th_get(((EndWait *)p)->thid);
    return !t || t->status == TS_DORMANT || t->status == TS_DEAD;
}

typedef struct { Obj *o; uint32_t data, size, mode, done; int recv; } MppWait;
static int mpp_check(void *p) {
    MppWait *w = (MppWait *)p;
    Obj *o = w->o;
    if (!o) return 1;
    if (!w->recv) {
        uint32_t fr = o->size - o->used;
        if (fr < (w->mode ? 1 : w->size) && w->size) return 0;
        uint32_t n = w->size < fr ? w->size : fr;
        for (uint32_t i = 0; i < n; i++) o->buf[(o->rd + o->used + i) % o->size] = (uint8_t)RD8(w->data + i);
        o->used += n; w->done = n;
        return 1;
    }
    if (o->used < (w->mode ? 1 : w->size) && w->size) return 0;
    uint32_t n = w->size < o->used ? w->size : o->used;
    for (uint32_t i = 0; i < n; i++) WR8(w->data + i, o->buf[(o->rd + i) % o->size]);
    o->rd = (o->rd + n) % o->size; o->used -= n; w->done = n;
    return 1;
}

static int64_t timeout_of(uint32_t p) { return p ? (int64_t)RD32(p) : -1; }

/* ---- ThreadManForUser ------------------------------------------------------------- */
int hle_threadman(Ctx *c, uint32_t nid) {
    switch (nid) {
    case 0x446D8DE6: { /* sceKernelCreateThread(name, entry, prio, stack, attr, opt) */
        pthread_mutex_lock(&K);
        int id = thread_create(gstr(A0), A1, (int)A2, A3, T0);
        { extern int g_movie_open; GThread *t = th_get(id); if (t) t->movie = g_movie_open; }
        pthread_mutex_unlock(&K);
        { extern int g_movie_open; LOG("CreateThread %s entry 0x%08X prio 0x%X stack 0x%X -> 0x%X%s\n", gstr(A0), A1, A2, A3, id, g_movie_open ? " (movie)" : ""); }
        RET(id);
        return 1;
    }
    case 0xF475845D: { /* sceKernelStartThread(id, argsize, argp) */
        pthread_mutex_lock(&K);
        GThread *t = th_get((int)A0);
        if (!t) RET(SCE_KERNEL_ERROR_UNKNOWN_THID);
        else {
            thread_start(t, A1, A2);
            RET(0);
            maybe_preempt();
        }
        pthread_mutex_unlock(&K);
        return 1;
    }
    case 0xAA73C935: { /* sceKernelExitThread(status) */
        pthread_mutex_lock(&K);
        cur->exit_status = A0;
        LOG("thread %s exits 0x%X\n", cur->name, A0);
        longjmp(cur->base, 1);
    }
    case 0x9FA03CD3: { /* sceKernelDeleteThread */
        pthread_mutex_lock(&K);
        GThread *t = th_get((int)A0);
        if (t && t != cur) {
            t->die = 1;
            pthread_cond_signal(&t->cv);
            T[t->id - 0x100] = NULL;  /* host thread frees nothing we still use */
            mem_free(t->stack);
        }
        RET(t ? 0 : SCE_KERNEL_ERROR_UNKNOWN_THID);
        pthread_mutex_unlock(&K);
        return 1;
    }
    case 0x616403BA: case 0x383F7BCC: { /* Terminate(Delete)Thread */
        pthread_mutex_lock(&K);
        GThread *t = th_get((int)A0);
        if (!t || t == cur) RET(SCE_KERNEL_ERROR_UNKNOWN_THID);
        else {
            t->status = TS_DORMANT;
            if (nid == 0x383F7BCC) {
                t->die = 1;
                pthread_cond_signal(&t->cv);
                T[t->id - 0x100] = NULL;
                mem_free(t->stack);
            } else {
                t->restart = 1;  /* its host stack still holds the old run: unwind on next start */
                t->die = 0;
            }
            wake_check_locked();
            RET(0);
        }
        pthread_mutex_unlock(&K);
        return 1;
    }
    case 0x278C0DF5: { /* sceKernelWaitThreadEnd(id, timeout*) */
        EndWait w = { (int)A0 };
        int r = kernel_wait(c, end_check, &w, timeout_of(A1), 0);
        if (r == 0) { GThread *t = th_get((int)A0); r = t ? (int)t->exit_status : 0; }
        RET(r);
        return 1;
    }
    case 0x3B183E26: { /* sceKernelGetThreadExitStatus */
        GThread *t = th_get((int)A0);
        if (!t) RET(SCE_KERNEL_ERROR_UNKNOWN_THID);
        else if (t->status != TS_DORMANT) RET(0x800201A4);
        else RET(t->exit_status);
        return 1;
    }
    case 0x293B45B8: RET(cur->id); return 1;                       /* GetThreadId */
    case 0xCEADEB47: kernel_wait(c, NULL, NULL, A0 < 200 ? 200 : A0, 0); RET(0); return 1; /* DelayThread */
    case 0x369ED59D: RET((uint32_t)now_us()); return 1;            /* GetSystemTimeLow */
    case 0x82BC5777: RET64(now_us()); return 1;                    /* GetSystemTimeWide */
    case 0xE81CAF8F: { /* sceKernelCreateCallback(name, func, arg) */
        pthread_mutex_lock(&K);
        int id = obj_new(O_CB, gstr(A0));
        Obj *o = obj_get(id, O_CB);
        o->func = A1; o->arg = A2; o->owner = cur->id;
        pthread_mutex_unlock(&K);
        RET(id);
        return 1;
    }
    /* semaphores */
    case 0xD6DA4BA1: { /* CreateSema(name, attr, init, max, opt) */
        pthread_mutex_lock(&K);
        int id = obj_new(O_SEMA, gstr(A0));
        Obj *o = obj_get(id, O_SEMA);
        o->attr = A1; o->count = (int)A2; o->max = (int)A3;
        pthread_mutex_unlock(&K);
        RET(id);
        return 1;
    }
    case 0x28B6489C: pthread_mutex_lock(&K); obj_del((int)A0); wake_check_locked(); pthread_mutex_unlock(&K); RET(0); return 1;
    case 0x3F53E640: { /* SignalSema(id, n) */
        pthread_mutex_lock(&K);
        Obj *o = obj_get((int)A0, O_SEMA);
        if (!o) RET(SCE_KERNEL_ERROR_UNKNOWN_SEMID);
        else {
            o->count += (int)A1;
            if (o->count > o->max) o->count = o->max;
            wake_check_locked();
            RET(0);
            maybe_preempt();
        }
        pthread_mutex_unlock(&K);
        return 1;
    }
    case 0x4E3A1105: { /* WaitSema(id, need, timeout*) */
        pthread_mutex_lock(&K);
        SemaWait w = { obj_get((int)A0, O_SEMA), (int)A1 };
        pthread_mutex_unlock(&K);
        if (!w.o) { RET(SCE_KERNEL_ERROR_UNKNOWN_SEMID); return 1; }
        RET(kernel_wait(c, sema_check, &w, timeout_of(A2), 0));
        return 1;
    }
    /* event flags */
    case 0x55C20A00: { /* CreateEventFlag(name, attr, bits, opt) */
        pthread_mutex_lock(&K);
        int id = obj_new(O_EVF, gstr(A0));
        Obj *o = obj_get(id, O_EVF);
        o->attr = A1; o->pattern = A2;
        pthread_mutex_unlock(&K);
        RET(id);
        return 1;
    }
    case 0xEF9E4C70: pthread_mutex_lock(&K); obj_del((int)A0); wake_check_locked(); pthread_mutex_unlock(&K); RET(0); return 1;
    case 0x1FB15A32: { /* SetEventFlag(id, bits) */
        pthread_mutex_lock(&K);
        Obj *o = obj_get((int)A0, O_EVF);
        if (!o) RET(SCE_KERNEL_ERROR_UNKNOWN_EVFID);
        else { o->pattern |= A1; wake_check_locked(); RET(0); maybe_preempt(); }
        pthread_mutex_unlock(&K);
        return 1;
    }
    case 0x812346E4: { /* ClearEventFlag(id, bits) */
        pthread_mutex_lock(&K);
        Obj *o = obj_get((int)A0, O_EVF);
        if (!o) RET(SCE_KERNEL_ERROR_UNKNOWN_EVFID);
        else { o->pattern &= A1; RET(0); }
        pthread_mutex_unlock(&K);
        return 1;
    }
    case 0x30FD48F0: { /* PollEventFlag(id, bits, mode, out*) */
        pthread_mutex_lock(&K);
        EvfWait w = { obj_get((int)A0, O_EVF), A1, A2, A3 };
        if (!w.o) RET(SCE_KERNEL_ERROR_UNKNOWN_EVFID);
        else if (evf_check(&w)) RET(0);
        else { if (A3) WR32(A3, w.o->pattern); RET(SCE_KERNEL_ERROR_EVF_COND); }
        pthread_mutex_unlock(&K);
        return 1;
    }
    case 0x402FCF22: case 0x328C546A: { /* WaitEventFlag(CB)(id, bits, mode, out*, timeout*) */
        pthread_mutex_lock(&K);
        EvfWait w = { obj_get((int)A0, O_EVF), A1, A2, A3 };
        pthread_mutex_unlock(&K);
        if (!w.o) { RET(SCE_KERNEL_ERROR_UNKNOWN_EVFID); return 1; }
        RET(kernel_wait(c, evf_check, &w, timeout_of(T0), nid == 0x328C546A));
        return 1;
    }
    /* message pipes */
    case 0x7C0DC2A0: { /* CreateMsgPipe(name, part, attr, size, opt) */
        pthread_mutex_lock(&K);
        int id = obj_new(O_MPP, gstr(A0));
        Obj *o = obj_get(id, O_MPP);
        o->attr = A2; o->size = A3 ? A3 : 1; o->buf = (uint8_t *)calloc(1, o->size);
        pthread_mutex_unlock(&K);
        RET(id);
        return 1;
    }
    case 0xF0B7DA1C: pthread_mutex_lock(&K); obj_del((int)A0); wake_check_locked(); pthread_mutex_unlock(&K); RET(0); return 1;
    case 0x876DBFAD: case 0x884C9F90: case 0x74829B76: case 0xDF52098F: {
        /* (Try)Send/Receive(id, data, size, mode, result*, [timeout*]) */
        int recv = nid == 0x74829B76 || nid == 0xDF52098F;
        int tryit = nid == 0x884C9F90 || nid == 0xDF52098F;
        pthread_mutex_lock(&K);
        MppWait w = { obj_get((int)A0, O_MPP), A1, A2, A3, 0, recv };
        if (!w.o) { pthread_mutex_unlock(&K); RET(0x800201B2); return 1; }
        if (tryit) {
            int ok = mpp_check(&w);
            if (ok) { wake_check_locked(); maybe_preempt(); }
            pthread_mutex_unlock(&K);
            if (T0) WR32(T0, w.done);
            RET(ok ? 0 : (recv ? 0x800201B4 : 0x800201B3));
            return 1;
        }
        pthread_mutex_unlock(&K);
        int r = kernel_wait(c, mpp_check, &w, timeout_of(T1), 0);
        if (T0) WR32(T0, w.done);
        kernel_wake_check();
        RET(r);
        return 1;
    }
    case 0x349B864D: { /* CancelMsgPipe(id, sendWaiting*, recvWaiting*) */
        pthread_mutex_lock(&K);
        Obj *o = obj_get((int)A0, O_MPP);
        if (o) { o->used = 0; o->rd = 0; }
        if (A1) WR32(A1, 0);
        if (A2) WR32(A2, 0);
        pthread_mutex_unlock(&K);
        RET(o ? 0 : 0x800201B2);
        return 1;
    }
    /* fixed-length pools */
    case 0xC07BB470: { /* CreateFpl(name, part, attr, bsize, nblocks, opt) */
        pthread_mutex_lock(&K);
        uint32_t bs = (A3 + 3) & ~3u;
        uint32_t base = mem_alloc(bs * T0, 0, gstr(A0));
        int id = base ? obj_new(O_FPL, gstr(A0)) : (int)SCE_KERNEL_ERROR_NO_MEMORY;
        if (base) {
            Obj *o = obj_get(id, O_FPL);
            o->base = base; o->bsize = bs; o->nblocks = T0;
            o->busy = (uint8_t *)calloc(1, T0 ? T0 : 1);
        }
        pthread_mutex_unlock(&K);
        RET(id);
        return 1;
    }
    case 0xED1410E0: {
        pthread_mutex_lock(&K);
        Obj *o = obj_get((int)A0, O_FPL);
        if (o) { mem_free(o->base); obj_del((int)A0); }
        pthread_mutex_unlock(&K);
        RET(0);
        return 1;
    }
    case 0x623AE665: { /* TryAllocateFpl(id, data*) */
        pthread_mutex_lock(&K);
        Obj *o = obj_get((int)A0, O_FPL);
        int r = (int)SCE_KERNEL_ERROR_NO_MEMORY;
        if (o) for (uint32_t i = 0; i < o->nblocks; i++) if (!o->busy[i]) {
            o->busy[i] = 1; WR32(A1, o->base + i * o->bsize); r = 0; break;
        }
        pthread_mutex_unlock(&K);
        RET(r);
        return 1;
    }
    case 0xF6414A71: { /* FreeFpl(id, addr) */
        pthread_mutex_lock(&K);
        Obj *o = obj_get((int)A0, O_FPL);
        if (o && A1 >= o->base && o->bsize) {
            uint32_t i = (A1 - o->base) / o->bsize;
            if (i < o->nblocks) o->busy[i] = 0;
        }
        pthread_mutex_unlock(&K);
        RET(0);
        return 1;
    }
    /* alarms */
    case 0x6652B8CA: { /* SetAlarm(us, handler, common) */
        pthread_mutex_lock(&K);
        int id = obj_new(O_ALARM, "alarm");
        Obj *o = obj_get(id, O_ALARM);
        o->handler = A1; o->common = A2; o->when = now_us() + A0;
        pthread_mutex_unlock(&K);
        RET(id);
        return 1;
    }
    case 0x7E65B999: pthread_mutex_lock(&K); obj_del((int)A0); pthread_mutex_unlock(&K); RET(0); return 1;
    }
    return 0;
}

/* ---- interrupts, Kernel_Library ---------------------------------------------------- */
int hle_intr(Ctx *c, uint32_t nid) {
    switch (nid) {
    case 0xCA04A2B9: /* RegisterSubIntrHandler(intno, no, handler, arg) */
        if (A0 == 30 && A1 < 16) { g_vblank_sub[A1].handler = A2; g_vblank_sub[A1].arg = A3; }
        else LOG("RegisterSubIntrHandler intr %u sub %u ignored\n", A0, A1);
        RET(0); return 1;
    case 0xD61E6961: if (A0 == 30 && A1 < 16) memset(&g_vblank_sub[A1], 0, sizeof(SubIntr)); RET(0); return 1;
    case 0xFB8E22EC: if (A0 == 30 && A1 < 16) g_vblank_sub[A1].enabled = 1; RET(0); return 1;
    case 0x092968F4: RET(g_intr_off ? 0 : 1); g_intr_off = 1; return 1;   /* CpuSuspendIntr -> old state */
    case 0x5F10D406: g_intr_off = A0 ? 0 : 1; RET(0); return 1;             /* CpuResumeIntr(state) */
    }
    return 0;
}

void kernel_note_call(uint32_t nid, uint32_t ra) {
    static uint64_t last;
    if (cur && !g_in_intr) { cur->last_nid = nid; cur->last_ra = ra; }
    uint64_t now = now_us();
    if (now - last > 5000000) {
        last = now;
        LOG("--- dump t=%llus vcount %u in_intr %d intr_off %d cur %X ---\n", (unsigned long long)(now / 1000000), vcount,
            g_in_intr, g_intr_off, cur ? cur->id : 0);
        for (int i = 0; i < MAXT; i++) if (T[i])
            LOG("  %X %-24s prio %02X status %d cpu %6llums last %08X ra %08X\n", T[i]->id, T[i]->name, T[i]->prio,
                T[i]->status, (unsigned long long)(T[i]->run_us / 1000), T[i]->last_nid, T[i]->last_ra);
        { void portrait_stats(void); portrait_stats(); extern uint32_t g_flips; extern uint64_t g_perf[8]; static uint64_t lp[8]; static uint32_t lf;
          LOG("  idle %llums, game flips +%u; GE busy %llums, present %llums, lock wait %llums, finish %llu, texup %llu, texdec %llu, prims %llu, alpha imports %llu\n",
              (unsigned long long)(g_idle_us / 1000), g_flips - lf, (unsigned long long)((g_perf[0] - lp[0]) / 1000),
              (unsigned long long)((g_perf[1] - lp[1]) / 1000), (unsigned long long)((g_perf[2] - lp[2]) / 1000),
              (unsigned long long)(g_perf[3] - lp[3]), (unsigned long long)(g_perf[4] - lp[4]), (unsigned long long)(g_perf[5] - lp[5]),
              (unsigned long long)(g_perf[6] - lp[6]), (unsigned long long)(g_perf[7] - lp[7]));
          { extern int g_stick_lo[2], g_stick_hi[2];
            if (g_stick_hi[0] > 160 || g_stick_lo[0] < 96 || g_stick_hi[1] > 160 || g_stick_lo[1] < 96)
                LOG("  stick reported x %d..%d, y %d..%d\n", g_stick_lo[0], g_stick_hi[0], g_stick_lo[1], g_stick_hi[1]);
            g_stick_lo[0] = g_stick_lo[1] = 255; g_stick_hi[0] = g_stick_hi[1] = 0; }
          { extern uint32_t g_pace[2][6]; static uint32_t pl[2][6]; uint32_t d[2][6]; static uint32_t pll;
            for (int i = 0; i < 2; i++) for (int k = 0; k < 6; k++) { d[i][k] = g_pace[i][k] - pl[i][k]; pl[i][k] = g_pace[i][k]; }
            LOG("  pace (vblanks between new frames, 1/2/3/4/5/6+): game %u/%u/%u/%u/%u/%u, screen %u/%u/%u/%u/%u/%u; vblank lock %u, error %d us; %u late frames went on at once\n",
                d[0][0], d[0][1], d[0][2], d[0][3], d[0][4], d[0][5], d[1][0], d[1][1], d[1][2], d[1][3], d[1][4], d[1][5], g_vbl_locked, (int)g_vbl_err, g_pace_late - pll); pll = g_pace_late; }
          { extern uint64_t g_gpu_wait_us; static uint64_t lw; void rb_draw_stats(void);
            LOG("  waited for the GPU %llu ms\n", (unsigned long long)(g_gpu_wait_us - lw) / 1000); lw = g_gpu_wait_us;
            rb_draw_stats(); }
          memcpy(lp, g_perf, sizeof lp); lf = g_flips; }
    }
}

/* ---- preemption ticker: lets loops that never call the system yield to
 *      higher-priority threads woken by time (vblank, timeouts, audio) ---------- */
volatile int g_preempt;
uint32_t g_pace_late;                  /* hooks.c: late frames that did not wait for another vblank */
void rt_preempt(Ctx *c) { if (g_in_intr) return; g_preempt = 0; kernel_poll(c); }   /* in an interrupt: keep it for after */
static void *ticker_main(void *p) {
    (void)p;
    while (!g_exit) { host_sleep_us(2000); g_preempt = 1; }
    return NULL;
}
#ifdef SO1_TRACE
/* SO1_PROF=<thread name>: sample that guest thread's shadow call stack every 100 us and
   log the hottest guest functions every 10 s (self = top of stack, incl = anywhere in
   the top 12 frames). Samples taken while the thread is not running are counted apart. */
#define PH 8192
static struct { uint32_t fn, self, incl; } g_ph[PH];
static void ph_add(uint32_t fn, int self) {
    unsigned h = (fn * 2654435761u) >> 19;
    for (int k = 0; k < PH; k++) {
        unsigned i = (h + k) & (PH - 1);
        if (g_ph[i].fn == fn || !g_ph[i].fn) { g_ph[i].fn = fn; if (self) g_ph[i].self++; g_ph[i].incl++; return; }
    }
}
static int ph_cmp_self(const void *a, const void *b) { return (int)(*(const uint32_t *)((const char *)b + 4)) - (int)(*(const uint32_t *)((const char *)a + 4)); }
static int ph_cmp_incl(const void *a, const void *b) { return (int)(*(const uint32_t *)((const char *)b + 8)) - (int)(*(const uint32_t *)((const char *)a + 8)); }
static void *prof_main(void *p) {
    const char *want = (const char *)p;
    unsigned run = 0, other = 0;
    uint64_t last = host_time_us();
    while (!g_exit) {
        { uint64_t until = host_time_us() + 100; while (host_time_us() < until) ; }   /* sleep is too coarse on Windows */
        GThread *t = cur;
        if (t && t->tstack && !strcmp(t->name, want) && t->status == TS_RUNNING) {
            unsigned d = *t->tdepth;
            if (d) {
                run++;
                uint32_t seen[12]; int ns = 0;
                for (unsigned k = 0; k < 12 && k < d; k++) {
                    uint32_t fn = t->tstack[(d - 1 - k) & 255];
                    int dup = 0;
                    for (int j = 0; j < ns; j++) if (seen[j] == fn) dup = 1;
                    if (dup) continue;
                    seen[ns++] = fn;
                    ph_add(fn, k == 0);
                }
            }
        } else other++;
        if (host_time_us() - last > 10000000) {
            last = host_time_us();
            static uint32_t tmp[PH * 3];
            memcpy(tmp, g_ph, sizeof g_ph);
            LOG("PROF %s: %u samples running, %u elsewhere\n  self:", want, run, other);
            qsort(tmp, PH, 12, ph_cmp_self);
            for (int i = 0; i < 25 && tmp[i * 3]; i++) LOG(" %08X:%u", tmp[i * 3], tmp[i * 3 + 1]);
            LOG("\n  incl:");
            qsort(tmp, PH, 12, ph_cmp_incl);
            for (int i = 0; i < 25 && tmp[i * 3]; i++) LOG(" %08X:%u", tmp[i * 3], tmp[i * 3 + 2]);
            LOG("\n");
            memset(g_ph, 0, sizeof g_ph); run = other = 0;
        }
    }
    return NULL;
}
#endif

#ifdef SO1_PROF
/* ping-pong between two host threads, the way guest thread switches hand over the CPU */
static pthread_mutex_t pp_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pp_cv[2] = { PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER };
static volatile int pp_turn, pp_left;
static void *pp_main(void *p) {
    int me = (int)(intptr_t)p;
    pthread_mutex_lock(&pp_m);
    while (pp_left > 0) {
        while (pp_turn != me && pp_left > 0) pthread_cond_wait(&pp_cv[me], &pp_m);
        if (pp_left <= 0) break;
        pp_left--; pp_turn = !me; pthread_cond_signal(&pp_cv[!me]);
    }
    pthread_cond_signal(&pp_cv[!me]);
    pthread_mutex_unlock(&pp_m);
    return NULL;
}
/* how many cores do default pthreads get: the same spin work on 1 thread, then on 3 at once */
static volatile int sp_go;
static void *spin_main(void *p) {
    (void)p; while (!sp_go) {}
    volatile uint32_t x = 1; for (int i = 0; i < 20000000; i++) x = x * 1664525u + 1013904223u;
    return NULL;
}
static double spin_bench(int n) {
    pthread_t th[4]; sp_go = 0;
    for (int i = 0; i < n; i++) pthread_create(&th[i], NULL, spin_main, NULL);
    uint64_t t = host_time_us(); sp_go = 1;
    for (int i = 0; i < n; i++) pthread_join(th[i], NULL);
    return (host_time_us() - t) / 1000.0;
}
static double sleep_bench(uint64_t us) {
    uint64_t t = host_time_us();
    for (int i = 0; i < 50; i++) host_sleep_us(us);
    return (host_time_us() - t) / 50.0;
}
static double pp_bench(void) {
    pp_turn = 0; pp_left = 2000;
    pthread_t a, b;
    uint64_t t = host_time_us();
    pthread_create(&a, NULL, pp_main, (void *)0); pthread_create(&b, NULL, pp_main, (void *)1);
    pthread_join(a, NULL); pthread_join(b, NULL);
    return (host_time_us() - t) / 2000.0;
}
/* profiling build: every ~0.5 ms, note which guest thread holds the guest CPU and the
   function on top of its shadow call stack (self) and all functions on it (inclusive),
   or the HLE call it is in; every 10 s log the top entries and start over */
#define QH 16384
static struct { uint32_t key, self, incl; } g_qh[QH];
static void qh_add(uint32_t key, int self) {
    unsigned i = (key * 2654435761u) >> 18;
    for (int n = 0; n < QH; n++, i = (i + 1) & (QH - 1))
        if (g_qh[i].key == key || !g_qh[i].key) { g_qh[i].key = key; if (self) g_qh[i].self++; g_qh[i].incl++; return; }
}
static int qh_cmp_self(const void *a, const void *b) { return (int)(*(const uint32_t *)((const char *)b + 4)) - (int)(*(const uint32_t *)((const char *)a + 4)); }
static int qh_cmp_incl(const void *a, const void *b) { return (int)(*(const uint32_t *)((const char *)b + 8)) - (int)(*(const uint32_t *)((const char *)a + 8)); }
static void *qprof_main(void *p) {
    (void)p;
    static unsigned per_thread[MAXT], hle_s[64]; static uint32_t hle_nid[64];
    unsigned total = 0, idle = 0, nhle = 0, in_intr = 0;
    static unsigned phs[3][12], gpu_busy;
    uint64_t last = host_time_us();
    while (!g_exit) {
        host_sleep_us(500);
        total++;
        { int rb_frames_behind(void); if (rb_frames_behind() > 0) gpu_busy++; }
        for (int s = 0; s < 3; s++) { int p = g_phase[s]; if (p >= 0 && p < 12) phs[s][p]++; }
        GThread *t = cur;
        int intr = g_in_intr;
        if (!intr && (!t || t->status != TS_RUNNING)) { idle++; }
        else {
            if (intr) in_intr++;
            else for (int i = 0; i < MAXT; i++) if (T[i] == t) { per_thread[i]++; break; }
            const Ctx *x = intr ? &g_intr_ctx : &t->ctx;
            unsigned d = x->pdepth;
            uint32_t nid = x->phle;
            if (nid && d != x->phle_d) nid = 0;        /* guest code the call is running: count that */
            if (nid) {                                  /* in an HLE call: self time goes to the NID */
                int k = 0;
                while (k < (int)nhle && hle_nid[k] != nid) k++;
                if (k == (int)nhle && nhle < 64) { hle_nid[nhle] = nid; hle_s[nhle] = 0; nhle++; }
                if (k < 64) hle_s[k]++;
            }
            uint32_t seen[16]; int ns = 0;
            for (unsigned k = 0; k < 16 && k < d && k < 64; k++) {
                uint32_t fn = x->pstack[(d - 1 - k) & 63];
                int dup = 0;
                for (int j = 0; j < ns; j++) if (seen[j] == fn) dup = 1;
                if (dup) continue;
                seen[ns++] = fn;
                qh_add(fn, k == 0 && !nid);
            }
        }
        if (host_time_us() - last >= 10000000) {
            last = host_time_us();
            static uint32_t tmp[QH * 3];
            memcpy(tmp, g_qh, sizeof g_qh);
            LOG("PROF: %u samples, %u with no guest thread running, %u in interrupt handlers; per thread:", total, idle, in_intr);
            for (int i = 0; i < MAXT; i++) if (per_thread[i] && T[i]) LOG(" %s:%u", T[i]->name, per_thread[i]);
            LOG("\n  in HLE (self):");
            for (unsigned k = 0; k < nhle; k++) if (hle_s[k]) { const char *hle_nid_name(uint32_t); LOG(" %s(%08X):%u", hle_nid_name(hle_nid[k]), hle_nid[k], hle_s[k]); }
            LOG("\n  self:");
            qsort(tmp, QH, 12, qh_cmp_self);
            for (int i = 0; i < 40 && tmp[i * 3]; i++) LOG(" %08X:%u", tmp[i * 3], tmp[i * 3 + 1]);
            LOG("\n  incl:");
            qsort(tmp, QH, 12, qh_cmp_incl);
            for (int i = 0; i < 40 && tmp[i * 3]; i++) LOG(" %08X:%u", tmp[i * 3], tmp[i * 3 + 2]);
            LOG("\n");
            {   /* HLE calls: count and total time (includes interrupts they ran and thread switches) */
                const char *hle_nid_name(uint32_t);
                LOG("  calls:");
                for (int k = 0; k < 256; k++) if (g_pcall_n[k] >= 100)
                    LOG(" %s:%u/%llums", hle_nid_name(hle_imports[k].nid), g_pcall_n[k], (unsigned long long)(g_pcall_us[k] / 1000));
                LOG("\n  poll: %llu, lock wait %llums, events %llums; interrupts %llu, %llums\n",
                    (unsigned long long)g_ppoll_n, (unsigned long long)(g_ppoll_lock_us / 1000), (unsigned long long)(g_ppoll_ev_us / 1000),
                    (unsigned long long)g_pintr_n, (unsigned long long)(g_pintr_us / 1000));
                memset(g_pcall_n, 0, sizeof g_pcall_n); memset(g_pcall_us, 0, sizeof g_pcall_us);
                g_ppoll_n = g_ppoll_lock_us = g_ppoll_ev_us = g_pintr_n = g_pintr_us = 0;
                extern uint64_t g_pq[8];
                LOG("  draw: %llu jobs, %llums running; turn waits %llums (%llu sleeps); GE thread: queue-full %llums, drain %llums; present wait %llums; alpha imports %llums\n",
                    (unsigned long long)g_pq[5], (unsigned long long)(g_pq[4] / 1000), (unsigned long long)(g_pq[0] / 1000),
                    (unsigned long long)g_pq[1], (unsigned long long)(g_pq[2] / 1000), (unsigned long long)(g_pq[3] / 1000),
                    (unsigned long long)(g_pq[6] / 1000), (unsigned long long)(g_pq[7] / 1000));
                memset(g_pq, 0, sizeof g_pq);
                LOG("  GE thread: waiting %u, parsing %u, texture hash %u, texture decode %u, alpha check %u, drain %u, queue full %u; in draws %u (state %u, queueing %u)\n",
                    phs[0][0], phs[0][1], phs[0][2], phs[0][3], phs[0][4], phs[0][5], phs[0][6], phs[0][7], phs[0][9], phs[0][8]);
                for (int w = 1; w < 3; w++)
                    LOG("  worker %d: asleep %u, preparing %u, turn wait %u, drawing %u, alpha import %u, run vertices %u, run triangles %u, batch data %u, batch draws %u\n",
                        w, phs[w][0], phs[w][1], phs[w][2], phs[w][3], phs[w][4], phs[w][5], phs[w][6], phs[w][7], phs[w][8]);
                memset(phs, 0, sizeof phs);
            }
            memset(g_qh, 0, sizeof g_qh); memset(per_thread, 0, sizeof per_thread); memset(hle_s, 0, sizeof hle_s);
            total = idle = in_intr = 0;
            {   /* console A/B (2026-12-15, 61 windows): one and two draw workers gave the same
                   frame rate, so one is the default; SO1_GEWORKERS=2 picks two */
                extern volatile int g_nwork, g_qpresent;
                LOG("  GPU busy in %u samples\n", gpu_busy); gpu_busy = 0;
                LOG("  (this window: %d draw worker%s, present %s)\n", g_nwork, g_nwork == 1 ? "" : "s", g_qpresent ? "queued" : "waits");
            }
        }
    }
    return NULL;
}
#endif

void kernel_start_ticker(void) {
    pthread_t th;
    pthread_create(&th, NULL, ticker_main, NULL);
    pthread_detach(th);
#ifdef SO1_PROF
    {   /* what the host primitives cost on this machine */
        static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
        uint64_t a = host_time_us();
        for (int i = 0; i < 20000; i++) { pthread_mutex_lock(&m); pthread_mutex_unlock(&m); }
        uint64_t b = host_time_us();
        volatile uint64_t s = 0; for (int i = 0; i < 20000; i++) s += host_time_us();
        uint64_t d = host_time_us();
        for (int i = 0; i < 20000; i++) { pthread_mutex_lock(&m); pthread_cond_signal(&cv); pthread_mutex_unlock(&m); }
        uint64_t e = host_time_us();
        LOG("PROF: per call: mutex lock+unlock %.2f us, clock %.2f us, lock+signal+unlock %.2f us, thread hand-over %.1f us\n",
            (b - a) / 20000.0, (d - b) / 20000.0, (e - d) / 20000.0, pp_bench());
        double s1 = spin_bench(1), s2 = spin_bench(2), s3 = spin_bench(3);
        LOG("PROF: spin work on 1/2/3 threads at once: %.0f / %.0f / %.0f ms (equal = that many cores)\n", s1, s2, s3);
        LOG("PROF: sleep(0) %.0f us, sleep(20) %.0f us, sleep(100) %.0f us, sleep(500) %.0f us\n",
            sleep_bench(0), sleep_bench(20), sleep_bench(100), sleep_bench(500));
    }
    pthread_create(&th, NULL, qprof_main, NULL);
    pthread_detach(th);
    LOG("PROF: sampling profiler on\n");
#endif
#ifdef SO1_TRACE
    const char *pn = getenv("SO1_PROF");
    if (pn) { pthread_create(&th, NULL, prof_main, (void *)pn); pthread_detach(th); }
#endif
}
