// C bridge to the at3_standalone ATRAC3/ATRAC3plus decoders (third_party).
#include "at3_decoders.h"
#include <cstring>
#include <pthread.h>

/* decoding runs on helper threads (kernel_block): one decoder call at a time, since
   the tables, their one-time setup and the scratch buffers below are shared */
static pthread_mutex_t g_at3m = PTHREAD_MUTEX_INITIALIZER;
struct At3Lock { At3Lock() { pthread_mutex_lock(&g_at3m); } ~At3Lock() { pthread_mutex_unlock(&g_at3m); } };

extern "C" {

struct At3Dec { int plus, channels; ATRAC3Context *a3; ATRAC3PContext *a3p; };

void *at3dec_open(int plus, int channels, int block_align, const uint8_t *extra, int extra_size) {
    At3Lock lk;
    At3Dec *d = new At3Dec();
    d->plus = plus; d->channels = channels;
    int ba = block_align;
    if (plus) d->a3p = atrac3p_alloc(channels, &ba);
    else d->a3 = atrac3_alloc(channels, &ba, extra, extra_size);
    if (!d->a3 && !d->a3p) { delete d; return nullptr; }
    return d;
}

void at3dec_close(void *h) {
    At3Lock lk;
    At3Dec *d = (At3Dec *)h;
    if (!d) return;
    if (d->a3p) atrac3p_free(d->a3p);
    if (d->a3) atrac3_free(d->a3);
    delete d;
}

void at3dec_flush(void *h) {
    At3Lock lk;
    At3Dec *d = (At3Dec *)h;
    if (d->a3p) atrac3p_flush_buffers(d->a3p);
    if (d->a3) atrac3_flush_buffers(d->a3);
}

// decodes one frame to interleaved stereo s16; returns samples per channel, or < 0
int at3dec_decode(void *h, const uint8_t *buf, int size, int16_t *out) {
    At3Lock lk;
    At3Dec *d = (At3Dec *)h;
    static float l[4096], r[4096];
    float *pl[2] = { l, r };
    int n = 0;
    int res = d->a3p ? atrac3p_decode_frame(d->a3p, pl, &n, buf, size)
                     : atrac3_decode_frame(d->a3, pl, &n, buf, size);
    if (res < 0) return res;
    const float *rr = d->channels > 1 ? r : l;
    for (int i = 0; i < n; i++) {
        float a = l[i] * 32768.0f, b = rr[i] * 32768.0f;
        out[i * 2] = (int16_t)(a > 32767.f ? 32767 : a < -32768.f ? -32768 : (int)a);
        out[i * 2 + 1] = (int16_t)(b > 32767.f ? 32767 : b < -32768.f ? -32768 : (int)b);
    }
    return n;
}

}
