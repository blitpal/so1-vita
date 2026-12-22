/* Audio: sceAudio output channels, the SAS voice engine (__sceSas*), and the mixer
   that the host output thread drains at 44.1 kHz.

   Each PSP channel queues stereo s16 frames. sceAudioOutput*Blocking returns once
   the hardware would have accepted the buffer (at most one buffer waiting behind the
   one playing), so the game's audio threads are paced by real playback. */
#include "runtime.h"
#include <pthread.h>
#include <string.h>
#include <stdlib.h>

/* ---- channel queues and mixer ----------------------------------------------------- */
#define NCH 8
#define QCAP 16384                     /* frames per channel queue */
typedef struct {
    int reserved, mono;
    int movie;                         /* fed by a movie player last (statistics) */
    uint32_t samples;
    int16_t q[QCAP * 2];
    uint32_t head, count;              /* ring of stereo frames */
} AudioCh;
static AudioCh g_ch[NCH];
static pthread_mutex_t g_am = PTHREAD_MUTEX_INITIALIZER;

/* called by the host output thread: mix every channel into out (stereo s16) */
/* per-channel diagnostics: frames queued by the game, read back with audio_stats() */
static uint32_t g_pushed[NCH], g_under[NCH], g_lastpush[NCH], g_mixno;
uint64_t g_at3_us, g_at3_frames;
void audio_stats(void) {
    LOG("AUDIO: at3 %llu frames, %llu ms decoding;", (unsigned long long)g_at3_frames, (unsigned long long)(g_at3_us / 1000));
    LOG(" pushed");
    for (int c = 0; c < NCH; c++) LOG(" ch%d=%u(q%u u%u%s)", c, g_pushed[c], g_ch[c].count, g_under[c], g_ch[c].movie ? ",movie" : "");
    LOG("\n");
}

void audio_mix(int16_t *out, int frames) {
    static int32_t acc[4096 * 2];
    if (frames > 4096) frames = 4096;
    memset(acc, 0, (size_t)frames * 8);
    static int mask = -1;
    if (mask == -1) { const char *e = getenv("SO1_CHMASK"); mask = e ? (int)strtol(e, NULL, 16) : 0xFF; }
    pthread_mutex_lock(&g_am);
    g_mixno++;
    for (int c = 0; c < NCH; c++) {
        AudioCh *a = &g_ch[c];
        int muted = !((mask >> c) & 1);
        int n = (int)(a->count < (uint32_t)frames ? a->count : (uint32_t)frames);
        if (n < frames && g_mixno - g_lastpush[c] < 20) g_under[c]++;   /* active channel ran dry: an audible gap */
        for (int i = 0; i < n; i++) {
            uint32_t p = (a->head + (uint32_t)i) % QCAP;
            if (muted) continue;
            acc[i * 2] += a->q[p * 2];
            acc[i * 2 + 1] += a->q[p * 2 + 1];
        }
        a->head = (a->head + (uint32_t)n) % QCAP;
        a->count -= (uint32_t)n;
    }
    pthread_mutex_unlock(&g_am);
    /* the queues have room now: a game thread blocked on audio output can go on at once,
       rather than at the scheduler's next pass (one block per pass starves the queue) */
    kernel_wake_check();
    for (int i = 0; i < frames * 2; i++) {
        int32_t v = acc[i];
        out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}

/* The PSP mixes each channel through a hardware buffer, so a game may hand over the
   next block as soon as the channel reports nothing left (rest length 0) or, for
   blocking output, while one block plays. Host output pulls 1024+ frames at a time
   and may wake guest threads late, so up to SLACK frames sit hidden in the queue:
   rest length and the blocking test only count what lies beyond them. */
#define SLACK 3072u
static uint32_t ch_rest(const AudioCh *a) { return a->count > SLACK ? a->count - SLACK : 0; }
static int ch_has_room(void *p) {
    AudioCh *a = (AudioCh *)p;
    return ch_rest(a) <= a->samples;    /* the previous buffer is playing; room for one more */
}

/* queue a guest buffer (stereo or mono s16) with PSP volumes (0x8000 = unity) */
int g_movie_open;                      /* set by sceMpeg between Create and Delete */
int kernel_current_is_movie(void);
static void ch_push(AudioCh *a, uint32_t buf, uint32_t lvol, uint32_t rvol) {
    uint32_t n = a->samples, bytes = n * (a->mono ? 2 : 4);
    g_pushed[a - g_ch] += n;
    g_lastpush[a - g_ch] = g_mixno;
    if (!mem_valid(buf) || !mem_valid(buf + bytes - 1)) return;
    const int16_t *s = (const int16_t *)MEMP(buf);
    int32_t lv = (int32_t)(lvol & 0xFFFF), rv = (int32_t)(rvol & 0xFFFF);
    if (lv > 0x8000) lv = 0x8000;
    if (rv > 0x8000) rv = 0x8000;
    pthread_mutex_lock(&g_am);
    for (uint32_t i = 0; i < n && a->count < QCAP; i++) {
        int32_t l = a->mono ? s[i] : s[i * 2], r = a->mono ? s[i] : s[i * 2 + 1];
        uint32_t p = (a->head + a->count) % QCAP;
        a->q[p * 2] = (int16_t)((l * lv) >> 15);
        a->q[p * 2 + 1] = (int16_t)((r * rv) >> 15);
        a->count++;
    }
    pthread_mutex_unlock(&g_am);
}

/* ---- SAS voice engine --------------------------------------------------------------- */
enum { ENV_OFF, ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE };
typedef struct {
    int on, playing, loop, loop_next, noise;
    uint32_t vag, vag_size, pos_block, loop_block;
    int32_t hist1, hist2;
    int16_t dec[28]; int dec_n;        /* current decoded block */
    int dec_i;                         /* index of the next sample in dec */
    int32_t s_prev, s_cur;             /* for interpolation */
    uint32_t frac;                     /* 12-bit fraction */
    uint32_t pitch;
    int lvol, rvol;
    /* PSX/SPU-style envelope */
    uint32_t adsr1, adsr2;
    int env_phase; int32_t env; int env_wait;
    int ended;
} SasVoice;
#define NVOICE 32
static SasVoice g_v[NVOICE];
static uint32_t g_grain = 256, g_outmode;
static uint32_t g_noise_lfsr = 1;

static const int vag_f[5][2] = { { 0, 0 }, { 60, 0 }, { 115, -52 }, { 98, -55 }, { 122, -60 } };

/* decode the next 16-byte VAG block; returns 0 when the sample has ended. Flag rules
   follow PPSSPP's VagDecoder (Core/HW/SasAudio.cpp): 7 ends the sample, 6 marks the
   loop start, 3 jumps back to it only when SetVoice enabled looping, and anything
   else just plays on until the end of the data. A one-shot voice must not follow a
   loop flag in its data: that replays the line forever or buzzes on a short loop. */
static int vag_next_block(SasVoice *v) {
    if (v->loop_next) {
        v->loop_next = 0;
        v->pos_block = v->loop_block == 0xFFFFFFFF ? 0 : v->loop_block;
    }
    uint32_t a = v->vag + v->pos_block * 16;
    if (v->pos_block >= v->vag_size / 16 || !mem_valid(a) || !mem_valid(a + 15)) return 0;
    const uint8_t *b = (const uint8_t *)MEMP(a);
    int shift = b[0] & 15, pred = (b[0] >> 4) & 7, flags = b[1];
    if (flags == 7) return 0;                           /* end-of-data marker block */
    if (flags == 6) v->loop_block = v->pos_block;       /* loop start */
    else if (flags == 3 && v->loop) v->loop_next = 1;   /* loop end: back to the start after this block */
    if (pred > 4) pred = 0;
    if (shift > 12) shift = 9;
    for (int i = 0; i < 28; i++) {
        int nib = (b[2 + i / 2] >> ((i & 1) * 4)) & 15;
        int32_t s = (int32_t)((int16_t)(nib << 12)) >> shift;
        s += (v->hist1 * vag_f[pred][0] + v->hist2 * vag_f[pred][1]) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        v->hist2 = v->hist1; v->hist1 = s;
        v->dec[i] = (int16_t)s;
    }
    v->dec_n = 28; v->dec_i = 0;
    v->pos_block++;
    return 1;
}

static int32_t voice_next_sample(SasVoice *v) {
    if (v->noise) { g_noise_lfsr = g_noise_lfsr * 1103515245u + 12345u; return (int16_t)(g_noise_lfsr >> 16); }
    if (v->dec_i >= v->dec_n && !vag_next_block(v)) { v->ended = 1; return 0; }
    return v->dec[v->dec_i++];
}

/* one envelope step (SPU rules: rate -> shift/step, exponential variants) */
static void env_step(SasVoice *v) {
    int rate, inc, expo;
    switch (v->env_phase) {
    case ENV_ATTACK:  rate = (v->adsr1 >> 8) & 0x7F; inc = 1; expo = (v->adsr1 >> 15) & 1; break;
    case ENV_DECAY:   rate = ((v->adsr1 >> 4) & 15) * 4; inc = 0; expo = 1; break;
    case ENV_SUSTAIN: rate = (v->adsr2 >> 6) & 0x7F; inc = !((v->adsr2 >> 14) & 1); expo = (v->adsr2 >> 15) & 1; break;
    case ENV_RELEASE: rate = (v->adsr2 & 31) * 4; inc = 0; expo = (v->adsr2 >> 5) & 1; break;
    default: return;
    }
    if (v->env_wait > 0) { v->env_wait--; return; }
    int shift = rate >> 2;
    int cycles = 1 << (shift > 11 ? shift - 11 : 0);
    int32_t step = (inc ? 7 - (rate & 3) : -8 + (rate & 3)) << (11 - shift > 0 ? 11 - shift : 0);
    if (expo && inc && v->env > 0x6000) cycles *= 4;
    if (expo && !inc) step = (int32_t)((int64_t)step * v->env / 0x8000);
    v->env_wait = cycles - 1;
    v->env += step;
    if (v->env > 0x7FFF) v->env = 0x7FFF;
    if (v->env < 0) v->env = 0;
    if (v->env_phase == ENV_ATTACK && v->env >= 0x7FFF) v->env_phase = ENV_DECAY;
    else if (v->env_phase == ENV_DECAY) {
        int32_t sl = (int32_t)(((v->adsr1 & 15) + 1) * 0x800);
        if (v->env <= sl) v->env_phase = ENV_SUSTAIN;
    } else if (v->env_phase == ENV_RELEASE && v->env == 0) { v->env_phase = ENV_OFF; v->ended = 1; }
}

/* SO1_SASLOG: log voice setup, key on/off and voice ends (sound debugging) */
static int sas_log(void) { static int on = -1; if (on < 0) on = getenv("SO1_SASLOG") != NULL; return on; }

static void sas_mix(uint32_t out, uint32_t grain) {
    static int32_t acc[2048 * 2];
    if (grain > 2048) grain = 2048;
    memset(acc, 0, grain * 8);
    for (int k = 0; k < NVOICE; k++) {
        SasVoice *v = &g_v[k];
        if (!v->playing) continue;
        uint32_t step = v->pitch ? v->pitch : 0x1000;
        for (uint32_t i = 0; i < grain && !v->ended; i++) {
            v->frac += step;
            while (v->frac >= 0x1000) { v->frac -= 0x1000; v->s_prev = v->s_cur; v->s_cur = voice_next_sample(v); }
            int32_t s = v->s_prev + (int32_t)(((int64_t)(v->s_cur - v->s_prev) * (int32_t)v->frac) >> 12);
            env_step(v);
            s = (int32_t)((int64_t)s * v->env >> 15);
            acc[i * 2] += (s * v->lvol) >> 12;
            acc[i * 2 + 1] += (s * v->rvol) >> 12;
        }
        if (v->ended && v->playing && sas_log())
            LOG("SAS: v%d ended at block %u (env %d phase %d)\n", k, v->pos_block, v->env, v->env_phase);
        if (v->ended) v->playing = 0;
    }
    if (!mem_valid(out) || !mem_valid(out + grain * 4 - 1)) return;
    int16_t *o = (int16_t *)MEMP(out);
    for (uint32_t i = 0; i < grain * 2; i++) {
        int32_t s = acc[i];
        o[i] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
    }
}

/* ---- HLE --------------------------------------------------------------------------- */
int hle_audio(Ctx *c, uint32_t nid) {
    switch (nid) {
    /* sceAudio */
    case 0x5EC81C55: {                                     /* ChReserve(ch, samples, fmt) */
        int n = (int)A0;
        if (n < 0) { for (n = 0; n < NCH && g_ch[n].reserved; n++); }
        if (n >= NCH || g_ch[n].reserved) { RET(0x80260002); return 1; }
        pthread_mutex_lock(&g_am);
        g_ch[n].reserved = 1; g_ch[n].samples = A1; g_ch[n].mono = (A2 == 0x10); g_ch[n].head = g_ch[n].count = 0;
        pthread_mutex_unlock(&g_am);
        RET((uint32_t)n); return 1;
    }
    case 0x6FC46853:                                       /* ChRelease */
        if (A0 < NCH) { pthread_mutex_lock(&g_am); g_ch[A0].reserved = 0; g_ch[A0].count = 0; pthread_mutex_unlock(&g_am); }
        RET(0); return 1;
    case 0xCB2E439E: if (A0 < NCH) { g_ch[A0].samples = A1; } RET(0); return 1; /* SetChannelDataLen */
    case 0x95FD0C2D: if (A0 < NCH) { g_ch[A0].mono = (A1 == 0x10); } RET(0); return 1; /* ChangeChannelConfig */
    case 0xB011922F: RET(A0 < NCH ? ch_rest(&g_ch[A0]) : 0x80260003); return 1;    /* GetChannelRestLength */
    case 0x13F592BC: {                                     /* OutputPannedBlocking(ch, lvol, rvol, buf) */
        if (A0 >= NCH || !g_ch[A0].reserved) { RET(0x80260003); return 1; }
        AudioCh *a = &g_ch[A0];
        a->movie = kernel_current_is_movie();
        if (!ch_has_room(a)) kernel_wait(c, ch_has_room, a, -1, 0);
        ch_push(a, A3, A1, A2);
        RET(a->samples); return 1;
    }
    /* __sceSas */
    case 0x42778A9F:                                       /* Init(core, grain, voices, outmode, freq) */
        g_grain = A1; g_outmode = A3; memset(g_v, 0, sizeof g_v);
        RET(0); return 1;
    case 0xA3589D81: sas_mix(A1, g_grain); RET(0); return 1;                       /* Core(core, out) */
    case 0x68A46B95: {                                     /* GetEndFlag */
        uint32_t m = 0;
        for (int k = 0; k < NVOICE; k++) if (!g_v[k].playing) m |= 1u << k;
        RET(m); return 1;
    }
    case 0xE175EF66: RET(g_outmode); return 1;             /* GetOutputmode */
    case 0x99944089: {                                     /* SetVoice(core, v, vag, size, loop) */
        if (A1 >= NVOICE) { RET(0x80420010); return 1; }
        SasVoice *v = &g_v[A1];
        v->vag = A2; v->vag_size = A3; v->loop = (int)T0; v->noise = 0;
        if (sas_log()) LOG("SAS: v%u voice %08X size %X loop %d (vcount %u)\n", A1, A2, A3, (int)T0, kernel_vcount());
        RET(0); return 1;
    }
    case 0xB7660A23:                                       /* SetNoise(core, v, freq) */
        if (A1 < NVOICE) g_v[A1].noise = 1;
        RET(0); return 1;
    case 0xAD84D37F: if (A1 < NVOICE) g_v[A1].pitch = A2; RET(0); return 1;         /* SetPitch */
    case 0x440CA7D8:                                       /* SetVolume(core, v, l, r, el, er) */
        if (A1 < NVOICE) { g_v[A1].lvol = (int)(int16_t)A2; g_v[A1].rvol = (int)(int16_t)A3; }
        RET(0); return 1;
    case 0xCBCD4F79:                                       /* SetSimpleADSR(core, v, adsr1, adsr2) */
        if (A1 < NVOICE) { g_v[A1].adsr1 = A2 & 0xFFFF; g_v[A1].adsr2 = A3 & 0xFFFF; }
        RET(0); return 1;
    case 0x76F01ACA: {                                     /* SetKeyOn(core, v) */
        if (A1 >= NVOICE) { RET(0x80420010); return 1; }
        SasVoice *v = &g_v[A1];
        if (sas_log()) {
            /* where and how the sample data ends: the first block whose flags are not 0 or 2 */
            char fl[160]; int n = 0;
            for (uint32_t b = 0; b < 200000 && b < v->vag_size / 16 && n < 140; b++) {
                uint32_t a = v->vag + b * 16 + 1;
                if (!mem_valid(a)) break;
                int f = RD8(a);
                if (f != 0 && f != 2) { n += snprintf(fl + n, sizeof fl - n, " %u:%d", b, f); if (f == 7 || f == 1 || f == 3) break; }
            }
            fl[n] = 0;
            LOG("SAS: v%u key on, pitch %X adsr %X/%X vol %d/%d, flags%s\n", A1, v->pitch, v->adsr1, v->adsr2, v->lvol, v->rvol, fl);
        }
        v->playing = 1; v->ended = 0;
        v->pos_block = 0; v->loop_block = 0xFFFFFFFF; v->loop_next = 0; v->hist1 = v->hist2 = 0;
        v->dec_n = v->dec_i = 0; v->s_prev = v->s_cur = 0; v->frac = 0;
        v->env = 0; v->env_wait = 0; v->env_phase = ENV_ATTACK;
        RET(0); return 1;
    }
    case 0xA0CF2FA4:                                       /* SetKeyOff(core, v) */
        if (sas_log() && A1 < NVOICE && g_v[A1].playing) LOG("SAS: v%u key off at block %u\n", A1, g_v[A1].pos_block);
        if (A1 < NVOICE && g_v[A1].playing) { g_v[A1].env_phase = ENV_RELEASE; g_v[A1].env_wait = 0; }
        RET(0); return 1;
    case 0x267A6DD2: case 0x33D4AB37: case 0xD5A229C9: case 0xF983B186:   /* reverb: not emulated */
        RET(0); return 1;
    }
    return 0;
}
