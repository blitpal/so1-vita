# tools/ : build helpers

- `make_portraits.py`: builds `data/portraits.bin` from `portraits/`. See `portraits/CLAUDE.md`.
- `make_ui_art.py`: builds `data/uiart.bin` from `portraits/ui_2x/`. The Makefile runs it.
- `make_art.py`: rebuilds the Vita icon, LiveArea, splash and picture for saves in `assets/`. Output is 8-bit palette
  PNGs of exact sizes. `assets/launchicon.png` (280x158, the Start button) is drawn by hand and not in
  the repository: use it as it is, never regenerate it. Without it the button shows the disc's ICON0.
  The picture for saves is cut out of `so1pack.bin` (330 KB read at a fixed place).
- `assets/sce_sys/livearea/contents/template.xml`: LiveArea layout, style `a1`. `frame3` is the 840x150 strip along the bottom;
  the Makefile fills in `@VERSION@` (-> `build/<build>/template.xml`). Vita3K centres frame text at half size and ignores
  its position and shadow: judge its look on a Vita. The dark box behind the version is
  `version_box.png` (840x150, transparent), the only picture in the repository.
- `vita_gap.py`: pads the Vita link to work around a vita-elf-create crash. The Makefile runs it.

Do not read the large archives (`so1pack.bin`) in bulk from a script or a tool. Read single known files by
offset from the archive's file table.
