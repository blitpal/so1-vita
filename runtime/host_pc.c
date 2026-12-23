/* PC host (development): no window yet; frames can be dumped as PPM files. */
#include "runtime.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#endif

static char data_dir[512] = "data";
static char save_dir[512] = "save";
static int dump_every;
void host_mkdir(const char *path);             /* host_pc_dir.cpp */

#ifdef _WIN32
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *e) {
    LOG("HOST CRASH: code %08lX at %p (base %p), access %p\n", e->ExceptionRecord->ExceptionCode,
        e->ExceptionRecord->ExceptionAddress, (void *)GetModuleHandleA(NULL),
        e->ExceptionRecord->NumberParameters > 1 ? (void *)e->ExceptionRecord->ExceptionInformation[1] : NULL);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

void host_init(int argc, char **argv) {
#ifdef _WIN32
    SetUnhandledExceptionFilter(crash_filter);
#endif
    if (argc > 1) snprintf(data_dir, sizeof data_dir, "%s", argv[1]);
    if (argc > 2) snprintf(save_dir, sizeof save_dir, "%s", argv[2]);
    /* further arguments: SO1_xxx=value settings (same as environment variables) */
    for (int i = 3; i < argc; i++) if (strchr(argv[i], '=')) putenv(argv[i]);
    if (getenv("SO1_DUMP")) dump_every = atoi(getenv("SO1_DUMP"));
    host_mkdir(save_dir);
}

const char *host_data_dir(void) { return data_dir; }
const char *host_save_dir(void) { return save_dir; }

uint64_t host_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

void host_sleep_us(uint64_t us) {
    const uint64_t ms = (us + 999) / 1000;     /* whole ones: on Windows nanosleep() does not wait at all for less */
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000 };
    nanosleep(&ts, NULL);
}

uint32_t host_buttons(void) {
    static int init;
    if (!init) { init = 1; input_script_parse(getenv("SO1_INPUT")); }
    return input_script_buttons();
}
void host_analog(uint8_t *x, uint8_t *y) { *x = 128; *y = 128; }
int host_rstick(void) { return 128; }

/* minimal PNG writer (stored deflate blocks) */
static uint32_t crc_tab[256];
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
    if (!crc_tab[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t k = i; for (int j = 0; j < 8; j++) k = k & 1 ? 0xEDB88320u ^ (k >> 1) : k >> 1; crc_tab[i] = k; }
    c = ~c; while (n--) c = crc_tab[(c ^ *p++) & 255] ^ (c >> 8); return ~c;
}
static void be(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void chunk(FILE *f, const char *type, const uint8_t *d, uint32_t n) {
    uint8_t h[8]; be(h, n); memcpy(h + 4, type, 4); fwrite(h, 1, 8, f);
    uint32_t c = crc(0, h + 4, 4); if (n) { fwrite(d, 1, n, f); c = crc(c, d, n); }
    be(h, c); fwrite(h, 1, 4, f);
}
static void write_png(const char *path, const uint32_t *px, int pitch, int w, int h) {
    size_t raw_n = (size_t)h * (1 + (size_t)w * 3);
    uint8_t *raw = (uint8_t *)malloc(raw_n), *z = (uint8_t *)malloc(raw_n + raw_n / 65535 * 5 + 64);
    size_t k = 0;
    for (int y = 0; y < h; y++) {
        raw[k++] = 0;
        for (int x = 0; x < w; x++) { uint32_t c = px[(size_t)y * pitch + x]; raw[k++] = c; raw[k++] = c >> 8; raw[k++] = c >> 16; }
    }
    size_t zn = 0; uint32_t a1 = 1, a2 = 0;
    z[zn++] = 0x78; z[zn++] = 0x01;
    for (size_t o = 0; o < raw_n; ) {
        size_t n = raw_n - o > 65535 ? 65535 : raw_n - o;
        z[zn++] = o + n == raw_n; z[zn++] = n; z[zn++] = n >> 8; z[zn++] = ~n; z[zn++] = (~n) >> 8;
        memcpy(z + zn, raw + o, n); zn += n;
        for (size_t i = 0; i < n; i++) { a1 = (a1 + raw[o + i]) % 65521; a2 = (a2 + a1) % 65521; }
        o += n;
    }
    be(z + zn, a2 << 16 | a1); zn += 4;
    FILE *f = fopen(path, "wb");
    if (f) {
        static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
        uint8_t ih[13]; be(ih, w); be(ih + 4, h); ih[8] = 8; ih[9] = 2; ih[10] = ih[11] = ih[12] = 0;
        fwrite(sig, 1, 8, f); chunk(f, "IHDR", ih, 13); chunk(f, "IDAT", z, (uint32_t)zn); chunk(f, "IEND", NULL, 0);
        fclose(f);
    }
    free(raw); free(z);
}

void host_present_rgba(const uint32_t *px, int pitch, int w, int h) {
    static int n;
    n++;
    if (!dump_every || n % dump_every) return;
    { static int from = -1, to; if (from < 0) { const char *f = getenv("SO1_DUMPFROM"), *t = getenv("SO1_DUMPTO");
        from = f ? atoi(f) : 0; to = t ? atoi(t) : 1 << 30; }
      if (n < from || n > to) return; }
    char p[600];
    snprintf(p, sizeof p, "%s/frame_%05d.png", save_dir, n);
    write_png(p, px, pitch, w, h);
    if (getenv("SO1_DUMPALPHA")) {             /* the PSP stencil (framebuffer alpha) as grey */
        uint32_t *g = (uint32_t *)malloc((size_t)w * h * 4);
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            uint32_t a = px[(size_t)y * pitch + x] >> 24;
            g[(size_t)y * w + x] = 0xFF000000u | a | a << 8 | a << 16;
        }
        snprintf(p, sizeof p, "%s/alpha_%05d.png", save_dir, n);
        write_png(p, g, w, w, h);
        free(g);
    }
}

/* ---- audio output -------------------------------------------------------------------
   SO1_AUDIO=1 plays through the default device on Windows (waveOut); otherwise a clock
   drains the mixer at 44.1 kHz. SO1_WAV=file records the mixed output. */
void audio_mix(int16_t *out, int frames);
#include <pthread.h>
static FILE *g_wav;
static uint32_t g_wav_bytes;
static void wav_header(void) {
    uint8_t h[44] = { 'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 1,0, 2,0,
                      0x44,0xAC,0,0, 0x10,0xB1,2,0, 4,0, 16,0, 'd','a','t','a', 0,0,0,0 };
    uint32_t riff = 36 + g_wav_bytes;
    memcpy(h + 4, &riff, 4); memcpy(h + 40, &g_wav_bytes, 4);
    fseek(g_wav, 0, SEEK_SET); fwrite(h, 1, 44, g_wav); fseek(g_wav, 0, SEEK_END);
}
static void wav_write(const int16_t *pcm, int frames) {
    if (!g_wav) return;
    fwrite(pcm, 4, (size_t)frames, g_wav);
    g_wav_bytes += (uint32_t)frames * 4;
    if ((g_wav_bytes & 0x3FFFF) < (uint32_t)frames * 4) { wav_header(); fflush(g_wav); }
}
extern volatile int g_exit;
static void *audio_thread(void *arg) {
    (void)arg;
    static int16_t buf[1024 * 2];
#ifdef _WIN32
    const char *e = getenv("SO1_AUDIO");
    if (e && atoi(e)) {
        HWAVEOUT wo;
        WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0 };
        if (waveOutOpen(&wo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR) {
            enum { NB = 4, FR = 1024 };
            static int16_t bufs[NB][FR * 2];
            WAVEHDR hd[NB];
            memset(hd, 0, sizeof hd);
            for (int i = 0; i < NB; i++) { hd[i].lpData = (LPSTR)bufs[i]; hd[i].dwBufferLength = FR * 4; hd[i].dwFlags = WHDR_DONE; }
            while (!g_exit) {
                int fed = 0;
                for (int i = 0; i < NB; i++) if (hd[i].dwFlags & WHDR_DONE) {
                    if (hd[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(wo, &hd[i], sizeof hd[i]);
                    audio_mix(bufs[i], FR); wav_write(bufs[i], FR);
                    hd[i].dwFlags = 0;
                    waveOutPrepareHeader(wo, &hd[i], sizeof hd[i]);
                    waveOutWrite(wo, &hd[i], sizeof hd[i]);
                    fed = 1;
                }
                if (!fed) Sleep(2);
            }
            return NULL;
        }
    }
#endif
    uint64_t t0 = host_time_us(), done = 0;
    while (!g_exit) {
        host_sleep_us(5000);
        uint64_t due = (host_time_us() - t0) * 44100 / 1000000;
        while (done + 1024 <= due) { audio_mix(buf, 1024); wav_write(buf, 1024); done += 1024; }
        { static uint64_t nl = 5000000; if (host_time_us() - t0 >= nl) { nl += 5000000; void audio_stats(void); audio_stats();
            const char *d = getenv("SO1_MEMDUMP");   /* SO1_MEMDUMP=addr:size:file, written at each stats tick */
            uint32_t da, ds; char fn[260];
            if (d && sscanf(d, "%x:%x:%259s", &da, &ds, fn) == 3 && mem_valid(da) && mem_valid(da + ds - 1)) {
                char nm[300]; static int dn; if (strstr(fn, "%d")) snprintf(nm, sizeof nm, fn, dn++); else strcpy(nm, fn); FILE *f = fopen(nm, "wb"); if (f) { fwrite(MEMP(da), 1, ds, f); fclose(f); } } } }
    }
    return NULL;
}
void host_audio_start(void) {
    const char *w = getenv("SO1_WAV");
    if (w && (g_wav = fopen(w, "wb"))) wav_header();
    pthread_t th;
    pthread_create(&th, NULL, audio_thread, NULL);
    pthread_detach(th);
}

/* ---- save data: plain files under save/SAVEDATA, and an automatic slot pick ---- */
#include <sys/stat.h>
const char *host_sd_root(void) {
    static char root[600];
    if (!root[0]) { snprintf(root, sizeof root, "%s/SAVEDATA", save_dir); host_mkdir(root); }
    return root;
}
int host_sd_commit(int slot, const char *dir, const SdFile *files, int nfiles, const SdMeta *meta) {
    (void)slot;
    char path[800];
    snprintf(path, sizeof path, "%s/%s", host_sd_root(), dir);
    host_mkdir(path);
    for (int i = 0; i <= nfiles; i++) {
        const char *nm = i < nfiles ? files[i].name : "META.BIN";
        const void *d = i < nfiles ? files[i].data : meta;
        uint32_t n = i < nfiles ? files[i].size : (uint32_t)sizeof *meta;
        snprintf(path, sizeof path, "%s/%s/%s", host_sd_root(), dir, nm);
        FILE *f = fopen(path, "wb");
        if (!f) return -1;
        size_t w = fwrite(d, 1, n, f);
        fclose(f);
        if (w != n) return -1;
    }
    return 0;
}
#include <dirent.h>
#include <unistd.h>
/* SO1_SLOT=N picks slot N; otherwise save to the first empty slot, load or delete
   the newest */
static int g_sd_pick = -2;
static void sd_remove_dir(const char *dir) {
    char path[800];
    snprintf(path, sizeof path, "%s/%s", host_sd_root(), dir);
    DIR *d = opendir(path);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char f[1100]; snprintf(f, sizeof f, "%s/%s", path, e->d_name);
        remove(f);
    }
    if (d) closedir(d);
    rmdir(path);
}
void host_sd_dialog_start(int kind, int n, const char (*dirs)[32], const uint8_t *exists) {
    const char *e = getenv("SO1_SLOT");
    int pick = -1, load = kind != SD_DLG_SAVE;
    if (e) pick = atoi(e);
    else if (!load) { for (int i = 0; i < n && pick < 0; i++) if (!exists[i]) pick = i; if (pick < 0) pick = 0; }
    else {
        time_t best = 0;
        for (int i = 0; i < n; i++) {
            if (!exists[i]) continue;
            char path[800]; struct stat st;
            snprintf(path, sizeof path, "%s/%s/META.BIN", host_sd_root(), dirs[i]);
            if (stat(path, &st) == 0 && (pick < 0 || st.st_mtime >= best)) { best = st.st_mtime; pick = i; }
        }
    }
    if (pick >= n || (load && pick >= 0 && !exists[pick])) pick = -1;
    LOG("SAVE: %s picks slot %d (%s)\n", kind == SD_DLG_SAVE ? "save" : kind == SD_DLG_LOAD ? "load" : "delete", pick, pick >= 0 ? dirs[pick] : "cancel");
    if (kind == SD_DLG_DELETE && pick >= 0) sd_remove_dir(dirs[pick]);
    g_sd_pick = pick;
}
int host_sd_dialog_poll(void) { int r = g_sd_pick; g_sd_pick = -2; return r; }
int host_sd_dialog_work(int *pick) { (void)pick; return 0; }   /* PC picks at once: no dialog to keep open */
void host_sd_dialog_result(int ok) { (void)ok; }
int host_sd_ready(void) { return 1; }
void host_sd_recover(void) { }
void host_sd_message(const char *text) { LOG("SAVE: message: %s\n", text); g_sd_pick = -1; }
int host_sd_list(char (*names)[40], int max) {
    DIR *d = opendir(host_sd_root());
    struct dirent *e;
    int n = 0;
    while (d && n < max && (e = readdir(d))) if (e->d_name[0] != '.') snprintf(names[n++], 40, "%s", e->d_name);
    if (d) closedir(d);
    return n;
}

int host_dialog_active(void) { return 0; }

/* ---- movies: no H.264 decoder here, so a test picture: the count in binary blocks, a
   moving bar. SO1_MPEGDUMP=<file> collects the video stream for checking. */
int host_avc_open(int w, int h) { (void)w; (void)h; return 0; }
void host_avc_close(void) { }
int host_avc_decode(const uint8_t *au, uint32_t n, uint8_t *dst, uint32_t pitch) {
    static uint32_t k; k++;
    const char *d = getenv("SO1_MPEGDUMP");
    if (d) { FILE *f = fopen(d, "ab"); if (f) { fwrite(au, 1, n, f); fclose(f); } }
    for (uint32_t y = 0; y < 272; y++) for (uint32_t x = 0; x < 480; x++) {
        const uint32_t on = y < 32 ? (k >> (x >> 5) & 1) : x / 8 == k % 60;
        ((uint32_t *)(void *)dst)[y * pitch + x] = on ? 0xFFFFFFFFu : 0xFF000000u | (y / 2) << 8 | x / 2;
    }
    return 1;
}

void *host_guest_memory(size_t size) { return calloc(1, size); }
