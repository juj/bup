#!/usr/bin/env python3
"""Draws bup's Windows icons: src/ui/win/bup.ico and src/overlay/*.ico.

The .ico files are checked in; run this only to change them. Needs nothing
beyond the Python standard library.
"""

import os
import struct
import zlib

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src")
SS = 6  # supersampling per axis


def segment_distance(px, py, a, b):
    ax, ay = a
    dx, dy = b[0] - ax, b[1] - ay
    t = max(0.0, min(1.0, ((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy)))
    return ((px - ax - t * dx) ** 2 + (py - ay - t * dy) ** 2) ** 0.5


def app_pixel(x, y):
    """Same design as the 'up to date' tray icon: a check mark on a green disk."""
    d = ((x - 8) ** 2 + (y - 8) ** 2) ** 0.5
    if d > 7.4:
        return None
    pts = [(4.6, 8.4), (7.0, 10.8), (11.4, 5.6)]
    if min(segment_distance(x, y, pts[0], pts[1]), segment_distance(x, y, pts[1], pts[2])) < 0.95 or d > 6.9:
        return (255, 255, 255)
    return (46, 143, 61)


def dot_pixel(color):
    """A small dot in the lower left corner, with a white rim to stand out on any icon."""
    def f(x, y):
        d = ((x - 4) ** 2 + (y - 12) ** 2) ** 0.5
        return None if d > 3.9 else (255, 255, 255) if d > 3.1 else color
    return f


def render(pixel, size):
    rows = []
    for y in range(size):
        row = bytearray([0])
        for x in range(size):
            r = g = b = n = 0
            for sy in range(SS):
                for sx in range(SS):
                    c = pixel((x + (sx + 0.5) / SS) * 16 / size, (y + (sy + 0.5) / SS) * 16 / size)
                    if c:
                        r, g, b, n = r + c[0], g + c[1], b + c[2], n + 1
            row += bytes([r // n, g // n, b // n, n * 255 // (SS * SS)]) if n else b"\0\0\0\0"
        rows.append(bytes(row))
    return rows


def png(rows, size):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(b"".join(rows), 9)) + chunk(b"IEND", b""))


def dib(rows, size):
    """Classic 32-bit icon image; small sizes stored as PNG are not understood everywhere."""
    out = struct.pack("<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0, 0, 0, 0, 0, 0)
    mask = b""
    for row in reversed(rows):
        px = row[1:]
        out += b"".join(bytes([px[i + 2], px[i + 1], px[i], px[i + 3]]) for i in range(0, len(px), 4))
        bits = bytearray((size + 31) // 32 * 4)
        for x in range(size):
            if px[x * 4 + 3] == 0:
                bits[x // 8] |= 0x80 >> (x % 8)
        mask += bytes(bits)
    return out + mask


def write_ico(path, pixel):
    images = []
    for size in (16, 20, 24, 32, 40, 48, 64, 128, 256):
        rows = render(pixel, size)
        images.append((size, png(rows, size) if size >= 128 else dib(rows, size)))
    offset = 6 + 16 * len(images)
    head = struct.pack("<HHH", 0, 1, len(images))
    for size, data in images:
        head += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    with open(path, "wb") as f:
        f.write(head + b"".join(d for _, d in images))


write_ico(os.path.join(ROOT, "ui", "win", "bup.ico"), app_pixel)
write_ico(os.path.join(ROOT, "overlay", "ok.ico"), dot_pixel((46, 170, 70)))
write_ico(os.path.join(ROOT, "overlay", "pending.ico"), dot_pixel((245, 140, 10)))
