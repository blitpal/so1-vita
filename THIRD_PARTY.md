# Third-party code

| What | Where | Licence |
| --- | --- | --- |
| ATRAC3 / ATRAC3+ decoder from FFmpeg, as extracted by PPSSPP | `third_party/at3_standalone/` | LGPL-2.1-or-later ([text](third_party/at3_standalone/COPYING.LGPLv2.1)) |
| Precompiled GXM shaders and their Cg sources from vitaGL (Rinnegatamante) | `third_party/vitagl_shaders/` | LGPL-3.0 ([text](third_party/vitagl_shaders/COPYING.LESSER)) |

Both are unmodified copies; each folder's `SOURCE.txt` names the upstream commit, and the file headers name the
authors. `third_party/at3_shim/` is this project's own glue for the decoder.

`runtime/rb_gxm.c` also builds smaller fragment programs at run time by replacing the instructions of vitaGL's
`texture2d_rgba_f` shader. Those are modified versions of that shader.

## PPSSPP

These parts follow the behaviour of [PPSSPP](https://github.com/hrydgard/ppsspp) (GPL-2.0-or-later, copyright the
PPSSPP Project), as noted in the files:

- `runtime/vfpu_impl.h`: VFPU register layout and semantics (`Core/MIPS/MIPSIntVFPU.cpp`)
- `runtime/gpu.c`: vertex transform and lighting
- `runtime/audio.c`: VAG decoding rules (`Core/HW/SasAudio.cpp`)
- `recomp/nids.txt`: system call names

## Why GPL-3.0-or-later

PPSSPP's licence allows version 2 or later, and the LGPL-3.0 shaders can be combined with GPL version 3 but not with
version 2 alone. Version 3 or later satisfies both.

## In the builder app's download

The zip in a release also has Python (with Tcl/Tk, OpenSSL and the other libraries that come with it) and Pillow, and
its launcher has parts of the MinGW-w64 and GCC runtimes. Their licences are in its `licences/` and `python/` folders.

## Tools, not included

[VitaSDK](https://vitasdk.org/), GCC or Clang (on Windows from MSYS2), Python and Pillow. `tools/make_title_text.py` draws with the Yu Gothic
fonts installed with Windows.
