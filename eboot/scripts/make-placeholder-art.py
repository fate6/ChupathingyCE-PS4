#!/usr/bin/env python3
"""Home-screen art when the checkout has none: a plain original icon and background.

The package needs sce_sys/icon0.png and sce_sys/pic1.png. A build normally takes them from
art/ (scripts/make-art.py, drawn from the player's own ui.map), or from scripts/art when
Pillow is not installed. This writes a plain pair with no game art in it, so a fresh clone
builds a package without carrying screenshots or renders of the game.

No dependencies: the PNGs are written here (zlib only).

    make-placeholder-art.py <sce_sys directory>
"""

import os
import struct
import sys
import zlib

BACKGROUND = (10, 16, 28)
RING = (86, 148, 214)
RING_DARK = (36, 62, 96)


def chunk(kind, data):
    return (struct.pack(">I", len(data)) + kind + data +
            struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF))


def write_png(path, width, height, pixel):
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # filter: none
        for x in range(width):
            raw.extend(pixel(x, y))
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    with open(path, "wb") as file:
        file.write(b"\x89PNG\r\n\x1a\n")
        file.write(chunk(b"IHDR", header))
        file.write(chunk(b"IDAT", zlib.compress(bytes(raw), 9)))
        file.write(chunk(b"IEND", b""))


def make_icon(size, path):
    centre = size / 2.0
    outer = size * 0.36
    inner = size * 0.30

    def pixel(x, y):
        dx = x + 0.5 - centre
        dy = y + 0.5 - centre
        distance = (dx * dx + dy * dy) ** 0.5
        if inner <= distance <= outer:
            return RING
        if distance < inner:
            return RING_DARK if (x - y) & 8 else BACKGROUND
        return BACKGROUND

    write_png(path, size, size, pixel)


def make_background(width, height, path):
    centre_x = width / 2.0
    centre_y = height / 2.0
    outer = height * 0.28
    inner = height * 0.24

    def pixel(x, y):
        dx = x + 0.5 - centre_x
        dy = y + 0.5 - centre_y
        distance = (dx * dx + dy * dy) ** 0.5
        if inner <= distance <= outer:
            return RING
        if distance < inner:
            return RING_DARK if (x - y) & 8 else BACKGROUND
        return BACKGROUND

    write_png(path, width, height, pixel)


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: make-placeholder-art.py <sce_sys directory>")
    folder = sys.argv[1]
    os.makedirs(folder, exist_ok=True)
    make_icon(512, os.path.join(folder, "icon0.png"))
    make_background(1920, 1080, os.path.join(folder, "pic1.png"))
    print("art: placeholder (no game art)")


if __name__ == "__main__":
    main()
