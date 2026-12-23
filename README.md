# Star Ocean: First Departure for PS Vita (unofficial recompilation)

The PSP game *Star Ocean: First Departure* (USA, ULUS10374) running natively on the PS Vita at 960x544 and up
to 60 fps. The game's executable is statically recompiled to C on your own computer, and a hand-written runtime
stands in for the PSP's kernel, GPU, audio and dialogs. It is not an emulator.

> **This repository contains no game files, and there is no ready-made download.** You need your own copy of the
> USA version, and you build the package yourself. Please don't ask for, link to or share game files or built
> packages here.

## What it does

- Native 960x544 picture; world map and battles at 60 fps with game speed unchanged.
- Pixel art stays sharp (no bilinear filter on 2D art and sprites).
- Right stick turns the world map camera.
- Saves go to the Vita's own save data, with the system dialogs.
- Movies and voices through the Vita's video decoder and a built-in ATRAC3+ decoder.
- Optional higher-resolution art, if you make your own (see [docs/BUILDING.md](docs/BUILDING.md#higher-resolution-art-optional)).

Developed and tested by one person on one Vita, and in Vita3K. The PC build is a development tool without a window.

## What you need

- Your own copy of the game, USA version (ULUS10374). Other versions will not work: patches and replaced
  functions are tied to addresses in this executable.
- A Vita that runs homebrew, with about 1.1 GB free, or Vita3K.
- To build: Windows (with MSYS2), Linux or macOS, with VitaSDK and Python 3. See [docs/BUILDING.md](docs/BUILDING.md).

## Build and install, in short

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
