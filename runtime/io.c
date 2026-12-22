/* IoFileMgrForUser: disc0:/umd0: map to the data folder, ms0:/fatms0: to the save folder. */
#include "runtime.h"
#include <stdlib.h>
#include <errno.h>

#define MAXF 64
typedef struct { FILE *f; char path[256]; int64_t async_res; int async_pending; } HFile;
static HFile F[MAXF];
static char g_cwd[256] = "disc0:/PSP_GAME/USRDIR";

void io_init(void) {}

static void host_path(const char *p, char *out, size_t n) {
    char full[512];
    if (!strchr(p, ':')) snprintf(full, sizeof full, "%s/%s", g_cwd, p);
    else snprintf(full, sizeof full, "%s", p);
    const char *rest = strchr(full, ':') + 1;
    while (*rest == '/') rest++;
    int ms = !strncmp(full, "ms0", 3) || !strncmp(full, "fatms0", 6);
    if (ms) { snprintf(out, n, "%s/%s", host_save_dir(), rest); return; }
    /* disc0:/PSP_GAME/USRDIR/x -> <data>/x ; other disc paths -> <data>/<rest> */
    const char *pre = "PSP_GAME/USRDIR/";
    if (!strncmp(rest, pre, strlen(pre))) rest += strlen(pre);
    snprintf(out, n, "%s/%s", host_data_dir(), rest);
}

int portrait_read(uint64_t pos); void portrait_wait(int id);
typedef struct { FILE *f; void *buf; uint32_t n; int64_t r; int pid; } RdJob;
static void rd_job(void *p) { RdJob *j = (RdJob *)p; j->r = (int64_t)fread(j->buf, 1, j->n, j->f); if (j->pid >= 0) portrait_wait(j->pid); }

int hle_io(Ctx *c, uint32_t nid) {
    switch (nid) {
    case 0x109F50BC: { /* sceIoOpen(path, flags, mode) */
        char hp[512];
        const char *p = gstr(A0);
        host_path(p, hp, sizeof hp);
        uint32_t fl = A1;
        const char *m = "rb";
        if ((fl & 3) == 2 || (fl & 3) == 3) m = (fl & 0x400) || (fl & 0x200) ? "w+b" : "r+b";
        if (fl & 0x100) m = "ab";
        FILE *f = fopen(hp, m);
        if (!f && (fl & 0x200)) f = fopen(hp, "w+b");
        /* game data is read in big blocks: without a stdio buffer each read is one host
           read (VitaSDK's stdio reads 1 KB at a time, ~25 ms for 64 KB) */
        if (f && !strcmp(m, "rb")) setvbuf(f, NULL, _IONBF, 0);
        int fd = -1;
        if (f) for (int i = 3; i < MAXF; i++) if (!F[i].f) { fd = i; F[i].f = f; snprintf(F[i].path, sizeof F[i].path, "%s", p); break; }
        LOG("IoOpen %s (%s) flags %X -> %d\n", p, hp, fl, fd);
        RET(fd >= 0 ? (uint32_t)fd : 0x80010002u);
        return 1;
    }
    case 0x810C4BC3: { int fd = (int)A0; if (fd >= 3 && fd < MAXF && F[fd].f) { fclose(F[fd].f); F[fd].f = NULL; RET(0); } else RET(0x80020323); return 1; }
    case 0x6A638D83: case 0xA0B5A7C2: { /* sceIoRead / ReadAsync(fd, buf, size) */
        int fd = (int)A0;
        int64_t r;
        if (fd < 3 || fd >= MAXF || !F[fd].f) r = (int32_t)0x80020323;
        else if (A2 >= 8192) {     /* other threads (sound, movie) run during a big read */
            RdJob j = { F[fd].f, MEMP(A1), A2, 0, strstr(F[fd].path, "so1pack") ? portrait_read((uint64_t)ftell(F[fd].f)) : -1 };
            kernel_block(c, rd_job, &j);
            r = j.r;
        } else r = (int64_t)fread(MEMP(A1), 1, A2, F[fd].f);
        if (nid == 0xA0B5A7C2) { if (fd >= 0 && fd < MAXF) { F[fd].async_res = r; F[fd].async_pending = 1; } RET(0); }
        else RET((uint32_t)r);
        return 1;
    }
    case 0x42EC03AC: { /* sceIoWrite */
        int fd = (int)A0;
        if (fd == 1 || fd == 2) {
            char buf[512];
            uint32_t n = A2 < sizeof buf - 1 ? A2 : sizeof buf - 1;
            memcpy(buf, MEMP(A1), n); buf[n] = 0;
            LOG("guest stdout: %s", buf);
            RET(A2);
        } else if (fd >= 3 && fd < MAXF && F[fd].f) RET(fwrite(MEMP(A1), 1, A2, F[fd].f));
        else RET(0x80020323);
        return 1;
    }
    case 0x27EB27B8: { /* sceIoLseek(fd, [pad], off64 in a2:a3, whence in t0) */
        int fd = (int)A0;
        int64_t off = (int64_t)(((uint64_t)A3 << 32) | A2);
        int wh = (int)T0;
        if (fd < 3 || fd >= MAXF || !F[fd].f) { RET64((int64_t)(int32_t)0x80020323); return 1; }
#ifdef SO1_TRACE
        if (getenv("SO1_FILES") && strstr(F[fd].path, "so1pack")) LOG("SEEK %u wh %d vc %u\n", (unsigned)off, wh, kernel_vcount());
#endif
        fseek(F[fd].f, (long)off, wh == 0 ? SEEK_SET : wh == 1 ? SEEK_CUR : SEEK_END);
        RET64((uint64_t)ftell(F[fd].f));
        return 1;
    }
    case 0x35DBD746: { /* sceIoWaitAsyncCB(fd, res64*) */
        int fd = (int)A0;
        if (fd < 0 || fd >= MAXF || !F[fd].async_pending) { RET(0x80020329); return 1; }
        F[fd].async_pending = 0;
        WR32(A1, (uint32_t)F[fd].async_res);
        WR32(A1 + 4, (uint32_t)((uint64_t)F[fd].async_res >> 32));
        RET(0);
        return 1;
    }
    case 0x55F4717D: snprintf(g_cwd, sizeof g_cwd, "%s", gstr(A0)); RET(0); return 1;    /* Chdir */
    case 0x779103A0: { char a[512], b[512]; host_path(gstr(A0), a, sizeof a); host_path(gstr(A1), b, sizeof b);
        RET(rename(a, b) == 0 ? 0 : 0x80010002); return 1; }
    case 0x54F5FB11: /* sceIoDevctl(dev, cmd, in, inlen, out, outlen) */
        { static int n; if (n++ < 32) LOG("IoDevctl %s cmd %08X\n", gstr(A0), A1); }
        /* the game's StickCheck thread polls the memory stick state nonstop; on a PSP
           the call takes real time, here it would keep a core busy (launch, title) */
        if (A1 == 0x02425823 || A1 == 0x02025806) kernel_wait(c, NULL, NULL, 2000, 0);
        if (A1 == 0x01F20001 && R(8) && R(9) >= 8) { WR32(R(8), 0); WR32(R(8) + 4, 0x10); } /* UMD type: game */
        /* Memory stick: inserted / ready */
        if ((A1 == 0x02025806 || A1 == 0x02425823) && R(8) && R(9) >= 4) WR32(R(8), 1);
        if (A1 == 0x02025801 && R(8) && R(9) >= 4) WR32(R(8), 4);
        if (A1 == 0x02425818 && A2) {   /* free space: in = pointer to struct pointer */
            uint32_t p = RD32(A2);
            if (p) { WR32(p, 0x10000); WR32(p + 4, 0x8000); WR32(p + 8, 0x8000); WR32(p + 12, 0x200); WR32(p + 16, 0x40); }
        }
        RET(0);
        return 1;
    }
    return 0;
}
