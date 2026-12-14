#!/usr/bin/python3
"""Writes a synthetic 96x96 cover (RGB565 little-endian, 18432 bytes) for the simulator's now-playing bar.

    python3 tools/sim/mkart.py tools/sim/art.rgb565

tools/test_all.sh runs it when the fixture is missing (*.rgb565 is not tracked).
"""
import struct
import sys

W = H = 96
out = bytearray()
for y in range(H):
    for x in range(W):
        r, g, b = 40 + x * 2, 60 + y, 200 - (x + y)  # a diagonal colour gradient
        if (x - 48) ** 2 + (y - 48) ** 2 < 24 ** 2:  # with a disc in the middle
            r, g, b = 240, 230 - y, 90
        out += struct.pack("<H", (r >> 3) << 11 | (g >> 2) << 5 | b >> 3)
open(sys.argv[1], "wb").write(out)
