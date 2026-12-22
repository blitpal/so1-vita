"""Makes the Vita icon, LiveArea, splash and save icon from the PSP game's own artwork.

Usage:   python tools/make_art.py
Takes no parameters. Run it once before `make vita`. Needs Pillow.

Reads (none of these pictures are in the repository):
  assets/psp/ICON0.PNG, PIC1.PNG   from PSP_GAME on the disc
  assets/psp/SAVEICON.PNG          optional: ICON0.PNG of a PSP save, for the logo; without it, the disc's ICON0
  assets/psp_2x/ICON0.png, PIC1.png, SAVEICON.png
                                   optional: your own versions at exactly twice the size, made with any tool;
                                   for a missing one the PSP picture is enlarged here
  assets/launchicon.png            optional: the LiveArea start button, 280x158, used as it is; without it, one is
                                   made from PIC1 and the logo
Writes:
  assets/saveicon.png
  assets/sce_sys/icon0.png, pic0.png
  assets/sce_sys/livearea/contents/bg.png, startup.png

The Vita installer wants 8-bit palette PNGs of exact sizes."""
import os
from PIL import Image, ImageChops
here = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'assets')
def load(n):       # always twice the PSP size
    p = os.path.join(here, 'psp_2x', n + '.png')
    if os.path.exists(p): return Image.open(p).convert('RGBA')
    im = Image.open(os.path.join(here, 'psp', n + '.PNG')).convert('RGBA')
    return im.resize((im.width * 2, im.height * 2), Image.Resampling.LANCZOS)
def save(im, p, dither=True):
    p = os.path.join(here, p); os.makedirs(os.path.dirname(p), exist_ok=True)
    im = im.convert('RGB')          # quantize() dithers only when it is given a palette
    pal = im.quantize(256, method=Image.Quantize.MEDIANCUT, kmeans=4)
    im.quantize(palette=pal, dither=Image.Dither.FLOYDSTEINBERG if dither else Image.Dither.NONE).save(p, optimize=True)
L = Image.Resampling.LANCZOS
has_logo = any(os.path.exists(os.path.join(here, p)) for p in ('psp_2x/SAVEICON.png', 'psp/SAVEICON.PNG'))
pic1, logo = load('PIC1'), load('SAVEICON' if has_logo else 'ICON0')
save(pic1, 'sce_sys/pic0.png')                                   # splash: exactly 2x
save(pic1.resize((882, 500), L).crop((42, 0, 882, 500)), 'sce_sys/livearea/contents/bg.png')
# start button: assets/launchicon.png (made by hand, the logo higher so that the
# system's Start bar below it covers none of it, as in Second Evolution)
if os.path.exists(os.path.join(here, 'launchicon.png')): st = Image.open(os.path.join(here, 'launchicon.png')).convert('RGB')
else:
    st = pic1.resize((280, 159), L).crop((0, 0, 280, 158)).convert('RGB')
    if has_logo:                    # white on black: added to the picture, in its upper part
        lg = logo.convert('RGB').resize((200, 111), L); top = Image.new('RGB', st.size); top.paste(lg, (40, 4)); st = ImageChops.screen(st, top)
assert st.size == (280, 158), 'launchicon.png must be 280x158'
save(st, 'sce_sys/livearea/contents/startup.png', dither=False)     # closest to the drawing: dithering added stray dots
# bubble (shown through a round mask): the hero's face with the logo below
b = pic1.crop((644, 212, 876, 444)).resize((128, 128), L).convert('RGB')
shade = Image.new('L', (1, 128)); shade.putdata([max(0, min(215, (y - 58) * 9)) for y in range(128)])
b = Image.composite(Image.new('RGB', b.size, (6, 10, 40)), b, shade.resize((128, 128)))
if has_logo:
    lg = logo.convert('RGB'); lg = lg.crop(lg.convert('L').point(lambda v: 255 * (v > 24)).getbbox())   # white on black
    w = 108; lg = lg.resize((w, round(lg.height * w / lg.width)), L)
    top = Image.new('RGB', b.size); top.paste(lg, ((128 - w) // 2, 118 - lg.height))
    b = ImageChops.screen(b, top)
save(b, 'sce_sys/icon0.png')
s = Image.new('RGBA', (160, 90), (0, 0, 0, 255)); g = logo.resize((160, 89), L); s.alpha_composite(g, (0, 0))
save(s, 'saveicon.png')
