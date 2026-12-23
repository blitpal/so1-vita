# Building and installing

The commands are written for Windows (in MSYS2), and should work the same on Linux and macOS. To only make the package, the builder app for Windows is
easier: see the [README](../README.md#with-the-builder-app-windows).

## 1. Tools

[VitaSDK](https://vitasdk.org/) on every system, and these (the compiler is for the PC build, Pillow for the picture scripts):

| System | Install | Run the commands in |
| --- | --- | --- |
| Windows | [MSYS2](https://www.msys2.org/), then `pacman -S make mingw-w64-x86_64-gcc mingw-w64-x86_64-python-pillow` | the **MSYS2 MINGW64** shell |
| Linux (Debian, Ubuntu) | `sudo apt install build-essential python3 python3-pil` | any shell |
| macOS 10.15 or later | `xcode-select --install`, then `python3 -m pip install --user pillow` | Terminal |

On Linux and macOS type `python3` where this guide says `python`. The Makefile does that itself.

The Makefile looks for VitaSDK in `/opt/vitasdk` and `/usr/local/vitasdk` (on Windows: inside MSYS2). To use something else,
set these in the environment or after `make`:

| Setting | Default |
| --- | --- |
| `VITASDK=<folder>` | the two places above |
| `PC_CC=<compiler>`, `PC_CXX=<compiler>` | `gcc`, `g++` (on macOS these are Clang) |
| `PYTHON=<python>` | `python` on Windows, `python3` elsewhere |

Run everything from the project folder. In other Windows shells, such as Git Bash, the compilers may stop with
`Cannot create temporary file` or with no message at all: they need `TMP` and the mingw64 tools on the `PATH`.

## 2. Files from your own disc

From your copy of the USA version (ULUS10374):

| On the disc | Put it in |
| --- | --- |
| `PSP_GAME/SYSDIR/BOOT.BIN` | `data/BOOT.BIN` |
| `PSP_GAME/USRDIR/so1pack.bin` | `data/so1pack.bin` |
| `PSP_GAME/USRDIR/movie/` | `data/movie/` |
| `PSP_GAME/ICON0.PNG`, `PSP_GAME/PIC1.PNG` | `assets/psp/` |

`BOOT.BIN` must be the decrypted executable: 2,223,700 bytes, starting with `7F 45 4C 46` (ELF). `EBOOT.BIN` is the
encrypted one and does not work. Check it with `sha256sum data/BOOT.BIN` (macOS: `shasum -a 256 data/BOOT.BIN`):

```
db28d7fc418155a083e4166965afd93b7bd4d99ce67948587c773323f0e79979
```

## 3. Generate

```sh
python recomp/recomp.py data/BOOT.BIN gen
python tools/make_art.py
```

The first writes the C code to `gen/`, which takes about a minute. Run it again after any change in `recomp/`.

## 4. Build

| Command | Result |
| --- | --- |
| `make vita` | `build/vita/so1.vpk` |
| `make vita VITA_SOFT=1` | the same with the software renderer: slow, for comparing pictures. Delete `build/vita` when switching |
| `make vitaprof` | `build/vitaprof/so1.vpk`: also logs the busiest game functions every 10 s |
| `make pc` | `build/pc/so1` (`so1.exe` on Windows): development build with memory checks, no window |

A full build takes several minutes or more; `-j4` helps. Messages that there is no `portraits.bin` or `uiart.bin` are
normal: the game then shows its own pictures.

### The builder app (optional)

The Windows app that lets players make the vpk from their own disc image. You don't need it to build the game for yourself.
It can only be built on Windows, after `make vita`:

```sh
python builder/package.py
```

Use a Python from [python.org](https://www.python.org/) with Pillow (`python -m pip install pillow`), not the one in MSYS2: it
becomes part of the app. PowerShell or the Command Prompt will do. If MSYS2 is not in `C:/msys64`, add `--msys2 <folder>`.

The result is `build/builder/SO1-Vita-Builder-<version>-windows.zip`, and the same as a folder to try out. It contains
nothing from the game. The first run downloads VitaSDK (105 MB) to compare it with yours. If they differ, install the release named in
`builder/core.py`, or change `VITASDK` there to yours.

## 5. Install on a Vita

1. Copy `BOOT.BIN`, `so1pack.bin` and `movie/` to `ux0:data/so1/`.
2. Copy `so1.vpk` to the Vita and install it, for example with VitaShell. The title ID is `SOFD00001`.

To update, install the new vpk over the old one. **Don't uninstall first: the system deletes the saves with the
game.** They are in `ux0:user/00/savedata/SOFD00001`.

In Vita3K, install the vpk and put the same files in its `ux0/data/so1/`.

## Versions

The version is in the file `VERSION`, as `MAJOR.MINOR.PATCH` ([Semantic Versioning](https://semver.org/)):

- **PATCH:** fixes only.
- **MINOR:** new features or settings; saves and installed data keep working.
- **MAJOR:** something the player has to act on, such as saves or data files that no longer work.

The Vita shows it as `XX.YY`: 1.2.3 is `01.23` there, so each part goes up to 9 only. The first line of the log
([`log.txt`](#the-log-logtxt)) has the version and the commit it was built from; please include that line in a bug report.

The LiveArea shows the version too, with a link to the project page. If you publish a fork, change the link in
`assets/sce_sys/livearea/contents/template.xml`.

## Higher-resolution art (optional)

The original PSP art was drawn for a 480x272 screen. The port can replace it with art at twice the resolution (2x), which
matches the Vita's 960x544. Anything without a 2x version keeps the PSP original.

This repository has no 2x art, because it would be derived from the PSP original. You supply your own.

### What can be replaced

Make a folder in `art2x/` for each kind of art you want to replace. One is enough, but each folder must be complete.

| Your folder | PSP art it replaces | Files |
| --- | --- | --- |
| `dialogue_2x` | character portraits in dialogue | 114 |
| `menu_2x` | characters in the menus and on the name screen | 42 |
| `items_2x` | items | 405 |
| `title_2x` | title logo and some bigger portraits | 17 |
| `title_text_2x` | words on the title screen, such as "New Game" | 6 |
| `ui_2x` | icons, window frames, buttons and battle signs | see [below](#making-your-own) |

The icon and the LiveArea can have 2x art too. These files go in `assets/`, and each one is optional:

| File in `assets/` | What it is | Size |
| --- | --- | --- |
| `psp_2x/ICON0.png` | the game's icon | 288x160 |
| `psp_2x/PIC1.png` | the LiveArea background and splash screen | 960x544 |
| `psp_2x/SAVEICON.png` | the image on your saves | 288x160 |
| `launchicon.png` | the LiveArea's Start button | 280x158 |

### Adding the art

**With the builder app:** put the folders you have (and `psp_2x` and `launchicon.png`, if you made them) together in one
folder or `.zip`, and choose it under "Larger art". The app tells you if it leaves out a folder because files are missing.

**From the source:** put the folders in `art2x/`, and build with the names of those you have, with commas and no spaces:

```sh
rm -f data/portraits.bin
make vita PORTRAITS=items_2x,title_text_2x
```

- If you have the first five folders, `make vita` is enough. If one that you name is missing, none of them are used.
- Don't name `ui_2x`: it is used whenever it is there.
- Run the `rm` line again whenever you change the art or the list of folders.
- After changing a file in `assets/`, run `python tools/make_art.py` before `make vita`.

### Making your own

**The title words** are the easy ones: a script draws them, with fonts that come with Windows.

```sh
python tools/make_title_text.py
```

On Linux and macOS, copy `YuGothB.ttc` and `YuGothM.ttc` from Windows and add their folder to the command.

**Portraits, menus, items and logo** take some technical skill, as there is no ready-made tool to extract the PSP art:

1. Get the originals. The [PC build](#4-build) saves every texture the game draws if you start it with
   `SO1_TEXDUMP=<folder>`. These are raw `.tex` files that you have to convert yourself; `runtime/gpu.c` has their layout.
2. Enlarge each one to exactly twice its width and height, with any program, and save it as PNG.
3. Give it the right name. The list `art2x/<folder>_sources.csv` has the file name for each original, which it identifies
   by the MD5 checksum of its palette and pixels.

**The interface art** (`ui_2x`) is the hardest: most of it must keep the game's 16 colour numbers. The start of
`tools/make_ui_art.py` describes the files.

## Settings

On the Vita, put settings in `ux0:data/so1/save/env.txt`, one `KEY=VALUE` a line. On PC they go at the end of the command line.

| Setting | Effect |
| --- | --- |
| `SO1_NOMOVIE=1` | skips movies |
| `SO1_AUTOLOAD=1` | Vita: loads the first save without the dialog |
| `SO1_PORTRAITS=0` | the game's own pictures and interface art even if 2x versions are there |
| `SO1_SCALE=n` | PC: size of the picture, 1 to 4 times the PSP's |
| `SO1_SLOT=N` | PC: the save slot to use. Otherwise it saves to the first empty slot and loads the newest save |

## The log: `log.txt`

The game writes this text file every time it runs. Nothing has to be switched on.

| Where | File |
| --- | --- |
| Vita | `ux0:data/so1/save/log.txt` |
| Vita3K | the same path inside its `ux0` folder |
| PC | `log.txt` in the save folder given on the command line; also printed in the terminal |

Each start begins a new log and keeps the one before it as `log_prev.txt`. After a crash, copy the log before starting the
game twice more.

It starts with the version, the commit and the data folder. After that come, as they happen:

- technical messages that begin with their area, such as `GPU:`, `GE:`, `AUDIO:` or `SAVE:`, and the
  game's calls to the PSP system (the first 64 of each kind, then only a few);
- problems: `UNIMPLEMENTED` (a PSP function the port lacks), `WARN`, and `FATAL` with the reason if the port had to stop;
- the results of the [self-tests](#testing), if switched on, and in the `vitaprof` build the busiest functions.

It is written twice a second, so after a sudden crash the last half second may be missing.

## Testing

For people who change the code. There are no unit tests: run the game with scripted input and read `log.txt`.

```sh
build/pc/so1 data save SO1_NOMOVIE=1 SO1_DUMP=60
```

The arguments are the data folder, the save folder (log and frame dumps go there too) and any settings.

**Driving a test run**

| Setting | Effect |
| --- | --- |
| `SO1_INPUT="vblank:BUTTON[+BUTTON]:length,..."` | scripted buttons: UP DOWN LEFT RIGHT CROSS CIRCLE SQUARE TRIANGLE L R START SELECT. CROSS skips cutscenes |
| `SO1_LIVE=<file>` | takes scripts from this file while running. It holds `<number> <script>`: the script is as above, with times counted from when it is read. For the next one, change the number too; the file stays. `n:DUMP` writes the game's memory; `n:SHOT` saves the picture (`vitaprof` build only) |

**Pictures and files (PC)**

| Setting | Effect |
| --- | --- |
| `SO1_DUMP=n` | writes every n-th frame |
| `SO1_TEXDUMP=<dir>` | writes every texture the game draws, once each, as raw `.tex` files (layout in `runtime/gpu.c`) |
| `SO1_FILES=1` | logs where the game reads in its archive |

**Comparisons and self-tests**

| Setting | Effect |
| --- | --- |
| `SO1_30FPS=1` | runs at the PSP's own pace, to compare the game's speed with |
| `SO1_HOOKTEST=1` | compares native replacements with the recompiled originals |
| `SO1_SDTEST=1` | tests saving and loading |
| `SO1_SDFAIL=1` or `2` | pretends that the save folder can't be reached, or that writing fails |
| `SO1_EARLYCHECK=1` | checks display lists that were started early |
| `SO1_PORTRAITTEST=ms` or `-1` | PC: 2x pictures arrive that late, or fail to load |

More are explained in the code: `grep -rn 'getenv("SO1_' runtime`.

## Problems

- **`vita-elf-create` crashes:** `tools/vita_gap.py` works around a crash seen with the August 2026 VitaSDK. The
  Makefile runs it.
- **`FASTMEM: f_XXXXXXXX` in the PC log:** that function touches video memory. Add it to `recomp/vram.txt` and generate
  again.
