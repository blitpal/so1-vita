"""Packs interface art of twice the size into uiart.bin (read by runtime/ui.c).

Usage:   python tools/make_ui_art.py [OUT]
  OUT    file to write; default data/uiart.bin
`make vita` runs it when portraits/ui_2x/ has pictures. Needs Pillow.

Reads, in portraits/ui_2x/ (these pictures are not in the repository):
  <sheet>_original.png, <sheet>_2x.png
      for each sheet: icons, camp, system, flags, battle (all five are needed). Palette PNGs, 256 and 512 pixels wide,
      with colour numbers 0-15 as in the game's texture. Squares of 8x8 that are all 0 in the original are left alone
      by the port. The palettes are only for looking at them: the game's own are used.
  pictures/<name>_original.png, pictures/<name>_2x.png
      any number of pictures with a texture of their own. The original is a palette PNG of up to 16 colours, and its
      palette matters (with its alphas: the game's picture is known by it). The larger one has its own colours, at
      most 256.

File format: "SOU1", number of sheets, number of pictures; for each sheet: rows of squares, the original squares (4 bytes a
line, first pixel in the low half), the larger ones (16x16, in Z order with y in the lowest bit, 4 bits a pixel); for each
picture: width and height of the original, its 16 colours (RGBA), its pixels, 256 colours, the larger pixels, row by row."""
import os, struct, sys
from PIL import Image
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
SRC = os.path.join(ROOT, 'portraits', 'ui_2x')
SHEETS = 'icons', 'camp', 'system', 'flags', 'battle'
Z = [(sum((i >> 2 * b + 1 & 1) << b for b in range(4)), sum((i >> 2 * b & 1) << b for b in range(4))) for i in range(256)]


def pack(v): return bytes(v[i] | v[i + 1] << 4 for i in range(0, len(v), 2))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'data', 'uiart.bin')
    pics = sorted(f[:-len('_2x.png')] for f in os.listdir(os.path.join(SRC, 'pictures')) if f.endswith('_2x.png'))
    d = b'SOU1' + struct.pack('<II', len(SHEETS), len(pics))
    for s in SHEETS:
        a, b = (Image.open(os.path.join(SRC, s + e)) for e in ('_original.png', '_2x.png'))
        assert a.mode == b.mode == 'P' and a.width == 256 and a.height % 8 == 0 and b.size == (512, 2 * a.height), s
        assert max(a.tobytes()) < 16 and max(b.tobytes()) < 16, s
        p, q = a.load(), b.load()
        at = [(x, y) for y in range(0, a.height, 8) for x in range(0, 256, 8)]
        d += struct.pack('<I', a.height // 8)
        d += b''.join(pack([p[x + i, y + j] for j in range(8) for i in range(8)]) for x, y in at)
        d += b''.join(pack([q[2 * x + i, 2 * y + j] for i, j in Z]) for x, y in at)
    for s in pics:
        a, b = (Image.open(os.path.join(SRC, 'pictures', s + e)) for e in ('_original.png', '_2x.png'))
        b = b.convert('RGBA')
        assert a.mode == 'P' and b.size == (2 * a.width, 2 * a.height) and max(a.tobytes()) < 16, s
        px = [p if p[3] else (0, 0, 0, 0) for p in zip(*[iter(b.tobytes())] * 4)]
        cols = sorted(set(px)); at = {c: i for i, c in enumerate(cols)}
        assert len(cols) <= 256, s
        pal = a.getpalette()[:48]; t = a.info['transparency']; al = [255 * (i != t) for i in range(16)] if isinstance(t, int) else list(t.ljust(16, b'\xff'))[:16]
        d += struct.pack('<II', *a.size) + b''.join(bytes(pal[3 * i:3 * i + 3] + al[i:i + 1]) for i in range(16)) + pack(a.tobytes())
        d += b''.join(map(bytes, cols)).ljust(1024, b'\0') + bytes(at[p] for p in px)
    with open(out, 'wb') as f: f.write(d)
    print(len(SHEETS), 'sheets,', len(pics), 'pictures,', len(d), 'bytes ->', out)


main()
