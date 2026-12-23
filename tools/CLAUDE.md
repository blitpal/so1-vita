# tools/ : build helpers

- `make_portraits.py`: builds `data/portraits.bin` from `portraits/`. See `portraits/CLAUDE.md`.
- `make_ui_art.py`: builds `data/uiart.bin` from `portraits/ui_2x/`. The Makefile runs it.
- `make_art.py`: rebuilds the Vita icon, LiveArea, splash and save icon in `assets/`. Output is 8-bit palette
  PNGs of exact sizes. `assets/launchicon.png` (280x158, the Start button) is drawn by hand and not in
  the repository: use it as it is, never regenerate it.
- `vita_gap.py`: pads the Vita link to work around a vita-elf-create crash. The Makefile runs it.

Do not read the large archives (`so1pack.bin`) in bulk from a script or a tool. Read single known files by
offset from the archive's file table.
