#!/usr/bin/env python3
"""first_pages.py OUT -- the pages of the PS3's first start (host_ps3/first_pages.c) as pictures: every page in every language,
six to a sheet, and a check that no letter comes near the edge, where a television may cut it off. Also the two strips of three
pages in the project's README (OUT/first-start-en.png and -es.png, kept in port/docs/ps3)."""
import os
import subprocess
import sys

from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
PS3, COMMON, STB = (os.path.join(HERE, "..", *p) for p in (("host_ps3",), ("host_common",), ("..", "third_party", "stb")))
MAIN = r'''
#include <stdio.h>
#include <stdlib.h>
#include "cart.h"
#include "first_pages.h"
int main(int argc, char **argv) {
    uint32_t *p = pages_open();
    if (!p) return 1;
    const char *longest = "Super Mario 64 DS (Europe) (En,Fr,De,Es,It) mi copia de seguridad del cartucho 2.nds";
    for (int l = atoi(argv[1]); l <= atoi(argv[1]); ++l)
        for (int k = 0; k < 8 + CART_STOPPED; ++k) {
            if (k == 0) page_language(l);
            else if (k == 1) page_need(l, 0, NULL, 0, -1);
            else if (k == 2) page_need(l, 0, NULL, 0, 45);
            else if (k <= 5) { page_copy(l, k == 3 ? COPY_DISK : k == 4 ? COPY_STICK : COPY_AGAIN); page_copy_bar(37, 100); }
            else if (k <= 7) page_done(l, k == 7);
            else if (k == 8) page_need(l, CART_CHANGED, longest, 0, 100);
            else page_need(l, k - 8, k & 1 ? longest : "SM64DS.nds", 1, -1);
            fprintf(stderr, "%d %d %d %d\n", l, k, page_right, page_bottom);
            fwrite(p, 4, PAGE_W * PAGE_H, stdout);
        }
    return 0;
}
'''


def strip(three):
    """three pages in a row, with an arrow between them, on nothing"""
    k, w, h, gap = 3, 400, 225, 40                 # drawn three times as large: PIL's edges are hard
    im = Image.new("RGBA", ((3 * w + 2 * gap) * k, h * k))
    d = ImageDraw.Draw(im)
    for i, page in enumerate(three):
        mask = Image.new("L", (w * k, h * k))
        ImageDraw.Draw(mask).rounded_rectangle((0, 0, w * k - 1, h * k - 1), 14 * k, fill=255)
        im.paste(page.resize((w * k, h * k), Image.LANCZOS), (i * (w + gap) * k, 0), mask)
        if i:
            x, y, r = (i * (w + gap) - gap / 2) * k, h * k / 2, 8 * k
            d.line((x - r / 2, y - r, x + r / 2, y, x - r / 2, y + r), fill="#ffb928", width=int(4.5 * k), joint="curve")
    return im.convert("RGBa").resize((3 * w + 2 * gap, h), Image.LANCZOS).convert("RGBA")


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    exe = os.path.join(out, "pages")
    with open(exe + ".c", "w") as f:
        f.write(MAIN)
    subprocess.run(["gcc", "-std=gnu11", "-O2", "-g", "-Wall", "-fsanitize=address,undefined", "-I" + PS3, "-I" + COMMON, "-I" + STB, "-Wa,-I," + PS3, "-o", exe,
                    exe + ".c", os.path.join(PS3, "first_pages.c"), os.path.join(PS3, "first_data.S"), "-lm"], check=True)
    n, bad, pages = 1280 * 720 * 4, 0, {}
    jobs = [subprocess.Popen([exe, str(i)], stdout=open("%s.%d" % (exe, i), "wb"), stderr=subprocess.PIPE) for i in range(5)]
    for i, job in enumerate(jobs):
        lines = job.communicate()[1].decode()
        if job.returncode:
            sys.exit(lines)
        with open("%s.%d" % (exe, i), "rb") as f:
            for line in lines.splitlines():
                lang, k, right, low = map(int, line.split())
                pages[lang, k] = Image.frombuffer("RGB", (1280, 720), f.read(n), "raw", "BGRX", 0, 1)
                if right > 1280 - 64 or low > 720 - 36:
                    bad += 1
                    print("language %d, page %d: letters as far as %d, %d" % (lang, k, right, low))
        os.unlink("%s.%d" % (exe, i))
    for lang in range(5):
        for s in range(0, 1 + max(k for _, k in pages), 6):
            sheet = Image.new("RGB", (1280, 1080))
            for i in range(6):
                if (lang, s + i) in pages:
                    sheet.paste(pages[lang, s + i].resize((640, 360), Image.LANCZOS), (i % 2 * 640, i // 2 * 360))
            sheet.save(os.path.join(out, "pages-%d-%d.png" % (lang, s // 6)))
    for lang, name in ((0, "en"), (4, "es")):
        strip([pages[lang, k] for k in (0, 3, 6)]).save(os.path.join(out, "first-start-%s.png" % name), optimize=True)
        pages[lang, 1].save(os.path.join(out, "need-%s.png" % name))
    print("%d pages; %s" % (len(pages), "%d BAD" % bad if bad else "all letters stay clear of the edges"))
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
