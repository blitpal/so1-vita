"""Packs larger portraits, menu, item and title pictures into portraits.bin (read by runtime/portraits.c).

Usage:   python tools/make_portraits.py [OUT [SETS]]
  OUT    file to write; default data/portraits.bin
  SETS   names of sets, with a comma and no space between them; default dialogue_2x_sharp
Example: python tools/make_portraits.py data/portraits.bin items_2x_sharp,title_text_2x
`make vita` runs it with the sets in the Makefile's PORTRAITS. Needs Pillow.

Reads, for each set:
  portraits/<set>_sources.csv      one line a picture. Columns:
    file                                 the PNG, below portraits/
    md5_palette_and_pixels_of_original   how the game's picture is recognised
    original_width, original_height      256 if left out; the PNG must be exactly twice that size
    archive_sector                       where its file starts in so1pack.bin; 0 or left out: inside event files
    quick_hash (or quick_hash_bytes_2048_to_2111)
                                         needed for originals of fewer than 65536 pixels: FNV-1a, in hex, of 64 bytes
                                         of the pixels, from 2048 on, or from the middle if they are fewer than 4096
  the PNGs named there

File format: "SOP4", count, then per picture the md5, offset, size, width and height of the original, archive sector and
quick hash; then the pictures, RGBA at twice that size in QOI chunks without its header or end mark."""
import csv, os, struct, sys
from PIL import Image
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')


def qoi(px):
    out, seen, prev, run = bytearray(), [(0, 0, 0, 0)] * 64, (0, 0, 0, 255), 0
    for p in px:
        if p == prev:
            run += 1
            if run == 62: out.append(0xC0 | 61); run = 0
            continue
        if run: out.append(0xC0 | run - 1); run = 0
        r, g, b, a = p
        h = (r * 3 + g * 5 + b * 7 + a * 11) & 63
        if seen[h] == p: out.append(h)
        else:
            seen[h] = p
            if a == prev[3]:
                w = lambda d: ((d + 128) & 255) - 128
                dr, dg, db = w(r - prev[0]), w(g - prev[1]), w(b - prev[2])
                if -2 <= dr <= 1 and -2 <= dg <= 1 and -2 <= db <= 1: out.append(0x40 | dr + 2 << 4 | dg + 2 << 2 | db + 2)
                elif -32 <= dg <= 31 and -8 <= dr - dg <= 7 and -8 <= db - dg <= 7: out += bytes((0x80 | dg + 32, dr - dg + 8 << 4 | db - dg + 8))
                else: out += bytes((0xFE, r, g, b))
            else: out += bytes((0xFF, r, g, b, a))
        prev = p
    if run: out.append(0xC0 | run - 1)
    return bytes(out)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'data', 'portraits.bin')
    name = sys.argv[2] if len(sys.argv) > 2 else 'dialogue_2x_sharp'
    rows = [r for n in name.split(',') for r in csv.DictReader(open(os.path.join(ROOT, 'portraits', n + '_sources.csv')))]
    head, body = b'', b''
    base = 8 + 36 * len(rows)
    for r in rows:
        im = Image.open(os.path.join(ROOT, 'portraits', r['file'])).convert('RGBA')
        w, h = int(r.get('original_width') or 256), int(r.get('original_height') or 256)
        assert im.size == (2 * w, 2 * h), r['file']
        raw = im.tobytes()
        d = qoi([(0, 0, 0, 0) if not raw[i + 3] else tuple(raw[i:i + 4]) for i in range(0, len(raw), 4)])
        head += bytes.fromhex(r['md5_palette_and_pixels_of_original']) + struct.pack('<IIHHII', base + len(body), len(d), w, h, int(r.get('archive_sector') or 0), int(r.get('quick_hash_bytes_2048_to_2111') or r.get('quick_hash') or '0', 16))
        body += d
    with open(out, 'wb') as f: f.write(b'SOP4' + struct.pack('<I', len(rows)) + head + body)
    print(len(rows), 'portraits,', base + len(body), 'bytes ->', out)


main()
