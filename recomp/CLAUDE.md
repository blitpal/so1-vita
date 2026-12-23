# recomp/ : static recompiler

Turns the PSP executable (`data/BOOT.BIN`) into C. Output goes to `gen/`, which is generated: never edit
it by hand. Change the recompiler or its lists, then regenerate:

    python recomp/recomp.py data/BOOT.BIN gen

Options: `--check` (functions return where they should), `--no-locals` (turns off register localisation).

## Files

- `analyze.py`: reads the ELF; finds code by recursive descent from the entry, plus exports and function
  pointers; splits functions; resolves jump tables.
- `recomp.py`: MIPS (Allegrex) -> C. One `f_XXXXXXXX(Ctx *c)` per guest function, using the macros in
  `runtime/cpu.h`. Output: `gen/code_NN.c` + `gen/table.c` (dispatch by address).
- `localize.py`: keeps guest registers in C locals (data-flow analysis).

## Text lists (each line is explained in its file)

- `patches.txt`: instruction patches applied to BOOT.BIN first (e.g. the 60 fps frame interval).
- `hooks.txt`: functions replaced by hand-written C in `runtime/hooks.c`. The original stays callable as
  `orig_f_XXXXXXXX`.
- `vram.txt`: functions that keep checked memory accesses (they touch pictures in VRAM). The PC log line
  `FASTMEM: f_XXXXXXXX` means a function touches VRAM with unchecked accesses: add it here and regenerate.
- `hot.txt`: per-frame functions placed together for the instruction cache.
- `nids.txt`: import names.

## Rules

- A change here changes generated code everywhere: test it alone (`--check`, `SO1_HOOKTEST=1`) before
  combining it with other work.
