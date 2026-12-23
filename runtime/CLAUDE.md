# runtime/ : hand-written PSP replacement

Stands in for the PSP kernel, GPU, audio, file system and dialogs. Compiled code in `gen/` calls into here.
Guest threads, the GPU and the platform layer are described below.

## Kernel and system calls

- `kernel.c`: PSP threads, each a host thread, but only one runs guest code at a time (the PSP's single-core
  priority scheduler). Switches happen only inside HLE calls under the kernel lock. Also semaphores, event
  flags, callbacks, alarms, vblank. `kernel_block()` runs slow host work (file reads, decoding) while other
  guest threads run.
- `hle.c`: dispatches imported system calls.
- `io.c`: files; `disc0:` maps to the data folder.
- `audio.c`: sceAudio, SAS.
- `media.c`: Atrac3+ (via `third_party/at3_standalone`) and MPEG movies.
- `savedata.c`: PSP save utility on top of the host's save data and dialog; rescue files when the save folder
  cannot be reached.
- `mem.c`: guest memory layout.

## Graphics

- `ge.c`: runs GE display lists on a host thread.
- `gpu.c`: GE state, vertex and texture decoding, fixed-function transform/lighting/clipping. Hands
  triangles and sprites to a render backend (`gpu.h`): `rb_soft.c` (reference, PC) or `rb_gxm.c` (Vita GPU).
  Render targets are 2x the PSP resolution.
- `portraits.c`: loads and substitutes the 2x art. See `portraits/CLAUDE.md`.
- `ui.c`: the 2x interface art (icons, frames, buttons), from `uiart.bin`. The result is an 8-bit texture
  with a palette (`TexEnt.idx`), so the game's own palettes and fades apply to it.

## Other

- `hooks.c`: hand-written replacements for guest functions listed in `recomp/hooks.txt`: 60 fps cap,
  frame-rate independent cameras, native memcpy/memset/decompression, VFPU vector library, ...
- `host_pc.c` / `host_vita.c`: platform layer (files, time, input, audio out, save data, dialogs).
  `host_pc.c` serves Windows, Linux and macOS; `host_pc_dir.cpp` makes its folders with `std::filesystem`. Only the crash
  report and `SO1_AUDIO=1` are for Windows alone.
- `third_party/`: vendored code: the Atrac3+ decoder and vitaGL's shaders. `at3_shim/` in it is ours.
- Runtime settings are read with `getenv("SO1_...")`. Useful ones are in `docs/BUILDING.md`; the rest only where they are read.

## Rules

- Game speed must not change at 60 fps: compare with `SO1_30FPS=1`.
- Hooks that only add speed must give the same results as the recompiled original (`SO1_HOOKTEST=1`).
- The root CLAUDE.md rules apply here too (log lines, Vita3K missing-file logging, 60 fps target).
