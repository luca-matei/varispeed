#!/usr/bin/env python3
"""Draws varispeed.ico (the app's file icon): a white dial on a dark disc, at 16-256 px."""
import math, struct, os

def pixels(size):
    c = size / 2.0
    disc = size * 0.48
    r_out, r_in = size * 0.36, size * 0.36 - max(1.2, size * 0.075)
    ang = -math.pi / 5
    nx, ny = math.sin(-ang), -math.cos(-ang)
    nlen, nw, hub = size * 0.28, max(0.7, size * 0.045), size * 0.075
    out = []
    for y in range(size):
        row = []
        for x in range(size):
            d_hits = g_hits = 0
            for sy in range(4):
                for sx in range(4):
                    dx, dy = x + (sx + .5) / 4 - c, y + (sy + .5) / 4 - c
                    r = math.hypot(dx, dy)
                    if r <= disc:
                        d_hits += 1
                        along, across = dx * nx + dy * ny, abs(dx * ny - dy * nx)
                        if (r_in <= r <= r_out) or (0 <= along <= nlen and across <= nw) or r <= hub:
                            g_hits += 1
            a = d_hits / 16
            g = g_hits / max(1, d_hits)
            v = int(round(40 + (255 - 40) * g))       # dark grey disc, white glyph
            row.append((v, v, v, int(round(a * 255))))
        out.append(row)
    return out

def bmp_entry(size):
    px = pixels(size)
    header = struct.pack('<IiiHHIIiiII', 40, size, size * 2, 1, 32, 0, 0, 0, 0, 0, 0)
    data = b''.join(struct.pack('<BBBB', b, g, r, a) for row in reversed(px) for (r, g, b, a) in row)
    mask_row = ((size + 31) // 32) * 4
    return header + data + b'\0' * (mask_row * size)

sizes = [16, 20, 24, 32, 40, 48, 64, 256]
entries = [bmp_entry(s) for s in sizes]
offset = 6 + 16 * len(sizes)
ico = struct.pack('<HHH', 0, 1, len(sizes))
for s, e in zip(sizes, entries):
    ico += struct.pack('<BBBBHHII', s % 256, s % 256, 0, 0, 1, 32, len(e), offset)
    offset += len(e)
ico += b''.join(entries)
path = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'varispeed.ico')
open(path, 'wb').write(ico)
print('wrote', path, len(ico), 'bytes')
