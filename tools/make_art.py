"""Makes the Vita icon, LiveArea, splash and picture for saves from the PSP game's own artwork.

Usage:   python tools/make_art.py [ARCHIVE [START]]
  ARCHIVE  file with the game's archive so1pack.bin in it; default: data/so1pack.bin
  START    the byte in ARCHIVE where so1pack.bin begins; default: 0. The builder app gives a disc image and the place in it
Example: python tools/make_art.py game.iso 123456789
Run it once before `make vita`. Needs Pillow.

Reads (none of these are in the repository):
  ARCHIVE                          330 KB of it, for the picture the game gives its saves (the logo on black)
  assets/psp/ICON0.PNG, PIC1.PNG   from PSP_GAME on the disc
  assets/psp_2x/ICON0.png, PIC1.png, SAVEICON.png (the picture for saves)
                                   optional: your own versions at exactly twice the size, made with any tool;
                                   for a missing one the PSP picture is enlarged here
  assets/launchicon.png            optional: the LiveArea start button, 280x158, used as it is; without it, the
                                   disc's ICON0 at twice its size, its edges trimmed to fit
Writes:
  assets/saveicon.png
  assets/sce_sys/icon0.png, pic0.png
  assets/sce_sys/livearea/contents/bg.png, startup.png

The Vita installer wants 8-bit palette PNGs of exact sizes."""
import io, os, struct, sys
from PIL import Image, ImageChops
here = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'assets')
def save_picture():
    """The PNG the game puts in its saves, 144x80, from the file of its save menu."""
    archive = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, '..', 'data', 'so1pack.bin')
    with open(archive, 'rb') as f: f.seek(int(sys.argv[2] if len(sys.argv) > 2 else 0) + 69484544 + 0x2800); d = f.read(320 << 10)
    if d[:4] != b'SLZ\x02': sys.exit('%s is not the archive of the USA version' % archive)
    size, i, o, flags = struct.unpack_from('<I', d, 8)[0], 16, bytearray(), 1
    while len(o) < size:            # LZ, as lz_unpack() in runtime/hooks.c
        if flags == 1: flags = d[i] | 256; i += 1
        if flags & 1: o.append(d[i]); i += 1
        else:
            n, off = (d[i + 1] >> 4) + 3, d[i] | (d[i + 1] & 15) << 8; i += 2
            if n < 18:
                for _ in range(n): o.append(o[-off])
            elif off < 256: o += d[i:i + 1] * (off + 19); i += 1
            else: o += bytes([off & 255]) * ((off >> 8) + 3)
        flags >>= 1
    return io.BytesIO(o[0x2B20:0x2B20 + 24624])
def load(n):       # always twice the PSP size
    p = os.path.join(here, 'psp_2x', n + '.png')
    if os.path.exists(p): return Image.open(p).convert('RGBA')
    im = Image.open(save_picture() if n == 'SAVEICON' else os.path.join(here, 'psp', n + '.PNG')).convert('RGBA')
    return im.resize((im.width * 2, im.height * 2), Image.Resampling.LANCZOS)
def save(im, p, dither=True):
    p = os.path.join(here, p); os.makedirs(os.path.dirname(p), exist_ok=True)
    im = im.convert('RGB')          # quantize() dithers only when it is given a palette
    pal = im.quantize(256, method=Image.Quantize.MEDIANCUT, kmeans=4)
    im.quantize(palette=pal, dither=Image.Dither.FLOYDSTEINBERG if dither else Image.Dither.NONE).save(p, optimize=True)
L = Image.Resampling.LANCZOS
pic1, logo = load('PIC1'), load('SAVEICON')
save(pic1, 'sce_sys/pic0.png')                                   # splash: exactly 2x
save(pic1.resize((882, 500), L).crop((42, 0, 882, 500)), 'sce_sys/livearea/contents/bg.png')
# start button: assets/launchicon.png (made by hand, the logo higher so that the
# system's Start bar below it covers none of it, as in Second Evolution)
if os.path.exists(os.path.join(here, 'launchicon.png')): st = Image.open(os.path.join(here, 'launchicon.png')).convert('RGB')
else:
    st = load('ICON0').convert('RGB').crop((4, 1, 284, 159))     # 288x160: trimmed, not scaled, to stay sharp
assert st.size == (280, 158), 'launchicon.png must be 280x158'
save(st, 'sce_sys/livearea/contents/startup.png', dither=False)     # closest to the drawing: dithering added stray dots
# bubble (shown through a round mask): the hero's face with the logo below
b = pic1.crop((644, 212, 876, 444)).resize((128, 128), L).convert('RGB')
shade = Image.new('L', (1, 128)); shade.putdata([max(0, min(215, (y - 58) * 9)) for y in range(128)])
b = Image.composite(Image.new('RGB', b.size, (6, 10, 40)), b, shade.resize((128, 128)))
lg = logo.convert('RGB'); lg = lg.crop(lg.convert('L').point(lambda v: 255 * (v > 24)).getbbox())   # white on black
w = 108; lg = lg.resize((w, round(lg.height * w / lg.width)), L)
top = Image.new('RGB', b.size); top.paste(lg, ((128 - w) // 2, 118 - lg.height))
b = ImageChops.screen(b, top)
save(b, 'sce_sys/icon0.png')
s = Image.new('RGBA', (160, 90), (0, 0, 0, 255)); g = logo.resize((160, 89), L); s.alpha_composite(g, (0, 0))
save(s, 'saveicon.png')
