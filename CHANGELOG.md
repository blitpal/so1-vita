# Changelog

What changed for people who build and play. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
the numbers [Semantic Versioning](https://semver.org/); see [docs/BUILDING.md](docs/BUILDING.md#versions-and-releases).

## [Unreleased]

### Added

- Builder app for Windows: makes the vpk and the files for the memory card from your disc image, with optional
  higher-resolution art. It downloads the compiler by itself the first time.

### Changed

- Without a picture of your own, the LiveArea's Start button shows the game's PSP icon instead of a copy of the background.
- The logo on the Vita icon and the picture on saves come from the disc's files; no PSP save is needed for them.

## [1.0.0] - 2026-12-22

First version.

### Added

- *Star Ocean: First Departure* (USA, ULUS10374) running natively on the PS Vita at 960x544, with the world map and
  battles at 60 fps and the game speed unchanged.
- Sharp pixel art, and optional higher-resolution art that you make yourself.
- World map camera on the right stick.
- Saves in the Vita's own save data, with the system dialogs.
- Movies and voices.
- Building on Windows, Linux and macOS.
- Version number on the Vita and, with the commit, in the first line of `log.txt`.
- The version on the LiveArea, with a link to the project page.

[Unreleased]: https://github.com/blitpal/so1-vita/compare/v1.0.0...HEAD
[1.0.0]: https://github.com/blitpal/so1-vita/releases/tag/v1.0.0
