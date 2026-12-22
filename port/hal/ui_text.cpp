/* ui_text.cpp -- see ui_text.h (run menu1, lane SETMENU1). */
#include "ui_text.h"
#include "../third_party/stb/stb_image.h"
#include "ui_font_plain.h"
#include <stdio.h>

#include <math.h>
#include <string.h>
#include <vector>
#include <unordered_map>

namespace {

/* The font in use. With a replacement font pack: its font.png (8-bit coverage atlas) + font_metrics.tsv (first line: em
   ascent descent aw ah; then 95 lines, chars 32..126: ch x y w h bx by adv, tab separated, atlas pixels). Without it: the port's own plain
   pixel font (hal/ui_font_plain.cpp). Either way one atlas and one glyph table, em pixels per em. */
UiGlyphSrc kGlyphSrc[95];
int g_em = 96, g_aw = 0, g_ah = 0;
const char *g_font_from = "plain";

struct Glyph { int ox, oy, w, h; std::vector<uint8_t> a; };   /* ox, oy: top left from the pen on the baseline, in pixels */

std::vector<uint8_t> g_atlas;
int g_tried, g_ok;
std::unordered_map<uint32_t, Glyph> g_cache;


void load()
{
    if (g_tried) return;
    g_tried = 1;
    {
        std::vector<uint8_t> at;
        ui_font_plain_build(kGlyphSrc, &at, &g_aw, &g_ah);
        g_atlas.swap(at);
        g_em = 96;
    }
    g_ok = 1;
    fprintf(stderr, "[ui-text] font: %s (%dx%d atlas, %d px per em)\n", g_font_from, g_aw, g_ah, g_em);
}

const UiGlyphSrc *src_of(int ch)
{
    if (ch < 32 || ch > 126) ch = '?';
    return &kGlyphSrc[ch - 32];
}

/* the glyph at k = em / 96: dest pixel (i, j) covers the source box [i / k, (i + 1) / k) x [j / k, (j + 1) / k) of the glyph's own
   coordinates (pen at 0, baseline at 0, up negative); its value is the mean atlas coverage over that box */
const Glyph *glyph_at(int ch, int em)
{
    const uint32_t key = (uint32_t)ch << 16 | (uint32_t)em;
    auto it = g_cache.find(key);
    if (it != g_cache.end()) return &it->second;
    if (g_cache.size() > 3000) g_cache.clear();
    Glyph &G = g_cache[key];
    const UiGlyphSrc *s = src_of(ch);
    if (!s->w) return &G;
    const double k = (double)em / g_em;
    const int x0 = (int)floor(s->bx * k), x1 = (int)ceil((s->bx + s->w) * k);
    const int y0 = (int)floor(s->by * k), y1 = (int)ceil((s->by + s->h) * k);
    G.ox = x0; G.oy = y0; G.w = x1 - x0; G.h = y1 - y0;
    if (G.w < 1 || G.h < 1 || G.w > 1024 || G.h > 1024) { G.w = G.h = 0; return &G; }
    G.a.assign((size_t)G.w * G.h, 0);
    const double inv = 1.0 / k;
    for (int j = 0; j < G.h; ++j) {
        const double sy0 = (y0 + j) * inv - s->by, sy1 = (y0 + j + 1) * inv - s->by;   /* atlas rows, relative to the glyph's box */
        const int ra = (int)floor(sy0), rb = (int)ceil(sy1);
        for (int i = 0; i < G.w; ++i) {
            const double sx0 = (x0 + i) * inv - s->bx, sx1 = (x0 + i + 1) * inv - s->bx;
            const int ca = (int)floor(sx0), cb = (int)ceil(sx1);
            double acc = 0, area = 0;
            for (int r = ra; r < rb; ++r) {
                const double wy = fmin(sy1, r + 1) - fmax(sy0, (double)r);
                if (wy <= 0) continue;
                for (int c = ca; c < cb; ++c) {
                    const double wx = fmin(sx1, c + 1) - fmax(sx0, (double)c);
                    if (wx <= 0) continue;
                    const double wgt = wx * wy;
                    area += wgt;
                    if (r >= 0 && r < s->h && c >= 0 && c < s->w) acc += wgt * g_atlas[(size_t)(s->y + r) * g_aw + s->x + c];
                }
            }
            const int v = area > 0 ? (int)(acc / area + 0.5) : 0;
            G.a[(size_t)j * G.w + i] = (uint8_t)(v > 255 ? 255 : v);
        }
    }
    return &G;
}

#include "ui_text_es.inc"

int g_spanish;

const char *translated(const char *s)
{
    if (g_spanish)
        for (const auto &e : kSpanish)
            if (!strcmp(e.en, s)) return e.es;
    return s;
}

/* The atlas holds printable ASCII only. A Spanish letter (and the one in "Français") is an ASCII one with its mark drawn
   here: read the next character of UTF-8 text into the letter to draw and the mark it wants. */
enum Mark { M_NONE, M_ACUTE, M_TILDE, M_FLIP, M_CEDILLA };
int next_char(const char *&s, Mark &mark)
{
    const unsigned char c = (unsigned char)*s++;
    mark = M_NONE;
    if ((c != 0xC2 && c != 0xC3) || !*s) return c;
    const unsigned char d = (unsigned char)*s++;
    if (c == 0xC2) { mark = M_FLIP; return d == 0xBF ? '?' : d == 0xA1 ? '!' : ' '; }
    if (d == 0xA7) { mark = M_CEDILLA; return 'c'; }
    mark = d == 0xB1 || d == 0x91 ? M_TILDE : M_ACUTE;
    switch (d) {
    case 0xA1: return 'a'; case 0xA9: return 'e'; case 0xAD: return 'i'; case 0xB3: return 'o'; case 0xBA: return 'u'; case 0xB1: return 'n';
    case 0x81: return 'A'; case 0x89: return 'E'; case 0x8D: return 'I'; case 0x93: return 'O'; case 0x9A: return 'U'; case 0x91: return 'N';
    }
    mark = M_NONE;
    return '?';
}

}  // namespace

void ui_text_set_spanish(int on) { g_spanish = on; }

float ui_text_width(const char *s, float em_px)
{
    load();
    int em = (int)(em_px + 0.5f);
    if (em < 4) em = 4;
    const float k = (float)em / g_em;
    float w = 0;
    s = translated(s);
    Mark mark;
    while (*s) w += src_of(next_char(s, mark))->adv * k;
    return w;
}

float ui_text_cap_height(float em_px) { return em_px * 0.75f; }

float ui_text_draw(const UiSurface *dst, float x, float by, const char *s, float em_px, uint32_t rgb, int alpha, const int *clip)
{
    load();
    if (!g_ok || !dst || !dst->px || alpha <= 0) return x;
    int em = (int)(em_px + 0.5f);
    if (em < 4) em = 4;
    if (em > 400) em = 400;
    const float k = (float)em / g_em;
    int cx0 = 0, cy0 = 0, cx1 = dst->w, cy1 = dst->h;
    if (clip) { cx0 = clip[0] > cx0 ? clip[0] : cx0; cy0 = clip[1] > cy0 ? clip[1] : cy0; cx1 = clip[2] < cx1 ? clip[2] : cx1; cy1 = clip[3] < cy1 ? clip[3] : cy1; }
    const int R = (rgb >> 16) & 255, G8 = (rgb >> 8) & 255, B = rgb & 255;
    const int iby = (int)floorf(by + 0.5f);
    s = translated(s);
    auto blend = [&](int xx, int yy, int v) {
        if (xx < cx0 || xx >= cx1 || yy < cy0 || yy >= cy1 || !v) return;
        v = v * alpha / 255;
        uint32_t *p = dst->px + (size_t)yy * dst->stride + xx;
        const uint32_t d = *p;
        const int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
        *p = 0xFF000000u | (uint32_t)((dr + (R - dr) * v / 255) << 16) | (uint32_t)((dg + (G8 - dg) * v / 255) << 8) | (uint32_t)(db + (B - db) * v / 255);
    };
    auto stroke = [&](float ax, float ay, float bx, float byy) {
        const int t = (int)(em * 0.10f + 0.5f) > 1 ? (int)(em * 0.10f + 0.5f) : 1;
        const int n = (int)(fabsf(bx - ax) + fabsf(byy - ay)) * 2 + 1;
        for (int i = 0; i <= n; ++i) {
            const int px = (int)floorf(ax + (bx - ax) * i / n), py = (int)floorf(ay + (byy - ay) * i / n);
            for (int v = 0; v < t; ++v)
                for (int u = 0; u < t; ++u) blend(px + u, py + v, 255);
        }
    };
    while (*s) {
        Mark mark;
        const int ch = next_char(s, mark);
        const UiGlyphSrc *gs = src_of(ch);
        const int px0 = (int)floorf(x + 0.5f);
        if (gs->w) {
            const Glyph *g = glyph_at(ch, em);
            const int xh = (int)(em * 0.5f + 0.5f);
            for (int j = 0; j < g->h; ++j) {
                const int yy = mark == M_FLIP ? iby - xh + (g->h - 1 - j) : iby + g->oy + j;
                if (mark == M_ACUTE && ch == 'i' && yy < iby - xh) continue;
                const uint8_t *a = &g->a[(size_t)j * g->w];
                for (int i = 0; i < g->w; ++i) blend(px0 + g->ox + i, yy, a[i]);
            }
            if (mark == M_CEDILLA) {
                const float mid = px0 + g->ox + g->w * 0.5f;
                stroke(mid, (float)iby, mid + em * 0.06f, iby + em * 0.09f);
                stroke(mid + em * 0.06f, iby + em * 0.09f, mid - em * 0.07f, iby + em * 0.17f);
            }
            if (mark == M_ACUTE || mark == M_TILDE) {
                const float mid = px0 + g->ox + g->w * 0.5f;
                const float top = (float)(ch == 'i' ? iby - xh : iby + g->oy);
                const float lo = top - em * 0.12f, hi = top - em * 0.24f;
                if (mark == M_ACUTE) stroke(mid - em * 0.05f, lo, mid + em * 0.09f, hi);
                else {
                    stroke(mid - em * 0.20f, lo, mid - em * 0.09f, hi);
                    stroke(mid - em * 0.09f, hi, mid + em * 0.05f, lo);
                    stroke(mid + em * 0.05f, lo, mid + em * 0.16f, hi);
                }
            }
        }
        x += gs->adv * k;
    }
    return x;
}

int ui_text_cache_count(void) { return (int)g_cache.size(); }

