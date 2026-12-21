/* spusim_plain.c -- the bottom screen's rows in plain C, one dot after the other: host_ps3/spu/sub.c as it was up to
   2026-12-21 (commit 1fdc98c), before it was written for four dots at a time. debug/spusim.py --random holds the SPUs' program against
   it. It was compared with the main processor's own drawing on the console (SM64DS_SPU_VERIFY=1); do not make it faster. */
#include <string.h>

#include "job.h"
#include "kernel.h"

#define VRAM 0x06200000u            /* engine B's BG memory, the only one these layers live in */
#define VRAM_SIZE 0x20000u

static SubJob job __attribute__((aligned(128)));
static uint8_t vram[0x20000 + 16] __attribute__((aligned(128)));
static uint32_t pal[256 + 4] __attribute__((aligned(128)));
static uint8_t ext_mem[4][8192 + 16] __attribute__((aligned(128)));
static uint8_t oam_mem[1024 + 16] __attribute__((aligned(128)));
static uint8_t rows_mem[3][384 + 16] __attribute__((aligned(128)));
static uint8_t out_mem[1024 + 16] __attribute__((aligned(128)));

/* where the module's [a, a+n) lies in main memory */
static inline uint64_t host_ea(uint32_t a, uint32_t n) { return job.mem_end - a - n; }

/* fetch the module's [a, a+n); returns the buffer's copy of it (still backwards). buf has 16 bytes of room over n. */
static uint8_t *fetch(uint8_t *buf, uint32_t a, uint32_t n)
{
    const uint64_t ea = host_ea(a, n);
    uint8_t *ls = buf + (ea & 15);
    dma_get(ls, ea, n);
    return ls;
}

/* the module's byte / halfword / word at offset o of a block of n bytes fetched backwards */
static inline uint32_t b8(const uint8_t *p, uint32_t n, uint32_t o) { return p[n - 1 - o]; }
static inline uint32_t b16(const uint8_t *p, uint32_t n, uint32_t o) { return __builtin_bswap16(*(const uint16_t *)(p + n - 2 - o)); }
static inline uint32_t b32(const uint8_t *p, uint32_t n, uint32_t o) { return __builtin_bswap32(*(const uint32_t *)(p + n - 4 - o)); }

static const uint8_t *g_vram;
static inline uint32_t v8(uint32_t a) { return b8(g_vram, VRAM_SIZE, (a - VRAM) & (VRAM_SIZE - 1)); }
static inline uint32_t v16(uint32_t a) { return b16(g_vram, VRAM_SIZE, (a - VRAM) & (VRAM_SIZE - 2)); }
static inline uint32_t v32(uint32_t a) { return b32(g_vram, VRAM_SIZE, (a - VRAM) & (VRAM_SIZE - 4)); }

enum { BG_OFF, BG_TEXT, BG_AFFINE, BG_EXT_AFFINE, BG_BITMAP_256, BG_BITMAP_DIRECT };

typedef struct {
    int kind, prio, bpp8, map_w, map_h, wrap, hofs, vofs, pa, pb, pc, pd, refx, refy;
    uint32_t screen, chars, ext;
    const uint8_t *extp;             /* its extended palettes, fetched */
} Bg;

static inline uint32_t bgr555(uint32_t c)
{
    const uint32_t r = c & 0x1F, g = (c >> 5) & 0x1F, b = (c >> 10) & 0x1F;
    return 0xFF000000u | ((r << 3 | r >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (b << 3 | b >> 2);
}

static inline uint32_t ext16(const Bg *c, uint32_t index_in_slot) { return b16(c->extp, 8192, index_in_slot * 2); }

static int tile_px(const Bg *c, const uint32_t *pal32, uint32_t tile, int fx, int fy, uint32_t se, uint32_t *out)
{
    uint32_t index;
    if (c->bpp8) {
        index = v8(c->chars + tile * 64 + fy * 8 + fx);
        if (index == 0) return 0;
        if (c->ext) { *out = bgr555(ext16(c, ((se >> 12) & 0xF) * 256 + index)); return 1; }
    } else {
        const uint32_t pair = v8(c->chars + tile * 32 + fy * 4 + (fx >> 1));
        index = (fx & 1) ? (pair >> 4) : (pair & 0xF);
        if (index == 0) return 0;
        index += ((se >> 12) & 0xF) * 16;
    }
    *out = pal32[index];
    return 1;
}

static void sample_line(const Bg *c, int y, const uint32_t *pal32, uint32_t *col, uint8_t *ok)
{
    if (c->kind == BG_TEXT) {
        const int py = (y + c->vofs) & (c->map_h * 8 - 1);
        const int ty = py >> 3, fy0 = py & 7;
        const int blocks_w = c->map_w >> 5;
        const uint32_t rowbase = c->screen + ((ty >> 5) * blocks_w) * 0x800 + (ty & 31) * 32 * 2;
        const int wm = c->map_w * 8 - 1;
        int x = 0;
        while (x < 256) {
            const int px = (x + c->hofs) & wm;
            const int tx = px >> 3, fx0 = px & 7;
            int n = 8 - fx0;
            if (n > 256 - x) n = 256 - x;
            const uint32_t se = v16(rowbase + (tx >> 5) * 0x800 + (tx & 31) * 2);
            const int fy = (se & 0x800) ? 7 - fy0 : fy0;
            const uint32_t tile = se & 0x3FF;
            const int hf = (se & 0x400) != 0;
            if (c->bpp8) {
                const uint32_t a = c->chars + tile * 64 + fy * 8;
                const uint32_t w0 = v32(a), w1 = v32(a + 4);
                const uint32_t extrow = ((se >> 12) & 0xF) * 256;
                for (int i = 0; i < n; ++i, ++x) {
                    const int fx = hf ? 7 - (fx0 + i) : fx0 + i;
                    const uint32_t index = (((fx & 4) ? w1 : w0) >> ((fx & 3) * 8)) & 0xFF;
                    if (index == 0) { ok[x] = 0; continue; }
                    ok[x] = 1;
                    col[x] = c->ext ? bgr555(ext16(c, extrow + index)) : pal32[index];
                }
            } else {
                const uint32_t w = v32(c->chars + tile * 32 + fy * 4);
                const uint32_t pb = ((se >> 12) & 0xF) * 16;
                for (int i = 0; i < n; ++i, ++x) {
                    const int fx = hf ? 7 - (fx0 + i) : fx0 + i;
                    const uint32_t index = (w >> (fx * 4)) & 0xF;
                    if (index == 0) { ok[x] = 0; continue; }
                    ok[x] = 1;
                    col[x] = pal32[index + pb];
                }
            }
        }
        return;
    }
    const int bx = c->refx + c->pb * y, by = c->refy + c->pd * y;
    if (c->kind == BG_BITMAP_256 || c->kind == BG_BITMAP_DIRECT) {
        for (int x = 0; x < 256; ++x) {
            int px = (bx + c->pa * x) >> 8, py = (by + c->pc * x) >> 8;
            if (c->wrap) { px &= c->map_w - 1; py &= c->map_h - 1; }
            else if (px < 0 || px >= c->map_w || py < 0 || py >= c->map_h) { ok[x] = 0; continue; }
            const uint32_t at = (uint32_t)py * (uint32_t)c->map_w + (uint32_t)px;
            if (c->kind == BG_BITMAP_DIRECT) {
                const uint32_t v = v16(c->screen + at * 2);
                ok[x] = (v & 0x8000) ? 1 : 0;
                if (ok[x]) col[x] = bgr555(v);
            } else {
                const uint32_t i8 = v8(c->screen + at);
                ok[x] = i8 ? 1 : 0;
                if (ok[x]) col[x] = pal32[i8];
            }
        }
        return;
    }
    const int tw = c->map_w >> 3;
    for (int x = 0; x < 256; ++x) {
        int px = (bx + c->pa * x) >> 8, py = (by + c->pc * x) >> 8;
        if (c->wrap) { px &= c->map_w - 1; py &= c->map_h - 1; }
        else if (px < 0 || px >= c->map_w || py < 0 || py >= c->map_h) { ok[x] = 0; continue; }
        uint32_t se, tile;
        int fx = px & 7, fy = py & 7;
        if (c->kind == BG_AFFINE) {
            tile = v8(c->screen + (py >> 3) * tw + (px >> 3));
            se = 0;
        } else {
            se = v16(c->screen + ((py >> 3) * tw + (px >> 3)) * 2);
            tile = se & 0x3FF;
            if (se & 0x400) fx = 7 - fx;
            if (se & 0x800) fy = 7 - fy;
        }
        ok[x] = tile_px(c, pal32, tile, fx, fy, se, &col[x]) ? 1 : 0;
    }
}

/* ---- windows, colour effects, master brightness: as in ppu_sub.cpp ---------------------------------------- */
static const uint8_t *g_rx1, *g_rx2, *g_rs;

static inline int win_h_inside(const uint32_t *w, int i, int x, int y)
{
    if (!w[SJ_WIN_ROWS_ON]) return x >= (int)w[SJ_WIN_X1 + i] && x < (int)w[SJ_WIN_X2 + i];
    const int x1 = (int)b8(g_rx1, 384, i * 192 + y), x2 = (int)b8(g_rx2, 384, i * 192 + y);
    const int rs = b8(g_rs, 384, i * 192 + y) != 0;
    if (x1 < x2) return x < x1 ? rs : x < x2;
    if (x1 > x2) return x < x2 ? rs : x >= x1;
    return x < x2 ? rs : 0;
}

static inline uint32_t blend_alpha(uint32_t top, uint32_t below, int eva, int evb)
{
    const int r1 = ((top >> 16) & 0xFF) >> 3, g1 = ((top >> 8) & 0xFF) >> 3, b1 = (top & 0xFF) >> 3;
    const int r2 = ((below >> 16) & 0xFF) >> 3, g2 = ((below >> 8) & 0xFF) >> 3, b2 = (below & 0xFF) >> 3;
    int r = (r1 * eva + r2 * evb) >> 4; if (r > 31) r = 31;
    int g = (g1 * eva + g2 * evb) >> 4; if (g > 31) g = 31;
    int b = (b1 * eva + b2 * evb) >> 4; if (b > 31) b = 31;
    return 0xFF000000u | ((uint32_t)(r << 3 | r >> 2) << 16) | ((uint32_t)(g << 3 | g >> 2) << 8) | (uint32_t)(b << 3 | b >> 2);
}

static uint32_t blend_apply(const uint32_t *w, unsigned mask, uint32_t top, int top_id, int top_semi, uint32_t below, int below_id)
{
    if (w[SJ_BL_OFF]) return top;
    if (!(mask & 0x20)) return top;
    const int below_second = (w[SJ_BL_SECOND] & (1u << below_id)) != 0;
    const int mode = (int)w[SJ_BL_MODE], eva = (int)w[SJ_BL_EVA], evb = (int)w[SJ_BL_EVB];
    if (top_semi) return below_second ? blend_alpha(top, below, eva, evb) : top;
    if (mode == 1 && (w[SJ_BL_FIRST] & (1u << top_id)) && below_second) return blend_alpha(top, below, eva, evb);
    if ((mode == 2 || mode == 3) && (w[SJ_BL_FIRST] & (1u << top_id))) {
        const int fine = (int)w[SJ_BL_FINE], e256 = (int)w[SJ_BL_E256], evy = (int)w[SJ_BL_EVY];
        if (fine == 1) return top;
        int r = (top >> 16) & 0xFF, g = (top >> 8) & 0xFF, b = top & 0xFF;
        if (fine == 2) {
            if (mode == 2) { r += ((255 - r) * e256) >> 12; g += ((255 - g) * e256) >> 12; b += ((255 - b) * e256) >> 12; }
            else { r -= (r * e256) >> 12; g -= (g * e256) >> 12; b -= (b * e256) >> 12; }
            return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
        r >>= 3; g >>= 3; b >>= 3;
        if (mode == 2) { r += ((31 - r) * evy) >> 4; g += ((31 - g) * evy) >> 4; b += ((31 - b) * evy) >> 4; }
        else { r -= (r * evy) >> 4; g -= (g * evy) >> 4; b -= (b * evy) >> 4; }
        if (r > 31) r = 31;
        if (g > 31) g = 31;
        if (b > 31) b = 31;
        return 0xFF000000u | ((uint32_t)(r << 3 | r >> 2) << 16) | ((uint32_t)(g << 3 | g >> 2) << 8) | (uint32_t)(b << 3 | b >> 2);
    }
    return top;
}

static inline uint32_t apply_bright(uint32_t c, int mode, int factor)
{
    if (!factor || mode == 0 || mode == 3) return c;
    int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    if (mode == 1) { r += (255 - r) * factor / 16; g += (255 - g) * factor / 16; b += (255 - b) * factor / 16; }
    else { r -= r * factor / 16; g -= g * factor / 16; b -= b * factor / 16; }
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

/* ---- THE SPRITES (raster_obj in port/ntr/ppu_sub.cpp), one row at a time ----
   The main processor walks the 128 entries from 127 down to 0 over the whole screen; here the same walk is made
   for each row, over the entries that touch it. A dot's result depends only on the order its own sprites come in,
   so the rows come out the same. Tiles and the extended palette are read through a small cache of 128-byte lines
   of the module's memory, emptied for every job. */
#define LINES 64
static uint8_t line_mem[LINES][128] __attribute__((aligned(128)));
static uint32_t line_tag[LINES];
static inline uint8_t *line_of(uint32_t a)
{
    const uint32_t l = a >> 7, s = (l ^ (l >> 6)) & (LINES - 1);
    if (line_tag[s] != l) {
        dma_get(line_mem[s], host_ea(l << 7, 128), 128);   /* mem_end is a multiple of 16 */
        line_tag[s] = l;
    }
    return line_mem[s];
}
static inline uint32_t m8(uint32_t a) { return line_of(a)[127 - (a & 127)]; }
static inline uint32_t m16(uint32_t a) { return __builtin_bswap16(*(const uint16_t *)(line_of(a) + 126 - (a & 127))); }   /* a even */

typedef struct {                     /* 32 bytes: every value fits in 16 bits */
    int16_t x, y, w, h, bw, bh, pa, pb, pc, pd;
    uint16_t tile, a2;
    uint8_t pal, prio, affine, c256, hflip, vflip, is_bmp, is_win, objmode, pad[3];
} Spr;
static Spr spr[128];
static int nspr;
static uint32_t opal32[256];         /* the standard OBJ palette, as raster_obj's bgr555 of each entry */
static uint32_t o_disp, o_vram, o_ext, o_boundary;
static int o_map1d;

/* the sprites that may touch rows y0 to y1, in raster_obj's order */
static void obj_prepare(const uint32_t *w, int y0, int y1)
{
    static const int sizes[3][4][2] = {
        {{8, 8}, {16, 16}, {32, 32}, {64, 64}},
        {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
        {{8, 16}, {8, 32}, {16, 32}, {32, 64}},
    };
    nspr = 0;
    o_disp = w[SJ_OBJ_DISPCNT];
    if (!((o_disp >> 12) & 1)) return;
    for (int i = 0; i < LINES; ++i) line_tag[i] = 0xFFFFFFFFu;
    o_vram = w[SJ_OBJ_VRAM];
    o_ext = w[SJ_OBJ_EXT];
    o_boundary = 32u << ((o_disp >> 20) & 3);
    o_map1d = (o_disp >> 4) & 1;
    const uint8_t *pp = fetch((uint8_t *)pal, w[SJ_OBJ_PLTT], 512);
    for (int i = 0; i < 256; ++i) opal32[i] = bgr555(b16(pp, 512, i * 2));
    const uint8_t *oam = fetch(oam_mem, w[SJ_OBJ_OAM], 1024);
    for (int i = 127; i >= 0; --i) {
        if ((w[SJ_OBJ_SKIP + (i >> 5)] >> (i & 31)) & 1) continue;
        const uint32_t a0 = b16(oam, 1024, i * 8), a1 = b16(oam, 1024, i * 8 + 2), a2 = b16(oam, 1024, i * 8 + 4);
        const int affine = (a0 & 0x100) != 0;
        if (!affine && (a0 & 0x200)) continue;
        const int shape = (a0 >> 14) & 3;
        if (shape == 3) continue;
        const int size = (a1 >> 14) & 3;
        Spr *s = &spr[nspr];
        s->w = sizes[shape][size][0]; s->h = sizes[shape][size][1];
        const int dbl = affine && (a0 & 0x200);
        s->bw = dbl ? s->w * 2 : s->w; s->bh = dbl ? s->h * 2 : s->h;
        int x = a1 & 0x1FF, y = a0 & 0xFF;
        if (x >= 256) x -= 512;
        if (y >= 192 && y >= 256 - s->bh) y -= 256;
        if (y >= y1 || y + s->bh <= y0 || x >= 256 || x + s->bw <= 0) continue;
        s->x = x; s->y = y;
        s->objmode = (a0 >> 10) & 3;
        s->is_bmp = s->objmode == 3; s->is_win = s->objmode == 2;
        s->affine = affine; s->c256 = (a0 & 0x2000) != 0;
        s->hflip = !affine && (a1 & 0x1000); s->vflip = !affine && (a1 & 0x2000);
        s->tile = a2 & 0x3FF; s->pal = (a2 >> 12) & 0xF; s->prio = (a2 >> 10) & 3; s->a2 = a2;
        s->pa = 256; s->pb = 0; s->pc = 0; s->pd = 256;
        if (affine) {
            const int grp = (a1 >> 9) & 0x1F;
            s->pa = (int16_t)b16(oam, 1024, (grp * 4 + 0) * 8 + 6);
            s->pb = (int16_t)b16(oam, 1024, (grp * 4 + 1) * 8 + 6);
            s->pc = (int16_t)b16(oam, 1024, (grp * 4 + 2) * 8 + 6);
            s->pd = (int16_t)b16(oam, 1024, (grp * 4 + 3) * 8 + 6);
        }
        ++nspr;
    }
}

/* row py's sprite dots: colour, priority, hit, semi; and the OBJ window */
static uint32_t r_color[256];
static uint8_t r_prio[256], r_hit[256], r_semi[256], r_win[256];
static void obj_row(int py)
{
    memset(r_hit, 0, sizeof r_hit);
    memset(r_win, 0, sizeof r_win);
    for (int k = 0; k < nspr; ++k) {
        const Spr *s = &spr[k];
        const int sy = py - s->y;
        if (sy < 0 || sy >= s->bh) continue;
        const int w = s->w, h = s->h, bw = s->bw, bh = s->bh;
        for (int sx = 0; sx < bw; ++sx) {
            const int px = s->x + sx;
            if (px < 0 || px >= 256) continue;
            int tx, ty;
            if (s->affine) {
                const int cx = sx - bw / 2, cy = sy - bh / 2;
                tx = ((s->pa * cx + s->pb * cy) >> 8) + w / 2;
                ty = ((s->pc * cx + s->pd * cy) >> 8) + h / 2;
                if (tx < 0 || tx >= w || ty < 0 || ty >= h) continue;
            } else {
                tx = s->hflip ? w - 1 - sx : sx;
                ty = s->vflip ? h - 1 - sy : sy;
            }
            const int tcol = tx >> 3, trow = ty >> 3, fx = tx & 7, fy = ty & 7;
            if (s->is_bmp) {
                if (!((s->a2 >> 12) & 0xF)) continue;
                uint32_t at;
                if ((o_disp >> 6) & 1) {
                    const uint32_t bnd = ((o_disp >> 22) & 1) ? 256u : 128u;
                    at = s->tile * bnd + (uint32_t)(ty * w + tx) * 2u;
                } else {
                    const uint32_t wide = ((o_disp >> 5) & 1) ? 256u : 128u;
                    const uint32_t mask = (wide >> 3) - 1u;
                    at = ((s->tile & mask) * 0x10u + (s->tile & ~mask) * 0x80u) + ((uint32_t)ty * wide + (uint32_t)tx) * 2u;
                }
                const uint32_t v = m16(o_vram + at);
                if (!(v & 0x8000)) continue;
                if (r_hit[px] && s->prio > r_prio[px]) continue;
                r_color[px] = bgr555(v); r_prio[px] = s->prio; r_hit[px] = 1; r_semi[px] = 0;
                continue;
            }
            const uint32_t slot = o_map1d ? (s->c256 ? (uint32_t)(trow * (w / 8) + tcol) * 2u : (uint32_t)(trow * (w / 8) + tcol))
                                          : (uint32_t)(trow * 32 + (s->c256 ? tcol * 2 : tcol));
            const uint32_t cell = o_vram + s->tile * o_boundary + slot * 32u;
            uint32_t color;
            if (s->c256) {
                const uint32_t idx = m8(cell + fy * 8u + fx);
                if (!idx) continue;
                color = o_ext ? bgr555(m16(o_ext + (s->pal * 256u + idx) * 2u)) : opal32[idx];
            } else {
                const uint32_t b = m8(cell + fy * 4u + fx / 2);
                const uint32_t idx = (fx & 1) ? (b >> 4) : (b & 0xF);
                if (!idx) continue;
                color = opal32[s->pal * 16u + idx];
            }
            if (s->is_win) { r_win[px] = 1; continue; }
            if (r_hit[px] && s->prio > r_prio[px]) continue;
            r_color[px] = color; r_prio[px] = s->prio; r_hit[px] = 1; r_semi[px] = s->objmode == 1;
        }
    }
}

void plain_run(uint64_t job_ea, uint32_t part, uint32_t parts)
{
    static uint32_t lcol[4][256];
    static uint8_t lok[4][256];
    Bg bg[4];
    dma_get(&job, job_ea, sizeof job);
    const uint32_t *w = job.w;
    const int y0 = (int)(192 * part / parts), y1 = (int)(192 * (part + 1) / parts);
    if (y0 >= y1) return;

    g_vram = fetch(vram, VRAM, VRAM_SIZE);
    const uint8_t *palp = fetch((uint8_t *)pal, w[SJ_PAL], 1024);
    uint32_t pal32[256];
    for (int i = 0; i < 256; ++i) pal32[i] = b32(palp, 1024, i * 4);
    for (int i = 0; i < 4; ++i) {
        const uint32_t *g = w + SJ_BG + i * SJ_BG_WORDS;
        Bg *c = &bg[i];
        c->kind = (int)g[BGW_KIND]; c->prio = (int)g[BGW_PRIO]; c->screen = g[BGW_SCREEN]; c->chars = g[BGW_CHARS];
        c->bpp8 = (int)g[BGW_BPP8]; c->map_w = (int)g[BGW_MAP_W]; c->map_h = (int)g[BGW_MAP_H]; c->wrap = (int)g[BGW_WRAP];
        c->hofs = (int)g[BGW_HOFS]; c->vofs = (int)g[BGW_VOFS];
        c->pa = (int)g[BGW_PA]; c->pb = (int)g[BGW_PB]; c->pc = (int)g[BGW_PC]; c->pd = (int)g[BGW_PD];
        c->refx = (int)g[BGW_REFX]; c->refy = (int)g[BGW_REFY]; c->ext = g[BGW_EXT];
        c->extp = 0;
        if (c->kind != BG_OFF && c->ext) c->extp = fetch(ext_mem[i], c->ext, 8192);
    }
    if (w[SJ_WIN_ROWS_ON]) {
        g_rx1 = fetch(rows_mem[0], w[SJ_WIN_RX1], 384);
        g_rx2 = fetch(rows_mem[1], w[SJ_WIN_RX2], 384);
        g_rs = fetch(rows_mem[2], w[SJ_WIN_RS], 384);
    }

    const int nflat = (int)w[SJ_NFLAT];
    int flat[4], fprio[4];
    for (int k = 0; k < 4; ++k) { flat[k] = (int)w[SJ_FLAT + k]; fprio[k] = (int)w[SJ_FPRIO + k]; }
    const uint32_t backdrop = w[SJ_BACKDROP];
    const int simple = (int)w[SJ_SIMPLE], bl_off = (int)w[SJ_BL_OFF], bl_mode = (int)w[SJ_BL_MODE];
    const int br_mode = (int)w[SJ_BR_MODE], br_factor = (int)w[SJ_BR_FACTOR];
    obj_prepare(w, y0, y1);

    {
        for (int y = y0; y < y1; ++y) {
            obj_row(y);
            for (int i = 0; i < 4; ++i)
                if (bg[i].kind != BG_OFF) sample_line(&bg[i], y, pal32, lcol[i], lok[i]);
            /* the row's picture, backwards as main memory holds it */
            const uint64_t ea = host_ea(w[SJ_FB] + y * 1024, 1024);
            uint32_t *out = (uint32_t *)(out_mem + (ea & 15));
            for (int x = 0; x < 256; ++x) {
                const uint32_t o_color = r_color[x];
                const int o_prio = r_prio[x], o_hit = r_hit[x], o_semi = r_semi[x];
                if (simple && (bl_off || !(o_hit && o_semi))) {
                    uint32_t c = backdrop;
                    for (int k = 0; k <= nflat; ++k) {
                        if (o_hit && (k == nflat || o_prio <= fprio[k])) { c = o_color; break; }
                        if (k == nflat) break;
                        if (lok[flat[k]][x]) { c = lcol[flat[k]][x]; break; }
                    }
                    out[255 - x] = apply_bright(c, br_mode, br_factor);
                    continue;
                }
                unsigned mask = 0x3F;
                if (w[SJ_WIN_ANY]) {
                    int i;
                    for (i = 0; i < 2; ++i)
                        if (w[SJ_WIN_ON + i] && win_h_inside(w, i, x, y) && y >= (int)w[SJ_WIN_Y1 + i] && y < (int)w[SJ_WIN_Y2 + i]) break;
                    if (i < 2) mask = w[SJ_WIN_IN + i];
                    else if (w[SJ_WIN_OBJ_ON] && r_win[x]) mask = w[SJ_WIN_OBJ_IN];
                    else mask = w[SJ_WIN_OUT];
                }
                uint32_t col[2] = {backdrop, backdrop};
                int id[2] = {5, 5};
                int semi = 0, found = 0, lim = 2;
                int objpend = o_hit && (mask & 0x10);
                for (int k = 0; k <= nflat; ++k) {
                    if (objpend && (k == nflat || o_prio <= fprio[k])) {
                        objpend = 0;
                        if (!found) semi = o_semi;
                        col[found] = o_color; id[found] = 4; ++found;
                        if (found == 1) lim = (!bl_off && (mask & 0x20) && (semi || bl_mode == 1)) ? 2 : 1;
                        if (found >= lim) break;
                    }
                    if (k == nflat) break;
                    const int b = flat[k];
                    if (!(mask & (1u << b))) continue;
                    if (lok[b][x]) {
                        col[found] = lcol[b][x]; id[found] = b; ++found;
                        if (found == 1) lim = (!bl_off && (mask & 0x20) && (semi || bl_mode == 1)) ? 2 : 1;
                        if (found >= lim) break;
                    }
                }
                const uint32_t c = found ? blend_apply(w, mask, col[0], id[0], semi, col[1], id[1]) : backdrop;
                out[255 - x] = apply_bright(c, br_mode, br_factor);
            }
            dma_put(out, ea, 1024);
        }
    }
}
