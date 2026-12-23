/* Entry point: load BOOT.BIN into guest memory and start the game's main thread. */
#include "runtime.h"
#include "version.h" /* written by the Makefile */
#include <stdlib.h>

void host_init(int argc, char **argv);

int main(int argc, char **argv) {
    host_init(argc, argv);
    { void debug_env_init(void); debug_env_init(); }
    host_audio_start();
    char path[512];
    snprintf(path, sizeof path, "%s/log.txt", host_save_dir());
    log_init(path);
    LOG("Star Ocean: First Departure recompiled runtime, version %s\n", SO1_VERSION);
    LOG("data folder: %s\n", host_data_dir());
    mem_init();
    snprintf(path, sizeof path, "%s/BOOT.BIN", host_data_dir());
    uint32_t gp = 0;
    if (mem_load_elf(path, &gp)) fatal("cannot load %s\n", path);
    kernel_init(gp);
    io_init();
    ge_init();
    kernel_run_main(guest_entry, "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN");
    return 0;
}
