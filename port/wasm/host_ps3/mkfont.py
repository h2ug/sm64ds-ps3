#!/usr/bin/env python3
"""mkfont.py FONT.ttf -- draws the letters of the first start's pages into first_font.png and first_font.h (first_pages.c).
Made once and kept with the sources; again only for another letter or another font. The font is Comfortaa Bold (SIL Open Font
License 1.1, Copyright 2011 The Comfortaa Project Authors; LICENCIAS.txt)."""
import os
import sys

from PIL import Image, ImageDraw, ImageFont

EM, CW, CH, LEFT, TOP, COLS = 64, 88, 100, 8, 16, 16
CHARS = [chr(c) for c in range(32, 127)] + sorted("¡¿«»ÀÁÂÄÇÈÉÊËÌÍÎÏÑÒÓÔÖÙÚÛÜŒßàáâäçèéêëìíîïñòóôöùúûüœ’…–")
CROSS, CIRCLE = "\ue000", "\ue001"          # the pad's buttons, drawn here


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    font = ImageFont.truetype(sys.argv[1], EM)
    chars = CHARS + [CROSS, CIRCLE]
    im = Image.new("L", (CW * COLS, CH * ((len(chars) + COLS - 1) // COLS)))
    d = ImageDraw.Draw(im)
    rows = []
    for i, c in enumerate(chars):
        x, y = i % COLS * CW, i // COLS * CH
        if c in (CROSS, CIRCLE):
            k = 4                            # large, then shrunk: PIL's circles have hard edges
            g = Image.new("L", (CW * k, CH * k))
            q = ImageDraw.Draw(g)
            cx, cy, r = (LEFT + 31) * k, (TOP + 39) * k, 30 * k
            q.ellipse((cx - r, cy - r, cx + r, cy + r), outline=255, width=6 * k)
            if c == CROSS:
                a = 12 * k
                for s in (1, -1):
                    q.line((cx - a, cy - s * a, cx + a, cy + s * a), fill=255, width=7 * k)
            else:
                q.ellipse((cx - 14 * k, cy - 14 * k, cx + 14 * k, cy + 14 * k), outline=255, width=6 * k)
            im.paste(g.resize((CW, CH), Image.LANCZOS), (x, y))
            adv = 62
        else:
            adv = font.getlength(c)
            box = font.getbbox(c)
            assert box[0] >= -LEFT and box[1] >= -TOP and box[2] <= CW - LEFT and box[3] <= CH - TOP, (c, box)   # it stays in its own cell
            d.text((x + LEFT, y + TOP), c, font=font, fill=255)
        rows.append("{0x%04x, %d}" % (ord(c), round(adv * 2)))
    im.save(os.path.join(here, "first_font.png"), optimize=True)
    with open(os.path.join(here, "first_font.h"), "w") as f:
        f.write("/* made by mkfont.py: the letters in first_font.png, a grid of cells, each with its letter's em box from FONT_LEFT, FONT_TOP */\n")
        f.write("enum { FONT_EM = %d, FONT_CW = %d, FONT_CH = %d, FONT_LEFT = %d, FONT_TOP = %d, FONT_COLS = %d, FONT_GLYPHS = %d };\n" % (EM, CW, CH, LEFT, TOP, COLS, len(chars)))
        f.write("static const struct { uint16_t code; uint8_t wide; } g_letter[FONT_GLYPHS] = {   /* wide: to the next one, in half pixels */\n")
        for i in range(0, len(rows), 9):
            f.write("    " + ", ".join(rows[i:i + 9]) + ",\n")
        f.write("};\n")
    print("%d letters, %dx%d, %d bytes" % (len(chars), im.width, im.height, os.path.getsize(os.path.join(here, "first_font.png"))))


if __name__ == "__main__":
    main()
