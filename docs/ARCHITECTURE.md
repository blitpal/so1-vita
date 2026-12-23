# How it works

```mermaid
flowchart LR
    boot["BOOT.BIN<br>(your copy)"] --> recomp["recomp/<br>recompiler"]
    lists["Text lists<br>patches, hooks, ..."] --> recomp
    recomp --> gen["gen/*.c<br>game code as C"]
    gen --> cc["Compiler"]
    runtime["runtime/<br>PSP replacement"] --> cc
    third["third_party/<br>ATRAC3+, shaders"] --> cc
    cc --> vita["so1.vpk<br>(Vita)"]
    cc --> pc["so1<br>(PC, development)"]
```

## Recompiler (`recomp/`)

- `analyze.py` reads the ELF, finds code by recursive descent from the entry point, exports and function pointers,
  splits it into functions and resolves jump tables.
- `recomp.py` turns each MIPS (Allegrex) function into a C function `f_XXXXXXXX(Ctx *c)`, named after its address,
  using the macros in `runtime/cpu.h`. `gen/table.c` dispatches by address.
  `gen/` is written anew on each run, so changes belong in `recomp/` or `runtime/hooks.c`.
- `localize.py` keeps guest registers in C locals, using data-flow analysis.

Options: `--check` tests that functions return where they should; `--no-locals` turns register localisation off.

The text lists steer it; each explains its lines:

| File | Contents |
| --- | --- |
| `patches.txt` | instruction words changed first, such as the 60 fps frame interval |
| `hooks.txt` | functions replaced in `runtime/hooks.c`; the original stays callable as `orig_f_XXXXXXXX` |
| `vram.txt` | functions that keep checked memory accesses because they touch pictures in video memory |
| `hot.txt` | per-frame functions, placed together for the instruction cache |
| `nids.txt` | names of imported system calls |

## Runtime (`runtime/`)

**Kernel.** `kernel.c` gives each PSP thread a host thread, but only one runs game code at a time, as on the PSP's
single core. Switches happen only inside system calls. `kernel_block()` lets other game threads run during slow host work.
`hle.c` dispatches system calls, `io.c` maps `disc0:` to the data folder, `mem.c` lays out memory.

**Graphics.** `ge.c` runs display lists on a host thread. `gpu.c` decodes vertices and textures, does transform, lighting
and clipping, and hands triangles and sprites to a backend (`gpu.h`): `rb_gxm.c` for the Vita's GPU, or `rb_soft.c`, the
software reference. Render targets are twice the PSP's resolution. 2D art and sprites are drawn unfiltered, so that
pixel art stays sharp; only the 3D ground is filtered.

**Sound and movies.** `audio.c` is output and the SAS voice mixer; `media.c` is ATRAC3+ and MPEG movies.

**Saves.** `savedata.c` implements the PSP save utility on the host's save data and dialogs. If the save folder can't be
reached, the save goes to a rescue file, which is restored at the next start.

**Higher-resolution art.** `portraits.c` and `ui.c` recognise the game's textures and draw 2x versions. The archive is never
changed.

**Hooks.** `hooks.c` holds hand-written replacements of two kinds. Some keep the game's speed the same at 60 fps: frame
pacing, animations and battle effects. `SO1_30FPS=1` runs at the PSP's own pace, to compare. The others are faster
versions of copying, unpacking, vector math and collision tests, with the same results as the originals; `SO1_HOOKTEST=1`
compares the two.

**Platform.** `host_vita.c` and `host_pc.c`: files, time, input, sound output, save data, dialogs.

## Builder app (`builder/`)

A Windows app that does the same as the Makefile, for people without the tools. `package.py` packs it with the recompiler,
Python and the runtime files that contain nothing from the game, already compiled. On the user's computer, `core.py`
checks the disc image, downloads VitaSDK, runs the recompiler, compiles the game's code and makes the vpk. `app.py` is its window.
