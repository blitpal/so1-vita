/* HLE dispatcher and small system modules (SysMem, Stdio, LoadExec, ModuleMgr,
   Utils, Dmac, Power, Impose, UMD, Ctrl, Display, Utility). */
#include <math.h>
#include "runtime.h"
#include "gpu.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* names for logging, from recomp/nids.txt */
typedef struct { uint32_t nid; const char *name; } NidName;
#include "nidnames.h"

static const char *nid_name(uint32_t nid) {
    for (size_t i = 0; i < sizeof nid_names / sizeof nid_names[0]; i++)
        if (nid_names[i].nid == nid) return nid_names[i].name;
    return "?";
}
const char *hle_nid_name(uint32_t nid) { return nid_name(nid); }

static int g_calls[256];
void kernel_note_call(uint32_t nid, uint32_t ra);

static void hle_call_(Ctx *c, int idx);
void hle_call(Ctx *c, int idx) {
#ifdef SO1_PROF
    const uint32_t onid = c->phle; const unsigned od = c->phle_d;
    c->phle = hle_imports[idx].nid; c->phle_d = c->pdepth;
    extern uint32_t g_pcall_n[256]; extern uint64_t g_pcall_us[256];
    uint64_t t = host_time_us();
    hle_call_(c, idx);
    if (idx < 256) { g_pcall_n[idx]++; g_pcall_us[idx] += host_time_us() - t; }
    c->phle = onid; c->phle_d = od;
#else
    hle_call_(c, idx);
#endif
}
static void hle_call_(Ctx *c, int idx) {
    uint32_t nid = hle_imports[idx].nid;
    /* the sound library brackets every register access with these, tens of thousands of
       times a second; disabling interrupts never switches threads, so skip the scheduler */
    if (nid == 0x092968F4) { hle_intr(c, nid); return; }
    /* enabling them again lets a waiting event in: kick_locked and the 2 ms ticker raise the
       flag for one, so without it there is nothing to run */
    if (nid == 0x5F10D406) { hle_intr(c, nid); if (g_preempt) rt_preempt(c); return; }
    /* data cache maintenance: nothing to do here, so nothing to schedule either */
    if (nid == 0x3EE30821 || nid == 0x79D1C3FA || nid == 0xB435DEC5 || nid == 0x34B9FA9E) { RET(0); return; }
    kernel_note_call(nid, R(31));
    kernel_poll(c);
    int n = idx < 256 ? ++g_calls[idx] : 0;
    int log = g_log_hle && idx < 256 && (n <= 64 || (n & (n - 1)) == 0);
    if (log && n > 64) LOG("(call #%d)\n", n);
    if (log)
        LOG("[%X] %s(%08X, %08X, %08X, %08X, %08X) ra=%08X\n", kernel_current_id(), nid_name(nid),
            A0, A1, A2, A3, T0, R(31));
    if (hle_threadman(c, nid) || hle_intr(c, nid) || hle_io(c, nid) || hle_ge(c, nid) ||
        hle_display(c, nid) || hle_audio(c, nid) || hle_media(c, nid) || hle_savedata(c, nid) || hle_misc(c, nid)) {
        if (log) LOG("    -> %08X\n", R(2));
        return;
    }
    static int warned[256];
    if (idx < 256 && !warned[idx]++) LOG("UNIMPLEMENTED %s::%s (%08X)\n", hle_imports[idx].lib, nid_name(nid), nid);
    RET(0);
}

/* ---- memory blocks --------------------------------------------------------------- */
static uint32_t g_blk_addr[256];
static char g_blk_used[256];

/* ---- display / ctrl --------------------------------------------------------------- */
static uint32_t fb_addr, fb_width, fb_fmt;

/* Scan-out runs on its own host thread: the kernel calls hle_display_vblank at each
   emulated vblank with its lock held, so it only hands over the framebuffer. If the
   presenter is still busy with the previous frame, this vblank is simply skipped. */
#include <pthread.h>
static pthread_mutex_t g_pm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pcv = PTHREAD_COND_INITIALIZER;
static int g_pending, g_pthread_up;
static uint32_t p_addr, p_width, p_fmt;
extern volatile int g_exit;

static void *present_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_pm);
    while (!g_exit) {
        if (!g_pending) { pthread_cond_wait(&g_pcv, &g_pm); continue; }
        uint32_t a = p_addr, w = p_width, f = p_fmt;
        pthread_mutex_unlock(&g_pm);
        gpu_present(a, (int)w, (int)f);
        pthread_mutex_lock(&g_pm);
        g_pending = 0;
        pthread_mutex_unlock(&g_pm);
        kernel_wake_check();                  /* the game may wait in present_flip */
        pthread_mutex_lock(&g_pm);
    }
    pthread_mutex_unlock(&g_pm);
    return NULL;
}

/* scripted input for test runs: SO1_INPUT="vcount:BUTTON[+BUTTON]:frames,..."
   e.g. "1500:START:6,1700:CROSS:6" presses Start at vblank 1500 for 6 vblanks */
static struct { uint32_t at, mask, len; int8_t x, y, rx; } g_inp[256];   /* x, y: the stick, "A-70.70" = left 70 %, down 70 %; rx: "C-100", right stick left */
static int g_ninp;
static uint32_t button_bit(const char *n, size_t len) {
    static const struct { const char *n; uint32_t b; } T[] = {
        { "SELECT", 0x1 }, { "START", 0x8 }, { "UP", 0x10 }, { "RIGHT", 0x20 }, { "DOWN", 0x40 }, { "LEFT", 0x80 },
        { "L", 0x100 }, { "R", 0x200 }, { "TRIANGLE", 0x1000 }, { "CIRCLE", 0x2000 }, { "CROSS", 0x4000 }, { "SQUARE", 0x8000 } };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) if (strlen(T[i].n) == len && !strncmp(T[i].n, n, len)) return T[i].b;
    return 0;
}
void input_script_parse(const char *s) {
    g_ninp = 0;
    while (s && *s && g_ninp < 256) {
        char *e;
        uint32_t at = (uint32_t)strtoul(s, &e, 10), mask = 0, len = 6;
        if (*e != ':') break;
        s = e + 1;
        int ax = 0, ay = 0, cx = 0;
        for (;;) {
            size_t n = strcspn(s, "+:,");
            if (*s == 'A') sscanf(s, "A%d.%d", &ax, &ay);
            if (*s == 'C') sscanf(s, "C%d", &cx);
            mask |= button_bit(s, n); s += n;
            if (*s != '+') break;
            s++;
        }
        if (*s == ':') { len = (uint32_t)strtoul(s + 1, &e, 10); s = e; }
        g_inp[g_ninp].at = at; g_inp[g_ninp].mask = mask; g_inp[g_ninp].len = len; g_inp[g_ninp].x = (int8_t)ax; g_inp[g_ninp].y = (int8_t)ay; g_inp[g_ninp].rx = (int8_t)cx; g_ninp++;
        if (*s == ',') s++;
    }
    if (g_ninp) LOG("HOST: %d scripted inputs\n", g_ninp);
}
/* SO1_LIVE=file: a script like SO1_INPUT put there is taken, its times
   counted from that moment (what the file holds: input_live_poll), to play a test run step by step. n:SHOT saves a picture then (Vita). */
char g_live_shots[256];
static uint32_t g_dump_at[16]; static int g_ndump;
/* test runs: <n>:DUMP in a live script writes the game's memory to <SO1_LIVE>.<vblank>.bin */
static void live_dumps(void) {
    const uint32_t v = kernel_vcount();
    for (int i = 0; i < g_ndump; i++) if (v >= g_dump_at[i]) {
        char fn[300]; snprintf(fn, sizeof fn, "%s.%u.bin", getenv("SO1_LIVE"), v);
        FILE *f = fopen(fn, "wb");
        if (f) { fwrite(MEMP(0x08800000), 1, 0x01800000, f); fclose(f); }
        g_dump_at[i--] = g_dump_at[--g_ndump];
    }
}
static void input_live_poll(void) {
    /* The file reads "<number> <script>" and is acted on when the number changes. It stays in
       place: Vita3K logs every look at a file that is not there. */
    static const char *live; static int lv = -1; static unsigned k, gone;
    static char last[32];
    if (lv < 0) { live = getenv("SO1_LIVE"); lv = live != NULL; }
    if (!lv || (++k & 15) || (gone && --gone)) return;
    FILE *f = fopen(live, "rb");
    if (!f) { gone = 40; return; }                       /* look again in about ten seconds */
    static char in[4096], out[8192];
    size_t n = fread(in, 1, sizeof in - 1, f), o = 0, so = 0;
    fclose(f); in[n] = 0;
    const size_t w = strcspn(in, " ");
    if (!in[w] || w >= sizeof last || (!strncmp(in, last, w) && !last[w])) return;
    memcpy(last, in, w); last[w] = 0;
    memmove(in, in + w + 1, n - w);
    for (char *q = in; *q; q++) if (*q == '\r' || *q == '\n') *q = 0;
    if (!in[0]) return;                                  /* nothing yet: keep the script of SO1_INPUT */
    const uint32_t now = kernel_vcount() + 2;
    char shots[256] = "";
    for (char *q = in; *q >= '0' && *q <= '9' && o < sizeof out - 64;) {
        const unsigned at = now + (unsigned)strtoul(q, &q, 10);
        const int shot = !strncmp(q, ":SHOT", 5);
        if (!strncmp(q, ":DUMP", 5) && g_ndump < 16) g_dump_at[g_ndump++] = at;      /* parsed as no button */
        if (shot && so < sizeof shots - 12) so += (size_t)snprintf(shots + so, sizeof shots - so, "%u,", at);
        if (!shot) o += (size_t)snprintf(out + o, sizeof out - o, "%u", at);
        while (*q && *q != ',' && o < sizeof out - 2) { if (!shot) out[o++] = *q; q++; }
        if (*q == ',') { if (!shot) out[o++] = ','; q++; }
    }
    out[o] = 0;
    input_script_parse(out);
    memcpy(g_live_shots, shots, sizeof shots);
}
uint32_t input_script_buttons(void) {
    input_live_poll();
    if (g_ndump) live_dumps();
    uint32_t v = kernel_vcount(), b = 0;
    for (int i = 0; i < g_ninp; i++) if (v >= g_inp[i].at && v < g_inp[i].at + g_inp[i].len) b |= g_inp[i].mask;
    return b;
}

/* The stick. The PSP's reports 0 or 255 well before the end of its travel, along the axes and
   near them on the diagonals too, and the game counts on that: running speed goes by the larger
   axis (full speed only at 0 or 255, walking below about 80 %), and menus take only 0 and 255
   as a direction. The Vita's reports a circle that ends about there. So: full at 88 % of the
   travel, and the circle stretched to a square. */
int g_stick_lo[2] = { 255, 255 }, g_stick_hi[2];     /* what the stick reported, for the log */
static void read_stick(uint8_t *ox, uint8_t *oy) {
    uint8_t rx, ry;
    host_analog(&rx, &ry);
    const uint32_t v = kernel_vcount();
    for (int i = 0; i < g_ninp; i++) if ((g_inp[i].x || g_inp[i].y) && v >= g_inp[i].at && v < g_inp[i].at + g_inp[i].len) {
        rx = (uint8_t)(127.5f + g_inp[i].x * 1.275f); ry = (uint8_t)(127.5f + g_inp[i].y * 1.275f);
    }
    if (rx < g_stick_lo[0]) g_stick_lo[0] = rx;
    if (rx > g_stick_hi[0]) g_stick_hi[0] = rx;
    if (ry < g_stick_lo[1]) g_stick_lo[1] = ry;
    if (ry > g_stick_hi[1]) g_stick_hi[1] = ry;
    *ox = rx; *oy = ry;
#if !defined __vita__ || defined SO1_PROF
    static int raw = -1; if (raw < 0) raw = getenv("SO1_RAWSTICK") != NULL;        /* to compare with */
    if (raw) return;
#endif
    const float x = ((float)rx - 127.5f) / 127.5f, y = ((float)ry - 127.5f) / 127.5f;
    const float m = sqrtf(x * x + y * y), big = fabsf(x) > fabsf(y) ? fabsf(x) : fabsf(y);
    if (m < 0.12f) { *ox = *oy = 128; return; }
    const float k = m / big / 0.88f * 127.5f;             /* a circle of radius m becomes a square of half-side m */
    const float qx = 127.5f + x * k, qy = 127.5f + y * k;
    *ox = qx <= 0 ? 0 : qx >= 255 ? 255 : (uint8_t)(qx + 0.5f);
    *oy = qy <= 0 ? 0 : qy >= 255 ? 255 : (uint8_t)(qy + 0.5f);
}

int read_rstick(void) {
    const uint32_t v = kernel_vcount();
    for (int i = 0; i < g_ninp; i++) if (g_inp[i].rx && v >= g_inp[i].at && v < g_inp[i].at + g_inp[i].len) return (int)(127.5f + g_inp[i].rx * 1.275f);
    return host_rstick();
}

uint32_t g_flips;   /* framebuffer swaps by the game: its real frame rate */
uint32_t g_pace[2][6];   /* vblanks from one new frame to the next: the game's swaps, the display's */
void pace_note(int which, uint32_t d) { g_pace[which][d < 1 ? 0 : d > 6 ? 5 : d - 1]++; }

static void present_post(void) {              /* g_pm held */
    if (!g_pthread_up) {
        g_pthread_up = 1;
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 256 * 1024);
        pthread_create(&th, &at, present_main, NULL);
        pthread_detach(th);
    }
    if (!g_pending) {
        g_pending = 1;
        p_addr = fb_addr; p_width = fb_width; p_fmt = fb_fmt;
        pthread_cond_signal(&g_pcv);
    }
}
static uint32_t g_flip_vc;                    /* vblank of the last flip handed over */
/* while the game flips, its flips do the presenting; otherwise (it draws into the shown
   buffer, a system dialog is up) every vblank does */
void hle_display_vblank(void) {
    int host_dialog_active(void);
    if (!fb_addr || (kernel_vcount() - g_flip_vc < 4 && !host_dialog_active())) return;
    pthread_mutex_lock(&g_pm);
    present_post();
    pthread_mutex_unlock(&g_pm);
}
/* A game flip. Every frame the game finishes is shown: the previous one must have been
   handed over (gpu_present also waits there for the GPU to be at most a frame behind),
   or the game would draw frames faster than they can appear, and none of them would. */
static volatile int g_committed;
void present_committed(void) { __atomic_store_n(&g_committed, 1, __ATOMIC_RELEASE); kernel_wake_check(); }
static int flip_committed(void *p) { (void)p; return __atomic_load_n(&g_committed, __ATOMIC_ACQUIRE); }
static int flip_taken(void *p) { (void)p; return !__atomic_load_n(&g_pending, __ATOMIC_ACQUIRE); }
/* test runs: SO1_TRACK=hex,hex,...: those words at every game flip, 30 flips to a line:
   "TRACK <vblank> w0 w1 ...;" */
static void track_flip(void) {
    static int n = -1, k; static uint32_t a[8]; static char line[4000]; static size_t o;
    if (n < 0) {
        const char *e = getenv("SO1_TRACK"); n = 0;
        while (e && *e && n < 8) { char *q; a[n] = (uint32_t)strtoul(e, &q, 16); if (q == e) break; n++; e = *q ? q + 1 : q; }
    }
    if (!n) return;
    o += (size_t)snprintf(line + o, sizeof line - o, " %u", kernel_vcount());
    for (int i = 0; i < n; i++) o += (size_t)snprintf(line + o, sizeof line - o, " %08X", mem_valid(a[i]) ? RD32(a[i]) : 0);
    o += (size_t)snprintf(line + o, sizeof line - o, ";");
    if (++k >= 30) { LOG("TRACK%s\n", line); k = 0; o = 0; }
}
static void present_flip(Ctx *c, uint32_t addr, uint32_t width, uint32_t fmt) {
    track_flip();
    if (addr && fb_addr) kernel_wait(c, flip_taken, NULL, 300000, 0);
    fb_addr = addr; fb_width = width; fb_fmt = fmt;
    if (!addr) return;
    int posted = 0;
    pthread_mutex_lock(&g_pm);
    if (!g_pending) { g_flip_vc = kernel_vcount(); g_committed = 0; present_post(); posted = 1; }     /* else the next vblank shows it */
    else g_flip_vc = kernel_vcount() - 4;
    pthread_mutex_unlock(&g_pm);
    /* the next frame's draws must come after this one in the draw queue */
    if (posted) kernel_wait(c, flip_committed, NULL, 50000, 0);
}

int hle_display(Ctx *c, uint32_t nid) {
    switch (nid) {
    case 0x0E20F177: RET(0); return 1;                                 /* SetMode */
    case 0x289D82FE:                                                   /* SetFrameBuf */
        if (A0 != fb_addr) { static uint32_t lv; uint32_t v = kernel_vcount(); g_flips++; pace_note(0, v - lv); lv = v; present_flip(c, A0, A1, A2); }
        fb_addr = A0; fb_width = A1; fb_fmt = A2;
        RET(0); return 1;
    case 0x984C27E7: case 0x46F186C3:                                  /* WaitVblankStart(CB) */
        kernel_vblank_wait(c, nid == 0x46F186C3);
        RET(0); return 1;
    case 0x9C6EAAD7:                                                   /* GetVcount */
        RET(kernel_vcount()); return 1;
    case 0x210EAB3A: RET(kernel_vcount() * 286); return 1;             /* GetAccumulatedHcount */
    case 0x6A2774F3: case 0x1F4011E6: RET(0); return 1;                /* Ctrl sampling cycle/mode */
    case 0x3A622550: {                                                 /* CtrlPeekBufferPositive(data, n) */
        uint8_t x, y;
        read_stick(&x, &y);
        extern uint32_t g_swallow;                 /* a press that skipped a movie ends with it */
        uint32_t b = host_buttons();
        g_swallow &= b; b &= ~g_swallow;
        for (uint32_t i = 0; i < (A1 ? A1 : 1); i++) {
            uint32_t p = A0 + i * 16;
            WR32(p, kernel_vcount() * 16683);
            WR32(p + 4, b);
            WR8(p + 8, x); WR8(p + 9, y);
            for (int k = 10; k < 16; k++) WR8(p + k, 0);
        }
        RET(A1);
        return 1;
    }
    }
    return 0;
}


int hle_misc(Ctx *c, uint32_t nid) {
    switch (nid) {
    /* StdioForUser */
    case 0x172D316E: RET(0); return 1;
    case 0xA6BAB2E9: RET(1); return 1;
    case 0xF78BA90A: RET(2); return 1;
    /* SysMemUserForUser */
    case 0x13A5ABEF: LOG("guest printf: %s", gstr(A0)); RET(0); return 1;
    case 0xF77D77CB: case 0xEBD5C3E6: RET(0); return 1;
    case 0x237DBD4F: { /* AllocPartitionMemory(part, name, type, size, addr) */
        uint32_t a = 0;
        if (A2 == 2 && T0) {
            /* fixed address: not supported by the simple allocator, take low */
            a = mem_alloc(A3, 0, gstr(A1));
        } else a = mem_alloc(A3, A2 == 1, gstr(A1));
        if (!a) { LOG("AllocPartitionMemory %s size 0x%X failed (free 0x%X)\n", gstr(A1), A3, mem_free_total()); RET(SCE_KERNEL_ERROR_NO_MEMORY); return 1; }
        for (int i = 1; i < 256; i++) if (!g_blk_used[i]) {
            g_blk_used[i] = 1; g_blk_addr[i] = a;
            LOG("AllocPartitionMemory %s size 0x%X -> 0x%08X\n", gstr(A1), A3, a);
            RET(0x2000 + i);
            return 1;
        }
        RET(SCE_KERNEL_ERROR_NO_MEMORY);
        return 1;
    }
    case 0x9D9A5BA1: { int i = (int)A0 - 0x2000; RET(i > 0 && i < 256 && g_blk_used[i] ? g_blk_addr[i] : 0x800200CB); return 1; }
    case 0xB6D61D02: { int i = (int)A0 - 0x2000; if (i > 0 && i < 256 && g_blk_used[i]) { mem_free(g_blk_addr[i]); g_blk_used[i] = 0; } RET(0); return 1; }
    /* LoadExecForUser */
    case 0x05572A5F: fatal("game called sceKernelExitGame\n");
    case 0x4AC57943: RET(0); return 1;
    /* ModuleMgrForUser */
    case 0xF0A26395: case 0xD8B73127: RET(1); return 1;
    case 0x2E0911AA: case 0xD1FF982A: RET(0); return 1;
    case 0x8F2DF740: fatal("game unloaded itself (status 0x%X)\n", A1);
    /* UtilsForUser */
    case 0x79D1C3FA: case 0x920F104A: case 0xB435DEC5: case 0x34B9FA9E: case 0x3EE30821: RET(0); return 1;
    case 0x91E4F6A7: RET((uint32_t)host_time_us()); return 1;                      /* LibcClock */
    case 0x27CC57F0: { uint32_t t = (uint32_t)time(NULL); if (A0) WR32(A0, t); RET(t); return 1; }
    case 0x71EC4271: { uint64_t us = (uint64_t)time(NULL) * 1000000 + host_time_us() % 1000000;
        if (A0) { WR32(A0, (uint32_t)(us / 1000000)); WR32(A0 + 4, (uint32_t)(us % 1000000)); } RET(0); return 1; }
    /* sceDmac */
    case 0x617F3FE6: {
        void gpu_host_copy(void *p);
        uint32_t j[3] = { A0, A1, A2 };
        /* a whole picture into the shown framebuffer (movies): not while it is being read */
        if ((A0 & 0x0F000000u) == 0x04000000u && A2 >= 0x20000u) kernel_block(c, gpu_host_copy, j);
        else memmove(MEMP(A0), MEMP(A1), A2);
        RET(0); return 1;
    }
    /* power, impose */
    case 0x090CCB3F: case 0x36AA6E91: RET(0); return 1;
    /* UMD */
    case 0xC6183D47: case 0x6AF9B50A: RET(0); return 1;
    case 0x6B4A146C: RET(0x32); return 1;
    case 0x8EF08FCE: case 0x4A9E5E29: RET(0); return 1;
    /* sceUtility */
    case 0x2A2B3DE0: case 0xE49BFE92: RET(0); return 1;
    }
    return 0;
}
