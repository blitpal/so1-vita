# builder/ : the Windows app that makes the vpk

For players: takes a disc image and optional larger art, makes `so1.vpk` and the game files for the memory card. The
release has the app, never a vpk: the game's code is generated and compiled on the user's computer.

## Files

- `app.py`: the window (tkinter), and the same without one (`--iso ... --out ...`).
- `core.py`: the work: checksum, disc image reader, art, recompiler, compiler, packing.
- `package.py`: makes `build/builder/SO1-Vita-Builder-<version>-windows.zip`. Needs `make vita` first.
- `launcher.c`: the `.exe`; it only starts `app.py` with the Python in the package.

## How it fits together

- Flags, file lists and the param.sfo settings come from the Makefile (`make buildinfo`): change them there only. The
  steps from linking to the vpk are written twice, in the Makefile and in `Builder.pack`: keep both the same.
- Runtime files that include `gen/` (`hle.c`, `hooks.c`) are compiled on the user's computer, the others in `package.py`.
  It stops if that list changes.
- The compiler is not in the package, so that we don't have to offer GCC's source: the app downloads the VitaSDK release in
  `core.py` (`VITASDK`: address, size, SHA-256) and unpacks only the files listed in `build.json`, without C++.
  `package.py` downloads it too and stops if it is not the one installed here.
- Python in the package is the one that runs `package.py`. Its licences and the others go in `licences/`.
- The label at the bottom left is the version tag, with the commit if that is not the tagged one. It is gray
  (user, 2026-12-23: magenta was too much).
- The user's computer keeps the compiled game in `%LOCALAPPDATA%/so1-vita-builder/work-<id>`. The id changes with the
  package's contents, and other ids are removed.
- The compiler fails on folder names with letters outside the system's code page, and short (8.3) names break its linker.
  So it is unpacked next to the work folder, where there are only ASCII letters (`work_base`: else `%ProgramData%`).

## Rules

- Nothing from the game in the package: `package.py` copies only files that git knows and checks the result. Keep that.
- Test the unpacked zip, not the source folder, in a folder with a space and other letters in its name. The `eboot.bin`
  must be the same as one linked from `make vita`'s objects.

## Releasing

Only when the user asks for a release. These steps stay here, not in `docs/`: players don't make releases.

1. Set the version in `VERSION`. In `CHANGELOG.md`, move the entries from "Unreleased" to a heading with the version and
   date, and update the links at the bottom: `[Unreleased]` compares with the new tag, `[1.2.3]` is its release page.
2. Commit, tag that commit and push both: `git tag -a v1.2.3 -m "Version 1.2.3"`, `git push origin main v1.2.3`.
3. From the tagged commit: `make vita`, then `python builder/package.py`. Try the zip as under "Rules".
4. Make a GitHub release from the tag, with the changelog entry as its text and the zip attached. Never attach a vpk: it
   contains the game.
