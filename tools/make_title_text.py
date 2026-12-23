"""Draws the words of the title screen at twice their size, as the picture set title_text_2x.

Usage:   python tools/make_title_text.py [FONTS]
  FONTS  folder with YuGothB.ttc and YuGothM.ttc, the Yu Gothic fonts of Windows; default: Windows' own font folder.
         Required on Linux and macOS, with copies of those two files
Example: python3 tools/make_title_text.py ~/fonts
Afterwards delete data/portraits.bin, so that `make vita` packs it again. Needs Pillow.

Reads:   data/so1pack.bin                      only archive file 5056, to recognise the originals
Writes:  portraits/title_text_2x/*.png
         portraits/title_text_2x_sources.csv   for tools/make_portraits.py

The lettering is that of the English Second Evolution (Yu Gothic Bold, white with a dark outline; copyright lines in
Yu Gothic Medium), and of its size: measured on its title screen (New Game 127 pixels wide, Movie Gallery 159).
The originals are 16-colour pictures, each a 64-byte palette and then the pixels."""
import csv, hashlib, os, sys
from PIL import Image, ImageDraw, ImageFont
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
SECTOR, SIZE = 226025, 2572288
FONTS = os.path.join(sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.environ.get('WINDIR', ''), 'Fonts'), '')
if not os.path.exists(FONTS + 'YuGothB.ttc'): sys.exit('no YuGothB.ttc in %s: give the folder that has it' % FONTS)
# file, offset of the palette, size of the original, text, left edge and baseline at twice the size
WORDS = [('new_game', 0x8210, 'New Game', 3, 23), ('continue', 0x8650, 'Continue', 2, 23),
         ('movie_gallery', 0x8A90, 'Movie Gallery', 3, 23), ('voice_gallery', 0x8ED0, 'Voice Gallery', 2, 23)]
S = 8                                       # drawn larger, then reduced


def finish(im): return im.resize((im.width // S, im.height // S), Image.BOX)


def word(text, x, base):
    im = Image.new('L', (256 * S, 32 * S), 0); ol = im.copy()
    f = ImageFont.truetype(FONTS + 'YuGothB.ttc', 24 * S)
    x = x * S - f.getbbox(text, anchor='ls')[0]
    ImageDraw.Draw(im).text((x, base * S), text, font=f, fill=255, anchor='ls')
    ImageDraw.Draw(ol).text((x, base * S), text, font=f, fill=255, anchor='ls', stroke_width=2 * S, stroke_fill=255)
    im, ol = finish(im), finish(ol)
    out = Image.new('RGBA', im.size)        # white over a black outline
    out.putdata([((v * 255 // o,) * 3 + (o,)) if o else (0, 0, 0, 0) for v, o in zip(im.tobytes(), ol.tobytes())])
    return out


def marks():
    """six question marks on black, as in the original, which covers what is behind it"""
    im = Image.new('L', (256 * S, 32 * S), 0); d = ImageDraw.Draw(im)
    f = ImageFont.truetype(FONTS + 'YuGothB.ttc', 24 * S)
    for c in (6.5, 23.5, 41.5, 58.5, 75.5, 93.5): d.text((2 * c * S, 30 * S), '?', font=f, fill=255, anchor='ms')
    im = finish(im); return Image.merge('RGBA', (im, im, im, Image.new('L', im.size, 255)))


def copyright():
    im = Image.new('L', (1024 * S, 64 * S), 0); d = ImageDraw.Draw(im)
    f = ImageFont.truetype(FONTS + 'YuGothM.ttc', 18 * S)
    for t, base in (('\u00a9 1996, 2008 SQUARE ENIX CO., LTD. All Rights Reserved.', 23), ('Original version developed by tri-Ace Inc.', 47)):
        gap = S * 0.35; w = sum(f.getlength(c) + gap for c in t) - gap; x = 511 * S - w / 2
        for c in t: d.text((x, base * S), c, font=f, fill=255, anchor='ls'); x += f.getlength(c) + gap
    im = finish(im); w = Image.new('L', im.size, 255); return Image.merge('RGBA', (w, w, w, im))


def fnv(b):
    h = 2166136261
    for x in b: h = (h ^ x) * 16777619 & 0xFFFFFFFF
    return h


out = os.path.join(ROOT, 'portraits', 'title_text_2x'); os.makedirs(out, exist_ok=True)
with open(os.path.join(ROOT, 'data', 'so1pack.bin'), 'rb') as f: f.seek(SECTOR * 2048); b = f.read(SIZE)
rows = []
for name, off, w, h, im in [(n, o, 128, 16, word(t, x, y)) for n, o, t, x, y in WORDS] + [('question_marks', 0x9310, 128, 16, marks()), ('copyright', 0x9750, 512, 32, copyright())]:
    n = w * h // 2; px = b[off + 64:off + 64 + n]; q = 2048 if n >= 4096 else n // 2
    im.save(os.path.join(out, name + '.png'), optimize=True)
    rows.append([f'title_text_2x/{name}.png', hashlib.md5(b[off:off + 64] + px).hexdigest(), w, h, 5056, '8888', SECTOR, off, '%08x' % fnv(px[q:q + 64])])
with open(os.path.join(ROOT, 'portraits', 'title_text_2x_sources.csv'), 'w', newline='') as f:
    csv.writer(f).writerows([['file', 'md5_palette_and_pixels_of_original', 'original_width', 'original_height', 'archive_file', 'palette_format', 'archive_sector', 'offset_of_palette', 'quick_hash']] + rows)
