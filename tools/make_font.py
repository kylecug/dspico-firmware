#!/usr/bin/env python3
# Builds the font blob of the in-game guide reader from a Fusion Pixel 12px BDF
# (SIL Open Font License 1.1, https://github.com/TakWolf/fusion-pixel-font).
#
# Characters: ASCII, the whole of GB2312 (symbols, 6763 hanzi), full width forms, general punctuation.
# Blob layout (little endian):
#   u32 magic 'IGF1'   u32 count   u32 data_offset (from the start of the blob)
#   u16 codepoint[count]  (sorted)
#   u32 offset[count]     (from data_offset)
#   glyph: u8 width (6 or 12), then 12 rows, one byte per row when width <= 8, else two bytes (big end first,
#          leftmost pixel = top bit of the first byte)
import argparse, struct, sys

ap = argparse.ArgumentParser()
ap.add_argument('--bdf', nargs='+', required=True, help='tried in order, the first with the glyph wins')
ap.add_argument('--out', required=True)
a = ap.parse_args()

def load(path):
    g = {}
    cp = None; w = None; rows = None; bbx = None
    for line in open(path, encoding='utf-8'):
        t = line.split()
        if not t: continue
        if t[0] == 'ENCODING': cp = int(t[1])
        elif t[0] == 'DWIDTH': w = int(t[1])
        elif t[0] == 'BBX': bbx = tuple(int(x) for x in t[1:5])
        elif t[0] == 'BITMAP': rows = []
        elif t[0] == 'ENDCHAR':
            if cp is not None and 0 < cp < 0x10000 and rows is not None:
                g[cp] = (w, bbx, rows)
            cp = None; rows = None
        elif rows is not None: rows.append(int(t[0], 16) << (4 * (4 - len(t[0])) if len(t[0]) < 4 else 0) if False else t[0])
    return g

def norm(w, bbx, rows):
    # a 12 row cell; the bitmap rows are hex strings of whole bytes, the leftmost pixel is the top bit
    bw, bh, bx, by = bbx
    cellw = 12 if w > 8 else 6
    ascent = 10
    out = []
    top = ascent - (by + bh)  # first row of the bitmap inside the cell
    for r in range(12):
        i = r - top
        v = 0
        if 0 <= i < bh:
            h = rows[i]
            bits = len(h) * 4
            n = int(h, 16)
            for x in range(bw):
                if n >> (bits - 1 - x) & 1:
                    px = bx + x
                    if 0 <= px < cellw: v |= 1 << (15 - px)
        out.append(v)
    return cellw, out

fonts = [load(p) for p in a.bdf]
cps = set(range(0x20, 0x7F))
for hi in range(0xA1, 0xF8):
    for lo in range(0xA1, 0xFF):
        try: cps.add(ord(bytes([hi, lo]).decode('gb2312')))
        except Exception: pass
cps |= set(range(0xFF01, 0xFF5F)) | set(range(0x2010, 0x2027)) | {0x3000, 0x3001, 0x3002, 0x300C, 0x300D, 0x300E, 0x300F, 0x00B7, 0x2026}
cps = sorted(c for c in cps if any(c in f for f in fonts))

glyphs = []; offs = []; pos = 0
for c in cps:
    f = next(f for f in fonts if c in f)
    w, bbx, rows = f[c]
    cw, rr = norm(w, bbx, rows)
    b = bytes([cw])
    for v in rr:
        b += bytes([v >> 8]) if cw <= 8 else struct.pack('>H', v)
    offs.append(pos); pos += len(b); glyphs.append(b)
n = len(cps)
data_off = 12 + n * 2 + n * 4
blob = struct.pack('<4sII', b'IGF1', n, data_off) + b''.join(struct.pack('<H', c) for c in cps) + b''.join(struct.pack('<I', o) for o in offs) + b''.join(glyphs)
open(a.out, 'wb').write(blob)
print(n, 'glyphs,', len(blob), 'bytes')
