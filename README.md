# Star Ocean: First Departure for PS Vita

The PSP game *Star Ocean: First Departure* running natively on the PS Vita, at 960x544 and up to 60 fps. No emulator: the game's program
is translated to C and compiled for the Vita (static recompilation), all on your own computer.

> **There are no game files here, and no ready-made Vita package.** You need your own copy of the game, and make the package from it
> yourself. Please don't ask for, link to or share game files or finished packages here.

## Features

- 60 fps instead of 30 on the world map and in battles, at normal game speed.
- Native 960x544 picture, twice the PSP's resolution. Pixel art stays sharp, without a blur filter.
- **Right stick** turns the camera on the world map.
- **Press X** to skip a movie.
- Saves are normal Vita saves, with the system's own dialogs.
- Optional [higher-resolution art](docs/BUILDING.md#higher-resolution-art-optional), if you make your own.

## Requirements

- *Star Ocean: First Departure*, **USA version (ULUS10374)**, as an unmodified, uncompressed `.iso`. Other versions and patched copies
  don't work.
- A Vita that runs homebrew, with about 1.1 GB free.
- 64-bit Windows 10 or 11 for the builder app. Without it, you can [build from the source](docs/BUILDING.md), which should also work on
  Linux and macOS.

## Install

1. Download `SO1-Vita-Builder-<version>-windows.zip` from the [releases](https://github.com/blitpal/so1-vita/releases) and unpack all of
   it to a folder.
2. Start `SO1 Vita Builder.exe`. It is not signed, so Windows may warn about it the first time.
3. Choose your disc image and press **Build**. This takes a few minutes. The first time, the app also downloads the compiler,
   [VitaSDK](https://vitasdk.org/) (105 MB); you don't have to install anything.
4. Copy the folder `so1` to `ux0:data/` on the Vita.
5. Copy `so1.vpk` to the Vita and install it, for example with VitaShell.

To update, build with the new version of the app and install the new `so1.vpk` over the old one.

> **Don't uninstall the game to update it: that deletes your saves.**

## Settings

There is nothing you have to set. To change something, create the text file `ux0:data/so1/env.txt` with one setting per line, and
restart the game. To undo it, remove the line.

| Setting | Effect |
| --- | --- |
| `SO1_NOMOVIE=1` | Skips all movies |
| `SO1_PORTRAITS=0` | Shows the original art, even if you added higher-resolution art |

The [build guide](docs/BUILDING.md#settings) lists the others, mostly for development.

## Logs

The logs are in `ux0:data/so1/`, next to the settings.

- `log.txt`: version, technical messages and any errors. Each start begins a new one.
- `log_prev.txt`: the log of the run before. After a crash, copy the logs before you start the game twice more.

## Documentation

- [How it works](docs/ARCHITECTURE.md)
- [Building it yourself](docs/BUILDING.md)
- [Changelog](CHANGELOG.md)
- [Third-party code](THIRD_PARTY.md)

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
