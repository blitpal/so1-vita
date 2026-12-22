/* sceAtrac3plus (decoded with the FFmpeg-derived at3_standalone decoder) and sceMpeg
   (the movies). sceAudio and SAS live in audio.c. */
#include "runtime.h"
#include <stdlib.h>
#include <string.h>


/* ---- sceMpeg state ---------------------------------------------------------------- */
enum { RB_PACKETS = 0, RB_READ = 4, RB_WRITTEN = 8, RB_AVAIL = 12, RB_PKTSIZE = 16, RB_DATA = 20,
       RB_CB = 24, RB_CBARG = 28, RB_UPPER = 32, RB_SEMA = 36, RB_MPEG = 40 };

static uint32_t be32(uint32_t a) {
    return (uint32_t)RD8(a) << 24 | (uint32_t)RD8(a + 1) << 16 | (uint32_t)RD8(a + 2) << 8 | RD8(a + 3);
}

/* run a guest function (callback) from inside a system call; all registers survive */
static uint32_t call_guest(Ctx *c, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2) {
    Ctx save = *c;
    c->r[4] = a0; c->r[5] = a1; c->r[6] = a2;
    c->r[29] -= 0x40;
    c->r[31] = 0x08800000;   /* never returned to: generated code returns through C */
    rt_call(c, fn);
    uint32_t v = c->r[2];
    *c = save;
    return v;
}

/* ---- movies ------------------------------------------------------------------------
   The game's own player does the buffering, the timing of sound and picture and the
   drawing; sceMpeg takes the streams apart and decodes them. The PMF files are MPEG
   program streams in 2048-byte packs: H.264 without reordered pictures (stream E0, one
   picture every 3003/90000 s) and ATRAC3plus (private stream 1, frames with an 8-byte
   header). What the game reads into its ring buffer is split up right away; a pack
   counts as free once every frame that starts in or before it has been handed out, so
   the ring fills and drains as it does on the PSP.
   X ends any movie: the rest of the stream is taken as read, and the player finishes
   the way it does at the end of the file. */
void *at3dec_open(int plus, int channels, int block_align, const uint8_t *extra, int extra_size);
void at3dec_close(void *h);
void at3dec_flush(void *h);
int at3dec_decode(void *h, const uint8_t *buf, int size, int16_t *out);
typedef struct { void *dec; const uint8_t *src; int size; int16_t *pcm; int n; } AtJob;
static void at_job(void *p) { AtJob *j = (AtJob *)p; j->n = at3dec_decode(j->dec, j->src, j->size, j->pcm); }

typedef struct { uint32_t end, pack; } EsMark;         /* bytes before .end came from pack .pack */
#define ES_MARKS 4096                                   /* more than the ring has packs */
typedef struct {
    uint8_t *b; uint32_t cap, rd, wr, scan;             /* bytes [rd, wr) are waiting */
    uint32_t base;                                      /* stream offset of b[0] */
    EsMark m[ES_MARKS]; uint32_t mr, mw;
    uint32_t t0; int has_t0; uint32_t n;                /* first time stamp, frames handed out */
    uint8_t *au; uint32_t au_len, au_cap;               /* the frame handed out last */
} Es;
static struct {
    Es v, a;
    uint32_t rb, total, packs;                          /* packs: how many were taken apart */
    int open, skip, x_was, avc, bad, channels;
    uint64_t last_pic;                                  /* when the last picture was decoded */
    void *at3;
    uint32_t pictures, sounds;
} mp;

static void es_reset(Es *e) {
    e->rd = e->wr = e->scan = e->base = e->mr = e->mw = e->n = e->au_len = 0; e->has_t0 = 0;
}
static int es_init(Es *e, uint32_t cap, uint32_t au_cap) {
    if (!e->b) { e->b = (uint8_t *)malloc(cap); e->cap = cap; }
    if (!e->au) { e->au = (uint8_t *)malloc(au_cap); e->au_cap = au_cap; }
    es_reset(e);
    return e->b && e->au;
}
static void es_free(Es *e) { free(e->b); free(e->au); e->b = e->au = NULL; e->cap = 0; es_reset(e); }
static void es_put(Es *e, const uint8_t *p, uint32_t n, uint32_t pack) {
    if (!e->b) return;
    if (e->wr + n > e->cap) {                           /* move what is waiting to the front */
        memmove(e->b, e->b + e->rd, e->wr - e->rd);
        e->base += e->rd; e->scan -= e->rd; e->wr -= e->rd; e->rd = 0;
        if (e->wr + n > e->cap) { static int w; if (!w++) LOG("Mpeg: stream buffer full\n"); return; }
    }
    memcpy(e->b + e->wr, p, n); e->wr += n;
    if (e->mw - e->mr < ES_MARKS) { EsMark *m = &e->m[e->mw++ % ES_MARKS]; m->end = e->base + e->wr; m->pack = pack; }
}
static void es_took(Es *e, uint32_t n) {                /* n bytes were handed out */
    e->rd += n;
    if (e->scan < e->rd) e->scan = e->rd;
    while (e->mr != e->mw && (int32_t)(e->m[e->mr % ES_MARKS].end - (e->base + e->rd)) <= 0) e->mr++;
}
static void mp_reset(void) {
    es_reset(&mp.v); es_reset(&mp.a);
    mp.packs = 0;
    if (mp.at3) at3dec_flush(mp.at3);
}
static int mp_all_in(void) { return mp.skip || (mp.total && mp.packs >= mp.total); }
static uint32_t pes_time(const uint8_t *p) {
    return (uint32_t)(p[0] >> 1 & 7) << 30 | (uint32_t)p[1] << 22 | (uint32_t)(p[2] >> 1) << 15 | (uint32_t)p[3] << 7 | p[4] >> 1;
}
static void mp_pack(const uint8_t *p) {                 /* one pack of 2048 bytes */
    const uint32_t pack = mp.packs++;
    if (p[0] || p[1] || p[2] != 1 || p[3] != 0xBA) { if (!mp.bad++) LOG("Mpeg: pack %u is damaged\n", pack); return; }
    uint32_t o = 14 + (p[13] & 7);
    while (o + 9 <= 2048 && !p[o] && !p[o + 1] && p[o + 2] == 1) {
        const uint32_t id = p[o + 3], len = (uint32_t)p[o + 4] << 8 | p[o + 5], end = o + 6 + len;
        if (end > 2048) break;
        if (id == 0xE0 || id == 0xBD) {
            uint32_t d = o + 9 + p[o + 8];
            Es *e = id == 0xE0 ? &mp.v : &mp.a;
            if ((p[o + 7] & 0x80) && !e->has_t0) { e->t0 = pes_time(p + o + 9); e->has_t0 = 1; }
            if (id == 0xBD) d += 4;                     /* stream number, offset of the first frame */
            if (d < end) es_put(e, p + d, end - d, pack);
        }
        o = end;
    }
}
/* free packs: everything before the oldest one still needed */
static void mp_account(void) {
    if (!mp.rb) return;
    uint32_t oldest = mp.packs;
    if (mp.v.mr != mp.v.mw && mp.v.m[mp.v.mr % ES_MARKS].pack < oldest) oldest = mp.v.m[mp.v.mr % ES_MARKS].pack;
    if (mp.a.mr != mp.a.mw && mp.a.m[mp.a.mr % ES_MARKS].pack < oldest) oldest = mp.a.m[mp.a.mr % ES_MARKS].pack;
    WR32(mp.rb + RB_READ, oldest); WR32(mp.rb + RB_WRITTEN, mp.packs);
    WR32(mp.rb + RB_AVAIL, mp.packs - oldest);
}
static int es_give(Es *e, const uint8_t *p, uint32_t n) {
    if (n > e->au_cap) { uint8_t *q = (uint8_t *)realloc(e->au, n); if (!q) return 0; e->au = q; e->au_cap = n; }
    memcpy(e->au, p, n); e->au_len = n;
    return 1;
}
/* the next picture: from one access unit delimiter up to the following one */
static int mp_next_video(void) {
    Es *e = &mp.v;
    const uint8_t *b = e->b;
    uint32_t i = e->scan > e->rd + 5 ? e->scan : e->rd + 5;
    while (i + 4 <= e->wr) {
        const uint8_t *q = (const uint8_t *)memchr(b + i, 0, e->wr - 3 - i);
        if (!q) { i = e->wr - 3; break; }
        i = (uint32_t)(q - b);
        if (!b[i + 1] && b[i + 2] == 1 && (b[i + 3] & 31) == 9) {
            const uint32_t at = b[i - 1] ? i : i - 1, n = at - e->rd;      /* with the fourth 0 of the start code */
            if (!es_give(e, b + e->rd, n)) return 0;
            es_took(e, n); e->n++;
            return 1;
        }
        i++;
    }
    e->scan = i;
    if (!mp_all_in() || e->wr - e->rd < 6) { if (mp_all_in()) es_took(e, e->wr - e->rd); return 0; }
    const uint32_t n = e->wr - e->rd;                   /* the last one */
    if (!es_give(e, b + e->rd, n)) return 0;
    es_took(e, n); e->n++;
    return 1;
}
static int mp_next_audio(void) {
    Es *e = &mp.a;
    for (;;) {
        const uint8_t *b = e->b + e->rd; const uint32_t have = e->wr - e->rd;
        if (have >= 8) {
            if (b[0] != 0x0F || b[1] != 0xD0) { if (!mp.bad++) LOG("Mpeg: sound frame header %02X%02X\n", b[0], b[1]); es_took(e, 1); continue; }
            const uint32_t n = (((uint32_t)(b[2] & 3) << 8 | b[3]) << 3) + 16;
            mp.channels = b[2] >> 2 & 7;
            if (have >= n) {
                if (!es_give(e, b + 8, n - 8)) return 0;
                es_took(e, n); e->n++;
                return 1;
            }
        }
        if (mp_all_in()) es_took(e, have);
        return 0;
    }
}
int host_avc_open(int w, int h);
int host_avc_decode(const uint8_t *au, uint32_t n, uint8_t *dst, uint32_t pitch_px);   /* 1: a picture came out, RGBA */
void host_avc_close(void);
typedef struct { const uint8_t *au; uint32_t n; uint8_t *dst; uint32_t pitch; int r; } AvcJob;
static volatile int mp_busy;                            /* a decode is running on a helper thread */
static void avc_job(void *p) { AvcJob *j = (AvcJob *)p; j->r = host_avc_decode(j->au, j->n, j->dst, j->pitch); __atomic_fetch_sub(&mp_busy, 1, __ATOMIC_RELEASE); }
static void mat_job(void *p) { at_job(p); __atomic_fetch_sub(&mp_busy, 1, __ATOMIC_RELEASE); }

static void mp_close(void) {
    if (mp.open) LOG("Mpeg: movie closed after %u pictures, %u sound frames%s\n", mp.pictures, mp.sounds, mp.skip ? ", skipped" : "");
    for (int i = 0; __atomic_load_n(&mp_busy, __ATOMIC_ACQUIRE) > 0 && i < 1000; i++) host_sleep_us(500);
    if (mp.avc) host_avc_close();
    if (mp.at3) at3dec_close(mp.at3);
    es_free(&mp.v); es_free(&mp.a);
    memset(&mp, 0, sizeof mp);
}
uint32_t g_swallow;                                     /* buttons the game must not see until released (hle.c) */
static void mp_poll_skip(void) {
    const uint32_t x = host_buttons() & 0x4000;
    /* only while it plays: the title screen opens its movie ahead of time and leaves it
       waiting on the first pictures, and there X is for the menu */
    const int playing = mp.pictures >= 12 && host_time_us() - mp.last_pic < 200000;
    static int none = -1;                               /* SO1_NOMOVIE (test runs): every movie skips itself */
    if (none < 0) none = getenv("SO1_NOMOVIE") != NULL;
    if (((x && !mp.x_was) || none) && playing && !mp.skip) {
        mp.skip = 1; g_swallow |= x;
        es_took(&mp.v, mp.v.wr - mp.v.rd); es_took(&mp.a, mp.a.wr - mp.a.rd);
        mp_account();
        LOG("Mpeg: skipped at picture %u\n", mp.pictures);
    }
    mp.x_was = x != 0;
}
static void au_write(uint32_t au, uint32_t t, uint32_t size) {       /* SceMpegAu: pts, dts (high word first), buffer, size */
    WR32(au + 0, 0); WR32(au + 4, t); WR32(au + 8, 0); WR32(au + 12, t); WR32(au + 20, size);
}

/* ---- sceAtrac3plus: whole RIFF files held in guest memory, decoded frame by frame
   with the at3_standalone decoder (third_party). Loop points come from the smpl chunk. */

typedef struct {
    int used, plus, channels, spf, loop, has_loop;
    uint32_t data, data_size, align, frames, pos;
    uint32_t end_sample, loop_start, loop_end;
    void *dec;
} Atrac;
#define AT_MAX 6
static Atrac g_at[AT_MAX];
static Atrac *at_get(uint32_t id) { return id < AT_MAX && g_at[id].used ? &g_at[id] : NULL; }

static int atrac_parse(Atrac *a, uint32_t buf, uint32_t size) {
    if (a->dec) at3dec_close(a->dec);
    memset(a, 0, sizeof *a);
    a->channels = 2; a->spf = 2048;
    if (!mem_valid(buf) || size < 12 || RD32(buf) != 0x46464952u) return -1;         /* "RIFF" */
    uint32_t fmt = 0, fmt_len = 0;
    for (uint32_t p = buf + 12; p + 8 <= buf + size && mem_valid(p + 8); ) {
        uint32_t id = RD32(p), len = RD32(p + 4);
        if (id == 0x20746D66u) { fmt = p + 8; fmt_len = len; }                          /* "fmt " */
        else if (id == 0x74636166u && len >= 4) a->end_sample = RD32(p + 8);           /* "fact" */
        else if (id == 0x6C706D73u && len >= 60 && RD32(p + 8 + 28)) {                   /* "smpl" */
            a->has_loop = 1; a->loop_start = RD32(p + 8 + 44); a->loop_end = RD32(p + 8 + 48);
        } else if (id == 0x61746164u) { a->data = p + 8; a->data_size = len; break; }    /* "data" */
        p += 8 + len;
    }
    if (!fmt || !a->data) return -1;
    uint32_t tag = RD16(fmt);
    a->channels = (int)RD16(fmt + 2);
    a->align = RD16(fmt + 12);
    a->plus = tag != 0x270;
    a->spf = a->plus ? 2048 : 1024;
    if (a->channels < 1 || a->channels > 2 || !a->align) return -1;
    if (a->data + a->data_size > buf + size) a->data_size = buf + size - a->data;
    a->frames = a->data_size / a->align;
    if (!a->end_sample) a->end_sample = a->frames * (uint32_t)a->spf - 1;
    const uint8_t *extra = NULL; int extra_size = 0;
    if (!a->plus && fmt_len >= 18) { extra_size = (int)RD16(fmt + 16); extra = (const uint8_t *)MEMP(fmt + 18); }
    a->dec = at3dec_open(a->plus, a->channels, (int)a->align, extra, extra_size);
    if (!a->dec) return -1;
    a->used = 1;
    LOG("Atrac: %s %d ch, %u frames of %u bytes, loop %d (%u-%u)\n", a->plus ? "ATRAC3plus" : "ATRAC3",
        a->channels, a->frames, a->align, a->has_loop, a->loop_start, a->loop_end);
    return 0;
}

static int atrac_at_end(const Atrac *a) { return a->pos >= a->frames; }

int hle_media(Ctx *c, uint32_t nid) {
    switch (nid) {
    /* sceAtrac3plus */
    case 0x7A20E7AF: {                                                          /* SetDataAndGetID(buf, size) */
        int id = -1;
        for (int i = 0; i < AT_MAX; i++) if (!g_at[i].used) { id = i; break; }
        if (id < 0) { RET(0x80630006); return 1; }
        if (atrac_parse(&g_at[id], A0, A1) < 0) { LOG("Atrac: unsupported data at %08X\n", A0); RET(0x80630002); return 1; }
        RET((uint32_t)id); return 1;
    }
    case 0x6A8C3CD5: {                                                          /* DecodeData(id, out, *samples, *finish, *remain) */
        Atrac *a = at_get(A0);
        if (!a) { RET(0x80630005); return 1; }
        if (atrac_at_end(a)) { WR32(A2, 0); WR32(A3, 1); if (T0) WR32(T0, 0); RET(0x80630024); return 1; }
        int16_t pcm[4096 * 2];
        const uint8_t *src = (const uint8_t *)MEMP(a->data + a->pos * a->align);
        uint64_t t0 = host_time_us();
        AtJob j = { a->dec, src, (int)a->align, pcm, 0 };
        kernel_block(c, at_job, &j);               /* other threads run while this decodes */
        int n = j.n;
        { extern uint64_t g_at3_us, g_at3_frames; g_at3_us += host_time_us() - t0; g_at3_frames++; }
        if (n < 0) n = a->spf, memset(pcm, 0, sizeof pcm);   /* bad frame: play silence, keep going */
        uint32_t start = a->pos * (uint32_t)a->spf;
        /* clip to the loop end or the end of the track */
        uint32_t limit = (a->has_loop && a->loop != 0) ? a->loop_end + 1 : a->end_sample + 1;
        if (start + (uint32_t)n > limit) n = limit > start ? (int)(limit - start) : 0;
        if (A1 && n > 0 && mem_valid(A1) && mem_valid(A1 + (uint32_t)n * 4 - 1)) memcpy(MEMP(A1), pcm, (size_t)n * 4);
        a->pos++;
        int finish = 0;
        if (start + (uint32_t)a->spf > limit || atrac_at_end(a)) {
            if (a->loop != 0) {                                    /* jump back to the loop start */
                a->pos = a->has_loop ? a->loop_start / (uint32_t)a->spf : 0;
                if (a->loop > 0) a->loop--;
                at3dec_flush(a->dec);
            } else { a->pos = a->frames; finish = 1; }
        }
        WR32(A2, (uint32_t)n);
        WR32(A3, (uint32_t)finish);
        if (T0) WR32(T0, 0xFFFFFFFF);          /* whole file is in memory */
        RET(0); return 1;
    }
    case 0xA2BBA8BE: {                                                          /* GetSoundSample(id, *end, *loopStart, *loopEnd) */
        Atrac *a = at_get(A0);
        if (!a) { RET(0x80630005); return 1; }
        if (A1) WR32(A1, a->end_sample);
        if (A2) WR32(A2, a->has_loop ? a->loop_start : 0xFFFFFFFF);
        if (A3) WR32(A3, a->has_loop ? a->loop_end : 0xFFFFFFFF);
        RET(0); return 1;
    }
    case 0xE23E3A35: {                                                          /* GetNextDecodePosition(id, *pos) */
        Atrac *a = at_get(A0);
        if (!a || atrac_at_end(a)) { if (A1) WR32(A1, 0); RET(0x80630024); return 1; }
        if (A1) WR32(A1, a->pos * (uint32_t)a->spf);
        RET(0); return 1;
    }
    case 0xFAA4F89B: {                                                          /* GetLoopStatus(id, *loopNum, *loopStatus) */
        Atrac *a = at_get(A0);
        if (A1) WR32(A1, a ? (uint32_t)a->loop : 0); if (A2) WR32(A2, a && a->has_loop ? 1 : 0);
        RET(0); return 1;
    }
    case 0xE88F759B: if (A1) WR32(A1, 0); RET(0); return 1;                   /* GetInternalErrorInfo */
    case 0xECA32A99: RET(0); return 1;                                          /* IsSecondBufferNeeded */
    case 0x868120B5: { Atrac *a = at_get(A0); if (a) a->loop = (int)A1; RET(0); return 1; }   /* SetLoopNum */
    case 0x644E5607: { Atrac *a = at_get(A0); if (a) { a->pos = 0; at3dec_flush(a->dec); } RET(0); return 1; } /* ResetPlayPosition */
    case 0x61EB33F5: { Atrac *a = at_get(A0); if (a) { at3dec_close(a->dec); a->dec = NULL; a->used = 0; } RET(0); return 1; } /* Release */
    /* sceMpeg: see "movies" above */
    case 0x682A619B: case 0x874624D6: RET(0); return 1;                        /* Init, Finish */
    case 0xC132E22F: RET(0x10000); return 1;                                    /* QueryMemSize */
    case 0xD7A29F46: RET(A0 * 2048 + 0x2000); return 1;                         /* RingbufferQueryMemSize */
    case 0x37295ED8: {                                                          /* RingbufferConstruct(rb, packets, data, size, cb, arg) */
        uint32_t rb = A0;
        WR32(rb + RB_PACKETS, A1); WR32(rb + RB_READ, 0); WR32(rb + RB_WRITTEN, 0); WR32(rb + RB_AVAIL, 0);
        WR32(rb + RB_PKTSIZE, 2048); WR32(rb + RB_DATA, A2); WR32(rb + RB_CB, T0); WR32(rb + RB_CBARG, T1);
        WR32(rb + RB_UPPER, A2 + A1 * 2048); WR32(rb + RB_SEMA, 0xFFFFFFFF); WR32(rb + RB_MPEG, 0);
        RET(0); return 1;
    }
    case 0x13407F13: RET(0); return 1;                                          /* RingbufferDestruct */
    case 0xD8C5F121: {                                                          /* Create(mpeg, data, size, rb, width, ...) */
        if (A0) WR32(A0, A1);
        if (A3) WR32(A3 + RB_MPEG, A0);
        mp_close();
        const uint32_t ring = A3 ? RD32(A3 + RB_PACKETS) * 2048 : 0;
        if (!es_init(&mp.v, ring + (ring >> 1) + 0x40000, 0x10000) || !es_init(&mp.a, 0x80000, 0x1000)) LOG("Mpeg: out of memory\n");
        mp.rb = A3; mp.open = 1; mp.x_was = 1;                                  /* X held since before does not count */
        mp.avc = host_avc_open(480, 272) == 0;
        { extern int g_movie_open; g_movie_open = 1; }   /* threads created from now on belong to the movie player */
        RET(0); return 1;
    }
    case 0x606A4649: { extern int g_movie_open; g_movie_open = 0; mp_close(); RET(0); return 1; }  /* Delete */
    case 0x21FF80E4: {                                                          /* QueryStreamOffset(mpeg, header, &offset) */
        if (RD32(A1) != 0x464D5350) { RET(0x806101FE); return 1; }              /* "PSMF" */
        if (A2) WR32(A2, be32(A1 + 8));
        RET(0); return 1;
    }
    case 0x611E9E11:                                                            /* QueryStreamSize(header, &size) */
        if (A1) WR32(A1, be32(A0 + 12));
        mp.total = be32(A0 + 12) >> 11;
        LOG("Mpeg: stream size 0x%X\n", be32(A0 + 12));
        RET(0); return 1;
    case 0x42560F23: { static int s; RET(0x100 + (s++ & 0xFF)); return 1; }    /* RegistStream: stream handle */
    case 0x591A4AA2: case 0x4571CC64: RET(0); return 1;                         /* UnRegistStream, AvcDecodeFlush */
    case 0x707B7629:                                                            /* FlushAllStream */
        mp_reset(); mp_account();
        RET(0); return 1;
    case 0xA780CF7E: RET(1); return 1;                                          /* MallocAvcEsBuf */
    case 0xCEB870B1: RET(0); return 1;                                          /* FreeAvcEsBuf */
    case 0x167AFD9E: RET(0); return 1;                                          /* InitAu */
    case 0xF8DCB679: if (A1) WR32(A1, 0x800); if (A2) WR32(A2, 0x2000); RET(0); return 1; /* QueryAtracEsSize(mpeg, &es, &pcm bytes) */
    case 0xB5F6DC87:                                                            /* RingbufferAvailableSize: free packets */
        if (mp.open) mp_poll_skip();
        RET(RD32(A0 + RB_PACKETS) - RD32(A0 + RB_AVAIL)); return 1;
    case 0xB240A59E: {                                                          /* RingbufferPut(rb, packets, available) */
        uint32_t rb = A0, want = A1 < A2 ? A1 : A2, total = 0;
        uint32_t packets = RD32(rb + RB_PACKETS);
        if (mp.skip) {                                                          /* the rest of the file counts as read */
            const uint32_t left = mp.total > mp.packs ? mp.total - mp.packs : 0;   /* the last read comes up short */
            if (want > left) want = left;
            mp.packs += want; mp_account();
            RET(want); return 1;
        }
        while (want > 0 && packets) {
            uint32_t wpos = RD32(rb + RB_WRITTEN) % packets;
            uint32_t chunk = want < packets - wpos ? want : packets - wpos;
            uint32_t at = RD32(rb + RB_DATA) + wpos * 2048;
            int32_t got = (int32_t)call_guest(c, RD32(rb + RB_CB), at, chunk, RD32(rb + RB_CBARG));
            if (got <= 0) break;
            if ((uint32_t)got > chunk) got = (int32_t)chunk;
            for (int32_t i = 0; i < got && mp.packs < (mp.total ? mp.total : ~0u); i++) mp_pack((const uint8_t *)MEMP(at + (uint32_t)i * 2048));
            mp_account();
            total += got; want -= got;
            if ((uint32_t)got < chunk) break;
        }
        RET(total); return 1;
    }
    case 0xFE246728: {                                                          /* GetAvcAu(mpeg, stream, au, attr) */
        mp_poll_skip();
        const int got = !mp.skip && mp_next_video();
        mp_account();
        if (!got) { RET(0x80618001); return 1; }                                /* no data (yet / any more) */
        if (A2) au_write(A2, mp.v.t0 + (mp.v.n - 1) * 3003, mp.v.au_len);
        if (A3) WR32(A3, 1);
        RET(0); return 1;
    }
    case 0xE1CE83A7: {                                                          /* GetAtracAu(mpeg, stream, au, attr) */
        const int got = !mp.skip && mp_next_audio();
        mp_account();
        if (!got) { RET(0x80618001); return 1; }
        if (A2) au_write(A2, mp.a.t0 + (uint32_t)((uint64_t)(mp.a.n - 1) * 204800 / 49), 0x800);   /* 2048 samples at 44.1 kHz */
        if (A3) WR32(A3, 0);
        RET(0); return 1;
    }
    case 0x0E3C2E9D: {                                                          /* AvcDecode(mpeg, au, width, &buf, &init) */
        const uint32_t dst = A3 ? RD32(A3) : 0, pitch = A2 ? A2 : 512, init = T0;
        AvcJob j = { mp.v.au, mp.v.au_len, NULL, pitch, 0 };
        if (mp.avc && mem_valid(dst) && mem_valid(dst + pitch * 4 * 272 - 1)) {
            j.dst = (uint8_t *)MEMP(dst);
            __atomic_fetch_add(&mp_busy, 1, __ATOMIC_RELAXED);
            kernel_block(c, avc_job, &j);
        }
        if (!mp.avc) j.r = 1;                                        /* no decoder: keep the timing */
        if (j.r > 0) { mp.pictures++; mp.last_pic = host_time_us(); }
        if (init) WR32(init, j.r > 0);
        RET(0); return 1;
    }
    case 0x800C44DF: {                                                          /* AtracDecode(mpeg, au, buf, init) */
        const uint32_t out = A2;
        int16_t pcm[4096 * 2];
        memset(pcm, 0, 8192);
        if (mp.a.au_len) {
            if (!mp.at3) mp.at3 = at3dec_open(1, mp.channels ? mp.channels : 2, (int)mp.a.au_len, NULL, 0);
            AtJob j = { mp.at3, mp.a.au, (int)mp.a.au_len, pcm, 0 };
            if (mp.at3) { __atomic_fetch_add(&mp_busy, 1, __ATOMIC_RELAXED); kernel_block(c, mat_job, &j); }
            if (j.n < 0) { memset(pcm, 0, 8192); if (!mp.bad++) LOG("Mpeg: sound frame %u does not decode\n", mp.sounds); }
            mp.sounds++;
        }
        if (mem_valid(out) && mem_valid(out + 8191)) memcpy(MEMP(out), pcm, 8192);
        RET(0); return 1;
    }
    }
    (void)c;
    return 0;
}
