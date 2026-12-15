#!/usr/bin/env python3
"""Generate the PWA icons (icon-192.png, icon-512.png) - pure Python, no PIL.

Draws a simple "baby monitor camera" glyph: dark rounded square, light lens
ring, cyan pupil. Writes 8-bit RGB PNGs with zlib + struct only.

Usage: python3 src/tools/make-icons.py   (output: src/webview/icons/)
"""
import os
import struct
import zlib

OUT_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                       "webview", "icons")

BG = (24, 27, 36)        # page background (#181b24)
CARD = (42, 48, 64)      # card grey (#2a3040)
RING = (226, 232, 240)   # lens ring (#e2e8f0)
PUPIL = (76, 194, 255)   # accent cyan (#4cc2ff)
DOT = (255, 209, 102)    # rec dot (#ffd166)


def rounded_square(x, y, n, radius):
    """True when (x, y) is inside a rounded square of size n."""
    if not (0 <= x < n and 0 <= y < n):
        return False
    rx = min(max(x, radius), n - 1 - radius)
    ry = min(max(y, radius), n - 1 - radius)
    return (x - rx) ** 2 + (y - ry) ** 2 <= radius ** 2 or (
        radius <= x < n - radius or radius <= y < n - radius)


def render(n):
    """Return an n x n RGB pixel buffer."""
    px = bytearray(n * n * 3)
    rad = n // 6
    cx = cy = n / 2
    r_out = n * 0.30          # lens outer radius
    r_in = n * 0.18           # pupil radius
    for y in range(n):
        for x in range(n):
            i = (y * n + x) * 3
            if not rounded_square(x, y, n, rad):
                px[i:i + 3] = b"\x00\x00\x00"  # corners: black (RGB PNG)
                continue
            d2 = (x - cx) ** 2 + (y - cy) ** 2
            if d2 <= r_in ** 2:
                px[i:i + 3] = bytes(PUPIL)
            elif d2 <= r_out ** 2:
                px[i:i + 3] = bytes(RING)
            else:
                px[i:i + 3] = bytes(CARD)
            # small "recording" dot top-right
            if (x - n * 0.78) ** 2 + (y - n * 0.22) ** 2 <= (n * 0.045) ** 2:
                px[i:i + 3] = bytes(DOT)
    return px


def png_chunk(tag, data):
    return (struct.pack("!I", len(data)) + tag + data
            + struct.pack("!I", zlib.crc32(tag + data) & 0xFFFFFFFF))


def write_png(path, n, px):
    raw = b"".join(b"\x00" + bytes(px[y * n * 3:(y + 1) * n * 3])
                   for y in range(n))
    ihdr = struct.pack("!IIBBBBB", n, n, 8, 2, 0, 0, 0)  # 8-bit RGB
    png = (b"\x89PNG\r\n\x1a\n"
           + png_chunk(b"IHDR", ihdr)
           + png_chunk(b"IDAT", zlib.compress(raw, 9))
           + png_chunk(b"IEND", b""))
    with open(path, "wb") as f:
        f.write(png)
    print("wrote", path, f"({len(png)} bytes)")


def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    write_png(os.path.join(OUT_DIR, "icon-512.png"), 512, render(512))
    write_png(os.path.join(OUT_DIR, "icon-192.png"), 192, render(192))


if __name__ == "__main__":
    main()
