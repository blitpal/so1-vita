/* Runtime internals shared by the runtime modules. */
#pragma once
#include "cpu.h"
#include <stdio.h>
#include <stdarg.h>

typedef struct { uint32_t addr; GuestFn fn; } FuncEntry;
typedef struct { uint32_t stub; uint32_t nid; const char *lib; } HleImport;

extern const FuncEntry func_table[];
extern const int func_table_count;
extern const HleImport hle_imports[];
extern const int hle_import_count;
extern const uint32_t guest_entry;

GuestFn rt_lookup(uint32_t addr);

/* ---- logging ------------------------------------------------------------------- */
void log_init(const char *path);
void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) logf_(__VA_ARGS__)
void fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
extern int g_log_hle;
/* profiling build: what the GE thread (slot 0) and the draw workers (1, 2) are doing,
   counted by the sampler in kernel.c */
#ifdef SO1_PROF
extern volatile int g_phase[3];
#define PHASE(slot, p) (g_phase[slot] = (p))
#define PHASE_SAVE(slot, p) int ph_old_ = g_phase[slot]; g_phase[slot] = (p)
#define PHASE_RESTORE(slot) (g_phase[slot] = ph_old_)
#else
#define PHASE(slot, p) ((void)0)
#define PHASE_SAVE(slot, p) ((void)0)
#define PHASE_RESTORE(slot) ((void)0)
#endif

/* ---- memory ---------------------------------------------------------------------- */
#define VRAM_BASE 0x04000000u
#define VRAM_SIZE 0x00200000u
extern uint8_t *g_vram;
#define VRAM_TRACKED 0x001A0000u       /* the three 512x272 pictures; the game keeps plain data above them */
#define GMEM_SIZE ((VRAM_BASE & GMASK) + VRAM_SIZE)   /* RAM, a hole, VRAM */
void *host_guest_memory(size_t size);   /* zeroed */
void mem_init(void);
int mem_load_elf(const char *path, uint32_t *gp_out);
uint32_t mem_alloc(uint32_t size, int high, const char *name);   /* returns guest addr or 0 */
int mem_free(uint32_t addr);
uint32_t mem_block_size(uint32_t addr);
uint32_t mem_free_total(void);
static inline int mem_valid(uint32_t a) {
    uint32_t o = (a & 0x1FFFFFFFu);
    return (o - RAM_BASE < RAM_SIZE) || (o - VRAM_BASE < 0x00800000u) || (o - 0x10000u < 0x4000u);
}
static inline char *gstr(uint32_t a) { return a ? (char *)MEMP(a) : NULL; }

/* ---- host ----------------------------------------------------------------------- */
const char *host_data_dir(void);     /* folder with BOOT.BIN, so1pack.bin, movie/ */
const char *host_save_dir(void);     /* log, rescued saves; PC: also the saves. Vita: the same as host_data_dir() */
uint64_t host_time_us(void);         /* monotonic */
void host_sleep_us(uint64_t us);
uint32_t host_buttons(void);         /* PSP button mask */
void host_analog(uint8_t *x, uint8_t *y);
int host_rstick(void);               /* right stick, left to right: 0..255 */
int read_rstick(void);               /* the same, or what a test script says */
void host_audio_start(void);          /* starts the thread that drains the audio mixer */
void host_present_rgba(const uint32_t *px, int pitch, int w, int h);  /* RGBA8888 frame */

/* save data (savedata.c on top of these) */
#define SD_MAX_SLOTS 64
typedef struct { char title[128], subtitle[128], detail[1024]; } SdMeta;   /* UTF-8 */
typedef struct { const char *name; const void *data; uint32_t size; } SdFile;
const char *host_sd_root(void);       /* folder holding one folder per save */
int host_sd_list(char (*names)[40], int max);   /* folder names under the root */
/* write a save's files and META.BIN into root/dir; slot is its place in the game's list (-1: none) */
int host_sd_commit(int slot, const char *dir, const SdFile *files, int nfiles, const SdMeta *meta);
/* pick a slot to save to or load from (dirs[i] is slot i's folder); poll: -2 running, -1 cancelled, else slot */
enum { SD_DLG_SAVE, SD_DLG_LOAD, SD_DLG_DELETE };
/* kind is SD_DLG_*; a delete dialog removes the chosen save itself */
void host_sd_dialog_start(int kind, int n, const char (*dirs)[32], const uint8_t *exists);
int host_sd_dialog_poll(void);
/* a save/load slot was picked and the dialog waits for the work: returns 1 and the slot
   once; after doing it, host_sd_dialog_result shows "completed" (ok) or closes */
int host_sd_dialog_work(int *pick);
void host_sd_dialog_result(int ok);
int host_sd_ready(void);              /* can the save folder be read at all? */
void host_sd_recover(void);           /* it cannot: connect to the system's save data again */
void host_sd_message(const char *text);   /* a message with OK; host_sd_dialog_poll reports its end */
int hle_savedata(Ctx *c, uint32_t nid);

/* ---- kernel (threads etc.) ------------------------------------------------------ */
void kernel_init(uint32_t gp);
void kernel_run_main(uint32_t entry, const char *argp);
int kernel_current_id(void);
void kernel_poll(Ctx *c);              /* deliver timers/vblank, maybe reschedule */
void kernel_vblank_wait(Ctx *c, int cb);
uint32_t kernel_vcount(void);
void kernel_trigger_subintr(int intr, int sub, uint32_t arg);
void kernel_run_guest(Ctx *c, uint32_t fn, int nargs, const uint32_t *args); /* nested call */
void kernel_check_callbacks(Ctx *c);
void kernel_notify_callback(int id, uint32_t arg);
int kernel_exiting(void);

/* thread-manager HLE (kernel.c) */
int hle_threadman(Ctx *c, uint32_t nid);
int hle_intr(Ctx *c, uint32_t nid);

/* other HLE modules */
int hle_io(Ctx *c, uint32_t nid);
int hle_ge(Ctx *c, uint32_t nid);
int hle_display(Ctx *c, uint32_t nid);
int hle_audio(Ctx *c, uint32_t nid);
int hle_misc(Ctx *c, uint32_t nid);
int hle_media(Ctx *c, uint32_t nid);
void ge_init(void);
void io_init(void);

/* kernel object waiting, used by io.c and others */
typedef int (*WaitCheck)(void *arg);
int kernel_wait(Ctx *c, WaitCheck check, void *arg, int64_t timeout_us, int cb);
void kernel_wake_check(void);
/* run fn(arg) on a helper host thread while the calling guest thread waits, so other
   guest threads run meanwhile (file reads, decoding: work that blocks the caller on a PSP) */
void kernel_block(Ctx *c, void (*fn)(void *), void *arg);
void input_script_parse(const char *s);   /* test input: "vcount:BUTTON[+BUTTON]:frames,..." */
uint32_t input_script_buttons(void);          /* re-evaluate waiting threads */

#define A0 R(4)
#define A1 R(5)
#define A2 R(6)
#define A3 R(7)
#define T0 R(8)
#define T1 R(9)
#define T2 R(10)
#define T3 R(11)
#define RET(x) (R(2) = (uint32_t)(x))
#define RET64(x) do { uint64_t _r = (uint64_t)(x); R(2) = (uint32_t)_r; R(3) = (uint32_t)(_r >> 32); } while (0)

/* PSP error codes */
#define SCE_KERNEL_ERROR_UNKNOWN_THID 0x80020198
#define SCE_KERNEL_ERROR_UNKNOWN_SEMID 0x80020199
#define SCE_KERNEL_ERROR_UNKNOWN_EVFID 0x8002019A
#define SCE_KERNEL_ERROR_WAIT_TIMEOUT 0x800201A8
#define SCE_KERNEL_ERROR_WAIT_CANCEL 0x800201A9
#define SCE_KERNEL_ERROR_WAIT_DELETE 0x800201B5
#define SCE_KERNEL_ERROR_SEMA_ZERO 0x800201AD
#define SCE_KERNEL_ERROR_EVF_COND 0x800201AF
#define SCE_KERNEL_ERROR_NO_MEMORY 0x80020190
#define SCE_KERNEL_ERROR_ILLEGAL_SIZE 0x800201BC
