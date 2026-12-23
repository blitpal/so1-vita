# CLAUDE.md

Star Ocean: First Departure (PSP, USA ULUS10374) on the PS Vita at native 960x544: the PSP executable is
statically recompiled to C, with a hand-written runtime standing in for the PSP kernel, GPU, audio and
dialogs. Game files, generated code, builds and art are ignored by git on purpose: never commit them.

## Architecture: see the nested files

Each folder has its own CLAUDE.md, loaded when you work in that folder:

- `recomp/CLAUDE.md`: the recompiler, the text lists, regenerating `gen/`.
- `runtime/CLAUDE.md`: kernel, system calls, GPU, platform layer.
- `portraits/CLAUDE.md`: the 2x art sets and their pack.
- `tools/CLAUDE.md`: build helper scripts and assets.
- `builder/CLAUDE.md`: the Windows app that makes the vpk from a disc image; it is what a release has.

## Build and run

Full guide, all settings and the disc files: `docs/BUILDING.md`. Keep new settings there, not here.

- The build must work on Windows, Linux and macOS: generic calls, as few `#ifdef`s as possible; the Makefile keeps its
  system differences in one block at the top and uses only what make 3.81 (macOS) knows.
- Shell on Windows: MSYS2 MINGW64. From Git Bash the compilers fail without `TMP` and `mingw64/bin` on the `PATH`.
- `make pc` -> `build/pc/so1` (`.exe` on Windows; dev build with memory checks, software renderer, no window).
- `make vita` -> `build/vita/so1.vpk`. `make vitaprof` -> `build/vitaprof/so1.vpk`, which logs the hottest guest
  functions; on the card it is `so1_prof.vpk`.
- After any change in `recomp/`, regenerate `gen/` (see `recomp/CLAUDE.md`). Never edit `gen/` by hand.
- PC: `build/pc/so1 <data dir> <save dir> [SO1_X=value ...]`. Vita: `ux0:data/so1/save/env.txt`, `KEY=VALUE` a line.
- No unit tests: run with scripted input (`SO1_INPUT`, `SO1_NOMOVIE=1`, `SO1_DUMP=n`) and read `log.txt` in the save dir.
- Version: the file `VERSION` only (the Makefile passes it on). Changes a user notices go under "Unreleased" in
  `CHANGELOG.md`. Releasing: `builder/CLAUDE.md`.
- Saves are the system save data; the system deletes them with the game: never advise uninstalling.

## Rules

- Target: steady, evenly paced 60 fps on a real Vita. Stabilise in Vita3K first to save device round trips,
  but don't take Vita3K speed as console speed. Avoid anything that may cost on a Vita.
- Pixel art (UI, 2D, sprites) stays sharp at 2x: point sampling, no bilinear filtering.
- Replaced art replaces the original outright: never show the old picture first, then swap. State visible
  trade-offs up front; don't choose them silently.
- Test every path of a change yourself before handing over. Say what was and wasn't tested.
- Never scan all of `so1pack.bin` or other large archives: read single known files by
  offset from the archive's file table.
- Vita3K logs every access to a missing file: don't poll absent files in test runs; keep per-frame log
  lines out of normal runs.
- Back up the builds on the memory card (`so1.vpk` and `so1_prof.vpk` in its `data/` folder) to `build/previousN`
  before copying new ones, and compare hashes after copying.

## Where to look

- Don't read `build/`, `data/` or `gen/` to look for something. Use the nested CLAUDE.md, then the source.
