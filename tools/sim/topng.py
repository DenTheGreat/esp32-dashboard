import sys, glob, os
from PIL import Image
for p in sorted(glob.glob(sys.argv[1] + "/*.rgb565")):
    d = open(p, "rb").read()
    img = Image.new("RGB", (480, 480))
    px = img.load()
    for i in range(480 * 480):
        v = d[2 * i] | d[2 * i + 1] << 8
        r = (v >> 11) & 31; g = (v >> 5) & 63; b = v & 31
        px[i % 480, i // 480] = (r * 255 // 31, g * 255 // 63, b * 255 // 31)
    img.save(p[:-7] + ".png")
    print(p[:-7] + ".png")
