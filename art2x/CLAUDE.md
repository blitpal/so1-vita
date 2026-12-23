# art2x/ : 2x art sources

The 2x replacement pictures. Each set is a folder `art2x/<set>/` with a `<set>_sources.csv` (the mapping
from sources to pictures) and its PNGs. The sets are built into `data/portraits.bin` by
`tools/make_portraits.py` (needs Python with Pillow). The pack, `runtime/portraits.c` and the settings keep the name
"portraits" from when there were only those: don't rename them, people use the pack and `SO1_PORTRAITS`.

## Build

- Only the sets named in `PORTRAITS` in the Makefile are built.
- Delete `data/portraits.bin` after changing `PORTRAITS`, a set's CSV, or its PNGs, so it is rebuilt.

## Interface art: `ui_2x/`

- Not part of `portraits.bin`: `tools/make_ui_art.py` builds `data/uiart.bin` (format `SOU1`), read by
  `runtime/ui.c`. `make` rebuilds it when a PNG changes.
- `<sheet>_original.png` / `_2x.png`: colour numbers 0-15 of the game's 256x256 textures. Matched in 8x8
  squares; squares that are all 0 in the original are left alone. The PNG palettes are only for viewing.
- `pictures/`: textures replaced whole, with their own colours; matched by exact palette and pixels.

## Runtime

- Pack format `SOP4`, read by `runtime/portraits.c`.
- A game texture is matched by the md5 of its palette and pixels (a cheap hash filters first) and replaced
  by a 2x picture. The archive `so1pack.bin` is never modified.
- A background thread loads pictures ahead of time (scene unpack, menu file read, item unpack). The
  original is never drawn; a picture that isn't ready is left out of the frame.
- `SO1_PORTRAITS=0` shows the game's own pictures; `SO1_PORTRAITTEST=ms|-1` checks late or failed pictures
  on PC.

## Reading the folder

- Use the CSVs for the mapping. Open a PNG only to check a picture visually: images are expensive in
  context.
