#!/usr/bin/env python3
"""icon.py OUT.png [BIG.png] -- draws the PS3 icon (320x176; BIG: four times that). All of it is drawn here, by code:
a painting in a golden frame, its surface in ripples, and a faceted star coming out of it."""
import math
import random
import sys

import cairo
from PIL import Image, ImageChops, ImageFilter

W, H, S = 320, 176, 4
CX, CY = 160, 89            # where the star comes through


def rgb(h, a=1.0):
    return tuple(int(h[i:i + 2], 16) / 255 for i in (1, 3, 5)) + (a,)


def mix(a, b, t):
    t = max(0.0, min(1.0, t))
    return "#" + "".join("%02x" % round(int(a[i:i + 2], 16) * (1 - t) + int(b[i:i + 2], 16) * t) for i in (1, 3, 5))


def layer(draw):
    s = cairo.ImageSurface(cairo.FORMAT_ARGB32, W * S, H * S)
    c = cairo.Context(s)
    c.scale(S, S)
    c.set_line_join(cairo.LINE_JOIN_ROUND)
    c.set_line_cap(cairo.LINE_CAP_ROUND)
    draw(c)
    s.flush()
    return Image.frombuffer("RGBA", (W * S, H * S), bytes(s.get_data()), "raw", "BGRa", s.get_stride(), 1).copy()


def ramp(x0, y0, x1, y1, stops):
    g = cairo.LinearGradient(x0, y0, x1, y1)
    for t, c in stops:
        g.add_color_stop_rgba(t, *(rgb(c) if isinstance(c, str) else rgb(*c)))
    return g


def poly(c, pts, col, seam=0.25):
    c.move_to(*pts[0])
    for p in pts[1:]:
        c.line_to(*p)
    c.close_path()
    c.set_source_rgba(*rgb(col))
    c.fill_preserve()
    c.set_line_width(seam)
    c.stroke()


# ------------------------------------------------------------------ the painting
def cloud(c, x, y, k):
    c.save()
    c.translate(x, y)
    c.scale(k, k)
    for dx, dy, r in ((-17, 0, 7), (-8, -5, 9.5), (4, -8, 11), (15, -2, 8.5), (23, 1, 5.5)):
        c.new_sub_path()
        c.arc(dx, dy, r, 0, 7)
    c.rectangle(-17, -2, 40, 8.6)
    c.set_source(ramp(0, -18, 0, 8, ((0, "#ffffff"), (0.6, "#eef7ff"), (1, "#b9dcfa"))))
    c.fill()
    c.restore()


def mountain(c, x, y, w, h, light, dark):
    """two lit sides and a cap of snow"""
    top, l, r = (x, y - h), (x - w, y), (x + w * 0.92, y)
    fold = (x + w * 0.16, y)
    poly(c, [top, l, fold], light)
    poly(c, [top, fold, r], dark)
    poly(c, [top, (x - w * 0.30, y - h * 0.52), (x - w * 0.62, y), l], mix(light, "#ffffff", 0.10))

    def at(p, q, t):
        return (p[0] + (q[0] - p[0]) * t, p[1] + (q[1] - p[1]) * t)
    poly(c, [top, at(top, l, .36), at(top, (x - w * .3, y), .27), at(top, (x - w * .1, y), .40), at(top, fold, .29)], "#ffffff")
    poly(c, [top, at(top, fold, .29), at(top, (x + w * .4, y), .41), at(top, (x + w * .62, y), .27), at(top, r, .34)], "#cfe2fb")


def ground(c, top, seed, near, far, step=19, rough=4.6):
    """a hill made of large triangles, as the first 3D games had them"""
    rnd = random.Random(seed)
    cols = int(W / step) + 4
    rows = [0, 10, 24, 42, 66]
    grid = []
    for j, d in enumerate(rows):
        row = []
        for i in range(cols):
            x = (i - 1) * step + (step / 2 if j % 2 else 0) + (rnd.uniform(-4, 4) if j else 0)
            row.append((x, top(x) + d + (rnd.uniform(-2.5, 2.5) if j else 0), rnd.uniform(-rough, rough)))
        grid.append(row)
    for j in range(len(rows) - 1):
        for i in range(cols - 1):
            a, b, p, q = grid[j][i], grid[j][i + 1], grid[j + 1][i], grid[j + 1][i + 1]
            for t in (([a, b, p], [b, q, p]) if j % 2 == 0 else ([a, q, p], [a, b, q])):
                u = [t[1][k] - t[0][k] for k in range(3)]
                w = [t[2][k] - t[0][k] for k in range(3)]
                n = (u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0])
                m = math.sqrt(sum(k * k for k in n)) * (1 if n[2] > 0 else -1)
                v = 1.55 * (sum(a * b for a, b in zip(n, (-.45, -.50, .74))) / m) - .62
                poly(c, [k[:2] for k in t], mix(mix(far[0], far[1], v), mix(near[0], near[1], v), j / 3.0), 0.35)


def pine(c, x, y, k):
    poly(c, [(x - .7 * k, y + 1.4 * k), (x - .7 * k, y - k), (x + .7 * k, y - k), (x + .7 * k, y + 1.4 * k)], "#7a4a22")
    for d, w in ((0, 3.6), (3.2, 2.9), (6.0, 2.1)):
        poly(c, [(x, y - (d + 5.2) * k), (x - w * k, y - d * k), (x + .5 * k, y - d * k)], "#2fae58")
        poly(c, [(x, y - (d + 5.2) * k), (x + .5 * k, y - d * k), (x + w * k, y - d * k)], "#137a41")


def castle(c, x, y, k):
    wall, shade, roof, roof2, line = "#fff3d6", "#cdbfe0", "#8a5be0", "#5f38b4", "#4b3a86"
    c.save()
    c.translate(x, y)
    c.scale(k, k)

    def tower(cx, w, h, roof_h, windows=()):
        poly(c, [(cx - w, 0), (cx - w, -h), (cx + w * .25, -h), (cx + w * .25, 0)], wall)
        poly(c, [(cx + w * .25, 0), (cx + w * .25, -h), (cx + w, -h), (cx + w, 0)], shade)
        e = w * 1.42
        poly(c, [(cx - e, -h), (cx, -h - roof_h), (cx + w * .3, -h + 1.4)], roof)
        poly(c, [(cx + w * .3, -h + 1.4), (cx, -h - roof_h), (cx + e, -h)], roof2)
        for wy in windows:
            c.new_sub_path()
            c.arc(cx - w * .32, wy, w * .26, math.pi, 0)
            c.rel_line_to(0, w * .62)
            c.rel_line_to(-w * .52, 0)
            c.close_path()
            c.set_source_rgba(*rgb("#ff9d2e"))
            c.fill()

    tower(0, 7.4, 50, 21, (-42, -30))
    c.set_source_rgba(*rgb("#ffb52e"))     # the pennant
    c.move_to(0, -80); c.line_to(12, -76.4); c.line_to(0, -72.6); c.close_path(); c.fill()
    c.set_source_rgba(*rgb(line)); c.set_line_width(1.1)
    c.move_to(0, -70); c.line_to(0, -80); c.stroke()
    tower(-22, 5.8, 32, 16, (-24,))
    tower(22, 5.8, 32, 16, (-24,))
    poly(c, [(-19, 0), (-19, -21), (8, -21), (8, 0)], wall)
    poly(c, [(8, 0), (8, -21), (19, -21), (19, 0)], shade)
    for i in range(6):                     # battlements
        poly(c, [(-19 + i * 6.8, -21), (-19 + i * 6.8, -24.6), (-15 + i * 6.8, -24.6), (-15 + i * 6.8, -21)], wall if i < 4 else shade)
    c.new_sub_path()                       # the gate
    c.arc(-1, -8, 5.2, math.pi, 0)
    c.line_to(4.2, 0); c.line_to(-6.2, 0); c.close_path()
    c.set_source_rgba(*rgb(line)); c.fill()
    c.restore()


def scene(c):
    c.set_source(ramp(0, 0, 0, 128, ((0, "#1a3cae"), (.38, "#2b7be6"), (.72, "#79c8fb"), (.95, "#fff0c4"), (1, "#ffe3a0"))))
    c.paint()
    cloud(c, 44, 35, .80)
    cloud(c, 262, 31, .88)
    mountain(c, 311, 131, 44, 50, "#86b3e8", "#5d8acb")
    mountain(c, 266, 131, 54, 74, "#9cc8f5", "#5f8ccf")
    ground(c, lambda x: 117 + 9 * math.sin(x / 46 + 2.4) + (x - 60) * .012, 3, ("#3fae72", "#a0e79c"), ("#5cc494", "#b9f0b6"))
    castle(c, 48, 119, .88)
    for x, y, k in ((84, 125, 1.15), (93, 128, .95), (17, 126, 1.0), (231, 122, 1.0), (241, 125, 1.25), (292, 125, 1.25), (302, 128, 1.0)):
        pine(c, x, y, k)
    ground(c, lambda x: 134 + 7 * math.sin(x / 41 + .3) + 2.5 * math.sin(x / 17), 11, ("#17803f", "#63cc4e"), ("#34a94a", "#a6e963"))
    for x, y, k in ((26, 146, 1.6), (283, 143, 1.75), (270, 147, 1.35)):
        pine(c, x, y, k)


HOLE = 53.0                 # the opening's edge


def ripple(img):
    """bends the painting like water around the place the star comes through, and lights the waves from the upper left"""
    lam = 23.0

    def wave(x, y):
        dx, dy = x - CX, y - CY
        r = math.hypot(dx, dy) or 1e-6
        a = math.exp(-((max(0.0, r - HOLE) / 105) ** 1.5)) * min(1.0, max(0.0, (r - HOLE + 8) / 10))
        return dx / r, dy / r, a, 2 * math.pi * (r - HOLE) / lam, r
    g = 2.0
    mesh = []

    def src(x, y):
        ux, uy, a, p, _ = wave(x, y)
        d = 4.0 * a * math.sin(p)
        return (x + ux * d) * S, (y + uy * d) * S
    for j in range(int(H / g)):
        for i in range(int(W / g)):
            x, y = i * g, j * g
            q = [src(x, y), src(x, y + g), src(x + g, y + g), src(x + g, y)]
            mesh.append(((round(x * S), round(y * S), round((x + g) * S), round((y + g) * S)), tuple(v for p in q for v in p)))
    img = img.convert("RGB").transform(img.size, Image.MESH, mesh, Image.BICUBIC)
    k = 2
    hi, lo, op = (Image.new("L", (W * k, H * k)) for _ in range(3))
    ph, pl, po = hi.load(), lo.load(), op.load()
    for j in range(H * k):
        for i in range(W * k):
            ux, uy, a, p, r = wave((i + .5) / k, (j + .5) / k)
            s = math.cos(p) * a
            l = s * (-.50 * ux - .80 * uy) * .42 + s * .62
            ph[i, j] = min(255, int(255 * max(0.0, l) ** 1.9 * 1.05))
            pl[i, j] = min(255, int(255 * max(0.0, -l) ** 1.2 * .62))
            po[i, j] = int(255 * max(0.0, min(1.0, (HOLE - r) / 9 + .5)))
    hi, lo, op = (m.resize(img.size, Image.BICUBIC) for m in (hi, lo, op))
    img = Image.composite(Image.new("RGB", img.size, "#12308a"), img, lo)
    img = Image.composite(Image.new("RGB", img.size, "#f6feff"), img, hi)

    def light(c):
        g = cairo.RadialGradient(CX, CY, 0, CX, CY, HOLE + 5)
        for t, col in ((0, "#ffffff"), (.62, "#fff6c9"), (.88, "#ffe07a"), (1, "#ffd25a")):
            g.add_color_stop_rgba(t, *rgb(col))
        c.set_source(g); c.paint()
    img = Image.composite(layer(light).convert("RGB"), img, op).convert("RGBA")

    def lip(c):
        for r, w, col, a in ((HOLE - 2.6, 2.6, "#d88a1c", .55), (HOLE + .4, 2.0, "#ffffff", .95)):
            c.new_sub_path(); c.arc(CX, CY, r, 0, 7)
            c.set_source_rgba(*rgb(col, a)); c.set_line_width(w); c.stroke()
    return Image.alpha_composite(img, blur(layer(lip), .35)).convert("RGB")


# ------------------------------------------------------------------ the star
TILT = math.radians(-9)


def star_points(R, r, cx, cy):
    out = []
    for i in range(10):
        a = -math.pi / 2 + TILT + i * math.pi / 5
        q = R if i % 2 == 0 else r
        out.append((cx + q * math.cos(a), cy + q * math.sin(a)))
    return out


def star_path(c, pts):
    c.move_to(*pts[0])
    for p in pts[1:]:
        c.line_to(*p)
    c.close_path()


GOLD = ((0, "#b35a00"), (.28, "#ee8f0a"), (.55, "#ffc021"), (.80, "#ffe25e"), (1, "#fffbd0"))


def gold(v):
    v = max(0.0, min(1.0, v))
    for (a, ca), (b, cb) in zip(GOLD, GOLD[1:]):
        if v <= b:
            return mix(ca, cb, (v - a) / (b - a))
    return GOLD[-1][1]


R, INNER = 77, 37.5


def star(c):
    cx, cy = CX, CY + 1
    pts = star_points(R, INNER, cx, cy)
    star_path(c, pts)
    c.set_source_rgba(*rgb("#8a3d00")); c.set_line_width(6.4); c.stroke_preserve(); c.fill()
    star_path(c, pts)
    c.set_source_rgba(*rgb("#ffe27a")); c.set_line_width(3.2); c.stroke()
    light = (-.42, -.62, .66)
    deep = 26.0
    for i in range(10):
        p, q = pts[i], pts[(i + 1) % 10]
        ax, ay, az = p[0] - cx, p[1] - cy, -deep
        bx, by, bz = q[0] - cx, q[1] - cy, -deep
        n = (ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx)
        m = math.sqrt(sum(v * v for v in n))
        n = tuple(v / m * (1 if n[2] > 0 else -1) for v in n)
        v = sum(a * b for a, b in zip(n, light))
        base = .10 + .98 * max(0.0, v)
        tip = p if i % 2 == 0 else q
        c.move_to(cx, cy); c.line_to(*p); c.line_to(*q); c.close_path()
        c.set_source(ramp(cx, cy, tip[0], tip[1], ((0, gold(base + .10)), (1, gold(base - .06)))))
        c.fill_preserve()
        c.set_line_width(.3)
        c.stroke()
    c.set_line_width(.9)                    # the edges that catch the light
    for i in range(0, 10, 2):
        g = ramp(cx, cy, pts[i][0], pts[i][1], ((0, ("#fffef0", .95)), (1, ("#fffef0", .15))))
        c.set_source(g)
        c.move_to(cx, cy); c.line_to(*pts[i]); c.stroke()


def sparkle(c, x, y, r, col="#ffffff", a=1.0):
    c.save()
    c.translate(x, y)
    c.move_to(0, -r)
    for i in range(1, 9):
        q = r if i % 2 == 0 else r * .17
        t = -math.pi / 2 + i * math.pi / 4
        c.line_to(q * math.cos(t), q * math.sin(t))
    c.close_path()
    c.set_source_rgba(*rgb(col, a))
    c.fill()
    c.restore()


def drop(c, x, y, r):
    c.new_sub_path()
    c.arc(x, y, r, 0, 7)
    c.set_source(ramp(x - r, y - r, x + r, y + r, ((0, "#ffffff"), (.5, "#9fe0ff"), (1, "#2f86dc"))))
    c.fill()


def bits(c):
    for ang, r, q in ((-128, 66, 2.9), (-120, 74, 1.7), (-138, 72, 1.4), (-54, 66, 2.7), (-46, 75, 1.6), (-62, 74, 1.2), (14, 71, 2.6), (22, 78, 1.5),
                      (157, 71, 2.6), (149, 79, 1.5), (90, 63, 2.2), (83, 68, 1.2)):
        a = math.radians(ang)
        drop(c, CX + r * math.cos(a), CY + r * math.sin(a), q)
    for x, y, r in ((101, 32, 8.0), (244, 66, 5.6), (89, 104, 4.2), (212, 26, 5.0)):
        sparkle(c, x, y, r)


# ------------------------------------------------------------------ the frame
F = 11.0


def rounded(c, x, y, w, h, r):
    c.new_sub_path()
    for cx, cy, a in ((x + w - r, y + r, -90), (x + w - r, y + h - r, 0), (x + r, y + h - r, 90), (x + r, y + r, 180)):
        c.arc(cx, cy, r, math.radians(a), math.radians(a + 90))
    c.close_path()


def frame(c):
    c.set_fill_rule(cairo.FILL_RULE_EVEN_ODD)
    rounded(c, 0, 0, W, H, 9)
    rounded(c, F, F, W - 2 * F, H - 2 * F, 3)
    c.clip()
    c.set_fill_rule(cairo.FILL_RULE_WINDING)
    m = F + 2
    sides = (([(0, 0), (W, 0), (W - m, m), (m, m)], (0, 0, 0, F), ("#fff3b0", "#ffcf4a", "#e39a14", "#b8690a")),
             ([(0, 0), (m, m), (m, H - m), (0, H)], (0, 0, F, 0), ("#ffe999", "#f8bd33", "#d98d10", "#a85e08")),
             ([(W, 0), (W, H), (W - m, H - m), (W - m, m)], (W, 0, W - F, 0), ("#a65a08", "#d58a12", "#f3b52f", "#ffd96a")),
             ([(0, H), (m, H - m), (W - m, H - m), (W, H)], (0, H, 0, H - F), ("#8e4a05", "#c4770d", "#eaa725", "#ffd25a")))
    for pts, g, cols in sides:
        c.move_to(*pts[0])
        for p in pts[1:]:
            c.line_to(*p)
        c.close_path()
        c.set_source(ramp(*g, tuple((i / 3, k) for i, k in enumerate(cols))))
        c.fill_preserve()
        c.set_line_width(.2)
        c.stroke()
    # a groove, and a row of beads in it
    rounded(c, F * .5, F * .5, W - F, H - F, 5.5)
    c.set_source_rgba(*rgb("#7a3d02", .55)); c.set_line_width(3.0); c.stroke()
    n = 0
    for x0, y0, x1, y1, k in ((16, F / 2, W - 16, F / 2, 37), (16, H - F / 2, W - 16, H - F / 2, 37),
                              (F / 2, 16, F / 2, H - 16, 19), (W - F / 2, 16, W - F / 2, H - 16, 19)):
        for i in range(k):
            t = i / (k - 1)
            x, y = x0 + (x1 - x0) * t, y0 + (y1 - y0) * t
            g = cairo.RadialGradient(x - .5, y - .6, .1, x, y, 1.75)
            g.add_color_stop_rgba(0, *rgb("#fffbe0"))
            g.add_color_stop_rgba(.55, *rgb("#ffc93c"))
            g.add_color_stop_rgba(1, *rgb("#a35806"))
            c.new_sub_path(); c.arc(x, y, 1.6, 0, 7); c.set_source(g); c.fill()
            n += 1
    c.reset_clip()
    rounded(c, .4, .4, W - .8, H - .8, 8.7)
    c.set_source_rgba(*rgb("#5c2c00")); c.set_line_width(.9); c.stroke()
    rounded(c, F, F, W - 2 * F, H - 2 * F, 3)
    c.set_source_rgba(*rgb("#5c2c00")); c.set_line_width(1.1); c.stroke()
    # a blue stone in each corner
    for x, y in ((9, 9), (W - 9, 9), (9, H - 9), (W - 9, H - 9)):
        for r, a, b in ((7.6, "#fff0a8", "#a85c06"), (5.0, "#7a3d02", "#7a3d02")):
            c.new_sub_path(); c.arc(x, y, r, 0, 7)
            c.set_source(ramp(x - r, y - r, x + r, y + r, ((0, a), (.5, mix(a, b, .45)), (1, b)))); c.fill()
        g = cairo.RadialGradient(x - 1.4, y - 1.6, .3, x, y, 4.4)
        g.add_color_stop_rgba(0, *rgb("#e6fbff")); g.add_color_stop_rgba(.35, *rgb("#5ec8ff")); g.add_color_stop_rgba(1, *rgb("#0f4fb8"))
        c.new_sub_path(); c.arc(x, y, 4.2, 0, 7); c.set_source(g); c.fill()


# ------------------------------------------------------------------ all together
def blur(img, r):
    return img.filter(ImageFilter.GaussianBlur(r * S))


def flat(img, col, k=1.0):
    """the layer's shape in one colour"""
    a = img.getchannel("A").point(lambda v: int(v * k))
    out = Image.new("RGBA", img.size, col)
    out.putalpha(a)
    return out


def picture():
    img = ripple(layer(scene)).convert("RGBA")
    # the light the star brings with it
    def halo(c):
        g = cairo.RadialGradient(CX, CY, HOLE - 6, CX, CY, 92)
        for t, a in ((0, .75), (.25, .42), (.6, .12), (1, 0)):
            g.add_color_stop_rgba(t, *rgb("#fff3b4", a))
        c.set_source(g); c.paint()
    img = Image.alpha_composite(img, layer(halo))
    # the frame's shadow on the painting
    fr = layer(frame)
    sh = ImageChops.offset(flat(fr, "#071a4a", .75), 0, int(1.5 * S))
    img = Image.alpha_composite(img, blur(sh, 3.2))
    img = Image.alpha_composite(img, fr)
    st = layer(star)
    sh = ImageChops.offset(flat(st, "#0a1c55", .62), int(4.5 * S), int(6 * S))
    img = Image.alpha_composite(img, blur(sh, 3.4))
    img = Image.alpha_composite(img, blur(flat(st, "#fff2a0", .55), 3.0))
    img = Image.alpha_composite(img, st)
    b = layer(bits)
    img = Image.alpha_composite(img, blur(flat(b, "#dff6ff", .8), 1.1))
    img = Image.alpha_composite(img, b)
    # outside the frame's round corners there is nothing
    def shape(c):
        rounded(c, 0, 0, W, H, 9)
        c.set_source_rgba(1, 1, 1, 1); c.fill()
    a = layer(shape).getchannel("A")
    out = Image.composite(img, Image.new("RGBA", img.size, "#5c2c00"), a.point(lambda v: 255 if v else 0))
    out.putalpha(a)
    return out


if __name__ == "__main__":
    big = picture()
    # shrunk with the colours weighed by their opacity, so the corners get no dark rim
    small = big.convert("RGBa").resize((W, H), Image.LANCZOS).convert("RGBA")
    small.save(sys.argv[1], optimize=True)
    if len(sys.argv) > 2:
        big.save(sys.argv[2], optimize=True)
