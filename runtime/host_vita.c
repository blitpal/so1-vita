/* PS Vita host. Game files go in ux0:data/so1/ (BOOT.BIN, so1pack.bin, movie/);
   the log and settings (env.txt) are in ux0:data/so1/save/; the saves are the system's own save data
   (savedata0:, that is ux0:user/00/savedata/SOFD00001), which goes when the game is deleted. */
#include "runtime.h"
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/ctrl.h>
#include <psp2/io/stat.h>
#include <psp2/io/fcntl.h>
#include <psp2/power.h>
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <string.h>
#include <stdlib.h>

int _newlib_heap_size_user = 128 * 1024 * 1024;

static void set_clocks(void);
void host_init(int argc, char **argv) {
    (void)argc; (void)argv;
    sceIoMkdir("ux0:data/so1", 0777);
    sceIoMkdir("ux0:data/so1/save", 0777);
    /* debug settings: ux0:data/so1/save/env.txt holds KEY=VAL lines, as argv on PC */
    SceUID fd = sceIoOpen("ux0:data/so1/save/env.txt", SCE_O_RDONLY, 0);
    if (fd >= 0) {
        static char buf[4096];
        int n = sceIoRead(fd, buf, sizeof buf - 1);
        sceIoClose(fd);
        buf[n > 0 ? n : 0] = 0;
        for (char *line = strtok(buf, "\r\n"); line; line = strtok(NULL, "\r\n")) {
            char *eq = strchr(line, '=');
            if (eq) { *eq = 0; setenv(line, eq + 1, 1); }
        }
    }
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    set_clocks();
}
static void set_clocks(void) {
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
}

void kernel_host_vblank(void);
extern volatile int g_exit;
static SceUID g_vbl_ev = -1;
static int vblank_main(SceSize args, void *argp) {
    (void)args; (void)argp;
    while (!g_exit) {
        if (sceDisplayWaitVblankStart() < 0) sceKernelDelayThread(16000);
        if (g_vbl_ev >= 0) sceKernelSetEventFlag(g_vbl_ev, 1);
        kernel_host_vblank();
    }
    return 0;
}
/* the next vblank, or 50 ms at most */
void host_vblank_wait(void) {
    const uint32_t v = (uint32_t)sceDisplayGetVcount();
    if (g_vbl_ev < 0) { sceDisplayWaitVblankStart(); return; }
    for (int i = 0; i < 3; i++) {
        SceUInt us = 25000; unsigned int got;
        sceKernelWaitEventFlag(g_vbl_ev, 1, SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR, &got, &us);
        if ((uint32_t)sceDisplayGetVcount() != v) return;     /* else a vblank from before the call */
    }
}
/* sleep and wake-up, for the log; the clocks asked for at the start are asked for again */
static void set_clocks(void);
static int power_cb(int id, int count, int arg, void *u) {
    (void)id; (void)count; (void)u;
    uint32_t kernel_vcount(void);
    LOG("power: event %08X at vblank %u\n", (unsigned)arg, kernel_vcount());
    if (arg & (0x20000 | 0x40000)) set_clocks();              /* resuming, resume complete */
    return 0;
}
static int power_main(SceSize args, void *argp) {
    (void)args; (void)argp;
    SceUID cb = sceKernelCreateCallback("so1_power", 0, power_cb, NULL);
    if (cb >= 0) scePowerRegisterCallback(cb);
    while (!g_exit) sceKernelDelayThreadCB(1000000);
    return 0;
}
void host_vblank_start(void) {
    g_vbl_ev = sceKernelCreateEventFlag("so1_vblank", 0, 0, NULL);
    SceUID p = sceKernelCreateThread("so1_power", power_main, 0x10000100, 0x2000, 0, 0, NULL);
    if (p >= 0) sceKernelStartThread(p, 0, NULL);
    SceUID t = sceKernelCreateThread("so1_vblank", vblank_main, 0x40, 0x4000, 0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
}

const char *host_data_dir(void) { return "ux0:data/so1"; }
const char *host_save_dir(void) { return "ux0:data/so1/save"; }

uint64_t host_time_us(void) { return sceKernelGetProcessTimeWide(); }
void host_sleep_us(uint64_t us) { sceKernelDelayThread((SceUInt)us); }

/* test runs: ux0:data/so1/save/input.txt holds a scripted input string, as SO1_INPUT on PC */
static void load_input_script(void) {
    static char buf[4096];
    SceUID fd = sceIoOpen("ux0:data/so1/save/input.txt", SCE_O_RDONLY, 0);
    if (fd < 0) return;
    int n = sceIoRead(fd, buf, sizeof buf - 1);
    sceIoClose(fd);
    if (n <= 0) return;
    buf[n] = 0;
    input_script_parse(buf);
}

/* While a system dialog is open its presses must not reach the game, nor the press
   that closed it: the game sees nothing until every button has been released. */
int host_dialog_active(void);
static int input_blocked(uint32_t pressed) {
    static int held;
    if (host_dialog_active()) { held = 1; return 1; }
    if (held && pressed) return 1;
    held = 0;
    return 0;
}

uint32_t host_buttons(void) {
    static int init;
    if (!init) { init = 1; load_input_script(); }
    SceCtrlData d;
    sceCtrlPeekBufferPositive(0, &d, 1);
    uint32_t b = 0, v = d.buttons;
    /* Vita and PSP share these bit positions */
    b |= v & (SCE_CTRL_SELECT | SCE_CTRL_START | SCE_CTRL_UP | SCE_CTRL_RIGHT | SCE_CTRL_DOWN | SCE_CTRL_LEFT |
              SCE_CTRL_TRIANGLE | SCE_CTRL_CIRCLE | SCE_CTRL_CROSS | SCE_CTRL_SQUARE);
    if (v & (SCE_CTRL_LTRIGGER | SCE_CTRL_L1)) b |= 0x100;   /* PSP L/R */
    if (v & (SCE_CTRL_RTRIGGER | SCE_CTRL_R1)) b |= 0x200;
    if (input_blocked(b)) return 0;
    return b | input_script_buttons();
}

void host_analog(uint8_t *x, uint8_t *y) {
    SceCtrlData d;
    sceCtrlPeekBufferPositive(0, &d, 1);
    *x = d.lx; *y = d.ly;
    if (host_dialog_active()) *x = *y = 128;
}
int host_rstick(void) {
    SceCtrlData d;
    if (host_dialog_active() || sceCtrlPeekBufferPositive(0, &d, 1) < 1) return 128;
    return d.rx;
}

/* two 960x544 display buffers in CDRAM; frames are copied in (software renderer) */
static uint32_t *g_disp[2];
static int g_disp_cur;
static void disp_init(void) {
    for (int i = 0; i < 2; i++) {
        SceUID b = sceKernelAllocMemBlock("so1_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 2 * 1024 * 1024, NULL);
        if (b < 0) return;
        sceKernelGetMemBlockBase(b, (void **)&g_disp[i]);
        memset(g_disp[i], 0, 960 * 544 * 4);
    }
}

void host_present_rgba(const uint32_t *px, int pitch, int w, int h) {
    if (!g_disp[0]) { disp_init(); if (!g_disp[0]) return; }
    uint32_t *d = g_disp[g_disp_cur];
    int cw = w < 960 ? w : 960, ch = h < 544 ? h : 544;
    for (int y = 0; y < ch; y++) memcpy(d + y * 960, px + (size_t)y * pitch, (size_t)cw * 4);
    SceDisplayFrameBuf fb = { sizeof fb, d, 960, SCE_DISPLAY_PIXELFORMAT_A8B8G8R8, 960, 544 };
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    g_disp_cur ^= 1;
}

/* ---- audio output: one stereo 44.1 kHz port fed from the mixer ---------------------- */
#include <psp2/audioout.h>
void audio_mix(int16_t *out, int frames);
static int audio_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    static int16_t buf[2][1024 * 2];
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, 1024, 44100, SCE_AUDIO_OUT_MODE_STEREO);
    LOG("AUDIO: port %d\n", port);
    if (port < 0) return 0;
    int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
    uint64_t t0 = host_time_us(), next_log = 5000000;
    int peak = 0; unsigned blocks = 0;
    for (int i = 0;; i ^= 1) {
        audio_mix(buf[i], 1024);
        for (int k = 0; k < 2048; k++) { int v = buf[i][k] < 0 ? -buf[i][k] : buf[i][k]; if (v > peak) peak = v; }
        int r = sceAudioOutOutput(port, buf[i]);
        blocks++;
        if (host_time_us() - t0 >= next_log) {
            LOG("AUDIO: %u blocks (%.1f s of audio) in %.1f s, peak %d, last ret %d\n", blocks,
                blocks * 1024 / 44100.0, (host_time_us() - t0) / 1e6, peak, r);
            next_log += 5000000; peak = 0;
            { void audio_stats(void); audio_stats(); }
        }
    }
    return 0;
}
void host_audio_start(void) {
    SceUID th = sceKernelCreateThread("so1_audio", audio_thread, 64, 0x4000, 0, 0, NULL);
    if (th >= 0) sceKernelStartThread(th, 0, NULL);
}

/* ---- save data: the system's save data (savedata0:) and its save/load dialog ---- */
#include <psp2/apputil.h>
#include <psp2/io/dirent.h>
#include <psp2/common_dialog.h>
#include <psp2/message_dialog.h>
#include <pthread.h>

/* SceSaveDataDialog types: VitaSDK has the functions but no header (layouts as in
   Vita3K's dialog/types.h and emuenv/app_util.h) */
typedef struct { const char *title, *iconPath; void *iconBuf; SceSize iconBufSize; SceUInt8 reserved[32]; } SdEmptyParam;
typedef struct { SceUInt32 id, status; int userParam; SdEmptyParam *emptyParam; } SdSlot;
typedef struct {
    SceUInt32 status; char title[64], subTitle[128], detail[512], iconPath[64];
    int userParam; SceSize sizeKiB; SceDateTime modifiedTime; SceUInt8 reserved[48];
} SdSlotParam;
typedef struct { SceUInt32 id; SdSlotParam *slotParam; SceUInt8 reserved[32]; } SdFileSlot;
typedef struct { const char *dataPath; const void *buf; SceSize bufSize; uint32_t pad; SceOff offset; int mode; SceUInt8 reserved[36]; } SdSaveItem;
typedef struct { const SdSlot *slotList; SceUInt32 slotListSize, focusPos, focusId; const char *listTitle; SceUInt32 itemStyle; SceUInt8 reserved[28]; } SdListParam;
typedef struct { SceUInt32 sysMsgType; SceInt32 value; SdSlot targetSlot; SceUInt8 reserved[32]; } SdSysMsgParam;
typedef struct {
    SceUInt32 sdkVersion; SceCommonDialogParam commonParam; SceUInt32 mode, dispType;
    void *fixedParam; SdListParam *listParam; void *userMsgParam; SdSysMsgParam *sysMsgParam;
    void *errorCodeParam, *progressBarParam, *slotConfParam; SceUInt32 flag; void *userdata; SceUInt8 reserved[32];
} SdDialogParam;
typedef struct { SceInt32 mode, result, buttonId, slotId; void *slotInfo, *userdata; SceUInt8 reserved[32]; } SdDialogResult;
int sceSaveDataDialogInit(const SdDialogParam *param);
int sceSaveDataDialogGetStatus(void);
int sceSaveDataDialogGetResult(SdDialogResult *result);
int sceSaveDataDialogTerm(void);
int sceSaveDataDialogGetSubStatus(void);
int sceSaveDataDialogContinue(const SdDialogParam *param);
typedef struct { SceUInt32 flag; SceUInt8 reserved[36]; } SdFinishParam;
int sceSaveDataDialogFinish(const SdFinishParam *param);
_Static_assert(sizeof(SdSlotParam) == 844, "slot param");
_Static_assert(sizeof(SdSaveItem) == 64, "save item");
enum { DLG_MODE_LIST = 2, DLG_MODE_SYSMSG = 4, DLG_TYPE_SAVE = 1, DLG_TYPE_LOAD = 2, DLG_TYPE_DELETE = 3,
       DLG_SYSMSG_NODATA = 1, DLG_SYSMSG_CONFIRM = 2, DLG_SYSMSG_FINISHED = 6, DLG_SYSMSG_OVERWRITE = 3, DLG_BUTTON_YES = 1, DLG_FOCUS_DATALATEST = 6, DLG_FOCUS_EMPTYHEAD = 2 };

const char *host_sd_root(void) { return "savedata0:"; }

static int g_apputil;
static void apputil_init(void) {
    if (g_apputil) return;
    SceAppUtilInitParam ip; SceAppUtilBootParam bp;
    memset(&ip, 0, sizeof ip); memset(&bp, 0, sizeof bp);
    int r = sceAppUtilInit(&ip, &bp);
    g_apputil = r >= 0;
    LOG("SAVE: sceAppUtilInit %08X\n", r);
}
int host_sd_ready(void) {
    SceUID d = sceIoDopen(host_sd_root());
    if (d < 0) { LOG("SAVE: savedata0: cannot be opened, %08X\n", d); return 0; }
    sceIoDclose(d);
    return 1;
}
void host_sd_recover(void) {
    if (g_apputil) { int r = sceAppUtilShutdown(); LOG("SAVE: sceAppUtilShutdown %08X\n", r); }
    g_apputil = 0;
    host_sleep_us(200000);
    apputil_init();
}

/* The slot's picture: the PSP save icon at the size Vita lists use (160x90, the game's own
   ICON0.PNG is 144x80), from the package; every save keeps a copy as SLOT.PNG. */
#define SLOT_ICON "SLOT.PNG"
static uint8_t g_icon[32768];
static int slot_icon(void) {             /* its size, 0 if missing */
    static int size = -1;
    if (size < 0) {
        SceUID f = sceIoOpen("app0:saveicon.png", SCE_O_RDONLY, 0);
        size = f >= 0 ? sceIoRead(f, g_icon, sizeof g_icon) : 0;
        if (f >= 0) sceIoClose(f);
        if (size <= 0 || size == (int)sizeof g_icon) { LOG("SAVE: no slot icon (%d)\n", size); size = 0; }
    }
    return size;
}
/* saves made by earlier versions: give them the icon */
static void slot_icon_upgrade(int slot, const char *dir) {
    SdSlotParam sp;
    const int n = slot_icon();
    if (!n || sceAppUtilSaveDataSlotGetParam((unsigned)slot, (void *)&sp, NULL) < 0 || strstr(sp.iconPath, SLOT_ICON)) return;
    char path[96];
    snprintf(path, sizeof path, "%s/" SLOT_ICON, dir);
    SdSaveItem it;
    memset(&it, 0, sizeof it);
    it.dataPath = path; it.buf = g_icon; it.bufSize = (SceSize)n;
    SceSize need = 0;
    int r = sceAppUtilSaveDataDataSave(NULL, (void *)&it, 1, NULL, &need), r2 = -1;
    if (r >= 0) {
        snprintf(sp.iconPath, sizeof sp.iconPath, "savedata0:%s", path);
        r2 = sceAppUtilSaveDataSlotSetParam((unsigned)slot, (void *)&sp, NULL);
    }
    LOG("SAVE: icon added to slot %d: %08X %08X\n", slot, r, r2);
}

int host_sd_commit(int slot, const char *dir, const SdFile *files, int nfiles, const SdMeta *meta) {
    apputil_init();
    static char paths[9][96];
    SdSaveItem it[9];
    int n = 0;
    memset(it, 0, sizeof it);
    snprintf(paths[n], sizeof paths[n], "%s", dir);
    it[n].dataPath = paths[n]; it[n].mode = 2; n++;                  /* the folder */
    for (int i = 0; i <= nfiles && n < 8; i++, n++) {
        snprintf(paths[n], sizeof paths[n], "%s/%s", dir, i < nfiles ? files[i].name : "META.BIN");
        it[n].dataPath = paths[n];
        it[n].buf = i < nfiles ? files[i].data : meta;
        it[n].bufSize = i < nfiles ? files[i].size : sizeof *meta;
        it[n].mode = 0;
    }
    const int icon = slot_icon();
    if (icon) {
        snprintf(paths[n], sizeof paths[n], "%s/" SLOT_ICON, dir);
        it[n].dataPath = paths[n]; it[n].buf = g_icon; it[n].bufSize = (SceSize)icon; n++;
    }
    static SdSlotParam sp;
    memset(&sp, 0, sizeof sp);
    snprintf(sp.title, sizeof sp.title, "%s", meta->title);
    snprintf(sp.subTitle, sizeof sp.subTitle, "%s", meta->subtitle);
    snprintf(sp.detail, sizeof sp.detail, "%s", meta->detail);
    for (int i = 0; i < nfiles; i++)
        if (!strcmp(files[i].name, "ICON0.PNG")) snprintf(sp.iconPath, sizeof sp.iconPath, "savedata0:%s/ICON0.PNG", dir);
    if (icon) snprintf(sp.iconPath, sizeof sp.iconPath, "savedata0:%s/" SLOT_ICON, dir);
    SdFileSlot fs;
    memset(&fs, 0, sizeof fs);
    fs.id = (SceUInt32)slot; fs.slotParam = &sp;
    if (slot >= 0) {
        SdSlotParam old;
        if (sceAppUtilSaveDataSlotGetParam((unsigned)slot, (void *)&old, NULL) < 0)
            sceAppUtilSaveDataSlotCreate((unsigned)slot, (void *)&sp, NULL);
    }
    SceSize need = 0;
    int r = sceAppUtilSaveDataDataSave(slot >= 0 ? (void *)&fs : NULL, (void *)it, (unsigned)n, NULL, &need);
    if (r < 0) LOG("SAVE: DataSave %08X (needs %u KiB)\n", r, (unsigned)need);
    return r < 0 ? -1 : 0;
}

/* The dialog is driven from the present thread (host_dialog_frame, once per frame,
   after the frame is drawn and before it is queued for display); the game thread
   only posts a request and polls the outcome. */
static pthread_mutex_t g_dlg_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_dlg_req, g_dlg_state, g_dlg_kind, g_dlg_n, g_dlg_out = -2, g_dlg_pick;
static char g_dlg_dirs[SD_MAX_SLOTS][32];
static uint8_t g_dlg_exist[SD_MAX_SLOTS];
static SdSlot g_dlg_slots[SD_MAX_SLOTS];
/* LIST: picking a slot; CONFIRM: a yes/no question about g_dlg_pick; NOTICE: a message
   with only OK that ends the dialog; WORKING: a save/load slot was picked and the game
   is writing/reading it; DONEMSG: "saving/loading/deletion complete"; CLOSING: Finish sent;
   TEXT: our own message, in the system's message dialog */
enum { DLG_IDLE, DLG_LIST, DLG_CONFIRM, DLG_NOTICE, DLG_DONEMSG, DLG_CLOSING, DLG_WORKING, DLG_TEXT };
static int g_dlg_pending;            /* outcome reported once the dialog has closed */
static int g_dlg_work = -1;          /* WORKING: the slot the game has not taken yet */
static const char *g_dlg_text;       /* a message to open */
static int g_dlg_msg;                /* WORKING: 1 = done, show "completed"; 2 = failed, close */

void host_sd_dialog_start(int kind, int n, const char (*dirs)[32], const uint8_t *exists) {
    apputil_init();
    for (int i = 0; i < n && i < SD_MAX_SLOTS; i++) if (exists[i]) slot_icon_upgrade(i, dirs[i]);
    pthread_mutex_lock(&g_dlg_lock);
    g_dlg_kind = kind; g_dlg_n = n > SD_MAX_SLOTS ? SD_MAX_SLOTS : n;
    memcpy(g_dlg_exist, exists, (size_t)g_dlg_n);
    memcpy(g_dlg_dirs, dirs, sizeof g_dlg_dirs[0] * (size_t)g_dlg_n);
    g_dlg_out = -2; g_dlg_req = 1;
#if defined SO1_PROF || defined SO1_AUTOTEST
    if (getenv("SO1_AUTOLOAD") && kind != SD_DLG_SAVE && kind != SD_DLG_DELETE)     /* scripted runs: the first save, no dialog */
        for (int i = 0; i < g_dlg_n; i++) if (exists[i]) { g_dlg_out = i; g_dlg_req = 0; break; }
#endif
    pthread_mutex_unlock(&g_dlg_lock);
}
void host_sd_message(const char *text) {
    pthread_mutex_lock(&g_dlg_lock);
    g_dlg_out = -2; g_dlg_text = text;
    pthread_mutex_unlock(&g_dlg_lock);
}
int host_sd_dialog_poll(void) {
    pthread_mutex_lock(&g_dlg_lock);
    int r = g_dlg_out;
    if (r != -2) g_dlg_out = -2;
    pthread_mutex_unlock(&g_dlg_lock);
    return r;
}
int host_sd_dialog_work(int *pick) {
    pthread_mutex_lock(&g_dlg_lock);
    int r = g_dlg_state == DLG_WORKING && g_dlg_work >= 0;
    if (r) { *pick = g_dlg_work; g_dlg_work = -1; }
    pthread_mutex_unlock(&g_dlg_lock);
    return r;
}
void host_sd_dialog_result(int ok) {
    pthread_mutex_lock(&g_dlg_lock);
    if (g_dlg_state == DLG_WORKING) g_dlg_msg = ok ? 1 : 2;
    pthread_mutex_unlock(&g_dlg_lock);
}
int host_dialog_active(void) { return g_dlg_req || g_dlg_text || g_dlg_state != DLG_IDLE; }

static void dlg_param(SdDialogParam *p, int mode) {
    memset(p, 0, sizeof *p);
    p->sdkVersion = PSP2_SDK_VERSION;
    _sceCommonDialogSetMagicNumber(&p->commonParam);
    p->mode = (SceUInt32)mode;
    p->dispType = g_dlg_kind == SD_DLG_LOAD ? DLG_TYPE_LOAD : g_dlg_kind == SD_DLG_DELETE ? DLG_TYPE_DELETE : DLG_TYPE_SAVE;
}
/* what the dialog shows for a slot that has no save (or no longer has one) */
static SdEmptyParam *empty_slot(const char *title) {
    static SdEmptyParam e;
    memset(&e, 0, sizeof e);
    e.title = title; e.iconBufSize = (SceSize)slot_icon(); e.iconBuf = e.iconBufSize ? g_icon : NULL;
    return &e;
}
/* a system message on the next screen of the open dialog */
static int dlg_message(int type, int slot) {
    static SdSysMsgParam mp;
    memset(&mp, 0, sizeof mp);
    mp.sysMsgType = (SceUInt32)type;
    mp.targetSlot.id = (SceUInt32)slot;
    if (type == DLG_SYSMSG_FINISHED && g_dlg_kind == SD_DLG_DELETE) mp.targetSlot.emptyParam = empty_slot("Deleted");
    else if (type == DLG_SYSMSG_CONFIRM && g_dlg_kind == SD_DLG_SAVE) mp.targetSlot.emptyParam = empty_slot("New Saved Data");
    SdDialogParam p;
    dlg_param(&p, DLG_MODE_SYSMSG);
    p.sysMsgParam = &mp;
    return sceSaveDataDialogContinue(&p);
}
/* remove a save: every file in its folder, the folder, then its slot */
static void sd_delete(int slot, const char *dir) {
    static char paths[16][96];
    SceAppUtilSaveDataRemoveItem it[16];
    int n = 0;
    memset(it, 0, sizeof it);
    char root[64]; snprintf(root, sizeof root, "savedata0:%s", dir);
    SceUID d = sceIoDopen(root);
    SceIoDirent e;
    while (d >= 0 && n < 15 && sceIoDread(d, &e) > 0) {
        if (e.d_name[0] == '.') continue;
        snprintf(paths[n], sizeof paths[n], "%s/%s", dir, e.d_name);
        it[n].dataPath = paths[n]; it[n].mode = SCE_APPUTIL_SAVEDATA_DATA_REMOVE_MODE_NO_SLOT; n++;
    }
    if (d >= 0) sceIoDclose(d);
    snprintf(paths[n], sizeof paths[n], "%s", dir);
    it[n].dataPath = paths[n]; it[n].mode = SCE_APPUTIL_SAVEDATA_DATA_REMOVE_MODE_NO_SLOT; n++;
    int r = sceAppUtilSaveDataDataRemove(NULL, it, (unsigned)n, NULL);
    int r2 = sceAppUtilSaveDataSlotDelete((unsigned)slot, NULL);
    LOG("SAVE: removed %s (%d items) %08X, slot %d %08X\n", dir, n, r, slot, r2);
}
static void dlg_done(int out) { g_dlg_state = DLG_IDLE; g_dlg_out = out; }

void host_dialog_frame(void *color, void *depth, void *sync) {
    pthread_mutex_lock(&g_dlg_lock);
    if (g_dlg_text && g_dlg_state == DLG_IDLE) {
        static SceMsgDialogUserMessageParam up;
        SceMsgDialogParam p;
        sceMsgDialogParamInit(&p);
        memset(&up, 0, sizeof up);
        up.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_OK;
        up.msg = (const SceChar8 *)g_dlg_text;
        p.mode = SCE_MSG_DIALOG_MODE_USER_MSG;
        p.userMsgParam = &up;
        int r = sceMsgDialogInit(&p);
        LOG("SAVE: message dialog init %08X: %s\n", r, g_dlg_text);
        g_dlg_text = NULL;
        if (r < 0) dlg_done(-1); else g_dlg_state = DLG_TEXT;
    }
    if (g_dlg_req) {                       /* open the slot list */
        g_dlg_req = 0;
        int n = 0;
        for (int i = 0; i < g_dlg_n; i++) {
            if (g_dlg_kind != SD_DLG_SAVE && !g_dlg_exist[i]) continue;
            /* a slot without a save is listed as "New Saved Data" (save lists only) */
            g_dlg_slots[n].id = (SceUInt32)i; g_dlg_slots[n].status = 0; g_dlg_slots[n].userParam = 0;
            g_dlg_slots[n].emptyParam = g_dlg_kind == SD_DLG_SAVE && !g_dlg_exist[i] ? empty_slot("New Saved Data") : NULL;
            n++;
        }
        if (n == 0) {                      /* nothing to load: the system's "no saved data" message */
            static SdSysMsgParam mp;
            memset(&mp, 0, sizeof mp);
            mp.sysMsgType = DLG_SYSMSG_NODATA;
            SdDialogParam p;
            dlg_param(&p, DLG_MODE_SYSMSG);
            p.sysMsgParam = &mp;
            int r = sceSaveDataDialogInit(&p);
            LOG("SAVE: no-data dialog init %08X\n", r);
            if (r < 0) dlg_done(-1); else g_dlg_state = DLG_NOTICE;   /* OK only closes it */
            g_dlg_pick = -1;
            pthread_mutex_unlock(&g_dlg_lock);
            return;
        }
        static SdListParam lp;
        memset(&lp, 0, sizeof lp);
        lp.slotList = g_dlg_slots; lp.slotListSize = (SceUInt32)n;
        lp.focusPos = g_dlg_kind != SD_DLG_SAVE ? DLG_FOCUS_DATALATEST : DLG_FOCUS_EMPTYHEAD;
        SdDialogParam p;
        dlg_param(&p, DLG_MODE_LIST);
        p.listParam = &lp;
        int r = sceSaveDataDialogInit(&p);
        LOG("SAVE: dialog init %08X (%d slots)\n", r, n);
        if (r < 0) dlg_done(-1); else g_dlg_state = DLG_LIST;
    }
    if (g_dlg_state == DLG_WORKING && g_dlg_msg) {   /* the game is done with the slot */
        int ok = g_dlg_msg == 1;
        g_dlg_msg = 0;
        if (ok && dlg_message(DLG_SYSMSG_FINISHED, g_dlg_pending) >= 0) g_dlg_state = DLG_DONEMSG;
        else {
            SdFinishParam fp;
            memset(&fp, 0, sizeof fp);
            g_dlg_state = DLG_CLOSING;
            sceSaveDataDialogFinish(&fp);
        }
    }
    if (g_dlg_state != DLG_IDLE) {
        SceCommonDialogUpdateParam up;
        memset(&up, 0, sizeof up);
        up.renderTarget.colorFormat = SCE_GXM_COLOR_FORMAT_A8B8G8R8;
        up.renderTarget.surfaceType = SCE_GXM_COLOR_SURFACE_LINEAR;
        up.renderTarget.width = 960; up.renderTarget.height = 544; up.renderTarget.strideInPixels = 960;
        up.renderTarget.colorSurfaceData = color;
        up.renderTarget.depthSurfaceData = depth;
        up.displaySyncObject = (SceGxmSyncObject *)sync;
        sceCommonDialogUpdate(&up);
        if (g_dlg_state == DLG_TEXT) {
            if (sceMsgDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_FINISHED) {
                sceMsgDialogTerm();
                LOG("SAVE: message closed\n");
                dlg_done(-1);
            }
            pthread_mutex_unlock(&g_dlg_lock);
            return;
        }
        /* A button press ends the current screen (sub-status finished): read the result,
           then show the next screen (Continue) or close the dialog (Finish). The dialog
           has closed once the main status is finished. */
        int st = sceSaveDataDialogGetStatus(), sub = sceSaveDataDialogGetSubStatus();
        if (st == SCE_COMMON_DIALOG_STATUS_FINISHED) {
            SdDialogResult res;
            memset(&res, 0, sizeof res);
            sceSaveDataDialogGetResult(&res);
            sceSaveDataDialogTerm();
            LOG("SAVE: dialog closed (state %d, result %d)\n", g_dlg_state, res.result);
            dlg_done(g_dlg_state == DLG_CLOSING ? g_dlg_pending : -1);
        } else if (sub == SCE_COMMON_DIALOG_STATUS_FINISHED && g_dlg_state != DLG_CLOSING && g_dlg_state != DLG_WORKING) {
            SdDialogResult res;
            memset(&res, 0, sizeof res);
            sceSaveDataDialogGetResult(&res);
            int ok = res.result == SCE_COMMON_DIALOG_RESULT_OK;
            LOG("SAVE: dialog screen %d result %d button %d slot %d\n", g_dlg_state, res.result, res.buttonId, res.slotId);
            int next = -1, cont = 0;
            if (g_dlg_state == DLG_LIST) {
                int sl = res.slotId;
                if (ok && sl >= 0 && sl < g_dlg_n) {
                    /* "load / save / delete this?", or "overwrite?" for a used save slot,
                       as Vita games ask; then "... complete." with OK (DLG_WORKING) */
                    int ask = g_dlg_kind == SD_DLG_SAVE && g_dlg_exist[sl] ? DLG_SYSMSG_OVERWRITE : DLG_SYSMSG_CONFIRM;
                    g_dlg_pick = sl;
                    if (ask && dlg_message(ask, sl) >= 0) { g_dlg_state = DLG_CONFIRM; cont = 1; }
                    else if (g_dlg_kind != SD_DLG_DELETE) next = sl;
                }
            } else if (g_dlg_state == DLG_CONFIRM && ok && res.buttonId == DLG_BUTTON_YES && g_dlg_pick >= 0 && g_dlg_pick < g_dlg_n) {
                next = g_dlg_pick;
                if (g_dlg_kind == SD_DLG_DELETE) {
                    sd_delete(next, g_dlg_dirs[next]);
                    if (dlg_message(DLG_SYSMSG_FINISHED, next) >= 0) { g_dlg_state = DLG_DONEMSG; g_dlg_pending = next; cont = 1; }
                }
            } else if (g_dlg_state == DLG_DONEMSG) next = g_dlg_pending;
            if (!cont && next >= 0 && g_dlg_state != DLG_DONEMSG && g_dlg_kind != SD_DLG_DELETE) {
                /* save/load: keep the dialog open while the game does it, then say so */
                g_dlg_state = DLG_WORKING; g_dlg_work = next; g_dlg_pending = next; g_dlg_msg = 0;
                cont = 1;
            }
            if (!cont) {
                SdFinishParam fp;
                memset(&fp, 0, sizeof fp);
                g_dlg_pending = next;
                g_dlg_state = DLG_CLOSING;
                sceSaveDataDialogFinish(&fp);
            }
        }
    }
    pthread_mutex_unlock(&g_dlg_lock);
}

/* sceIoDopen directly: newlib's opendir makes vita-elf-create crash on this binary */
int host_sd_list(char (*names)[40], int max) {
    SceUID d = sceIoDopen("savedata0:");
    if (d < 0) return 0;
    SceIoDirent e;
    int n = 0;
    while (n < max && sceIoDread(d, &e) > 0) if (e.d_name[0] != '.') snprintf(names[n++], 40, "%s", e.d_name);
    sceIoDclose(d);
    return n;
}

/* ---- movies: the H.264 decoder in hardware ---------------------------------------------
   It writes to physically contiguous, uncached memory; the picture is then copied into
   the game's buffer, row by row with wide loads (about 30 pictures a second). */
#include <malloc.h>
#include <psp2/videodec.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/sysmem.h>
#include <arm_neon.h>
static struct { int lib, made; SceUID blk; SceAvcdecCtrl ctl; uint8_t *pic, *es; uint32_t es_cap; } g_avc = { 0, 0, -1, { 0, { 0, 0 } }, 0, 0, 0 };
#define AVC_PIC (512 * 272 * 4)
void host_avc_close(void) {
    if (g_avc.made) sceAvcdecDeleteDecoder(&g_avc.ctl);
    if (g_avc.lib) sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
    if (g_avc.blk >= 0) sceKernelFreeMemBlock(g_avc.blk);
    g_avc.made = g_avc.lib = 0; g_avc.blk = -1; g_avc.pic = NULL;
}
int host_avc_open(int w, int h) {
    static int mod;
    int r;
    if (!mod) { mod = 1; r = sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC); LOG("AVC: module %08X\n", r); }
    host_avc_close();
    SceVideodecQueryInitInfoHwAvcdec in; memset(&in, 0, sizeof in);
    in.size = sizeof in; in.horizontal = (uint32_t)w; in.vertical = (uint32_t)h; in.numOfRefFrames = 4; in.numOfStreams = 1;
    r = sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &in);
    if (r < 0) { LOG("AVC: init failed %08X\n", r); return -1; }
    g_avc.lib = 1;
    SceAvcdecQueryDecoderInfo q = { (uint32_t)w, (uint32_t)h, 4 };
    SceAvcdecDecoderInfo di = { 0 };
    r = sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &q, &di);
    if (r < 0) { LOG("AVC: query failed %08X\n", r); host_avc_close(); return -1; }
    const uint32_t fm = (di.frameMemSize + 0xFFF) & ~0xFFFu, sz = (fm + AVC_PIC + 0xFFFFF) & ~0xFFFFFu;
    g_avc.blk = sceKernelAllocMemBlock("so1_avc", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, sz, NULL);
    if (g_avc.blk < 0) {
        LOG("AVC: %u bytes of contiguous memory: %08X; trying video memory\n", sz, g_avc.blk);
        g_avc.blk = sceKernelAllocMemBlock("so1_avc", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, sz, NULL);
    }
    void *base = NULL;
    if (g_avc.blk < 0 || sceKernelGetMemBlockBase(g_avc.blk, &base) < 0) { LOG("AVC: no memory %08X\n", g_avc.blk); host_avc_close(); return -1; }
    g_avc.ctl.handle = 0; g_avc.ctl.frameBuf.pBuf = base; g_avc.ctl.frameBuf.size = di.frameMemSize;
    r = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &g_avc.ctl, &q);
    if (r < 0) { LOG("AVC: create failed %08X\n", r); host_avc_close(); return -1; }
    g_avc.made = 1; g_avc.pic = (uint8_t *)base + fm;
    LOG("AVC: decoder ready, %u bytes\n", sz);
    return 0;
}
/* one row of luma and one of interleaved U, V (BT.601, full range: the game's
   movies are flagged so) to RGBA */
static void nv12_row(uint32_t *d, const uint8_t *ly, const uint8_t *uv, int w) {
    const uint8x8_t c128 = vdup_n_u8(128);
    for (int x = 0; x < w; x += 16) {
        const uint8x16_t y = vld1q_u8(ly + x);
        const uint8x8x2_t c = vld2_u8(uv + x);
        const int16x8_t u = vshlq_n_s16(vreinterpretq_s16_u16(vsubl_u8(c.val[0], c128)), 7);
        const int16x8_t v = vshlq_n_s16(vreinterpretq_s16_u16(vsubl_u8(c.val[1], c128)), 7);
        const int16x8_t rv = vqrdmulhq_n_s16(v, 22970), bu = vqrdmulhq_n_s16(u, 29032);   /* 1.402, 1.772; 6 fraction bits */
        const int16x8_t gc = vaddq_s16(vqrdmulhq_n_s16(u, 5638), vqrdmulhq_n_s16(v, 11700));   /* 0.344, 0.714 */
        const int16x8x2_t r2 = vzipq_s16(rv, rv), g2 = vzipq_s16(gc, gc), b2 = vzipq_s16(bu, bu);
        for (int h = 0; h < 2; h++) {
            const int16x8_t l = vreinterpretq_s16_u16(vshll_n_u8(h ? vget_high_u8(y) : vget_low_u8(y), 6));
            const uint8x8x4_t o = { { vqrshrun_n_s16(vqaddq_s16(l, r2.val[h]), 6), vqrshrun_n_s16(vqsubq_s16(l, g2.val[h]), 6),
                                      vqrshrun_n_s16(vqaddq_s16(l, b2.val[h]), 6), vdup_n_u8(255) } };
            vst4_u8((uint8_t *)(d + x + h * 8), o);
        }
    }
}
int host_avc_decode(const uint8_t *au, uint32_t n, uint8_t *dst, uint32_t pitch) {
    static int yuv = 1;                        /* 0: the decoder refused it, take its own RGBA */
    if (!g_avc.made) return 0;
    if (g_avc.es_cap < n) {                    /* the decoder may read a little past the end */
        free(g_avc.es); g_avc.es_cap = (n + 0xFFFF) & ~0xFFFFu; g_avc.es = (uint8_t *)memalign(256, g_avc.es_cap + 256);
        if (!g_avc.es) { g_avc.es_cap = 0; return 0; }
    }
    memcpy(g_avc.es, au, n); memset(g_avc.es + n, 0, 64);
    SceAvcdecAu a; memset(&a, 0, sizeof a);
    a.pts.upper = a.pts.lower = a.dts.upper = a.dts.lower = 0xFFFFFFFFu;
    a.es.pBuf = g_avc.es; a.es.size = n;
    SceAvcdecPicture p; memset(&p, 0, sizeof p);
    p.size = sizeof p;
    p.frame.frameWidth = 480; p.frame.frameHeight = 272;
    p.frame.pPicture[0] = g_avc.pic;
again:
    if (yuv) {
        p.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER;
        p.frame.framePitch = 480; p.frame.opt.rgba.alpha = 0;
        p.frame.pPicture[1] = g_avc.pic + 480 * 272;
    } else {
        p.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_RGBA8888;
        p.frame.framePitch = 512; p.frame.opt.rgba.alpha = 255;
    }
    SceAvcdecPicture *pp = &p;
    SceAvcdecArrayPicture arr = { 0, 1, &pp };
    const uint64_t t0 = host_time_us();
    const int r = sceAvcdecDecode(&g_avc.ctl, &a, &arr);
    const uint64_t t1 = host_time_us();
    static uint32_t cnt, bad, none; static uint64_t td, tc;
    if (r < 0 && yuv && !cnt) { yuv = 0; LOG("AVC: no YUV output (%08X), trying RGBA\n", r); goto again; }
    if (r < 0) { if (bad++ < 5) LOG("AVC: decode of %u bytes failed %08X\n", n, r); return 0; }
    if (!arr.numOfOutput) { none++; return 0; }
    if (yuv) for (int y = 0; y < 272; y++)
        nv12_row((uint32_t *)(void *)(dst + (size_t)y * pitch * 4), g_avc.pic + y * 480, g_avc.pic + (272 + y / 2) * 480, 480);
    else
    for (int y = 0; y < 272; y++) {
        const uint32_t *s = (const uint32_t *)(const void *)(g_avc.pic + y * 2048);
        uint32_t *d = (uint32_t *)(void *)(dst + (size_t)y * pitch * 4);
        for (int x = 0; x < 480; x += 16) {
            __builtin_prefetch(d + x + 32, 1);
            const uint32x4x2_t q0 = { { vld1q_u32(s + x), vld1q_u32(s + x + 4) } }, q1 = { { vld1q_u32(s + x + 8), vld1q_u32(s + x + 12) } };
            vst1q_u32(d + x, q0.val[0]); vst1q_u32(d + x + 4, q0.val[1]); vst1q_u32(d + x + 8, q1.val[0]); vst1q_u32(d + x + 12, q1.val[1]);
        }
    }
    td += t1 - t0; tc += host_time_us() - t1;
    if (!(++cnt & 255)) { LOG("AVC: %u pictures, %u late, %u bad; decoding %u us, copying %u us each\n", cnt, none, bad, (unsigned)(td >> 8), (unsigned)(tc >> 8)); td = tc = 0; }
    return 1;
}

/* the guest's memory: a block of its own, so that the heap need not hold its hole */
void *host_guest_memory(size_t size) {
    void *p = NULL;
    SceUID b = sceKernelAllocMemBlock("so1_guest", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (SceSize)((size + 0xFFFFF) & ~(size_t)0xFFFFF), NULL);
    if (b < 0 || sceKernelGetMemBlockBase(b, &p) < 0) { LOG("guest memory: %u bytes failed %08X\n", (unsigned)size, b); return NULL; }
    memset(p, 0, size);
    SceKernelFreeMemorySizeInfo f; memset(&f, 0, sizeof f); f.size = sizeof f;
    if (sceKernelGetFreeMemorySize(&f) >= 0) LOG("guest memory at %p; still free: %d KB main, %d KB video, %d KB contiguous\n", p, f.size_user / 1024, f.size_cdram / 1024, f.size_phycont / 1024);
    return p;
}
