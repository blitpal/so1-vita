# Star Ocean: First Departure for PS Vita (unofficial recompilation)

The PSP game *Star Ocean: First Departure* (USA, ULUS10374) running natively on the PS Vita at 960x544 and up
to 60 fps. The game's executable is statically recompiled to C on your own computer, and a hand-written runtime
stands in for the PSP's kernel, GPU, audio and dialogs. It is not an emulator.

> **This repository and its releases contain no game files and no ready-made Vita package.** You need your own copy of
> the USA version, and you make the package on your own computer: with the builder app for Windows, or from the source.
> Please don't ask for, link to or share game files or built packages here.

## What it does

- Native 960x544 picture; world map and battles at 60 fps with game speed unchanged.
- Pixel art stays sharp (no bilinear filter on 2D art and sprites).
- Right stick turns the world map camera.
- Saves go to the Vita's own save data, with the system dialogs.
- Movies and voices through the Vita's video decoder and a built-in ATRAC3+ decoder.
- Optional higher-resolution art, if you make your own (see [docs/BUILDING.md](docs/BUILDING.md#higher-resolution-art-optional)).

## What you need

- Your own copy of the game, USA version (ULUS10374). Other versions will not work: patches and replaced
  functions are tied to addresses in this executable.
- A Vita that runs homebrew, with about 1.1 GB free, or Vita3K.
- For the builder app: 64-bit Windows 10 or 11, your disc image as a plain `.iso`, and the internet for the first build.
- To build from the source: Windows with MSYS2, VitaSDK and Python 3. It should also build on Linux and macOS. See
  [docs/BUILDING.md](docs/BUILDING.md).

## With the builder app (Windows)

1. Download `SO1-Vita-Builder-<version>-windows.zip` from the [releases](https://github.com/blitpal/so1-vita/releases)
   and unpack all of it to a folder.
2. Start `SO1 Vita Builder.exe`, choose your disc image and, if you have any, a folder or `.zip` with
   [higher-resolution art](docs/BUILDING.md#higher-resolution-art-optional). The app checks that the disc image is an
   exact copy of the USA disc.
3. Press **Build**. It takes a few minutes. The first time, the app downloads the compiler, [VitaSDK](https://vitasdk.org/),
   from its official page on GitHub (105 MB) and checks it; nothing has to be installed.
4. Copy the folder `so1` to `ux0:data/` on the Vita, then install `so1.vpk`, for example with VitaShell.

The app is not signed, so Windows may warn about it the first time.

## From the source, in short

First put the [files from your disc](docs/BUILDING.md#2-files-from-your-own-disc) in `data/` and `assets/psp/`. Then:

```sh
# on Linux and macOS: python3
python recomp/recomp.py data/BOOT.BIN gen   # your BOOT.BIN -> C
python tools/make_art.py                    # icon and LiveArea from your disc's pictures
make vita                                   # -> build/vita/so1.vpk
```

Copy `BOOT.BIN`, `so1pack.bin` and `movie/` to `ux0:data/so1/`, then install the vpk. The full steps are in
[docs/BUILDING.md](docs/BUILDING.md).

> **Uninstalling the game on the Vita deletes its saves.** To update, install the new vpk over the old one.

## Documentation

- [docs/BUILDING.md](docs/BUILDING.md): tools, files, build, install, settings, testing
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): how the recompiler and the runtime work
- [CHANGELOG.md](CHANGELOG.md): what changed in each version
- [THIRD_PARTY.md](THIRD_PARTY.md): code from other projects and its licences

## Legal

This is an unofficial fan project. It is not affiliated with, endorsed by or supported by Square Enix, tri-Ace or
Sony Interactive Entertainment. *Star Ocean* and *First Departure* are trademarks or registered trademarks of
Square Enix; PSP, PlayStation and PS Vita are trademarks of Sony Interactive Entertainment. The names are used
only to say what this software works with. The game, its art, music, text and code belong to their owners.

The licence below covers this project's own code only. It gives you no rights to the game. Whether you may extract
or convert your own copy depends on the law where you live. Code and pictures that you generate from your copy are
for your own use: do not distribute them.

Rights holders with a concern can open an issue.

## Licence

GNU General Public License, version 3 or (at your option) any later version: see [LICENSE](LICENSE). Files under
`third_party/` keep their own licences: see [THIRD_PARTY.md](THIRD_PARTY.md). There is no warranty.
