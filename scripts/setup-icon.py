#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Build a classic planar Workbench tool icon from the AmigaOS DiskObject layout."""

import struct
import sys
from pathlib import Path


def icon():
    width, height = 48, 24
    pixels = [[0] * width for _ in range(height)]

    def rect(x, y, w, h, color):
        for row in pixels[y:y + h]:
            row[x:x + w] = [color] * w

    # PCI card, bracket, two fans and edge connector.
    rect(0, 0, 7, 2, 1)
    rect(3, 1, 3, 22, 1)
    rect(6, 2, 42, 18, 1)
    rect(6, 3, 41, 16, 3)
    rect(6, 3, 40, 1, 2)
    for x in range(10, 40, 3):
        rect(x, 20, 2, 3, 1)
    for cx in (17, 36):
        for y in range(-7, 8):
            for x in range(-8, 9):
                radius = x * x + y * y
                if radius <= 49:
                    pixels[y + 11][x + cx] = 2 if radius <= 4 or 31 <= radius <= 40 else 1

    disk = bytearray(78)
    struct.pack_into(">HH", disk, 0, 0xe310, 1)
    struct.pack_into(">HHHHHI", disk, 12, width, height, 4, 1, 1, 1)
    disk[48] = 3  # WBTOOL
    struct.pack_into(">II", disk, 58, 0x80000000, 0x80000000)
    struct.pack_into(">I", disk, 74, 32768)
    disk.extend(struct.pack(">hhHHHIBBI", 0, 0, width, height, 2, 1, 3, 0, 0))
    for plane in range(2):
        for row in pixels:
            bits = sum(((color >> plane) & 1) << i for i, color in enumerate(reversed(row)))
            disk.extend(bits.to_bytes(width // 8, "big"))
    return disk


if __name__ == "__main__":
    Path(sys.argv[1]).write_bytes(icon())
