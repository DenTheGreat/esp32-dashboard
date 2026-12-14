"""The gaming tab at the panel's true size, to judge legibility at desk distance (0.5.0-rc3).

    python3 truesize.py out        writes out/truesize_sheet.png (120 dpi) from the sim's renders

The 480x480 glass is 4.0" across the diagonal, so 71.8 mm square; the 86-box module around it is 86 mm. At 120 dpi
that is 339 px of screen inside a 406 px frame. View the sheet at 100 % on a screen of about 120 dpi (check the 50 mm
ruler with a real one and zoom until it matches), or print it at 120 dpi.
"""
import os
import sys

from PIL import Image, ImageDraw

DPI = 120
MM = DPI / 25.4
SCREEN = round(71.8 * MM)  # 4.0" diagonal, square
FRAME = round(86 * MM)
SHOTS = [("y6_gaming_dota_early", "Dota 2, 2:10"), ("y7_gaming_dota_mid", "Dota 2, Roshan and Aegis"),
         ("y9_gaming_dota_last_match", "Dota 2, last match"), ("y2_gaming_cs2_live", "CS2, in a match"),
         ("y3_gaming_cs2_last_match", "CS2, last match"), ("o2_bomb_kit_only", "CS2, bomb")]


def main(out):
    cols, pad, cap = 3, 30, 28
    w = cols * FRAME + (cols + 1) * pad
    rows = (len(SHOTS) + cols - 1) // cols
    h = 70 + rows * (FRAME + cap + pad) + 60
    sheet = Image.new("RGB", (w, h), (240, 240, 240))
    d = ImageDraw.Draw(sheet)
    d.text((pad, 20), "True size at %d dpi: the 86 mm module, the 71.8 mm (4.0\") glass. Match the ruler to a real one "
                      "before judging." % DPI, fill=(0, 0, 0))
    for i, (name, caption) in enumerate(SHOTS):
        path = os.path.join(out, name + ".png")
        if not os.path.exists(path):
            continue
        x = pad + i % cols * (FRAME + pad)
        y = 70 + i // cols * (FRAME + cap + pad)
        d.rectangle([x, y, x + FRAME - 1, y + FRAME - 1], fill=(26, 26, 26))
        img = Image.open(path).convert("RGB").resize((SCREEN, SCREEN), Image.LANCZOS)
        sheet.paste(img, (x + (FRAME - SCREEN) // 2, y + (FRAME - SCREEN) // 2))
        d.text((x, y + FRAME + 6), caption, fill=(0, 0, 0))
    y = h - 40
    d.line([pad, y, pad + round(50 * MM), y], fill=(0, 0, 0), width=3)
    for k in range(6):
        tx = pad + round(k * 10 * MM)
        d.line([tx, y - 8, tx, y], fill=(0, 0, 0), width=2)
    d.text((pad + round(50 * MM) + 10, y - 12), "50 mm", fill=(0, 0, 0))
    dest = os.path.join(out, "truesize_sheet.png")
    sheet.save(dest, dpi=(DPI, DPI))
    print(dest)


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "out")
