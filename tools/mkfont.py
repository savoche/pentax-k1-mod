#!/usr/bin/env python3
"""Make card/K1/FONT.BIN: two monospace bitmap fonts (ASCII 32..126), 2 bits of coverage per pixel.
Rendered from DejaVu Sans Mono (Bitstream Vera / DejaVu licence, see NOTICE.md).
Layout: 'K1FN' u32 nfonts, then per font: u16 cw, ch, asc, first, count, row_bytes, u32 offset;
glyph data = count * ch * row_bytes, pixels packed 4 per byte, MSB first."""
import struct, sys, os
from PIL import Image, ImageDraw, ImageFont
FONTS = [('/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf', 22),
         ('/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf', 17)]
out = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'card', 'K1', 'FONT.BIN')
hdr, data = [], b''
for path, size in FONTS:
    f = ImageFont.truetype(path, size)
    asc, desc = f.getmetrics()
    cw = round(f.getlength('M')); ch = asc + desc
    rb = (cw + 3) // 4
    glyphs = b''
    for c in range(32, 127):
        im = Image.new('L', (cw, ch), 0)
        ImageDraw.Draw(im).text((0, 0), chr(c), font=f, fill=255)
        px = im.load()
        for y in range(ch):
            row = 0; bits = 0; rowb = b''
            for x in range(rb * 4):
                v = (px[x, y] + 42) // 85 if x < cw else 0
                row = (row << 2) | min(v, 3); bits += 2
                if bits == 8: rowb += bytes([row]); row = 0; bits = 0
            glyphs += rowb
    hdr.append((cw, ch, asc, 32, 95, rb, len(data)))
    data += glyphs
base = 8 + 16 * len(hdr)
blob = b'K1FN' + struct.pack('<I', len(hdr))
for cw, ch, asc, first, cnt, rb, off in hdr:
    blob += struct.pack('<6HI', cw, ch, asc, first, cnt, rb, base + off)
blob += data
assert len(blob) <= 0x6000, len(blob)
open(out, 'wb').write(blob)
print('FONT.BIN', len(blob), [(h[0], h[1]) for h in hdr])
