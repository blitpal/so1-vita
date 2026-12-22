/* Hand-written replacements for game functions (listed in recomp/hooks.txt; the
   recompiled original is still available as orig_f_XXXXXXXX). */
#include "funcs.h"
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#include "runtime.h"
#include <stdlib.h>
#include <string.h>

/* ---- 60 fps frame cap ---------------------------------------------------------------
   recomp/patches.txt makes the world map and the battle loop pass interval 1 to the
   frame limiter f_089669B4. Interval 1 only measures time and does not wait (interval 0
   waits for one more vblank, which with the frame's own display wait gave 30 fps in
   Vita3K), so those loops would run uncapped (~200 fps in battle, frames with zero
   elapsed time). Here they wait only if no vblank has passed since their last frame. */
static int paced_site(uint32_t ra) {
    switch (ra) {
    case 0x08929608: case 0x08929118: case 0x0893FA38: case 0x08932104:   /* world map */
    case 0x08932148: case 0x08932254: case 0x08932260:
    case 0x0888CFDC:                                                       /* battle */
        return 1;
    }
    return 0;
}

/* Scenery animations (below) are made for 30 updates a second. Each paced frame: the
   vblanks it covers (1 or 2; 0: not in a paced loop), whether it completes one of those
   updates, and whether half of one is left over before and after it. */
static int g_anim_v, g_anim_tick, g_anim_odd, g_anim_odd0;
static uint32_t g_anim_at;                   /* when: a loop that never calls the limiter must not get an old step */
static int anim_on(void) { return g_anim_v && kernel_vcount() - g_anim_at < 8; }
static int g_swirl;                          /* the battle swirl is on: see f_08923FA4 */

#ifndef __vita__
/* SO1_FRAMEDUMP=vblank:frames:dir (PC): main memory at each of so many consecutive frames, to
   compare how far every value moves per frame at 60 fps and at the PSP's pace (SO1_30FPS) */
#include <stdio.h>
static void frame_dump(int battle) {
    static int on = -1, n, want;
    static uint32_t at, v[256];
    static char dir[260];
    static uint8_t *m;
    if (on < 0) { const char *e = getenv("SO1_FRAMEDUMP"); on = e && sscanf(e, "%u:%d:%259s", &at, &want, dir) == 3 && want <= 256; }
    if (on <= 0) return;
    if (at < 400) { if (battle) at += kernel_vcount(); else return; }      /* below 400: vblanks after a battle starts */
    if (kernel_vcount() < at) return;
    const size_t sz = 0x01800000;
    if (!m) m = (uint8_t *)malloc(sz * (size_t)want);
    if (!m) { on = 0; return; }
    v[n] = kernel_vcount();
    memcpy(m + sz * (size_t)n, MEMP(0x08800000), sz);
    if (++n < want) return;
    for (int i = 0; i < n; i++) {
        char fn[300]; snprintf(fn, sizeof fn, "%s/%d.bin", dir, i);
        FILE *f = fopen(fn, "wb"); if (f) { fwrite(m + sz * (size_t)i, 1, sz, f); fclose(f); }
        LOG("FRAMEDUMP %d vblank %u\n", i, v[i]);
    }
    free(m); on = 0;
}
#else
#define frame_dump(battle) ((void)0)
#endif

#define BATTLE_STEP 0x08A27AD8
/* Does this frame complete a PSP frame (two vblanks of battle time)? Counts the game's own steps:
   a late frame can still have a step of 1. Frames on which the battle stands still don't count. */
static uint32_t g_frames;                    /* calls of the limiter */
static uint32_t g_moves;                     /* frames on which the battle moved */
static int battle_tick(void) {
    static uint32_t seen;
    static int odd, tick = 1;
    if (seen != g_frames) {
        seen = g_frames;
        if (!(RD8(0x08A29103) & 0xBF)) {
            const int n = odd + (int)RD32(BATTLE_STEP);
            tick = n >= 2; odd = n & 1;
            g_moves++;
        }
    }
    return tick;
}

/* The slow motion when a battle is won: f_0888C2FC lets one frame through each time 6 vblanks
   have built up (0x08A29132) and moves everything on by that frame's step: 2 of 6 on the PSP, but
   1 of 6 at 60 fps, half as fast and twice as long (0x08A29112 counts it down by the same step).
   Frames of one vblank count double here: 1 of 3, the PSP's speed in finer steps. */
static void battle_slow_motion(void) {
    if (RD8(0x08A29111) || !RD8(0x08A29112)) return;         /* the hit stop comes first */
    WR8(0x08A29132, RD8(0x08A29132) + 1);
}

void f_089669B4(Ctx *c) {
    static uint32_t last_v;
    if (R(4) != 0) g_anim_v = 0;             /* another loop, at the pace it was made for */
    if (R(4) == 1 && paced_site(R(31))) {
        const uint32_t ra = R(31);
        rt_preempt(c);                       /* take in a vblank that came while the game was computing */
        static int ref = -1;                 /* SO1_30FPS=1: the PSP's own pace, to compare speeds with */
        if (ref < 0) ref = getenv("SO1_30FPS") != NULL;
        if (kernel_vcount() == last_v) kernel_vblank_wait(c, 0);
        if ((ref || g_swirl) && kernel_vcount() == last_v + 1) kernel_vblank_wait(c, 0);
        g_swirl = 0;
        const uint32_t dv = kernel_vcount() - last_v;
        g_anim_v = dv < 2 ? 1 : 2;
        g_anim_odd0 = g_anim_odd;
        g_anim_tick = (g_anim_odd + g_anim_v) >> 1;
        g_anim_odd = (g_anim_odd + g_anim_v) & 1;
        g_anim_at = last_v = kernel_vcount();
        g_frames++;
        if (ra == 0x0888CFDC && dv == 1) battle_slow_motion();
        frame_dump(ra == 0x0888CFDC);
        R(4) = 1; R(31) = ra;
    }
    orig_f_089669B4(c);
}

/* ---- scenery animations, frame-rate independent ---------------------------------------
   f_0897CD04 moves the animations of a map object on by one fixed step of 1/30 s: waterfalls,
   rivers, clouds, spinning parts; on the world map and in battle, once per frame. Some take the
   step (f12), others count updates: +8C a delay, +90 the texture frame, +4C the place of the
   scrolling texture, +6C a fade. The counts stay whole 1/30 s updates, as the PSP has them, and
   at 60 fps the frame in between shows the half step. With two vblanks to a frame everything
   here does exactly what the original does. */
void f_0897CD04(Ctx *c) {
    if (!anim_on()) { orig_f_0897CD04(c); return; }
    TRACE(0x0897CD04);
    const uint32_t m = R(4), sp = R(29);
    const uint32_t s16 = R(16), s17 = R(17);
    if (RD32(m + 0x14) && RD32(RD32(m + 0x14))) {
        const float dt = RDF(0x08A16C40) * (float)g_anim_v * 0.5f;
        R(29) = sp - 0x20;
        for (uint32_t i = 0; i < RD32(m + 0x18); i++) {
            PREEMPT_CHECK();
            if (!g_anim_tick) {              /* undo the two counts f_0897CD94 is about to make */
                WR32(m + 0x90, RD32(m + 0x90) - 1);
                if ((int32_t)RD32(m + 0x8C) > 0) WR32(m + 0x8C, RD32(m + 0x8C) + 1);
            }
            R(4) = m; R(5) = i; c->f[12].f = dt;
            f_0897CD94(c);
        }
    }
    R(29) = sp; R(16) = s16; R(17) = s17;
    LEAVE;
}
/* texture frames: f12 = updates (counted just before) x rate (+88) / 12 */
void f_08981B1C(Ctx *c) {
    if (anim_on() && g_anim_odd && RD32(R(4) + 0x94)) c->f[12].f += 0.5f * RDF(R(4) + 0x88) / 12.0f;
    orig_f_08981B1C(c);
}
/* scrolling textures: place = updates (+00, of +04) x speed (+18), counted afterwards */
void f_089819B0(Ctx *c) {
    const uint32_t a = R(6);
    if (!anim_on() || !a || !R(7) || (g_anim_tick && !g_anim_odd0)) { orig_f_089819B0(c); return; }
    const uint32_t n = RD32(a), speed = RD32(a + 0x18);
    WR32(a, 1);
    WRF(a + 0x18, RDF(a + 0x18) * ((float)n + 0.5f * (float)g_anim_odd0));
    orig_f_089819B0(c);
    WR32(a + 0x18, speed);
    WR32(a, !g_anim_tick ? n : n + 1 < RD32(a + 4) ? n + 1 : 0);
}
/* fades: +04 goes up and down, +14 the way; a half step shows the next one early */
void f_08983C54(Ctx *c) {
    const uint32_t a = R(6);
    if (!anim_on() || g_anim_tick || !a) { orig_f_08983C54(c); return; }
    const uint32_t n = RD32(a + 4), way = RD8(a + 0x14);
    orig_f_08983C54(c);
    WR32(a + 4, n); WR8(a + 0x14, way);
}
/* the world map's own count of updates: map parts that load later start from it */
void f_089EEC24(Ctx *c) {
    if (anim_on() && R(4) == 1) R(4) = (uint32_t)g_anim_tick;
    orig_f_089EEC24(c);
}

/* ---- battle effects that count frames ---------------------------------------------------
   Battles move things by the step (0x08A27AD8: vblanks since the last frame), but these add a
   fixed amount each frame, made for the PSP's step of 2: gravity of thrown objects, growing,
   shrinking and turning effects. At a step of 1 half of it is added. The original runs first;
   a value it did not change by just that amount (paused, set anew, at its limit) is left alone. */
typedef struct { uint32_t off; int32_t add; uint32_t mask; } PerFrame;
static void half_steps(Ctx *c, void (*orig)(Ctx *), const PerFrame *p, int n) {
    const uint32_t self = R(4);
    const int tick = battle_tick();
    uint32_t old[4];
    if (RD32(BATTLE_STEP) != 1) { orig(c); return; }
    for (int i = 0; i < n; i++) old[i] = RD32(self + p[i].off);
    orig(c);
    for (int i = 0; i < n; i++)
        if (RD32(self + p[i].off) == ((old[i] + (uint32_t)p[i].add) & p[i].mask)) {
            const int32_t half = tick ? p[i].add - p[i].add / 2 : p[i].add / 2;
            WR32(self + p[i].off, (old[i] + (uint32_t)half) & p[i].mask);
        }
}
#define PER_FRAME(f, ...) \
    void f(Ctx *c) { static const PerFrame p[] = { __VA_ARGS__ }; half_steps(c, orig_##f, p, (int)(sizeof p / sizeof *p)); }
#define ALL 0xFFFFFFFFu
PER_FRAME(f_0888C244, { 0x64, 0x800, ALL })                                /* thrown objects: gravity */
PER_FRAME(f_0888ACB4, { 0x64, 0x800, ALL })
PER_FRAME(f_088D60D0, { 0x3C, 0x800, ALL })                                /* flying pieces: gravity */
PER_FRAME(f_088781C8, { 0xAC, 0x30, ALL }, { 0xB0, -0x18, ALL })           /* +AC, +B0: width, height */
PER_FRAME(f_089DCE3C, { 0xAC, 0x30, ALL }, { 0xB0, -0x18, ALL })
PER_FRAME(f_089A2888, { 0xAC, 0x80, ALL }, { 0xB0, 0x80, ALL })
PER_FRAME(f_089AA058, { 0xAC, 0x400, ALL }, { 0xB0, 0x400, ALL })
PER_FRAME(f_089B0840, { 0xAC, 0x800, ALL }, { 0xB0, 0x800, ALL })
PER_FRAME(f_088A7E7C, { 0x178, 0x71, ALL })                                /* turning */
PER_FRAME(f_088C0D0C, { 0x20, 0x20, 0xFFF })
PER_FRAME(f_089DBA6C, { 0x29C, -0x7530, ALL })                             /* rising */
PER_FRAME(f_089D9FA0, { 0x29C, -0x7530, ALL })
PER_FRAME(f_089C6018, { 0x258, -0x2710, ALL })
PER_FRAME(f_089D86EC, { 0x30C, -0x500, ALL }, { 0x1B0, -0x500, ALL })      /* a rush that slows down */

/* a fighter rises while +20 counts down; its height is in another object (+14) */
void f_089DD44C(Ctx *c) {
    const uint32_t self = R(4), who = RD32(self + 0x14), n = RD32(self + 0x20);
    const int half = RD32(BATTLE_STEP) == 1 && mem_valid(who);
    const uint32_t y = half ? RD32(who + 0x44) : 0;
    orig_f_089DD44C(c);
    if (half && RD32(self + 0x20) == n - 2 && RD32(who + 0x44) == y - 0x4E20) {
        WR32(self + 0x20, n - 1);
        WR32(who + 0x44, y - 0x2710);
    }
}

/* speeds that fade by a fixed part every frame (or come from a table, one a frame). At a step of 1
   each speed is used for two frames: the first change is held back, the next let through. Pairs are
   kept for each object, so the first speed lasts a whole PSP frame too. */
static int hold(uint32_t self) {
    static struct { uint32_t self, at; int held; } t[16];
    static int next;
    battle_tick();
    if (RD32(BATTLE_STEP) != 1) return 0;
    for (int i = 0; i < 16; i++)
        if (t[i].self == self) {
            t[i].held = !(t[i].held && t[i].at == g_moves - 1);
            t[i].at = g_moves;
            return t[i].held;
        }
    t[next].self = self; t[next].at = g_moves; t[next].held = 1;
    next = (next + 1) & 15;
    return 1;
}

/* 17 speeds from a table (+17C: the place in it), then (+170 = 2) a quarter faster every frame */
void f_089A252C(Ctx *c) {
    const uint32_t self = R(4), at = RD32(self + 0x17C), v = RD32(self + 0x64);
    const int faster = RD8(self + 0x170) == 2 && RD32(self + 0x174);
    orig_f_089A252C(c);
    if ((int32_t)at >= 0) {
        if (RD32(self + 0x17C) != at && hold(self)) WR32(self + 0x17C, at);
    } else if (faster && RD32(self + 0x64) != v && hold(self)) WR32(self + 0x64, v);
}

/* a slide to an eighth of the speed each frame. Each call moves it twice, but only once in the call
   that starts it (+170: 0 -> 1, 20 units, fades at once): the frame after that gets half the speed. */
void f_089AC3B4(Ctx *c) {
    const uint32_t self = R(4);
    const int start = !RD16(self + 0x170);
    const int32_t v = (int32_t)RD32(self + 0x60);
    orig_f_089AC3B4(c);
    const int32_t now = (int32_t)RD32(self + 0x60);
    if (!now || !RD16(self + 0x170)) return;
    if (start) { if (hold(self)) WR32(self + 0x60, (uint32_t)now << 2); }
    else if (v == 10 << 12 || v == -(10 << 12)) WR32(self + 0x60, (uint32_t)(v >> 2)), hold(self);
    else if (now == v >> 3 && hold(self)) WR32(self + 0x60, (uint32_t)v);
}

/* lunges that lose a quarter of the speed each frame. A new one (12 units, or the old speed turned
   round) also loses its first quarter in the call that starts it. */
static void lunge(Ctx *c, void (*orig)(Ctx *)) {
    const uint32_t self = R(4);
    const int32_t v = (int32_t)RD32(self + 0x60), full = 12 << 12;
    orig(c);
    const int32_t now = (int32_t)RD32(self + 0x60);
    int32_t from;
    if (!now || now == v) return;
    if (now == v - (v >> 2)) from = v;
    else if (now == full - (full >> 2) || now == -full - (-full >> 2)) from = now > 0 ? full : -full;
    else if (now == -v - (-v >> 2)) from = -v;
    else return;
    if (hold(self)) WR32(self + 0x60, (uint32_t)from);
}
void f_089AD65C(Ctx *c) { lunge(c, orig_f_089AD65C); }
void f_089AD010(Ctx *c) { lunge(c, orig_f_089AD010); }

/* a jump back that loses an eighth of the speed each frame (+64 may get gravity in the same call) */
void f_089AF720(Ctx *c) {
    const uint32_t self = R(4);
    const int32_t vx = (int32_t)RD32(self + 0x60), vy = (int32_t)RD32(self + 0x64);
    orig_f_089AF720(c);
    if (vx && vx != vx * 7 / 8 && (int32_t)RD32(self + 0x60) == vx * 7 / 8 && hold(self)) {
        WR32(self + 0x60, (uint32_t)vx);
        WR32(self + 0x64, RD32(self + 0x64) + (uint32_t)(vy - vy * 7 / 8));
    }
}

/* a rise (+1B8 = 1) divided by 4 x step each frame: by 8 on the PSP */
void f_089CA2D0(Ctx *c) {
    const uint32_t self = R(4);
    const int32_t vy = (int32_t)RD32(self + 0x64);
    const int rise = RD32(self + 0x1B8) == 1 && RD32(BATTLE_STEP) == 1;
    orig_f_089CA2D0(c);
    if (rise && vy && (int32_t)RD32(self + 0x64) == vy / 4) WR32(self + 0x64, (uint32_t)(hold(self) ? vy : vy / 8));
}

/* one particle a frame while +20 counts 90 vblanks (+3C = 1): (step + 1) / 2 of them, so none at a
   step of 0. The step is put back and counted here. */
void f_088BC4E8(Ctx *c) {
    const uint32_t self = R(4);
    const int tick = battle_tick();
    const int none = RD32(BATTLE_STEP) == 1 && !tick && RD32(self + 0x3C) == 1 && !RD32(self + 0x1C)
                     && !(RD8(0x08A29103) & 4);
    if (none) WR32(BATTLE_STEP, 0);
    orig_f_088BC4E8(c);
    if (none) { WR32(BATTLE_STEP, 1); WR32(self + 0x20, RD32(self + 0x20) + 1); }
}
#undef ALL

/* ---- the swirl before a battle ---------------------------------------------------------
   f_08924C1C copies the finished frame to 0x04110000 with the CPU and sets its alpha to 0x40;
   the effect then draws every frame from the one before plus the copy, enlarged and turned.
   Here the GE's pictures are in render targets, so the copy is one between those. The picture
   builds up with every frame: at 60 fps the effect would come out twice as strong, so it keeps
   the PSP's 30 (its length goes by the clock). */
void f_08923FA4(Ctx *c) {
    g_swirl = 1;
#if !defined __vita__ || defined SO1_PROF
    { const char *e = getenv("SO1_SWIRL"); if (e) WR32(R(4) + 4, (uint32_t)atoi(e)); }   /* testing: which of the three */
#endif
    orig_f_08923FA4(c);
}

void f_08924C1C(Ctx *c) {
    void gpu_copy_frame(uint32_t dst, uint32_t src, uint32_t alpha);
    TRACE(0x08924C1C);
    const uint32_t dst = RD32(R(4) + 0x14), gp = R(28);
    if (dst) {
        R(4) = 0; f_0897299C(c);             /* until the GE is done */
        gpu_copy_frame(dst, 0x04000000u + RD32(gp + 0xFFFFA4D8u + (RD32(gp + 0xFFFFA4ECu) & 1) * 4), 0x40);
    }
    LEAVE;
}

/* ---- world map camera turn (L/R), frame-rate independent ---------------------------
   f_08964974 runs once per world-map frame. The game tuned it for 30 fps: each frame it
   adds L/R input (scaled by the frame step, 0x08A2B17C = vblanks since the last frame)
   to an impulse, feeds the impulse into a turn speed (+0x4C) that grows, decays and is
   capped per call, and adds the turn speed to the yaw 0x08A2B8E4. Only the input is
   scaled by time, so at 60 fps (recomp/patches.txt) the camera would turn twice as fast.
   This version runs the speed update in 2-vblank ticks, as the 30 fps game did, and
   moves the yaw by speed x step / 2 every frame. At a step of 2 it does exactly what the
   original does; at 60 fps the yaw makes the same moves in two halves. */

/* The right stick turns the camera too, as if L (stick left) or R (right) were held; past a
   third of its travel, as in the Second Evolution patch. Only this camera sees it: fields,
   menus and battles do not. While the game ignores its buttons (0x08A2B12C: events, fades),
   it ignores the stick as well. */
static uint32_t stick_turn(uint32_t b_left, uint32_t b_right) {
    if (RD32(0x08A2B12C)) return 0;
    const int x = read_rstick();
    return x < 85 ? b_left : x > 171 ? b_right : 0;
}

static int32_t turn_ticks_owed;   /* vblanks not yet turned into a speed tick */

static void turn_tick(uint32_t self) {   /* one 30 fps update of the turn speed */
    const uint32_t ctl = RD32(0x08A2774C);
    const int slow = (RD8(RD32(0x08A2B52C) + 1) >> 4) & 1;
    const uint32_t b_left = RD16(ctl + 8), b_right = RD16(ctl + 0xA);
    const int32_t cap = slow ? 0x14000 : 0x19000;
    const int32_t accel = slow ? 0x1000 : 0x2000;
    const int32_t brake = slow ? 0x380 : 0x600;
    const uint32_t btn = RD32(0x08A2B56C) | stick_turn(b_left, b_right), both = b_left | b_right;
    if ((both & btn) != both && (int16_t)RD16(RD32(0x08A2B534) + 0x10) != -1) {
        if (btn & b_left)  WR32(self + 0x40, RD32(self + 0x40) + accel * 2);
        if (btn & b_right) WR32(self + 0x40, RD32(self + 0x40) - accel * 2);
    }
    int neg = 0;
    if ((int32_t)RD32(self + 0x4C) < 0) {   /* work on the magnitude */
        WR32(self + 0x40, -(int32_t)RD32(self + 0x40));
        WR32(self + 0x4C, -(int32_t)RD32(self + 0x4C));
        neg = 1;
    }
    int32_t imp = (int32_t)RD32(self + 0x40), v = (int32_t)RD32(self + 0x4C);
    if (imp != 0) {
        const int si = imp > 0 ? 1 : -1, sv = v > 0 ? 1 : v < 0 ? -1 : 0;
        if (sv != si) v -= brake;            /* turning the other way: brake first */
        if (v < 0) v = 0;
        v += imp;
        WR32(self + 0x40, (uint32_t)(imp / 10));
    } else {
        if (v != 0) v -= 10000;              /* no input: coast to a stop */
        if (v < 0) v = 0;
    }
    if (v > cap) v = cap;
    WR32(self + 0x4C, (uint32_t)(neg ? -v : v));
}

void f_08964974(Ctx *c) {
    const uint32_t ra_in = R(31), self = R(4);
    int32_t step = (int32_t)RD32(0x08A2B17C);
    if (step < 1) step = 1;
    if (step > 8) step = 8;
    turn_ticks_owed += step;
    while (turn_ticks_owed >= 2) { turn_tick(self); turn_ticks_owed -= 2; }

    const int32_t v = (int32_t)RD32(self + 0x4C);
    const uint32_t yaw = RD32(0x08A2B8E4) + (uint32_t)(v * step / 2);
    WR32(0x08A2B8E4, yaw);
    /* the original's tail: place the camera at the new yaw */
    R(4) = RD32(0x08A2B0F8);
    R(5) = self + 0x30;
    R(6) = (uint32_t)((int32_t)yaw >> 12);
    R(7) = (uint32_t)((int32_t)RD32(0x08A2B8E8) >> 12);
    R(8) = 0x1F40; R(9) = 0; R(10) = 0x80; R(11) = 5;
    R(31) = 0x08964BB0; f_088499E4(c);
    R(4) = RD32(0x08A2B0F8);
    R(25) = RD32(RD32(R(4)) + 8);
    R(31) = 0x08964BC8; rt_call(c, R(25));
    R(31) = 0x08964BD0; f_08855490(c);
    R(31) = ra_in;
}

/* ---- field depth map ----------------------------------------------------------------
   f_08861628 copies the field's depth map (one byte a pixel, the PSP's stencil) into the
   alpha bytes of the frame being drawn: rows y0..y1-1 and columns x0..x1-1 of the
   512-pixel-wide 32-bit framebuffer at GE EDRAM + the draw buffer offset, from
   src + stride * (y - sy) - sx + (x - x0). The game does it byte by byte, and every
   VRAM byte takes the slow memory path here (about 130,000 a frame while the field
   scrolls): this version finds each row's memory once. */
void f_08861628(Ctx *c) {
    const uint32_t ra = R(31);
    R(31) = 0x08861658; f_089F1BB0(c);              /* sceGeEdramGetAddr */
    const uint32_t edram = R(2);
    R(31) = 0x08861664; R(4) = 0; f_08974A10(c);   /* the draw buffer's offset */
    R(31) = ra;
    const uint32_t base = (edram + R(2)) & 0x1FFFFFFFu;
    const int32_t x0 = (int32_t)RD32(0x08A29808), y0 = (int32_t)RD32(0x08A2980C);
    const int32_t x1 = (int32_t)RD32(0x08A29810), y1 = (int32_t)RD32(0x08A29814);
    const uint32_t sx = RD32(0x08A29818), sy = RD32(0x08A2981C), sstride = RD32(0x08A29820);
    const uint32_t src = RD32(0x08A29828);
    if (x0 >= x1) return;
    {   /* the whole screen, as the field always does: see gpu_field_alpha */
        int gpu_field_alpha(uint32_t fb, const uint8_t *src, uint32_t sstride);
        const uint32_t s0 = (src - sstride * sy - sx) & 0x1FFFFFFFu, s1 = s0 + sstride * 271 + 479;
        if (x0 == 0 && y0 == 0 && x1 == 480 && y1 == 272 && sstride < 0x10000 && s0 < s1 && s0 - RAM_BASE < RAM_SIZE && s1 - RAM_BASE < RAM_SIZE
            && base - VRAM_BASE < 0x00800000u && gpu_field_alpha(base, (const uint8_t *)MEMP(s0), sstride)) return;
    }
    const uint32_t n = (uint32_t)(x1 - x0);
    for (int32_t y = y0; y < y1; y++) {
        const uint32_t s = src + sstride * (uint32_t)(y - (int32_t)sy) - sx;
        const uint32_t d = base + ((uint32_t)y << 11) + ((uint32_t)x0 << 2) + 3;
        if (n <= 4096 && mem_valid(s) && mem_valid(s + n - 1) && mem_valid(d) && mem_valid(d + (n - 1) * 4)
            && ((d ^ (d + (n - 1) * 4)) & ~0xFFFFu) == 0) {   /* one 64 KB piece: one mark for the row */
            const uint8_t *sp = (const uint8_t *)MEMP(s);
            uint8_t *dp = (uint8_t *)MEMP(d);
            for (uint32_t i = 0; i < n; i++) dp[i * 4] = sp[i];
        } else {
            for (uint32_t i = 0; i < n; i++) WR8(d + i * 4, RD8(s + i));
        }
    }
}

/* ---- vector library -------------------------------------------------------------------
   The game's only VFPU code is a small library of leaf functions (0897AD84..0897B59C),
   called thousands of times a frame by the ground collision and the cameras. Each loads
   its arguments from memory, so nothing depends on the vector registers it leaves
   behind. These are the three-component ones. */
static inline float *vec3(uint32_t a) {
    const uint32_t o = (a & 0x1FFFFFFFu) - RAM_BASE;
    return __builtin_expect(o <= RAM_SIZE - 12, 1) && !(a & 3) ? (float *)(void *)(g_ram + o) : NULL;
}
void f_0897ADD0(Ctx *c) {
    float *d = vec3(R(4)); const float *a = vec3(R(5)), *b = vec3(R(6));
    if (!d || !a || !b) { orig_f_0897ADD0(c); return; }
    const float x = a[0] + b[0], y = a[1] + b[1], z = a[2] + b[2];
    d[0] = x; d[1] = y; d[2] = z; R(2) = R(4);
}
void f_0897AE04(Ctx *c) {
    float *d = vec3(R(4)); const float *a = vec3(R(5)), *b = vec3(R(6));
    if (!d || !a || !b) { orig_f_0897AE04(c); return; }
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    d[0] = x; d[1] = y; d[2] = z; R(2) = R(4);
}
void f_0897AE38(Ctx *c) {
    float *d = vec3(R(4)); const float *a = vec3(R(5)); const float s = c->f[12].f;
    if (!d || !a) { orig_f_0897AE38(c); return; }
    const float x = a[0] * s, y = a[1] * s, z = a[2] * s;
    d[0] = x; d[1] = y; d[2] = z; R(2) = R(4); R(8) = c->f[12].u;
}
void f_0897AE68(Ctx *c) {
    const float *a = vec3(R(4)), *b = vec3(R(5));
    if (!a || !b) { orig_f_0897AE68(c); return; }
    c->f[0].f = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
void f_0897AE98(Ctx *c) {
    float *d = vec3(R(4)); const float *a = vec3(R(5)), *b = vec3(R(6));
    if (!d || !a || !b) { orig_f_0897AE98(c); return; }
    const float x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2], z = a[0] * b[1] - a[1] * b[0];
    d[0] = x; d[1] = y; d[2] = z; R(2) = R(4);
}
void f_0897AECC(Ctx *c) {
    float *d = vec3(R(4)); const float *a = vec3(R(5));
    if (!d || !a) { orig_f_0897AECC(c); return; }
    const float l = a[0] * a[0] + a[1] * a[1] + a[2] * a[2], s = l == 0 ? 0 : 1.0f / sqrtf(l);
    for (int i = 0; i < 3; i++) { const float x = a[i] * s; d[i] = x < -1 ? -1 : x > 1 ? 1 : x; }   /* the original saturates */
    R(2) = R(4);
}
void f_0897AF0C(Ctx *c) {
    const float *a = vec3(R(4));
    if (!a) { orig_f_0897AF0C(c); return; }
    c->f[0].f = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
}

/* ---- memcpy, ground collision boxes -------------------------------------------------- */
void f_08816450(Ctx *c) {
    const uint32_t d = R(4), s = R(5), n = R(6), od = (d & 0x1FFFFFFFu) - RAM_BASE, os = (s & 0x1FFFFFFFu) - RAM_BASE;
    if (n > RAM_SIZE || od > RAM_SIZE - n || os > RAM_SIZE - n || (od > os && od - os < n)) { orig_f_08816450(c); return; }
    memmove(g_ram + od, g_ram + os, n);
    R(2) = d;
}
static void box_xz(const float *p, int n, float *lo, float *hi) {     /* n > 0 points of 3 floats */
    lo[0] = hi[0] = p[0]; lo[1] = hi[1] = p[2];
    for (int i = 1; i < n; i++) {
        const float x = p[3 * i], z = p[3 * i + 2];
        if (hi[0] < x) hi[0] = x; else if (lo[0] > x) lo[0] = x;
        if (hi[1] < z) hi[1] = z; else if (lo[1] > z) lo[1] = z;
    }
}
static uint32_t box_hit(const float *al, const float *ah, const float *bl, const float *bh) {
    return al[0] <= bh[0] && !(ah[0] < bl[0]) && al[1] <= bh[1] && !(ah[1] < bl[1]);
}
void f_089CCB6C(Ctx *c) {
    const int na = (int)R(5), nb = (int)R(7);
    const float *a = vec3(R(4)), *b = vec3(R(6));
    if (na <= 0 || nb <= 0 || na > 64 || nb > 64 || !a || !b || !vec3(R(4) + (uint32_t)na * 12 - 12) || !vec3(R(6) + (uint32_t)nb * 12 - 12)) { orig_f_089CCB6C(c); return; }
    float al[2], ah[2], bl[2], bh[2];
    box_xz(a, na, al, ah); box_xz(b, nb, bl, bh);
    R(2) = box_hit(al, ah, bl, bh);
}
/* (mesh, point, group, polygon): groups are { count, first, ? }, polygons 40 bytes with
   the corner count at 8 (2 to 4 are valid) and vertex numbers from 0x14 */
void f_089CCCC4(Ctx *c) {
    const uint32_t m = R(4), g = R(6), k = R(7);
    if ((int32_t)g < 0 || (int32_t)k < 0 || (int32_t)g >= (int32_t)RD32(m + 0x1C)) { R(2) = 0; return; }
    const uint32_t ge = RD32(m + 8) + g * 12;
    if ((int32_t)k >= (int32_t)RD32(ge)) { R(2) = 0; return; }
    const uint32_t q = RD32(m) + RD32(ge + 4) + k * 40, n = RD32(q + 8), vb = RD32(m + 0x14);
    if (n < 2 || n > 4) { R(2) = 0; return; }
    const float *p = vec3(R(5));
    float v[12];
    for (uint32_t i = 0; i < n; i++) {
        const float *s = vec3(vb + RD32(q + 0x14 + 4 * i) * 12);
        if (!s || !p) { orig_f_089CCCC4(c); return; }
        memcpy(v + 3 * i, s, 12);
    }
    float pl[2] = { p[0], p[2] }, bl[2], bh[2];
    box_xz(v, (int)n, bl, bh);
    R(2) = box_hit(pl, pl, bl, bh);
}

/* sceGuDrawArray. The library has one context each for direct (0), call (1) and send (2)
   lists; the type in use is at 08A25300, the send context at 08A25538 (+4 = the list's
   start, +8 = the next free word). Draws into the send list let the GE start on it (ge.c) */
void orig_f_088088A4(Ctx *c);
void ge_draw_written(uint32_t start, uint32_t cur);
void f_088088A4(Ctx *c) {
    orig_f_088088A4(c);
    if (RD32(0x08A2533C) == 0x08A25538 && RD32(0x08A25300) == 2) ge_draw_written(RD32(0x08A2553C), RD32(0x08A25540));
}

#if defined SO1_WATCH || defined SO1_COLLTEST
/* SO1_HOOKTEST=1: the original next to the replacement, comparing all they wrote */
static int hook_test(void) { static int v = -1; if (v < 0) v = getenv("SO1_HOOKTEST") != NULL; return v; }
#endif
/* ---- ground collision: lines of sight and points against the map's polygons ------------- */
/* A mesh: +00 polygons, +08 groups {count, offset, -}, +0C grid {w, h, cells, size, -, x, -, z},
   +10 cells {count, offset of the list}, +14 vertices, +1C number of groups. A polygon is 40
   bytes: +08 corners (2 to 4), +0C highest y, +10 lowest y, +14 vertex numbers. */
static inline const uint32_t *words(uint32_t a, uint32_t n) {
    const uint32_t o = (a & 0x1FFFFFFFu) - RAM_BASE;
    return __builtin_expect(o <= RAM_SIZE - 4 * n, 1) && !(a & 3) ? (const uint32_t *)(const void *)(g_ram + o) : NULL;
}
typedef struct { const uint32_t *poly; const float *v[4]; int tris; } CollPoly;
/* 1 found, 0 there is no such polygon, -1 outside memory */
static inline int coll_poly(const uint32_t *mesh, int g, int p, CollPoly *o) {
    if (g < 0 || g >= (int)mesh[7] || p < 0) return 0;
    const uint32_t *gr = words(mesh[2] + (uint32_t)g * 12, 2);
    if (!gr) return -1;
    if (p >= (int)gr[0]) return 0;
    const uint32_t *q = words(mesh[0] + gr[1] + (uint32_t)p * 40, 10);
    if (!q) return -1;
    const int n = (int)q[2];
    if (n < 2 || n > 4) return 0;
    o->poly = q; o->tris = n - 2;
    return 1;
}
static inline int coll_verts(const uint32_t *mesh, CollPoly *o) {
    for (int i = 0; i < (o->tris == 1 ? 3 : 4); i++) if (!(o->v[i] = vec3(mesh[5] + o->poly[5 + i] * 12))) return 0;
    return 1;
}
static inline int edge_in(const float *a, const float *b, const float *o, const float *d) {
    const float px = a[0] - o[0], py = a[1] - o[1], pz = a[2] - o[2], qx = b[0] - o[0], qy = b[1] - o[1], qz = b[2] - o[2];
    const float x = py * qz - pz * qy, y = pz * qx - px * qz, z = px * qy - py * qx;
    return x * d[0] + y * d[1] + z * d[2] < 0;
}
static inline void norm3(float *v) {                                  /* as f_0897AECC */
    const float l = v[0] * v[0] + v[1] * v[1] + v[2] * v[2], s = l == 0 ? 0 : 1.0f / sqrtf(l);
    for (int i = 0; i < 3; i++) { const float x = v[i] * s; v[i] = x < -1 ? -1 : x > 1 ? 1 : x; }
}
/* Does the line from o to e, of direction d, go through the triangle? (089D0700, 089CB790)
   The original finds the point on the plane first; the tests are independent of each other,
   so the cheap ones that fail most often come first here. */
static int tri_hit(const float *t0, const float *t1, const float *t2, const float *o, const float *e, const float *d) {
    if (!(t0[1] > e[1]) && !(t1[1] > e[1]) && !(t2[1] > e[1])) return 0;
    if (!edge_in(t0, t1, o, d) || !edge_in(t1, t2, o, d) || !edge_in(t2, t0, o, d)) return 0;
    const float ax = t1[0] - t0[0], ay = t1[1] - t0[1], az = t1[2] - t0[2], bx = t2[0] - t0[0], by = t2[1] - t0[1], bz = t2[2] - t0[2];
    float n[3] = { ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx };
    norm3(n);
    const float d0 = (o[0] - t0[0]) * n[0] + (o[1] - t0[1]) * n[1] + (o[2] - t0[2]) * n[2];
    const float dn = d[0] * n[0] + d[1] * n[1] + d[2] * n[2];
    if (dn < 0.01f && dn > -0.01f) return 0;
    const float t = -d0 / dn, hx = o[0] + t * d[0], hz = o[2] + t * d[2];
    const float cx = e[0] - o[0], cz = e[2] - o[2], ux = hx - o[0], uz = hz - o[2];
    return !(cx * cx + cz * cz <= ux * ux + uz * uz);
}
void orig_f_089CE724(Ctx *c);
/* Is something of the map between two points? Walks the grid cells under the line. */
static int sight_test(Ctx *c, uint32_t ctx, uint32_t from, uint32_t to) {
    const uint32_t sp = R(29), s = sp - 0x80;
    const uint32_t *mesh = words(ctx, 0x84 / 4);
    const float *pf = vec3(from), *pt = vec3(to);
    if (!mesh || !pf || !pt || !words(ctx + 0x98, 2) || !words(s, 32)) return -1;
    WR16(ctx + 0x98, 0); WR32(ctx + 0x9C, 0);
    /* both points into the map's coordinates, by the object's own function */
    const uint32_t fn = RD32(RD32(ctx + 0x28) + 0x10);
    for (int i = 0; i < 3; i++) WR32(s + 0x34 + 4 * i, RD32(from + 4 * i));
    R(29) = s; R(4) = ctx; R(5) = s + 0x74; R(6) = s + 0x34; R(31) = 0x089D0BA8; rt_call(c, fn);
    for (int i = 0; i < 3; i++) WR32(s + 0x28 + 4 * i, RD32(to + 4 * i));
    R(29) = s; R(4) = ctx; R(5) = s + 0x68; R(6) = s + 0x28; R(31) = 0x089D0BD8; rt_call(c, RD32(RD32(ctx + 0x28) + 0x10));
    R(29) = sp;
    const float *le = vec3(s + 0x74), *lo = vec3(s + 0x68);
    const float e[3] = { le[0], le[1] + 1.0f, le[2] }, o[3] = { lo[0], lo[1], lo[2] };
    float d[3] = { e[0] - o[0], e[1] - o[1], e[2] - o[2] };
    norm3(d);
    const float dx = (e[0] - o[0]) / 19.0f, dz = (e[2] - o[2]) / 19.0f;
    int was = -1;
    for (int i = 0; i < 20; i++) {
        PREEMPT_CHECK();
        const uint32_t *gr = words(mesh[3], 8);
        if (!gr) return -1;
        const float *gf = (const float *)(const void *)gr;
        const float x = i == 0 ? o[0] : i == 19 ? e[0] : o[0] + (float)i * dx, z = i == 0 ? o[2] : i == 19 ? e[2] : o[2] + (float)i * dz;
        const int cx = F2I_TRUNC((x - gf[5]) / gf[3]), cz = F2I_TRUNC((z - gf[7]) / gf[3]), w = (int)gr[0];
        const int cell = cx < 0 || w < cx || cz < 0 || (int)gr[1] < cz ? -1 : (int)((uint32_t)cz * (uint32_t)w + (uint32_t)cx);
        if (i && cell == was) continue;
        was = cell;
        if (cell < 0 || cell >= (int)gr[2]) continue;
        const uint32_t *ce = words(mesh[4] + (uint32_t)cell * 8, 2);
        if (!ce) return -1;
        const uint32_t la = mesh[0] + ce[1]; const int n = (int)ce[0], na = (int)mesh[0x7C / 4];
        if (!la || n <= 0) continue;
        if (n > 0x10000 || na > 0x10000) return -1;
        const uint32_t *l = words(la, (uint32_t)n * 2), *act = na > 0 ? words(mesh[0x80 / 4], (uint32_t)na * 2) : NULL;
        if (!l || (na > 0 && !act)) return -1;
        for (int k = 0; k < n; k++, l += 2) {
            int j = 0;
            while (j < na && act[2 * j] != l[0]) j++;
            if (j == na) continue;                                    /* a group that is switched off */
            CollPoly q; const int r = coll_poly(mesh, (int)l[0], (int)l[1], &q);
            if (r < 0) return -1;
            if (!r || !q.tris) continue;
            if (!coll_verts(mesh, &q)) return -1;
            if (tri_hit(q.v[0], q.v[1], q.v[2], o, e, d) || (q.tris > 1 && tri_hit(q.v[2], q.v[3], q.v[0], o, e, d))) return 1;
        }
    }
    return 0;
}
static void sight_native(Ctx *c) {
    const uint32_t r4 = R(4), r5 = R(5), r6 = R(6), r29 = R(29);
    TRACE(0x089CE724);
    const int r = sight_test(c, r4 + 0xA8, r5, r6);
    R(29) = r29;
    if (r < 0) { R(4) = r4; R(5) = r5; R(6) = r6; orig_f_089CE724(c); LEAVE; }
    R(2) = (uint32_t)r;
    LEAVE;
}
/* the sign of the y part of cross(e, v) after normalizing (which may round it to 0) */
static inline int side_y(const float *a, const float *b, const float *p) {
    const float ex = b[0] - a[0], ey = b[1] - a[1], ez = b[2] - a[2], px = p[0] - a[0], py = p[1] - a[1], pz = p[2] - a[2];
    const float x = ey * pz - ez * py, y = ez * px - ex * pz, z = ex * py - ey * px;
    const float l = x * x + y * y + z * z;
    if (__builtin_expect(fabsf(y) > 1e-8f && l < 1e30f, 1)) return y > 0 ? 1 : -1;
    float n[3] = { x, y, z }; norm3(n);
    return n[1] > 0 ? 1 : n[1] < 0 ? -1 : n[1] == 0 ? 0 : 2;
}
static inline int same_side(const float *a, const float *b, const float *third, const float *p) {
    const int s = side_y(a, b, p);
    if (s == 2) return 0;
    const int t = side_y(a, b, third);
    return (s <= 0 && t == -1) || (s >= 0 && t == 1);
}
/* is the point above or below the triangle? (089CC88C) */
static int tri_under(const float *t0, const float *t1, const float *t2, const float *p) {
    return same_side(t0, t1, t2, p) && same_side(t1, t2, t0, p) && same_side(t2, t0, t1, p);
}
void orig_f_089CCE64(Ctx *c);
static void under_native(Ctx *c) {
    const uint32_t *mesh = words(R(4), 8); const float *p = vec3(R(5));
    const int g = (int)R(6), k = (int)R(7), box = R(8) != 0, high = R(9) != 0; const float up = c->f[12].f;
    CollPoly q; int r;
    if (!mesh || !p || (r = coll_poly(mesh, g, k, &q)) < 0 || (r && !coll_verts(mesh, &q))) { orig_f_089CCE64(c); return; }
    TRACE(0x089CCE64);
    if (r && box) { f_089CCCC4(c); r = R(2) != 0; }
    if (r && high) {
        const float y = p[1] + up; const float *f = (const float *)(const void *)q.poly;
        if (f[3] < y || f[4] > y) r = 0;
    }
    if (r) r = q.tris > 0 && (tri_under(q.v[0], q.v[1], q.v[2], p) || (q.tris > 1 && tri_under(q.v[2], q.v[3], q.v[0], p)));
    R(2) = (uint32_t)r;
    LEAVE;
}
#if defined SO1_WATCH || defined SO1_COLLTEST
/* SO1_HOOKTEST=1: each call, and the same one with its points moved about, both ways */
static float coll_rnd(float r) { static uint32_t s = 12345; s = s * 1664525u + 1013904223u; return ((float)(s >> 8) / 8388608.0f - 1.0f) * r; }
static void sight_compare(Ctx *c) {
    static unsigned n, hits, bad; static uint64_t to, tn;
    static const float far[] = { 0, 1, 10, 60, 300, 1500 };
    const uint32_t r4 = R(4), r5 = R(5), r6 = R(6), sp = R(29), a = sp - 0x1000, b = a + 16;
    for (int i = 0; i < 120; i++) {
        for (int k = 0; k < 3; k++) { WRF(a + 4 * k, RDF(r5 + 4 * k) + coll_rnd(k == 1 ? far[i % 6] * (float)(i % 4) : far[i % 6])); WRF(b + 4 * k, RDF(r6 + 4 * k) + coll_rnd(k == 1 ? far[i % 6] * (float)(i % 4) : far[i % 6])); }
        R(4) = r4; R(5) = a; R(6) = b; uint64_t q0 = host_time_us(); orig_f_089CE724(c); to += host_time_us() - q0; const uint32_t want = R(2), w29 = R(29);
        R(29) = sp; R(4) = r4; R(5) = a; R(6) = b; q0 = host_time_us(); sight_native(c); tn += host_time_us() - q0;
        n++; hits += want;
        if ((R(2) != want || R(29) != w29) && bad++ < 20) LOG("HOOKTEST: sight %g %g %g to %g %g %g is %u, not %u\n", RDF(a), RDF(a + 4), RDF(a + 8), RDF(b), RDF(b + 4), RDF(b + 8), R(2), want);
        if (!(n % 1200)) LOG("HOOKTEST: %u sights, %u blocked, %u differ, %llu and %llu us\n", n, hits, bad, (unsigned long long)to, (unsigned long long)tn);
    }
    R(4) = r4; R(5) = r5; R(6) = r6; sight_native(c);
}
static void under_compare(Ctx *c) {
    static unsigned n, hits, bad;
    static const float far[] = { 0, 0, 1, 10, 60, 300 };
    const uint32_t r[6] = { R(4), R(5), R(6), R(7), R(8), R(9) }, sp = R(29), a = sp - 0x1000; const float f = c->f[12].f;
    for (int i = 0; i < 6; i++) {
        for (int k = 0; k < 3; k++) WRF(a + 4 * k, RDF(r[1] + 4 * k) + coll_rnd(far[i]));
        uint32_t want = 0;
        for (int w = 0; w < 2; w++) {
            for (int k = 0; k < 6; k++) R(4 + k) = r[k];
            R(5) = a; if (i & 1) { R(8) = i == 5; R(9) = i == 3; }
            R(29) = sp; c->f[12].f = f;
            if (w) under_native(c); else { orig_f_089CCE64(c); want = R(2); }
        }
        n++; hits += want;
        if (R(2) != want && bad++ < 20) LOG("HOOKTEST: point %g %g %g on %u %u is %u, not %u\n", RDF(a), RDF(a + 4), RDF(a + 8), r[2], r[3], R(2), want);
        if (!(n % 60000)) LOG("HOOKTEST: %u points, %u on the polygon, %u differ\n", n, hits, bad);
    }
    for (int k = 0; k < 6; k++) R(4 + k) = r[k];
    c->f[12].f = f; under_native(c);
}
#endif
void f_089CE724(Ctx *c) {
#if defined SO1_WATCH || defined SO1_COLLTEST
    if (hook_test()) { sight_compare(c); return; }
#endif
    sight_native(c);
}
void f_089CCE64(Ctx *c) {
#if defined SO1_WATCH || defined SO1_COLLTEST
    if (hook_test()) { under_compare(c); return; }
#endif
    under_native(c);
}

/* ---- scene graph: the two functions battles spend most of their time in ---------- */
/* matrix product: row i of d = a's rows weighted by row i of b. Each row of b is read
   before that row of d is written, so d may be b; d = a is done from a copy */
void orig_f_0898AA48(Ctx *c);
void f_0898AA48(Ctx *c) {
    const uint32_t od = (R(4) & 0x1FFFFFFFu) - RAM_BASE, oa = (R(5) & 0x1FFFFFFFu) - RAM_BASE, ob = (R(6) & 0x1FFFFFFFu) - RAM_BASE;
    if (od > RAM_SIZE - 64 || oa > RAM_SIZE - 64 || ob > RAM_SIZE - 64 || ((od | oa | ob) & 3)) { orig_f_0898AA48(c); return; }
    float *d = (float *)(void *)(g_ram + od); const float *b = (const float *)(const void *)(g_ram + ob);
    float a[16];
    memcpy(a, g_ram + oa, 64);
    if ((od != oa && od < oa + 64 && oa < od + 64) || (od != ob && od < ob + 64 && ob < od + 64)) { orig_f_0898AA48(c); return; }   /* partly overlapping */
#ifdef __ARM_NEON
    const float32x4_t a0 = vld1q_f32(a), a1 = vld1q_f32(a + 4), a2 = vld1q_f32(a + 8), a3 = vld1q_f32(a + 12);
    for (int i = 0; i < 4; i++, d += 4, b += 4) {
        const float32x4_t r = vld1q_f32(b);
        float32x4_t t = vaddq_f32(vmulq_lane_f32(a0, vget_low_f32(r), 0), vmulq_lane_f32(a1, vget_low_f32(r), 1));
        t = vaddq_f32(vmulq_lane_f32(a2, vget_high_f32(r), 0), t);
        vst1q_f32(d, vaddq_f32(vmulq_lane_f32(a3, vget_high_f32(r), 1), t));
    }
#else
    for (int i = 0; i < 4; i++, d += 4, b += 4) {
        const float x = b[0], y = b[1], z = b[2], w = b[3];
        for (int k = 0; k < 4; k++) { float t = a[k] * x + a[4 + k] * y; t = a[8 + k] * z + t; d[k] = a[12 + k] * w + t; }
    }
#endif
    R(2) = R(4);
}
/* draws one mesh: writes the vertex type, index and vertex addresses and then the same
   PRIM n times into the list at *(09137028); *(0913702C) = its end (0: full) */
void f_08988A80(Ctx *c);
void orig_f_08986788(Ctx *c);
/* after f_08988A80: 0 = the original must do it */
static int mesh_write(uint32_t mesh, uint32_t cmd, uint32_t n) {
    const uint32_t p0 = RD32(0x09137028), o = (p0 & 0x1FFFFFFFu) - RAM_BASE;
    if (n > 0x10000 || (p0 & 3) || o > RAM_SIZE - 4 * (0x10000 + 8)) return 0;
    const uint32_t flags = RD32(cmd + 4), count = RD32(cmd + 8), end = RD32(0x0913702C);
    uint32_t vt = RD32(mesh), idx = cmd + 16, vtx = mesh + 16;
    if (flags & 0x100) {
        const uint32_t a = (uint32_t)((int32_t)vt >> 24), b = (vt >> 18) & 7;
        vtx += (a + b * a) * RD16(idx);
        vt &= 0xFFFFEFFF; idx = 0;
    }
    /* the mesh writer works behind the send list's end (which is moved there when the scene
       is complete), so this is also how far that list has been written */
    if (end && RD32(0x08A2533C) == 0x08A25538 && RD32(0x08A25300) == 2 && p0 >= RD32(0x08A25540)) ge_draw_written(RD32(0x08A2553C), p0);
    if (end < p0 + (n + 5) * 4) { WR32(0x0913702C, 0); return 1; }
    uint32_t *p = (uint32_t *)(void *)(g_ram + o);
    *p++ = 0x12000000u | (vt & 0xFFFFFF);
    *p++ = 0x10000000u | ((idx >> 24) & 15) << 16;
    *p++ = 0x02000000u | (idx & 0xFFFFFF);
    *p++ = 0x10000000u | ((vtx >> 24) & 15) << 16;
    *p++ = 0x01000000u | (vtx & 0xFFFFFF);
    const uint32_t prim = 0x04000000u | (flags & 15) << 16 | count;
    for (uint32_t i = 0; i < n; i++) *p++ = prim;
    WR32(0x09137028, p0 + (n + 5) * 4);
    return 1;
}
void f_08986788(Ctx *c) {
    const uint32_t mesh = R(4), cmd = R(5), sp = R(29), ra_in = R(31), n = RD32(cmd + 12);
    const uint32_t ptr = RD32(0x09137028), o = (ptr & 0x1FFFFFFFu) - RAM_BASE;
    if (n > 0x10000 || (ptr & 3) || o > RAM_SIZE - 4 * (0x10000 + 8)) { orig_f_08986788(c); return; }
    R(29) = sp - 16; R(4) = R(5) = R(6) = 0; R(31) = 0x089867B0;
    f_08988A80(c);
    R(29) = sp; R(31) = ra_in;
    if (!mesh_write(mesh, cmd, n)) { R(4) = mesh; R(5) = cmd; orig_f_08986788(c); }
}
/* draws the meshes of one scene node: walks a list of { type, header size, size } records,
   looks each one's vertices up by number and calls the writer for its type. Battles and
   the world map have thousands of records a frame, nearly all of type 66 */
void f_08986194(Ctx *c); void f_08986274(Ctx *c); void f_08986A10(Ctx *c); void f_08986D98(Ctx *c); void f_08986BD0(Ctx *c);
void f_0898F278(Ctx *c) {
    const uint32_t node = R(4), tab = R(5), sp = R(29);
    TRACE(0x0898F278);
    const uint32_t box = RD32(node + 0x1C), list = RD32(node);
    uint32_t patch = 0;
    R(29) = sp - 32;
    if (box) {
        R(4) = box + 4; R(5) = RD32(box); R(31) = 0x0898F2B8;
        f_08986194(c);
        patch = R(2);
    }
    const uint32_t end = list + RD32(list + 4);
    uint32_t p = RD16(list) & 0x8000 ? end : list + RD32(list + 8), size;
    uint32_t last = 0xFFFFFFFFu, mesh = 0;
    for (; p < end; p += size) {
        PREEMPT_CHECK();
        const uint32_t hw = RD16(p), type = hw & 0x7FFF;
        size = RD32(p + 4);
        if (type < 0x66 || type > 0x6A) continue;
        const uint32_t cmd = p + (hw & 0x8000 ? 8 : RD16(p + 2)), id = RD32(cmd);
        __builtin_prefetch(MEMP(p + size + 64));
        if (id != last) {
            uint32_t e = 0;
            if (tab && (int32_t)(id & 0xFFF) < (int32_t)RD32(tab + 0x2C)) e = RD32(RD32(tab + 0x24) + (id & 0xFFF) * 4);
            if (!e) continue;
            mesh = e + (RD16(e) & 0x8000 ? 8 : RD16(e + 2));
            last = id;
        }
        if (type == 0x66 && !(RD32(0x09137034) & 0x200) && mesh_write(mesh, cmd, RD32(cmd + 12))) continue;
        R(4) = mesh; R(5) = cmd; R(29) = sp - 32;
        switch (type) {
        case 0x66: R(31) = 0x0898F3E0; f_08986788(c); break;
        case 0x68: R(31) = 0x0898F3F0; f_08986A10(c); break;
        case 0x69: R(31) = 0x0898F400; f_08986D98(c); break;
        case 0x6A: R(31) = 0x0898F410; f_08986BD0(c); break;
        }
    }
    R(3) = 0;
    if (patch) { R(4) = patch; R(31) = 0x0898F434; f_08986274(c); }
    R(29) = sp;
    LEAVE;
}

/* ---- map streaming --------------------------------------------------------------------
   The world map unpacks its tiles while the player walks, in bursts of several
   milliseconds. These are the game's memset, its two LZ unpackers and its file lookup. */
static int ram_off(uint32_t a, uint32_t n, uint32_t *o) {
    *o = (a & 0x1FFFFFFFu) - RAM_BASE;
    return n <= RAM_SIZE && *o <= RAM_SIZE - n;
}
void orig_f_08816830(Ctx *c);
void f_08816830(Ctx *c) {
    uint32_t o;
    if (!ram_off(R(4), R(6), &o)) { orig_f_08816830(c); return; }
    memset(g_ram + o, (int)(R(5) & 0xFF), R(6));
    R(2) = R(4);
}
/* copies n (3..18) bytes from off bytes back, exactly n (the source may follow closely
   when unpacking in place), as a byte loop would */
static inline void lz_copy(uint8_t *d, uint32_t off, uint32_t n) {
    const uint8_t *s = d - off;
    if (off >= 8) {
        uint64_t a, b;
        if (n >= 8) {
            memcpy(&a, s, 8); memcpy(d, &a, 8);
            if (n > 16) { memcpy(&a, s + 8, 8); memcpy(d + 8, &a, 8); }
            /* the last 8 bytes: they may start inside what was just written, which is right */
            if (off >= 16 || n <= off) { memcpy(&b, s + n - 8, 8); memcpy(d + n - 8, &b, 8); return; }
            for (uint32_t i = n > 16 ? 16 : 8; i < n; i++) d[i] = s[i];
            return;
        }
        if (n >= 4) {
            uint32_t x, y;
            memcpy(&x, s, 4); memcpy(&y, s + n - 4, 4); memcpy(d, &x, 4); memcpy(d + n - 4, &y, 4);
            return;
        }
    }
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}
#define LZ_ROOM (8 * 274)      /* the most one flag byte can write */
/* runs: 08997A04, which stops after `size` bytes and codes byte runs with length 18;
   otherwise 089976B4, which stops at offset 0. Returns 0 if it left guest memory. */
static int lz_unpack(Ctx *c, uint32_t src, uint32_t dst, uint32_t size, int runs) {
    uint32_t os, od;
    if (!ram_off(src, 32, &os) || !ram_off(dst, runs ? size : 0, &od)) return 0;
    const uint8_t *s = g_ram + os, *const slim = g_ram + RAM_SIZE - 32;
    uint8_t *d = g_ram + od, *const dlim = g_ram + RAM_SIZE - LZ_ROOM, *const end = runs ? d + size : NULL;
    uint32_t groups = 0;
    while (!runs || d < end) {
        if (s > slim || d > dlim) return 0;
        if (!(++groups & 127)) PREEMPT_CHECK();          /* sound and loading go on meanwhile */
        uint32_t f = *s++;
        for (int k = 0; k < 8; k++, f >>= 1) {
            if (runs && d >= end) break;
            if (f & 1) { *d++ = *s++; continue; }
            const uint32_t b0 = s[0], b1 = s[1], off = b0 | (b1 & 15) << 8, n = (b1 >> 4) + 3;
            if (!runs && !off) return 1;
            if (runs && n == 18) {                         /* a run of one byte */
                uint32_t v, m;
                if (off < 256) { v = s[2]; m = off + 19; s += 3; }
                else { v = off & 0xFF; m = (off >> 8) + 3; s += 2; }
                memset(d, (int)v, m); d += m;
                continue;
            }
            if (off > (uint32_t)(d - g_ram)) return 0;
            s += 2;
            lz_copy(d, off, n); d += n;
        }
    }
    return 1;
}
#ifdef SO1_WATCH
static void lz_test(Ctx *c, void (*orig)(Ctx *), int runs) {
    static uint8_t *was, *want; static unsigned n, bad;
    enum { WIN = 2 << 20 };
    if (!was) { was = malloc(WIN); want = malloc(WIN); }
    uint32_t o;
    if (!ram_off(R(6), 0, &o)) return;
    const uint32_t len = RAM_SIZE - o < WIN ? RAM_SIZE - o : WIN, src = R(5), dst = R(6), size = R(7);
    memcpy(was, g_ram + o, len);
    orig(c);
    memcpy(want, g_ram + o, len); memcpy(g_ram + o, was, len);
    const int ok = lz_unpack(c, src, dst, size, runs);
    /* the original saves registers on the stack, which may lie within the window */
    const uint32_t sp = R(29) & 0x0FFFFFFF;
    uint32_t lo = len, hi = 0;
    for (uint32_t i = 0; i < len; i++) if (want[i] != g_ram[o + i]) {
        const uint32_t at = (dst & 0x0FFFFFFF) + i;
        if (at < sp && at >= sp - 256) continue;
        if (lo == len) lo = i;
        hi = i;
    }
    if (!ok || lo < len) { if (bad++ < 20) LOG("HOOKTEST: unpack %d of %08X to %08X size %X differs from +%X to +%X, sp %08X (%d)\n", runs, src, dst, size, lo, hi, sp, ok); }
    memcpy(g_ram + o, want, len);
    if (!(++n & 63)) LOG("HOOKTEST: %u unpacked, %u differ\n", n, bad);
}
#endif
static void lz_bad(const char *f, uint32_t s, uint32_t d) { LOG("%s: %08X to %08X leaves memory\n", f, s, d); }
void orig_f_08997A04(Ctx *c);
void f_08997A04(Ctx *c) {
#ifdef SO1_WATCH
    if (hook_test()) { lz_test(c, orig_f_08997A04, 1); return; }
#endif
    const uint32_t dst = R(6), size = R(7); uint32_t o;
    if (!lz_unpack(c, R(5), dst, size, 1)) lz_bad("unpack", R(5), dst);
    else if (size == 1024 + 65536 && ram_off(dst, size, &o)) { void portrait_soon(const uint8_t *d); portrait_soon(g_ram + o); }
    R(2) = 1;
}
void orig_f_089976B4(Ctx *c);
void f_089976B4(Ctx *c) {
#ifdef SO1_WATCH
    if (hook_test()) { lz_test(c, orig_f_089976B4, 0); return; }
#endif
    const uint32_t dst = R(6); uint32_t o;
    if (!lz_unpack(c, R(5), dst, 0, 0)) lz_bad("unpack2", R(5), dst);
    else if (ram_off(dst, 0, &o)) { void portrait_item(const uint8_t *d, uint32_t n); portrait_item(g_ram + o, RAM_SIZE - o); }
    R(2) = 1;
}
/* which file of the archive a sector belongs to: walks the table of file starts (empty
   files repeat the next one's start) until one lies beyond it */
void orig_f_0885F624(Ctx *c);
void f_0885F624(Ctx *c) {
    uint32_t o; const uint32_t tab = RD32(0x08A0504C), arg = R(4);
    if (!ram_off(tab, 14317 * 4, &o) || (tab & 3)) { orig_f_0885F624(c); return; }
    const int32_t *t = (const int32_t *)(const void *)(g_ram + o);
    int32_t cur = t[0]; const int32_t want = (int32_t)((uint32_t)cur + (arg << 11));
    uint32_t at = 0;
    for (uint32_t i = 1; i <= 14316; i++) {
        if (cur < t[i]) {
            if (want < t[i]) break;
            at = i; cur = t[i];
        }
    }
#ifdef SO1_WATCH
    if (hook_test()) {
        static unsigned n, bad;
        orig_f_0885F624(c);
        if (R(2) != at && bad++ < 20) LOG("HOOKTEST: file of sector %u is %u, not %u\n", arg, R(2), at);
        if (!(++n & 63)) LOG("HOOKTEST: %u looked up, %u differ\n", n, bad);
    }
#endif
    R(2) = at;
}

/* ---- the main loop's wait for the next vblank ------------------------------------------
   f_0886034C clears the "vblank" event and waits for the next one, so a frame that takes
   17 ms instead of 16 is shown for two vblanks and the loop stumbles. With interval 0
   (one wait per frame; the frame limiter calls it, returning to 089669E4) a frame that is
   late goes on at once instead: the following one starts earlier by as much and is on
   time again. The flips go through a queue that shows one a vblank, so the picture keeps
   an even pace as long as frames take less than a vblank on average, and the limiter
   still reports one vblank for each. Only while the display has nothing in hand but the
   frame just finished: with more it can spare the wait, and running further ahead would
   only fill the queue and add lag. Longer intervals count their waits: unchanged. */
void orig_f_0886034C(Ctx *c);
#ifdef SO1_PROF
static uint64_t g_slow_t0;
#endif
static int never(void *p) { (void)p; return 0; }
void f_0886034C(Ctx *c) {
    static uint32_t last_v; static int run;
    const uint32_t ra = R(31);
    int grace = 1;
#ifdef SO1_PROF
    {   /* test runs: SO1_SLOW=us makes every frame take that long, SO1_NOGRACE=1 turns this off */
        static int init, slow, off;
        if (!init) { const char *e = getenv("SO1_SLOW"); init = 1; slow = e ? atoi(e) : 0; off = getenv("SO1_NOGRACE") != NULL; }
        if (slow) { const uint64_t t = g_slow_t0 + (uint64_t)slow; while (host_time_us() < t) PREEMPT_CHECK(); }
        g_slow_t0 = host_time_us(); grace = !off;
    }
#endif
    if (ra == 0x089669E4) rt_preempt(c);     /* take in a vblank that came while the game was computing */
    const uint32_t v = kernel_vcount(), late = v - last_v;
    if (ra == 0x089669E4 && grace) {
        extern uint32_t g_pace_late; int gpu_backlog(void);
#ifdef SO1_PROF
        {   static uint32_t n, h[6], b[6]; const int bl = gpu_backlog(); int rb_display_backlog(void);
            h[late > 5 ? 5 : late]++; b[bl < 0 ? 0 : bl > 5 ? 5 : bl]++;
            if (!(++n & 255)) { LOG("  wait: vblanks since the last %u/%u/%u/%u/%u/%u+, backlog %u/%u/%u/%u/%u/%u+, display %d\n", h[0], h[1], h[2], h[3], h[4], h[5], b[0], b[1], b[2], b[3], b[4], b[5], rb_display_backlog()); memset(h, 0, sizeof h); memset(b, 0, sizeof b); } }
#endif
        if (late && late < 4 && gpu_backlog() < 2) {
            g_pace_late++; last_v = v;
            /* a short rest now and then: threads below the main one need their turn */
            if (++run >= 4) { run = 0; kernel_wait(c, never, NULL, 500, 0); R(31) = ra; }
            R(2) = 0; return;
        }
        run = 0;
    }
    orig_f_0886034C(c);
    last_v = kernel_vcount();
#ifdef SO1_PROF
    g_slow_t0 = host_time_us();
#endif
}
