#!/usr/bin/python3
"""Convert a TTF/OTF to an LVGL 9 `lv_font_fmt_txt` C font (bpp 4, uncompressed, no kerning).

Produces the same layout as lv_font_conv 1.5.3 `--bpp 4 --format lvgl --no-compress`, using Pillow's
FreeType renderer, so no npm package is needed.

    ttf2lvgl.py FONT.ttf SIZE_PX NAME OUT.c (--symbols CHARS | --range 0x20-0x7E) [--tabular]

--tabular: the digits 0-9 all get the widest digit's advance, each centred in it (tabular figures), so a counting
number does not shift sideways as its digits change.
"""
import argparse
import math
import os

from PIL import Image, ImageDraw, ImageFont


def chars_from(args):
    cps = set()
    if args.symbols:
        cps.update(ord(c) for c in args.symbols)
    for r in args.range or []:
        a, _, b = r.partition("-")
        cps.update(range(int(a, 0), int(b or a, 0) + 1))
    return sorted(cps)


def render(font, ch):
    """(box_w, box_h, ofs_x, ofs_y, adv_w_16, pixels) with pixels as 0..15 ints, row-major."""
    adv16 = round(font.getlength(ch) * 16)
    x0, y0, x1, y1 = font.getbbox(ch, anchor="ls")  # relative to the baseline origin; y grows down
    w, h = x1 - x0, y1 - y0
    if w <= 0 or h <= 0:
        return 0, 0, 0, 0, adv16, []
    im = Image.new("L", (w, h), 0)
    ImageDraw.Draw(im).text((-x0, -y0), ch, font=font, fill=255, anchor="ls")
    px = [v >> 4 for v in im.tobytes()]
    return w, h, x0, -y1, adv16, px


def ranges(cps):
    out, start = [], cps[0]
    for prev, cur in zip(cps, cps[1:] + [None]):
        if cur != prev + 1:
            out.append((start, prev))
            start = cur
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("font"); ap.add_argument("size", type=int); ap.add_argument("name"); ap.add_argument("out")
    ap.add_argument("--symbols"); ap.add_argument("--range", action="append")
    ap.add_argument("--tabular", action="store_true")
    args = ap.parse_args()
    font = ImageFont.truetype(args.font, args.size)
    ascent, descent = font.getmetrics()
    cps = chars_from(args)
    digit_adv = max(round(font.getlength(d) * 16) for d in "0123456789") if args.tabular else None

    bitmap, dscs, idx = [], [], 0
    for cp in cps:
        w, h, ox, oy, adv, px = render(font, chr(cp))
        if digit_adv is not None and chr(cp) in "0123456789":
            ox += round((digit_adv - adv) / 32)  # centred in the common advance (adv is in 1/16 px)
            adv = digit_adv
        packed = bytes((px[i] << 4) | (px[i + 1] if i + 1 < len(px) else 0) for i in range(0, len(px), 2))
        dscs.append((idx, adv, w, h, ox, oy))
        bitmap.append((cp, packed))
        idx += len(packed)

    guard = "FONT_" + args.name.upper()
    o = []
    o.append("/*******************************************************************************\n"
             f" * Size: {args.size} px\n * Bpp: 4\n"
             f" * Opts: tools/fonts/ttf2lvgl.py {os.path.basename(args.font)} {args.size} {args.name}"
             f"{' --symbols ' + args.symbols if args.symbols else ''}"
             f"{''.join(' --range ' + r for r in args.range or [])}{' --tabular' if args.tabular else ''}\n"
             " ******************************************************************************/\n\n"
             "#include \"lvgl.h\"\n\n"
             f"#ifndef {guard}\n#define {guard} 1\n#endif\n\n#if {guard}\n\n"
             "static LV_ATTRIBUTE_LARGE_CONST const uint8_t glyph_bitmap[] = {\n")
    for cp, packed in bitmap:
        label = chr(cp) if 0x20 < cp < 0x7f and chr(cp) not in "\\*/" else f"U+{cp:04X}"
        o.append(f"    /* U+{cp:04X} \"{label}\" */\n")
        for i in range(0, len(packed), 16):
            o.append("    " + ", ".join(f"0x{b:x}" for b in packed[i:i + 16]) + ",\n")
        o.append("\n")
    o.append("};\n\nstatic const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {\n"
             "    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0} /* id = 0 reserved */,\n")
    o.append(",\n".join(f"    {{.bitmap_index = {i}, .adv_w = {a}, .box_w = {w}, .box_h = {h}, .ofs_x = {x}, .ofs_y = {y}}}"
                        for i, a, w, h, x, y in dscs))
    o.append("\n};\n\nstatic const lv_font_fmt_txt_cmap_t cmaps[] = {\n")
    gid, cm = 1, []
    for a, b in ranges(cps):
        cm.append(f"    {{.range_start = {a}, .range_length = {b - a + 1}, .glyph_id_start = {gid}, "
                  ".unicode_list = NULL, .glyph_id_ofs_list = NULL, .list_length = 0, "
                  ".type = LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY}")
        gid += b - a + 1
    o.append(",\n".join(cm))
    o.append(f"\n}};\n\nstatic const lv_font_fmt_txt_dsc_t font_dsc = {{\n"
             "    .glyph_bitmap = glyph_bitmap, .glyph_dsc = glyph_dsc, .cmaps = cmaps,\n"
             f"    .kern_dsc = NULL, .kern_scale = 0, .cmap_num = {len(cm)}, .bpp = 4, .kern_classes = 0,\n"
             "    .bitmap_format = 0,\n};\n\n"
             f"const lv_font_t {args.name} = {{\n"
             "    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,\n"
             "    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,\n"
             f"    .line_height = {ascent + descent},\n    .base_line = {descent},\n"
             "    .subpx = LV_FONT_SUBPX_NONE,\n"
             f"    .underline_position = {-math.ceil(descent / 3)},\n"
             f"    .underline_thickness = {max(1, round(args.size / 20))},\n"
             "    .dsc = &font_dsc,\n    .fallback = NULL,\n    .user_data = NULL,\n};\n\n"
             f"#endif /* {guard} */\n")
    with open(args.out, "w") as f:
        f.write("".join(o))
    print(f"{args.out}: {len(cps)} glyphs, {idx} bitmap bytes, line_height {ascent + descent}, base_line {descent}")


if __name__ == "__main__":
    main()
