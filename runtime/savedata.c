/* sceUtilitySavedata: PSP saves kept as one folder each (gameName + saveName, e.g.
   ULUS10374SO10003) under host_sd_root(), holding the game's data file, ICON0.PNG
   and META.BIN (the text the PSP shows in its save list). Writing goes through
   host_sd_commit, so on the Vita it lands in the system's save data, and the list
   modes (pick a slot to save to / load from) use host_sd_dialog_*: the Vita's own
   save data dialog there, an automatic pick on PC.

   Status follows the PSP utility: 2 while visible, 3 once finished, 4 after
   ShutdownStart, then 0 when the game has read it. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* SceUtilitySavedataParam offsets */
enum {
    P_RESULT = 28, P_MODE = 48, P_GAME = 60, P_SAVE = 76, P_LIST = 96, P_FILE = 100,
    P_DBUF = 116, P_DBUFSIZE = 120, P_DSIZE = 124, P_SFO = 128,
    P_ICON0 = 0x584, P_FOCUS = 0x5C8, P_IDLIST = 0x5F4,
};
enum { SFO_TITLE = 0, SFO_SDTITLE = 0x80, SFO_DETAIL = 0x100 };
#define ERR_LOAD_NODATA 0x80110307u
#define ERR_SAVE_FAILED 0x8011038Bu   /* "access error" */
#define ERR_DELETE_NODATA 0x80110347u
#define ERR_DELETE_FAILED 0x80110343u   /* "memory stick access error" */
#define RESULT_CANCEL 1u

static int sd_status;
static uint32_t sd_param, sd_mode;
static int sd_dialog;                 /* a list dialog is running */
static int sd_worked;                 /* its pick was acted on while it stayed open */
static int sd_nslots, sd_nodata;     /* load/delete with no saves: the dialog only says so */
static char sd_names[SD_MAX_SLOTS][20];  /* save names offered by the game */
static uint8_t sd_exist[SD_MAX_SLOTS];

static void gcopy(char *dst, uint32_t src, int n) {
    int i = 0;
    for (; i < n - 1 && mem_valid(src + i) && RD8(src + i); i++) dst[i] = (char)RD8(src + i);
    dst[i] = 0;
}
static void dir_of(char *dst, size_t n, uint32_t p, const char *save) {
    char game[16]; gcopy(game, p + P_GAME, 14);
    snprintf(dst, n, "%s%s", game, save);
}
static void path_of(char *dst, size_t n, const char *dir, const char *file) {
    snprintf(dst, n, "%s/%s/%s", host_sd_root(), dir, file);
}
static int dir_exists(const char *dir) {
    char p[256]; snprintf(p, sizeof p, "%s/%s/META.BIN", host_sd_root(), dir);
    struct stat st; return stat(p, &st) == 0;
}

/* ---- when the save folder cannot be reached --------------------------------------------
   On the Vita the system's save data (savedata0:) has been seen to stop answering in a
   running game (after sleep, 2026-12-20): every slot looked empty and saving failed. A
   restart brings it back. So: "all saves gone" is never taken for "no saves"; the
   connection is made again and retried; if that fails too, the game's save goes to a
   rescue file in the log folder (rescue0.sav ...), the user is told, and the next start
   puts it in a free slot. Test: SO1_SDFAIL=1 (folder unreachable), =2 (writing fails). */
#define RESCUES 10
typedef struct { char magic[8], file[16]; uint32_t size, icon; SdMeta meta; } RescueHdr;
static char sd_known[SD_MAX_SLOTS][64];      /* saves seen in this run */
static int sd_nknown, sd_fail = -1;
static const char *sd_msg;                   /* to show before the game goes on */
static int sd_message;                       /* only a message is up: the result is set already */
static int sd_rescue = -1;                   /* this run's rescue file */
static int imported;                         /* rescue files were looked for */
static const char MSG_RESCUED[] = "The system's saved data can't be accessed. Your progress was kept in a temporary file: "
    "restart the game and it will appear as a new save.";
static const char MSG_LOST[] = "The game could not be saved. Do not close it yet: try saving again.";
static const char MSG_UNREADABLE[] = "The system's saved data can't be accessed. Restart the game to load your saves.";

static int fail_mode(void) {
    if (sd_fail < 0) { const char *e = getenv("SO1_SDFAIL"); sd_fail = e ? atoi(e) : 0; }
    return sd_fail;
}
static void know(const char *dir) {
    for (int i = 0; i < sd_nknown; i++) if (!strcmp(sd_known[i], dir)) return;
    if (sd_nknown < SD_MAX_SLOTS) snprintf(sd_known[sd_nknown++], sizeof sd_known[0], "%s", dir);
}
static void forget(const char *dir) {
    for (int i = 0; i < sd_nknown; i++) if (!strcmp(sd_known[i], dir)) {
        sd_nknown--;
        if (i != sd_nknown) memcpy(sd_known[i], sd_known[sd_nknown], sizeof sd_known[0]);
        return;
    }
}
static int reachable_now(void) {
    static int ever;
    if (fail_mode() == 1) return 0;
    if (!host_sd_ready()) return !ever && !sd_nknown;    /* a new install may have no folder yet */
    ever = 1;
    for (int i = 0; i < sd_nknown; i++) if (dir_exists(sd_known[i])) return 1;
    if (sd_nknown) LOG("SAVE: none of the %d saves seen earlier can be found\n", sd_nknown);
    return !sd_nknown;
}
static int sd_reachable(void) {
    if (reachable_now()) return 1;
    for (int i = 0; i < 2; i++) {
        host_sd_recover();
        if (reachable_now()) { LOG("SAVE: save data reachable again\n"); return 1; }
    }
    LOG("SAVE: save data NOT reachable\n");
    return 0;
}
static int commit(int slot, const char *dir, const SdFile *fl, int nf, const SdMeta *m) {
    if (fail_mode()) return -1;
    return host_sd_commit(slot, dir, fl, nf, m);
}
static void rescue_path(char *dst, size_t n, int i, const char *ext) { snprintf(dst, n, "%s/rescue%d.%s", host_save_dir(), i, ext); }
static int rescue_write(const SdFile *fl, int nf, const SdMeta *m) {
    char path[300], tmp[300]; struct stat st;
    if (sd_rescue < 0) {                         /* never over one left by an earlier run */
        int i = 0;
        for (; i < RESCUES; i++) { rescue_path(path, sizeof path, i, "sav"); if (stat(path, &st)) break; }
        if (i == RESCUES) { LOG("SAVE: no room for another rescue file\n"); return -1; }
        sd_rescue = i;
    }
    rescue_path(path, sizeof path, sd_rescue, "sav");
    rescue_path(tmp, sizeof tmp, sd_rescue, "tmp");
    static RescueHdr h;
    memset(&h, 0, sizeof h);
    memcpy(h.magic, "SO1RESC1", 8);
    snprintf(h.file, sizeof h.file, "%s", fl[0].name);
    h.size = fl[0].size; h.icon = nf > 1 ? fl[1].size : 0; h.meta = *m;
    FILE *f = fopen(tmp, "wb");
    int ok = f && fwrite(&h, sizeof h, 1, f) == 1 && fwrite(fl[0].data, 1, h.size, f) == h.size &&
             (!h.icon || fwrite(fl[1].data, 1, h.icon, f) == h.icon);
    if (f && fclose(f)) ok = 0;
    if (ok) { remove(path); ok = rename(tmp, path) == 0; }
    LOG("SAVE: rescue copy %s: %s\n", path, ok ? "written" : "FAILED");
    return ok ? 0 : -1;
}
/* at the start of a run: put rescued saves in free slots (names <game><SO1>0000 .. 0029) */
static void rescue_import(const char *game, const char *prefix) {
    char path[300]; struct stat st;
    int n = 0;
    for (; n < RESCUES; n++) { rescue_path(path, sizeof path, n, "sav"); if (stat(path, &st)) break; }
    while (n-- > 0) {                            /* last first, so what is left stays 0..n */
        rescue_path(path, sizeof path, n, "sav");
        static RescueHdr h;
        uint8_t *d = NULL;
        FILE *f = fopen(path, "rb");
        int ok = f && fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, "SO1RESC1", 8) && h.size <= 1u << 20 && h.icon <= 1u << 20 &&
                 (d = (uint8_t *)malloc(h.size + h.icon + 1)) && fread(d, 1, h.size + h.icon, f) == h.size + h.icon;
        if (f) fclose(f);
        int slot = 0; char dir[64];
        for (; slot < 30; slot++) { snprintf(dir, sizeof dir, "%s%s%04d", game, prefix, slot); if (!dir_exists(dir)) break; }
        if (ok && slot < 30) {
            h.file[sizeof h.file - 1] = 0;
            SdFile fl[2] = { { h.file, d, h.size }, { "ICON0.PNG", d + h.size, h.icon } };
            ok = commit(slot, dir, fl, h.icon ? 2 : 1, &h.meta) >= 0 && dir_exists(dir);
        } else ok = 0;
        free(d);
        LOG("SAVE: rescued save %s -> %s: %s\n", path, dir, ok ? "restored" : "NOT restored, file kept");
        if (!ok) return;
        remove(path);
    }
}

/* load the game's data file of a save into its buffer */
static uint32_t do_load(uint32_t p, const char *save) {
    char dir[64], file[16], path[256];
    dir_of(dir, sizeof dir, p, save);
    gcopy(file, p + P_FILE, 14);
    path_of(path, sizeof path, dir, file);
    FILE *f = fopen(path, "rb");
    if (!f) { LOG("SAVE: no %s\n", path); return ERR_LOAD_NODATA; }
    uint32_t buf = RD32(p + P_DBUF), cap = RD32(p + P_DBUFSIZE), n = 0;
    if (mem_valid(buf) && cap && mem_valid(buf + cap - 1)) n = (uint32_t)fread(MEMP(buf), 1, cap, f);
    fclose(f);
    WR32(p + P_DSIZE, n);
    /* hand the save's text back too, as the PSP does */
    SdMeta m;
    snprintf(path, sizeof path, "%s/%s/META.BIN", host_sd_root(), dir);
    if ((f = fopen(path, "rb"))) {
        if (fread(&m, sizeof m, 1, f) == 1) {
            for (int i = 0; i < 0x80 && m.subtitle[i]; i++) WR8(p + P_SFO + SFO_SDTITLE + i, (uint8_t)m.subtitle[i]);
        }
        fclose(f);
    }
    LOG("SAVE: loaded %s/%s, %u bytes\n", dir, file, n);
    return 0;
}

/* save NULL: the save folder cannot be reached, go straight to the rescue file */
static uint32_t do_save(uint32_t p, int slot, const char *save) {
    char dir[64], file[16];
    dir_of(dir, sizeof dir, p, save ? save : "(none)");
    gcopy(file, p + P_FILE, 14);
    SdMeta m; memset(&m, 0, sizeof m);
    gcopy(m.title, p + P_SFO + SFO_TITLE, 0x80);
    gcopy(m.subtitle, p + P_SFO + SFO_SDTITLE, 0x80);
    gcopy(m.detail, p + P_SFO + SFO_DETAIL, 0x400);
    SdFile fl[2];
    int nf = 0;
    uint32_t buf = RD32(p + P_DBUF), size = RD32(p + P_DSIZE);
    if (!mem_valid(buf) || (size && !mem_valid(buf + size - 1))) return ERR_SAVE_FAILED;
    fl[nf].name = file; fl[nf].data = MEMP(buf); fl[nf].size = size; nf++;
    uint32_t ib = RD32(p + P_ICON0), isz = RD32(p + P_ICON0 + 8);
    if (ib && isz && mem_valid(ib) && mem_valid(ib + isz - 1)) { fl[nf].name = "ICON0.PNG"; fl[nf].data = MEMP(ib); fl[nf].size = isz; nf++; }
    int r = save ? commit(slot, dir, fl, nf, &m) : -1;
    if (r < 0 && save) { host_sd_recover(); r = commit(slot, dir, fl, nf, &m); }
    LOG("SAVE: saved %s/%s (%u bytes, slot %d) -> %d\n", dir, file, size, slot, r);
    if (r >= 0) know(dir);
    else {
        r = rescue_write(fl, nf, &m);
        sd_msg = r < 0 ? MSG_LOST : MSG_RESCUED;
    }
    return r < 0 ? ERR_SAVE_FAILED : 0;
}

/* seconds since 1970 (UTC) -> year, month, day, hour, minute, second. Done by hand:
   localtime() drags in newlib's time zone code, which vita-elf-create crashes on */
static void civil(int64_t t, int *o) {
    int64_t days = t / 86400, rem = t % 86400;
    if (rem < 0) { rem += 86400; days--; }
    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    int64_t doe = days - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int d = (int)(doy - (153 * mp + 2) / 5 + 1), m = (int)(mp < 10 ? mp + 3 : mp - 9);
    o[0] = (int)(yoe + era * 400 + (m <= 2)); o[1] = m; o[2] = d;
    o[3] = (int)(rem / 3600); o[4] = (int)(rem / 60 % 60); o[5] = (int)(rem % 60);
}

/* mode 11: the saves whose names match the game's pattern ("SO1*") */
static void do_list(uint32_t p) {
    uint32_t idl = RD32(p + P_IDLIST);
    if (!mem_valid(idl)) { WR32(p + P_RESULT, 0); return; }
    uint32_t max = RD32(idl), ent = RD32(idl + 8), n = 0;
    char game[16], pat[24];
    gcopy(game, p + P_GAME, 14);
    gcopy(pat, p + P_SAVE, 20);
    size_t gl = strlen(game), pl = strcspn(pat, "*");
    static char names[SD_MAX_SLOTS * 4][40];
    if (sd_reachable() && !imported) {
        char prefix[24]; snprintf(prefix, sizeof prefix, "%.*s", (int)pl, pat);
        imported = 1;
        rescue_import(game, prefix);
    }
    int nn = host_sd_list(names, SD_MAX_SLOTS * 4);
    for (int k = 0; k < nn && n < max; k++) {
        const char *nm = names[k];
        if (strncmp(nm, game, gl) || strncmp(nm + gl, pat, pl) || !dir_exists(nm)) continue;
        know(nm);
        uint32_t o = ent + n * 72;
        if (!mem_valid(o + 71)) break;
        char path[256]; struct stat st;
        snprintf(path, sizeof path, "%s/%s/META.BIN", host_sd_root(), nm);
        int64_t t = stat(path, &st) == 0 ? (int64_t)st.st_mtime : 0;
        int dt[6]; civil(t, dt);
        WR32(o, 0x11FF);
        for (int k2 = 0; k2 < 3; k2++) {          /* ctime, atime, mtime */
            uint32_t q = o + 4 + k2 * 16;
            for (int f = 0; f < 6; f++) WR16(q + f * 2, (uint32_t)dt[f]);
            WR32(q + 12, 0);
        }
        const char *sv = nm + gl;                 /* the save name without the game name */
        size_t sl = strlen(sv);
        for (size_t i = 0; i < 20; i++) WR8(o + 52 + (uint32_t)i, i < sl ? (uint8_t)sv[i] : 0);
        n++;
    }
    WR32(idl + 4, n);
    WR32(p + P_RESULT, 0);
    LOG("SAVE: list %s%s: %u saves\n", game, pat, n);
}

/* modes 4/5/7: the game's list of save names; the dialog picks one */
static int start_list_dialog(uint32_t p, int kind) {
    uint32_t lp = RD32(p + P_LIST);
    sd_message = 0; sd_msg = NULL;
    if (!sd_reachable()) {               /* no list: it would show every slot as empty */
        WR32(p + P_RESULT, kind == SD_DLG_SAVE ? do_save(p, -1, NULL) : RESULT_CANCEL);
        const char *t = kind == SD_DLG_SAVE && sd_msg ? sd_msg : MSG_UNREADABLE;
        sd_msg = NULL; sd_message = 1;
        host_sd_message(t);
        return 1;
    }
    sd_nslots = 0;
    for (; sd_nslots < SD_MAX_SLOTS && mem_valid(lp + sd_nslots * 20) && RD8(lp + sd_nslots * 20); sd_nslots++) {
        gcopy(sd_names[sd_nslots], lp + sd_nslots * 20, 20);
        char dir[64]; dir_of(dir, sizeof dir, p, sd_names[sd_nslots]);
        sd_exist[sd_nslots] = (uint8_t)dir_exists(dir);
        if (sd_exist[sd_nslots]) know(dir);
    }
    int any = 0;
    for (int i = 0; i < sd_nslots; i++) any |= sd_exist[i];
    LOG("SAVE: %s dialog, %d slots, %s\n", kind == SD_DLG_SAVE ? "save" : kind == SD_DLG_LOAD ? "load" : "delete", sd_nslots, any ? "some used" : "all empty");
    if (!sd_nslots) return 0;
    sd_nodata = kind != SD_DLG_SAVE && !any;
    char dirs[SD_MAX_SLOTS][32];
    for (int i = 0; i < sd_nslots; i++) dir_of(dirs[i], sizeof dirs[i], p, sd_names[i]);
    host_sd_dialog_start(kind, sd_nslots, (const char (*)[32])dirs, sd_exist);
    return 1;
}

/* the dialog has closed: act on the choice */
static void finish_list_dialog(int pick) {
    uint32_t p = sd_param;
    if (sd_nodata) { WR32(p + P_RESULT, sd_mode == 7 ? ERR_DELETE_NODATA : ERR_LOAD_NODATA); return; }
    if (pick < 0 || pick >= sd_nslots) { WR32(p + P_RESULT, RESULT_CANCEL); return; }
    if (sd_mode == 7) {                                 /* the host removed it */
        char dir[64]; dir_of(dir, sizeof dir, p, sd_names[pick]);
        int gone = !dir_exists(dir);
        if (gone) forget(dir);
        LOG("SAVE: delete %s: %s\n", sd_names[pick], gone ? "done" : "FAILED, still there");
        WR32(p + P_RESULT, gone ? 0 : ERR_DELETE_FAILED);
        return;
    }
    for (int i = 0; i < 20; i++) WR8(p + P_SAVE + i, (uint8_t)sd_names[pick][i]);
    WR32(p + P_RESULT, sd_mode == 4 ? do_load(p, sd_names[pick]) : do_save(p, pick, sd_names[pick]));
}

static void poll_dialog(void) {
    if (!sd_dialog) return;
    int pick;
    if (host_sd_dialog_work(&pick)) {             /* save/load now, the dialog shows the outcome */
        finish_list_dialog(pick);
        sd_worked = 1;
        host_sd_dialog_result(RD32(sd_param + P_RESULT) == 0 && !sd_msg);   /* "completed" only if it is */
        return;
    }
    int r = host_sd_dialog_poll();
    if (r == -2) return;
    if (!sd_worked && !sd_message) finish_list_dialog(r);
    sd_worked = 0;
    if (sd_msg) {                                 /* the save went wrong: say so, then finish */
        const char *t = sd_msg;
        sd_msg = NULL; sd_message = 1;
        host_sd_message(t);
        return;
    }
    sd_message = 0;
    sd_dialog = 0;
    sd_status = 3;
}

void savedata_selftest_start(void);
int hle_savedata(Ctx *c, uint32_t nid) {
    savedata_selftest_start();
    switch (nid) {
    case 0x50C4CD57: {                                  /* SavedataInitStart(params) */
        uint32_t p = A0, mode = RD32(p + P_MODE);
        char save[24]; gcopy(save, p + P_SAVE, 20);
        sd_param = p; sd_mode = mode;
        LOG("SavedataInitStart mode %u save %s\n", mode, save);
        sd_status = 3;                                  /* most modes finish at once */
        switch (mode) {
        case 0: case 2: WR32(p + P_RESULT, do_load(p, save)); break;        /* (auto)load */
        case 1: case 3: WR32(p + P_RESULT, do_save(p, -1, save)); break;    /* (auto)save */
        case 4: case 5: case 7:                                             /* list load / save / delete */
            if (start_list_dialog(p, mode == 4 ? SD_DLG_LOAD : mode == 5 ? SD_DLG_SAVE : SD_DLG_DELETE)) { sd_dialog = 1; sd_worked = 0; sd_status = 2; }
            else WR32(p + P_RESULT, mode == 4 ? ERR_LOAD_NODATA : mode == 7 ? ERR_DELETE_NODATA : ERR_SAVE_FAILED);
            break;
        case 11: do_list(p); break;
        default: LOG("SAVE: mode %u not supported\n", mode); WR32(p + P_RESULT, ERR_LOAD_NODATA); break;
        }
        RET(0); return 1;
    }
    case 0x8874DBE0: {                                  /* SavedataGetStatus */
        poll_dialog();
        int st = sd_status;
        if (st == 4) sd_status = 0;
        RET((uint32_t)st); return 1;
    }
    case 0xD4B95FFB: poll_dialog(); RET(0); return 1;   /* SavedataUpdate */
    case 0x9790B33C: sd_status = 4; RET(0); return 1;   /* SavedataShutdownStart */
    }
    return 0;
}

/* ---- self-test: SO1_SDTEST=1 runs the save, load, list and delete paths through the
   entry points above with a made-up save (ULUS10374SDTEST0/1) once the title screen is
   up, and logs "SDTEST PASS/FAIL" per check. On PC the picks come from SO1_SLOT; on the
   Vita the real dialogs open and each step logs which buttons to press. It refuses to
   run while the game has saves of its own, so their slots are never touched. Its
   data lives in the PSP kernel area (0x08400000), which the game never uses. */
#include <pthread.h>
enum { T_P = 0x08400000, T_LIST = 0x08401000, T_BUF = 0x08402000, T_IDL = 0x08403000, T_ENT = 0x08403100, T_SIZE = 256 };
static int t_fail, t_pass;
static void t_check(const char *what, int ok) {
    LOG("SDTEST %s: %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) t_pass++; else t_fail++;
}
static void t_str(uint32_t a, const char *s, int n) { for (int i = 0; i < n; i++) WR8(a + i, i < (int)strlen(s) ? (uint8_t)s[i] : 0); }
static void t_param(uint32_t mode, const char *save, uint8_t fill) {
    memset(MEMP(T_P), 0, 0x800);
    WR32(T_P, 0x640);
    WR32(T_P + P_MODE, mode);
    t_str(T_P + P_GAME, "ULUS10374", 13);
    t_str(T_P + P_SAVE, save, 20);
    t_str(T_P + P_FILE, "TEST.BIN", 13);
    memset(MEMP(T_LIST), 0, 0x100);
    t_str(T_LIST, "SDTEST0", 20); t_str(T_LIST + 20, "SDTEST1", 20);
    WR32(T_P + P_LIST, T_LIST);
    for (int i = 0; i < T_SIZE; i++) WR8(T_BUF + i, (uint8_t)(fill + i));
    WR32(T_P + P_DBUF, T_BUF); WR32(T_P + P_DBUFSIZE, T_SIZE); WR32(T_P + P_DSIZE, T_SIZE);
    t_str(T_P + P_SFO + SFO_TITLE, "STAR OCEAN self-test", 0x80);
    t_str(T_P + P_SFO + SFO_SDTITLE, "Self-test save", 0x80);
    t_str(T_P + P_SFO + SFO_DETAIL, "Made by SO1_SDTEST; safe to delete.", 0x100);
    WR32(T_IDL, 8); WR32(T_IDL + 4, 0); WR32(T_IDL + 8, T_ENT);
    WR32(T_P + P_IDLIST, T_IDL);
}
/* InitStart, wait until finished, shut down; returns the result field */
static uint32_t t_run(const char *step, const char *vita_keys, const char *pc_slot) {
#ifdef __vita__
    (void)pc_slot;
    if (vita_keys) LOG("SDTEST step %s -- press: %s\n", step, vita_keys);
#else
    (void)vita_keys;
    static char env[32];
    snprintf(env, sizeof env, "SO1_SLOT=%s", pc_slot ? pc_slot : "");
    putenv(env);
    LOG("SDTEST step %s\n", step);
#endif
    Ctx c; memset(&c, 0, sizeof c);
    c.r[4] = T_P;
    hle_savedata(&c, 0x50C4CD57);
    do { host_sleep_us(20000); hle_savedata(&c, 0x8874DBE0); } while (c.r[2] == 2);
    hle_savedata(&c, 0x9790B33C);
    hle_savedata(&c, 0x8874DBE0);
    uint32_t r = RD32(T_P + P_RESULT);
    LOG("SDTEST step %s -> result %08X\n", step, r);
    return r;
}
static int t_file(const char *save, uint8_t fill) {     /* the save's data file holds fill+i */
    char path[256]; uint8_t b[T_SIZE];
    snprintf(path, sizeof path, "%s/ULUS10374%s/TEST.BIN", host_sd_root(), save);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    int n = (int)fread(b, 1, sizeof b, f);
    fclose(f);
    if (n != T_SIZE) return 0;
    for (int i = 0; i < T_SIZE; i++) if (b[i] != (uint8_t)(fill + i)) return 0;
    return 1;
}
static int t_buf(uint8_t fill) {
    for (int i = 0; i < T_SIZE; i++) if (RD8(T_BUF + i) != (uint8_t)(fill + i)) return 0;
    return 1;
}
static void *t_thread(void *arg) {
    (void)arg;
    host_sleep_us(15000000);                            /* let the title screen come up */
    static char names[SD_MAX_SLOTS * 4][40];
    int nn = host_sd_list(names, SD_MAX_SLOTS * 4);
    for (int i = 0; i < nn; i++)
        if (!strncmp(names[i], "ULUS10374", 9) && strncmp(names[i], "ULUS10374SDTEST", 15)) {
            LOG("SDTEST not run: the game has saves (%s); it would use their slots\n", names[i]);
            return NULL;
        }
    LOG("SDTEST start\n");
    const uint32_t NODATA = ERR_LOAD_NODATA, DEL_NODATA = ERR_DELETE_NODATA;

    t_param(5, "SO1%04d", 0x10);
    t_check("save to an empty slot", t_run("1 save new", "Cross on the first (empty) slot", "0") == 0 && t_file("SDTEST0", 0x10));
    t_param(5, "SO1%04d", 0x20);
    t_check("overwrite, answer yes", t_run("2 overwrite yes", "Cross on SDTEST0's slot, then Yes", "0") == 0 && t_file("SDTEST0", 0x20));
#ifdef __vita__
    t_param(5, "SO1%04d", 0x30);
    t_check("overwrite, answer no keeps the old data", t_run("3 overwrite no", "Cross on SDTEST0's slot, then No", NULL) == RESULT_CANCEL && t_file("SDTEST0", 0x20));
#endif
    t_param(4, "SO1%04d", 0x00);
    uint32_t r = t_run("4 load", "Cross on the save", NULL);
    char nm[24]; gcopy(nm, T_P + P_SAVE, 20);
    t_check("load returns the saved data and name", r == 0 && t_buf(0x20) && RD32(T_P + P_DSIZE) == T_SIZE && !strcmp(nm, "SDTEST0"));
    t_param(4, "SO1%04d", 0x00);
    t_check("cancelled load changes nothing", t_run("5 load cancel", "Circle", "-1") == RESULT_CANCEL && t_buf(0x00));
    t_param(11, "SDTEST*", 0);
    t_run("6 list", NULL, NULL);
    gcopy(nm, T_ENT + 52, 20);
    t_check("list finds the one save", RD32(T_IDL + 4) == 1 && !strcmp(nm, "SDTEST0"));
    t_param(2, "SDTEST1", 0);
    t_check("loading a missing save says no data", t_run("7 load missing", NULL, NULL) == NODATA);
    t_param(7, "SO1%04d", 0);
    t_check("delete, answer no keeps it", t_run("8 delete no", "Cross on the save, then No", "-1") == RESULT_CANCEL && t_file("SDTEST0", 0x20));
    t_param(7, "SO1%04d", 0);
    t_check("delete, answer yes removes it", t_run("9 delete yes", "Cross on the save, Yes, then OK", "0") == 0 && !t_file("SDTEST0", 0x20) && !dir_exists("ULUS10374SDTEST0"));
    t_param(7, "SO1%04d", 0);
    t_check("delete with no saves says no data", t_run("10 delete none", "OK (Cross)", NULL) == DEL_NODATA);
    t_param(4, "SO1%04d", 0);
    t_check("load with no saves says no data", t_run("11 load none", "OK (Cross)", NULL) == NODATA);
    t_param(11, "SDTEST*", 0);
    t_run("12 list", NULL, NULL);
    t_check("nothing left behind", RD32(T_IDL + 4) == 0);
#ifndef __vita__
    /* the save folder stops answering while the game runs, then a new run */
    struct stat st; char rp[300], rp1[300];
    rescue_path(rp, sizeof rp, 0, "sav"); rescue_path(rp1, sizeof rp1, 1, "sav");
    t_param(5, "SO1%04d", 0x40);
    t_check("a known save", t_run("13 save", NULL, "0") == 0 && t_file("SDTEST0", 0x40));
    sd_fail = 1;
    t_param(5, "SO1%04d", 0x50);
    t_check("folder unreachable: kept as a rescue file", t_run("14 save, unreachable", NULL, "0") == 0 && !stat(rp, &st) && t_file("SDTEST0", 0x40));
    t_param(4, "SO1%04d", 0x00);
    t_check("folder unreachable: load cancels", t_run("15 load, unreachable", NULL, NULL) == RESULT_CANCEL && t_buf(0x00));
    sd_fail = 2;
    t_param(5, "SO1%04d", 0x60);
    t_check("write fails: the rescue file is replaced", t_run("16 save, write fails", NULL, "1") == 0 && !stat(rp, &st) && stat(rp1, &st) && !t_file("SDTEST1", 0x60));
    sd_rescue = -1; imported = 0;                       /* a new run that still fails */
    t_param(11, "SDTEST*", 0);
    t_run("17 restart, still failing", NULL, NULL);
    t_check("a rescue that cannot be restored is kept", !stat(rp, &st));
    t_param(5, "SO1%04d", 0x70);
    t_check("a second run's rescue does not replace the first", t_run("18 save, write fails", NULL, "1") == 0 && !stat(rp, &st) && !stat(rp1, &st));
    sd_rescue = -1; imported = 0; sd_fail = 0;
    t_param(11, "SDTEST*", 0);
    t_run("19 restart, working", NULL, NULL);
    t_check("both rescued saves restored, the old one untouched", RD32(T_IDL + 4) == 3 && t_file("SDTEST0", 0x40) &&
            t_file("SDTEST0000", 0x70) && t_file("SDTEST0001", 0x60) && stat(rp, &st) && stat(rp1, &st));
    snprintf(sd_known[0], sizeof sd_known[0], "ULUS10374GONE"); sd_nknown = 1;
    t_param(5, "SO1%04d", 0x71);
    t_check("every known save missing counts as unreachable", t_run("20 save, all gone", NULL, "0") == 0 && !stat(rp, &st) && t_file("SDTEST0", 0x40));
    remove(rp); sd_nknown = 0; sd_rescue = -1;
#endif
    LOG("SDTEST done: %d passed, %d failed\n", t_pass, t_fail);
    return NULL;
}
void savedata_selftest_start(void) {
    static int started;
    const char *e = getenv("SO1_SDTEST");
    if (started || !e || !*e || *e == '0') return;
    started = 1;
    pthread_t th;
    pthread_create(&th, NULL, t_thread, NULL);
}
