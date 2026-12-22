#!/usr/bin/env python3
"""banner.py OUT.png [FONT.ttf] -- draws the picture at the top of the project's page (1280x400): the icon's painting, made wide, with
the name beside the star. Drawn by code like the icon (icon.py). The letters are Comfortaa Bold (SIL Open Font License 1.1)."""
import math
import sys

from PIL import Image, ImageChops, ImageDraw, ImageFont

import icon
from icon import castle, cloud, ground, mountain, pine, ramp, rgb

icon.W, icon.H, icon.S = 640, 200, 4
icon.CX, icon.CY = 150, 99
W, H, S = icon.W, icon.H, icon.S


def scene(c):
    c.set_source(ramp(0, 0, 0, 150, ((0, "#16369f"), (.36, "#2873e0"), (.70, "#74c5fa"), (.95, "#fff0c4"), (1, "#ffe3a0"))))
    c.paint()
    for x, y, k in ((40, 42, .85), (300, 30, .62), (438, 27, .95), (590, 46, 1.0)):
        cloud(c, x, y, k)
    for x, y, w, h, a, b in ((452, 150, 50, 42, "#9cc3ee", "#7ba3d8"), (622, 150, 52, 62, "#86b3e8", "#5d8acb"), (562, 150, 62, 88, "#9cc8f5", "#5f8ccf")):
        mountain(c, x, y, w, h, a, b)
    ground(c, lambda x: 135 + 8 * math.sin(x / 58 + 2.4) + 3 * math.sin(x / 23), 3, ("#3fae72", "#a0e79c"), ("#5cc494", "#b9f0b6"))
    castle(c, 38, 136, .92)
    for x, y, k in ((66, 143, 1.15), (76, 146, .95), (232, 141, 1.1), (243, 144, 1.35), (330, 145, 1.0), (341, 147, 1.2), (468, 143, 1.0), (479, 146, 1.25), (598, 144, 1.2)):
        pine(c, x, y, k)
    ground(c, lambda x: 155 + 7 * math.sin(x / 47 + .3) + 2.5 * math.sin(x / 19), 11, ("#17803f", "#63cc4e"), ("#34a94a", "#a6e963"))
    for x, y, k in ((22, 166, 1.6), (290, 166, 1.5), (304, 170, 1.9), (412, 171, 1.4), (520, 165, 1.7), (534, 170, 1.35), (612, 168, 1.9)):
        pine(c, x, y, k)


def name(font):
    """the name, white and gold, with a dark edge; as a layer"""
    f = ImageFont.truetype(font, 52 * S)
    parts, gap = (("SM64DS", "#ffffff", "#cfe6ff"), ("PS3", "#fff3a6", "#ffb928")), 16 * S
    left = 245 * S
    x = left + (W * S - 13 * S - left - sum(f.getlength(t) for t, _, _ in parts) - gap) / 2
    places = []
    for t, top, low in parts:
        places.append((x, t, top, low))
        x += f.getlength(t) + gap

    def letters(x, t, edge):
        m = Image.new("L", (W * S, H * S))
        ImageDraw.Draw(m).text((x, 98 * S), t, font=f, fill=255, anchor="ls", stroke_width=edge)
        return m
    im = Image.new("RGBA", (W * S, H * S))
    for x, t, _, _ in places:
        im = Image.alpha_composite(im, Image.merge("RGBA", (*Image.new("RGB", im.size, "#12296f").split(), letters(x, t, 4 * S))))
    for x, t, top, low in places:
        def shade(c, top=top, low=low):
            c.set_source(ramp(0, 58, 0, 99, ((0, top), (.45, top), (1, low))))
            c.paint()
        im = Image.alpha_composite(im, Image.merge("RGBA", (*icon.layer(shade).convert("RGB").split(), letters(x, t, 0))))
    return im


def main():
    font = sys.argv[2] if len(sys.argv) > 2 else "/usr/share/fonts/truetype/comfortaa/Comfortaa-Bold.ttf"
    icon.scene = scene
    # the icon's own picture(), with the name between the painting and the frame's shine
    big = icon.picture()
    n = name(font)
    sh = ImageChops.offset(icon.flat(n, "#0a1c55", .55), int(2.5 * S), int(3.5 * S))
    a = big.getchannel("A")
    big = Image.alpha_composite(Image.alpha_composite(big, icon.blur(sh, 2.4)), n)
    big.putalpha(a)
    big.convert("RGBa").resize((1280, 400), Image.LANCZOS).convert("RGBA").save(sys.argv[1], optimize=True)


if __name__ == "__main__":
    main()
