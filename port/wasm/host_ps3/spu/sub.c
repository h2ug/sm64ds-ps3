/* port/wasm/host_ps3/spu/sub.c -- the bottom screen's rows on an SPU: scan_fast's loop (port/ntr/ppu_sub.cpp:
   sample_line and the resolve) and its sprites (raster_obj), the same picture to the bit. SM64DS_SPU_VERIFY=1 compares on
   the console; debug/spusim.py --random holds this program against a plain version on made-up screens, and counts its cycles.
   An SPU loses some twenty cycles on every branch it did not expect and has no small loads or stores. So (2026-12-21) nothing
   here branches on a dot: four or eight of them go through the same steps together, and a dot that is not there is the colour 0
   (every colour the main processor hands over has 0xFF on top: bgr555). Tables are read four places at a time (look8, look16,
   look32). The SPUs take the rows in turn, not in bands: the sprites sit close together, and everybody waits for the last SPU. */
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <string.h>

#include "job.h"
#include "kernel.h"

#define VRAM 0x06200000u            /* engine B's BG memory, the only one these layers live in */
#define VRAM_SIZE 0x20000u

typedef vector unsigned int vu;
typedef vector signed int vs;
typedef vector unsigned short vh;
typedef vector unsigned char vb;
#define INLINE static inline __attribute__((always_inline))
#define U(x) spu_splats((unsigned int)(x))
#define S(x) spu_splats((int)(x))
#define THERE(c) spu_cmpgt(S(0), (vs)(c))     /* all ones where the colour is one */

static SubJob job __attribute__((aligned(128)));
#define vram arena   /* backwards, as in main memory */
typedef char vram_fits[ARENA_SIZE >= VRAM_SIZE + 16 ? 1 : -1];
static uint8_t pal_mem[1024 + 16] __attribute__((aligned(128)));
static uint8_t oam_mem[1024 + 16] __attribute__((aligned(128)));
static uint8_t rows_mem[3][384 + 16] __attribute__((aligned(128)));
static vu pal32[64], opal32[64];     /* the standard palettes, BG and OBJ, forwards */
/* Extended palettes: sixteen of 256 colours a layer, 8 KB. A turned layer reads them all over, so it has them whole; where
   there are two such layers (no picture of the game has them) they are fetched again for every row. A text layer keeps the
   last two its tiles asked for. */
static uint8_t ext_all[8192 + 16] __attribute__((aligned(128)));
static const uint8_t *ext_all_at;
static uint32_t ext_all_of;
#define EXT_KEPT 2
static uint8_t ext_mem[4][EXT_KEPT][512 + 16] __attribute__((aligned(128)));
static const uint8_t *ext_at[4][EXT_KEPT];
static uint32_t ext_tag[4][EXT_KEPT];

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
static inline uint32_t b16(const uint8_t *p, uint32_t n, uint32_t o) { return *(const uint16_t *)(p + n - 2 - o); }

static const uint8_t *g_vram;
static inline uint32_t v8(uint32_t a) { return b8(g_vram, VRAM_SIZE, (a - VRAM) & (VRAM_SIZE - 1)); }
static inline uint32_t v16(uint32_t a) { return b16(g_vram, VRAM_SIZE, (a - VRAM) & (VRAM_SIZE - 2)); }

enum { BG_OFF, BG_TEXT, BG_AFFINE, BG_EXT_AFFINE, BG_BITMAP_256, BG_BITMAP_DIRECT };

typedef struct {
    int kind, prio, bpp8, map_w, map_h, wrap, hofs, vofs, pa, pb, pc, pd, refx, refy;
    uint32_t screen, chars, ext;
    int n;                           /* which layer it is: its place in ext_mem */
} Bg;

/* ---- tables read at four places at once: a holds the four addresses in the local store ------------------------- */
#define AT(a, i) (*(const vb *)spu_extract((a), (i)))
static const vb HALVES = {0, 0, 0, 0, 0, 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255};
INLINE vu look(vu a, vu how) { return (vu)spu_sel(spu_shuffle(AT(a, 0), AT(a, 1), (vb)how), spu_shuffle(AT(a, 2), AT(a, 3), (vb)how), HALVES); }
/* the shuffle's control: which bytes of the first or second line of each pair make up the word, 0x80 for a zero */
INLINE vu look8(vu a) { const vu k = {0x80808000, 0x80808010, 0x80808000, 0x80808010}; return look(a, spu_or(spu_and(a, 15), k)); }
INLINE vu look16(vu a)
{
    const vu k = {0x80800001, 0x80801011, 0x80800001, 0x80801011}, n = spu_and(a, 14);
    return look(a, spu_add(spu_add(spu_sl(n, 8), n), k));
}
static const vb SPREAD = {3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15};   /* each word's low byte, four times */
INLINE vu look32(vu a)
{
    const vu k = {0x00010203, 0x10111213, 0x00010203, 0x10111213};
    return look(a, spu_add(spu_and((vu)spu_shuffle((vb)a, (vb)a, SPREAD), U(0x0C0C0C0C)), k));
}

/* four of the DS's colours (bits 0-14 of each word) as bgr555 makes them */
INLINE vu rgb(vu c)
{
    const vu r = spu_sel(spu_sl(c, 19), spu_sl(c, 14), U(0x00070000)), g = spu_sel(spu_sl(c, 6), spu_sl(c, 1), U(0x0700));
    const vu b = spu_sel(spu_rlmask(c, -7), spu_rlmask(c, -12), U(7));
    return spu_sel(U(0xFF000000), spu_sel(spu_sel(g, r, U(0x00FF0000)), b, U(0xFF)), U(0x00FFFFFF));
}
static inline uint32_t bgr555(uint32_t c) { return spu_extract(rgb(spu_promote(c, 0)), 0); }

/* the layer's extended palette number bank, 512 bytes, backwards */
static const uint8_t *ext_row(const Bg *c, uint32_t bank)
{
    const uint32_t s = bank & (EXT_KEPT - 1);
    if (__builtin_expect(ext_tag[c->n][s] != bank, 0)) {
        ext_at[c->n][s] = fetch(ext_mem[c->n][s], c->ext + bank * 512, 512);
        ext_tag[c->n][s] = bank;
    }
    return ext_at[c->n][s];
}

/* ---- text layers ---------------------------------------------------------------------------------------------- */
/* the eight numbers of a tile's row: w holds sixteen-colour ones, dot 0 in the low four bits */
INLINE void nibbles(uint32_t w, vu flip, vu *i0, vu *i1)
{
    const vs f0 = {0, -4, -8, -12}, f1 = {-16, -20, -24, -28}, b0 = {-28, -24, -20, -16}, b1 = {-12, -8, -4, 0};
    *i0 = spu_and(spu_rlmask(U(w), spu_sel(f0, b0, flip)), 15);
    *i1 = spu_and(spu_rlmask(U(w), spu_sel(f1, b1, flip)), 15);
}
/* four numbers' colours out of the sixteen at p; number 0 is no dot */
INLINE vu of16(const vu *p, vu i)
{
    const vb s = spu_shuffle((vb)i, (vb)i, SPREAD);
    const vb how = (vb)spu_add(spu_sl(spu_and((vu)s, U(0x07070707)), 2), U(0x00010203));
    return spu_and(spu_sel(spu_shuffle(p[0], p[1], how), spu_shuffle(p[2], p[3], how), spu_cmpgt(i, 7)), spu_cmpgt(i, 0));
}
/* the eight numbers of a 256-colour tile's row: line holds its eight bytes, backwards, at at (a multiple of 8) */
INLINE void octets(vb line, uint32_t at, vu flip, vu *i0, vu *i1)
{
    const vu f0 = {0x80808007, 0x80808006, 0x80808005, 0x80808004}, f1 = {0x80808003, 0x80808002, 0x80808001, 0x80808000};
    const vu b0 = {0x80808000, 0x80808001, 0x80808002, 0x80808003}, b1 = {0x80808004, 0x80808005, 0x80808006, 0x80808007};
    const vu half = U(at & 8);
    *i0 = (vu)spu_shuffle(line, line, (vb)spu_or(spu_sel(f0, b0, flip), half));
    *i1 = (vu)spu_shuffle(line, line, (vb)spu_or(spu_sel(f1, b1, flip), half));
}
#define TILES 33                     /* a row of 256 dots touches one more than fit in it */
/* the row's tiles whole, from the one dot 0 lies in; dot 0 is number (hofs & 7) of out */
static void text_row(const Bg *c, int y, vu *out)
{
    const int py = (y + c->vofs) & (c->map_h * 8 - 1), ty = py >> 3;
    const uint32_t fy0 = py & 7, across = (uint32_t)c->map_w - 1;
    const uint32_t rowbase = c->screen + ((ty >> 5) * (c->map_w >> 5)) * 0x800 + (ty & 31) * 32 * 2;
    uint32_t tx = (uint32_t)c->hofs >> 3;
    const uint32_t chars = c->chars - VRAM;
    const uint8_t *const last = g_vram + VRAM_SIZE;
    if (!c->bpp8) {
        for (int t = 0; t < TILES; ++t, ++tx) {
            tx &= across;
            const uint32_t se = v16(rowbase + (tx >> 5) * 0x800 + (tx & 31) * 2);
            const vu flip = U(0u - ((se >> 10) & 1));
            const uint32_t fy = fy0 ^ ((0u - ((se >> 11) & 1)) & 7);
            const uint32_t w = *(const uint32_t *)(last - 4 - ((chars + (se & 0x3FF) * 32 + fy * 4) & (VRAM_SIZE - 4)));
            const vu *const p = pal32 + (se >> 12) * 4;
            vu i0, i1;
            nibbles(w, flip, &i0, &i1);
            out[t * 2] = of16(p, i0);
            out[t * 2 + 1] = of16(p, i1);
        }
        return;
    }
    for (int t = 0; t < TILES; ++t, ++tx) {
        tx &= across;
        const uint32_t se = v16(rowbase + (tx >> 5) * 0x800 + (tx & 31) * 2);
        const vu flip = U(0u - ((se >> 10) & 1));
        const uint32_t fy = fy0 ^ ((0u - ((se >> 11) & 1)) & 7);
        const uint8_t *const at = last - 8 - ((chars + (se & 0x3FF) * 64 + fy * 8) & (VRAM_SIZE - 8));
        vu i0, i1, c0, c1;
        octets(*(const vb *)at, (uint32_t)at, flip, &i0, &i1);
        if (c->ext) {
            const vu e = U((uint32_t)ext_row(c, se >> 12) + 510);
            c0 = rgb(look16(spu_sub(e, spu_sl(i0, 1))));
            c1 = rgb(look16(spu_sub(e, spu_sl(i1, 1))));
        } else {
            const vu e = U((uint32_t)pal32);
            c0 = look32(spu_add(e, spu_sl(i0, 2)));
            c1 = look32(spu_add(e, spu_sl(i1, 2)));
        }
        out[t * 2] = spu_and(c0, spu_cmpgt(i0, 0));
        out[t * 2 + 1] = spu_and(c1, spu_cmpgt(i1, 0));
    }
}

/* ---- turned and scaled layers, tiles and bitmaps -------------------------------------------------------------- */
typedef struct { vu wx, wy, mw, mh, scr, chr, last8, last16, pal, ext; vh across; } Turn;

INLINE vu turned4(const Turn *k, vs ax, vs ay, int kind, int ext)
{
    const vu px = spu_and((vu)spu_rlmaska(ax, -8), k->wx), py = spu_and((vu)spu_rlmaska(ay, -8), k->wy);
    vu in = spu_and(spu_cmpgt(k->mw, px), spu_cmpgt(k->mh, py));
    if (kind == BG_BITMAP_256 || kind == BG_BITMAP_DIRECT) {
        const vu at = spu_add(spu_mulo((vh)py, k->across), px);
        if (kind == BG_BITMAP_DIRECT) {
            const vu v = look16(spu_sub(k->last16, spu_and(spu_add(k->scr, spu_sl(at, 1)), U(VRAM_SIZE - 2))));
            return spu_and(rgb(v), spu_and(in, spu_cmpgt(v, U(0x7FFF))));
        }
        const vu i = look8(spu_sub(k->last8, spu_and(spu_add(k->scr, at), U(VRAM_SIZE - 1))));
        return spu_and(look32(spu_add(k->pal, spu_sl(i, 2))), spu_and(in, spu_cmpgt(i, 0)));
    }
    const vu cell = spu_add(spu_mulo((vh)spu_rlmask(py, -3), k->across), spu_rlmask(px, -3));
    vu fx = px, fy = py, se;
    if (kind == BG_EXT_AFFINE) {
        se = look16(spu_sub(k->last16, spu_and(spu_add(k->scr, spu_sl(cell, 1)), U(VRAM_SIZE - 2))));
        fx = spu_xor(px, spu_cmpeq(spu_and(se, U(0x400)), U(0x400)));
        fy = spu_xor(py, spu_cmpeq(spu_and(se, U(0x800)), U(0x800)));
    } else se = look8(spu_sub(k->last8, spu_and(spu_add(k->scr, cell), U(VRAM_SIZE - 1))));
    const vu dot = spu_sel(spu_sel(spu_sl(se, 6), spu_sl(fy, 3), U(0x38)), fx, U(7));
    const vu i = look8(spu_sub(k->last8, spu_and(spu_add(k->chr, spu_and(dot, U(0xFFFF))), U(VRAM_SIZE - 1))));
    in = spu_and(in, spu_cmpgt(i, 0));
    if (ext) {
        const vu at = spu_sl(i, 1);
        return spu_and(rgb(look16(spu_sub(k->ext, kind == BG_EXT_AFFINE ? spu_sel(at, spu_rlmask(se, -3), U(0x1E00)) : at))), in);
    }
    return spu_and(look32(spu_add(k->pal, spu_sl(i, 2))), in);
}

INLINE void turned_loop(const Turn *k, vs ax, vs ay, vs sx, vs sy, int kind, int ext, vu *out)
{
    const vs sx2 = spu_add(sx, sx), sy2 = spu_add(sy, sy);
    vs bx = spu_add(ax, sx), by = spu_add(ay, sy);
    for (int q = 0; q < 64; q += 2) {
        out[q] = turned4(k, ax, ay, kind, ext);
        out[q + 1] = turned4(k, bx, by, kind, ext);
        ax = spu_add(ax, sx2); ay = spu_add(ay, sy2);
        bx = spu_add(bx, sx2); by = spu_add(by, sy2);
    }
}

/* an affine layer whose register says sixteen-colour tiles: no game does it, the picture has to be the same all the same */
static void odd_row(const Bg *c, int y, uint32_t *out)
{
    const uint32_t *const pal = (const uint32_t *)pal32;
    const int bx = c->refx + c->pb * y, by = c->refy + c->pd * y;
    for (int x = 0; x < 256; ++x) {
        int px = (int)((uint32_t)bx + (uint32_t)c->pa * (uint32_t)x) >> 8, py = (int)((uint32_t)by + (uint32_t)c->pc * (uint32_t)x) >> 8;
        out[x] = 0;
        if (c->wrap) { px &= c->map_w - 1; py &= c->map_h - 1; }
        else if (px < 0 || px >= c->map_w || py < 0 || py >= c->map_h) continue;
        const uint32_t tile = v8(c->screen + (py >> 3) * (c->map_w >> 3) + (px >> 3));
        const uint32_t pair = v8(c->chars + tile * 32 + (py & 7) * 4 + ((px & 7) >> 1)), i = px & 1 ? pair >> 4 : pair & 0xF;
        if (i) out[x] = pal[i];
    }
}

static void turned_row(const Bg *c, int y, vu *out)
{
    if (c->kind == BG_AFFINE && !c->bpp8) { odd_row(c, y, (uint32_t *)out); return; }
    const int bx = c->refx + c->pb * y, by = c->refy + c->pd * y, pa = c->pa, pc = c->pc;
    const uint32_t last = (uint32_t)g_vram + VRAM_SIZE;
    const int bitmap = c->kind == BG_BITMAP_256 || c->kind == BG_BITMAP_DIRECT;
    Turn k;
    k.wx = c->wrap ? U(c->map_w - 1) : U(-1); k.wy = c->wrap ? U(c->map_h - 1) : U(-1);
    k.mw = U(c->map_w); k.mh = U(c->map_h);
    k.scr = U(c->screen - VRAM); k.chr = U(c->chars - VRAM);
    k.last8 = U(last - 1); k.last16 = U(last - 2);
    if (c->ext && ext_all_of != c->ext) { ext_all_at = fetch(ext_all, c->ext, 8192); ext_all_of = c->ext; }
    k.pal = U((uint32_t)pal32); k.ext = U((uint32_t)ext_all_at + 8190);
    k.across = spu_splats((unsigned short)(bitmap ? c->map_w : c->map_w >> 3));
    const vs ax = {bx, bx + pa, bx + 2 * pa, bx + 3 * pa}, ay = {by, by + pc, by + 2 * pc, by + 3 * pc};
    const vs sx = S(4 * pa), sy = S(4 * pc);
    switch (c->kind) {
    case BG_EXT_AFFINE: if (c->ext) turned_loop(&k, ax, ay, sx, sy, BG_EXT_AFFINE, 1, out); else turned_loop(&k, ax, ay, sx, sy, BG_EXT_AFFINE, 0, out); break;
    case BG_AFFINE: if (c->ext) turned_loop(&k, ax, ay, sx, sy, BG_AFFINE, 1, out); else turned_loop(&k, ax, ay, sx, sy, BG_AFFINE, 0, out); break;
    case BG_BITMAP_256: turned_loop(&k, ax, ay, sx, sy, BG_BITMAP_256, 0, out); break;
    default: turned_loop(&k, ax, ay, sx, sy, BG_BITMAP_DIRECT, 0, out); break;
    }
}

/* ---- THE SPRITES (raster_obj in port/ntr/ppu_sub.cpp), one row at a time ----
   The main processor walks the 128 entries from 127 down to 0 over the whole screen; here the same walk is made
   for each row, over the entries that touch it. A dot's result depends only on the order its own sprites come in,
   so the rows come out the same. Tiles and the extended palette are read through a small cache of 128-byte lines
   of the module's memory, emptied for every job. */
#define LINES 64
static uint8_t line_mem[LINES][128] __attribute__((aligned(128)));
static uint32_t line_tag[LINES];
static __attribute__((noinline)) void line_get(uint32_t l, uint32_t s)
{
    dma_get(line_mem[s], host_ea(l << 7, 128), 128);   /* mem_end is a multiple of 16 */
    line_tag[s] = l;
}
static inline uint8_t *line_of(uint32_t a)
{
    const uint32_t l = a >> 7, s = (l ^ (l >> 6)) & (LINES - 1);
    if (__builtin_expect(line_tag[s] != l, 0)) line_get(l, s);
    return line_mem[s];
}
static inline uint32_t m8(uint32_t a) { return line_of(a)[127 - (a & 127)]; }
static inline uint32_t m32(uint32_t a) { return *(const uint32_t *)(line_of(a) + 124 - (a & 127)); }   /* a a multiple of 4 */
static inline uint32_t m16(uint32_t a) { return *(const uint16_t *)(line_of(a) + 126 - (a & 127)); }   /* a even */

typedef struct {
    int16_t x, y, w, h, bw, bh, pa, pb, pc, pd;
    uint16_t tile, a2;
    uint8_t pal, prio, affine, c256, hflip, vflip, is_bmp, is_win, objmode, pad[3];
} Spr;
static Spr spr[128];
static uint32_t on_row[192][4] __attribute__((aligned(16)));   /* the sprites that touch each of this SPU's rows, bit 31 of word 0 first */
static uint32_t o_disp, o_vram, o_ext, o_boundary;
static int o_map1d;

/* the sprites of rows part, part + parts... in raster_obj's order */
static void obj_prepare(const uint32_t *w, int part, int parts)
{
    static const int sizes[3][4][2] = {
        {{8, 8}, {16, 16}, {32, 32}, {64, 64}},
        {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
        {{8, 16}, {8, 32}, {16, 32}, {32, 64}},
    };
    int nspr = 0;
    memset(on_row, 0, sizeof on_row);
    o_disp = w[SJ_OBJ_DISPCNT];
    if (!((o_disp >> 12) & 1)) return;
    for (int i = 0; i < LINES; ++i) line_tag[i] = 0xFFFFFFFFu;
    o_vram = w[SJ_OBJ_VRAM];
    o_ext = w[SJ_OBJ_EXT];
    o_boundary = 32u << ((o_disp >> 20) & 3);
    o_map1d = (o_disp >> 4) & 1;
    {
        const uint32_t e = (uint32_t)fetch(pal_mem, w[SJ_OBJ_PLTT], 512) + 510;
        vu at = {e, e - 2, e - 4, e - 6};
        for (int i = 0; i < 64; ++i, at = spu_sub(at, U(8))) opal32[i] = rgb(look16(at));
    }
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
        if (y >= 192 || y + s->bh <= 0 || x >= 256 || x + s->bw <= 0) continue;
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
        const int end = y + s->bh < 192 ? y + s->bh : 192;
        for (int r = part; r < end; r += parts)
            if (r >= y) on_row[r][nspr >> 5] |= 0x80000000u >> (nspr & 31);
        ++nspr;
    }
}

/* row py's sprite dots, from dot -8 on: the colour, priority | semi-transparent << 8, and the OBJ window (all ones) */
#define ROOM (2 + 64 + 3)
static vu o_col[ROOM], o_att[ROOM], o_win[ROOM];
static int o_any, o_any_semi, o_any_win;

/* eight dots at at: each over what is there, unless that is nearer */
INLINE void put8(int at, vu c0, vu c1, uint32_t prio, uint32_t att, int is_win)
{
    const uint32_t d = (uint32_t)(at + 8), q = d >> 2;
    const int sh = (int)(d & 3) * 4;
    vu v[3];
    v[0] = spu_rlmaskqwbyte(c0, -sh);
    v[1] = spu_or(spu_slqwbyte(c0, 16 - sh), spu_rlmaskqwbyte(c1, -sh));
    v[2] = spu_slqwbyte(c1, 16 - sh);
    if (__builtin_expect(is_win, 0)) {
        for (int i = 0; i < 3; ++i) o_win[q + i] = spu_or(o_win[q + i], THERE(v[i]));
        return;
    }
#define OVER(i) do { \
        const vu old = o_col[q + i], olda = o_att[q + i]; \
        const vu now = spu_andc(THERE(v[i]), spu_and(THERE(old), spu_cmpgt(U(prio), spu_and(olda, 0xFF)))); \
        o_col[q + i] = spu_sel(old, v[i], now); o_att[q + i] = spu_sel(olda, U(att), now); \
    } while (0)
    OVER(0); OVER(1); OVER(2);
#undef OVER
}

/* a sprite's piece of a row where it is turned, scaled or a bitmap: a dot at a time */
static void obj_dots(const Spr *s, int sy)
{
    uint32_t *const r_col = (uint32_t *)o_col + 8, *const r_att = (uint32_t *)o_att + 8, *const r_win = (uint32_t *)o_win + 8;
    const uint32_t *const opal = (const uint32_t *)opal32;
    const int w = s->w, h = s->h, bw = s->bw, bh = s->bh;
    const uint32_t att = s->prio | (s->objmode == 1 ? 0x100u : 0);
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
            if (r_col[px] && (uint32_t)s->prio > (r_att[px] & 0xFF)) continue;
            r_col[px] = bgr555(v); r_att[px] = s->prio;
            continue;
        }
        const uint32_t slot = o_map1d ? (s->c256 ? (uint32_t)(trow * (w / 8) + tcol) * 2u : (uint32_t)(trow * (w / 8) + tcol))
                                      : (uint32_t)(trow * 32 + (s->c256 ? tcol * 2 : tcol));
        const uint32_t cell = o_vram + s->tile * o_boundary + slot * 32u;
        uint32_t color;
        if (s->c256) {
            const uint32_t idx = m8(cell + fy * 8u + fx);
            if (!idx) continue;
            color = o_ext ? bgr555(m16(o_ext + (s->pal * 256u + idx) * 2u)) : opal[idx];
        } else {
            const uint32_t b = m8(cell + fy * 4u + fx / 2);
            const uint32_t idx = (fx & 1) ? (b >> 4) : (b & 0xF);
            if (!idx) continue;
            color = opal[s->pal * 16u + idx];
        }
        if (s->is_win) { r_win[px] = 0xFFFFFFFFu; continue; }
        if (r_col[px] && (uint32_t)s->prio > (r_att[px] & 0xFF)) continue;
        r_col[px] = color; r_att[px] = att;
    }
}

static void obj_row(int py)
{
    const uint32_t *const set = on_row[py];
    o_any = (set[0] | set[1] | set[2] | set[3]) != 0;
    o_any_semi = o_any_win = 0;
    if (!o_any) return;
    for (int q = 0; q < ROOM; ++q) { o_col[q] = U(0); o_win[q] = U(0); }
    for (int word = 0; word < 4; ++word)
        for (uint32_t bits = set[word]; bits;) {
            const uint32_t k = spu_extract(spu_cntlz(spu_promote(bits, 0)), 0);
            bits &= ~(0x80000000u >> k);
            const Spr *const s = &spr[word * 32 + k];
            const int sy = py - s->y, w = s->w, h = s->h;
            if (s->objmode == 1) o_any_semi = 1;
            if (s->is_win) o_any_win = 1;
            if (s->affine || s->is_bmp) { obj_dots(s, sy); continue; }
            /* a plain sprite: the eight dots of each of its tiles together; an empty piece costs one look */
            const int ty = s->vflip ? h - 1 - sy : sy, trow = ty >> 3, fy = ty & 7, c256 = s->c256, hflip = s->hflip;
            const uint32_t prio = s->prio, att = prio | (s->objmode == 1 ? 0x100u : 0);
            const uint32_t step = (c256 ? 2u : 1u) * 32u;
            uint32_t cell = o_vram + s->tile * o_boundary + (o_map1d ? (uint32_t)(trow * (w / 8)) * step : (uint32_t)trow * 32u * 32u) + fy * (c256 ? 8u : 4u);
            const vu flip = U(hflip ? -1 : 0);
            int at = s->x + (hflip ? w - 8 : 0);
            for (int tcol = 0; tcol < w >> 3; ++tcol, cell += step, at += hflip ? -8 : 8) {
                if (at <= -8 || at >= 256) continue;
                vu i0, i1, c0, c1;
                if (c256) {
                    const uint8_t *const p = line_of(cell) + 120 - (cell & 120);
                    octets(*(const vb *)p, (uint32_t)p, flip, &i0, &i1);
                    if (o_ext) {
                        uint32_t c[8] __attribute__((aligned(16)));
                        const uint32_t *const i = (const uint32_t *)&i0, *const j = (const uint32_t *)&i1;
                        for (int n = 0; n < 4; ++n) {
                            c[n] = i[n] ? bgr555(m16(o_ext + (s->pal * 256u + i[n]) * 2u)) : 0;
                            c[4 + n] = j[n] ? bgr555(m16(o_ext + (s->pal * 256u + j[n]) * 2u)) : 0;
                        }
                        c0 = *(const vu *)c; c1 = *(const vu *)(c + 4);
                    } else {
                        const vu e = U((uint32_t)opal32);
                        c0 = spu_and(look32(spu_add(e, spu_sl(i0, 2))), spu_cmpgt(i0, 0));
                        c1 = spu_and(look32(spu_add(e, spu_sl(i1, 2))), spu_cmpgt(i1, 0));
                    }
                } else {
                    const uint32_t bits8 = m32(cell);
                    if (!bits8) continue;
                    const vu *const p = opal32 + s->pal * 4;
                    nibbles(bits8, flip, &i0, &i1);
                    c0 = of16(p, i0);
                    c1 = of16(p, i1);
                }
                put8(at, c0, c1, prio, att, s->is_win);
            }
        }
}

/* ---- windows: each dot's bits of what may show there, as window_mask in ppu_sub.cpp ----------------------------- */
static const uint8_t *g_rx1, *g_rx2, *g_rs;
static vu may[64];

static void window_row(const uint32_t *w, int y)
{
    const vu out = U(w[SJ_WIN_OUT]), obj_in = U(w[SJ_WIN_OBJ_IN]);
    const int obj = w[SJ_WIN_OBJ_ON] && o_any_win;
    for (int q = 0; q < 64; ++q) may[q] = obj ? spu_sel(out, obj_in, o_win[q + 2]) : out;
    for (int i = 1; i >= 0; --i) {       /* window 0 is asked first: it goes over the other */
        if (!w[SJ_WIN_ON + i] || y < (int)w[SJ_WIN_Y1 + i] || y >= (int)w[SJ_WIN_Y2 + i]) continue;
        int x1 = (int)w[SJ_WIN_X1 + i], x2 = (int)w[SJ_WIN_X2 + i], rs = 0;
        vu a = U(-1), b = U(0);            /* inside: left of x2 (a) or not left of x1 (b), but rs left of the first edge */
        vu first = U(0);
        if (w[SJ_WIN_ROWS_ON]) {
            x1 = (int)b8(g_rx1, 384, i * 192 + y); x2 = (int)b8(g_rx2, 384, i * 192 + y);
            rs = b8(g_rs, 384, i * 192 + y) != 0;
            if (x1 > x2) { a = U(0); b = U(-1); }
            else if (x1 == x2) a = U(0);
            first = U(-1);
        }
        const vu in = U(w[SJ_WIN_IN + i]), vrs = U(rs ? -1 : 0);
        vs x = {0, 1, 2, 3};
        for (int q = 0; q < 64; ++q, x = spu_add(x, 4)) {
            const vu lt1 = spu_cmpgt(S(x1), x), lt2 = spu_cmpgt(S(x2), x);
            vu inside;
            if (w[SJ_WIN_ROWS_ON]) {
                const vu left = x1 < x2 ? lt1 : lt2;
                inside = spu_sel(spu_or(spu_and(lt2, a), spu_andc(b, lt1)), vrs, spu_and(left, first));
            } else inside = spu_andc(lt2, lt1);
            may[q] = spu_sel(may[q], in, inside);
        }
    }
}

/* ---- colour effects, four dots at a time: blend_alpha, blend_apply's brightness and apply_bright ----------------- */
/* a colour's three top-five-bit channels with five bits between them, and back */
INLINE vu pack5(vu c) { return spu_sel(spu_sel(spu_and(spu_rlmask(c, -3), U(0x1F)), spu_rlmask(c, -1), U(0x7C00)), spu_sl(c, 1), U(0x01F00000)); }
INLINE vu open5(vu f)
{
    const vu r = spu_sel(spu_rlmask(f, -1), spu_rlmask(f, -6), U(0x00070000)), g = spu_sel(spu_sl(f, 1), spu_rlmask(f, -4), U(0x0700));
    const vu b = spu_sel(spu_sl(f, 3), spu_rlmask(f, -2), U(7));
    return spu_sel(U(0xFF000000), spu_sel(spu_sel(g, r, U(0x00FF0000)), b, U(0xFF)), U(0x00FFFFFF));
}
INLINE vu times(vu a, vu n) { return spu_add((vu)spu_mulh((vector signed short)a, (vector signed short)n), spu_mulo((vh)a, (vh)n)); }   /* n below 65536 */
#define FIVES U(0x01F07C1F)
INLINE vu alpha(vu top, vu below, vu eva, vu evb)
{
    const vu s = spu_and(spu_rlmask(spu_add(times(pack5(top), eva), times(pack5(below), evb)), -4), U(0x03F0FC3F));   /* up to 62 each */
    const vu over = spu_and(spu_rlmask(s, -5), U(0x00100401));
    return open5(spu_and(spu_or(s, spu_sub(spu_sl(over, 5), over)), FIVES));
}
INLINE vu bright5(vu c, vu evy, vu up)
{
    const vu p = pack5(c), from = spu_sel(p, spu_sub(FIVES, p), up);
    const vu d = spu_and(spu_rlmask(times(from, evy), -4), FIVES);
    return open5(spu_sel(spu_sub(p, d), spu_add(p, d), up));
}
INLINE vu bright8(vu c, vu n, int shift, vu up)   /* each channel by n / 2^shift of the way to white (up) or black */
{
    const vu x = spu_xor(c, up);   /* 255 - r for the way up */
    const vu r = spu_rlmask(spu_mulo((vh)spu_and(spu_rlmask(x, -16), U(0xFF)), (vh)n), -shift);
    const vu g = spu_rlmask(spu_mulo((vh)spu_and(spu_rlmask(x, -8), U(0xFF)), (vh)n), -shift);
    const vu b = spu_rlmask(spu_mulo((vh)spu_and(x, U(0xFF)), (vh)n), -shift);
    const vu d = spu_or(spu_or(spu_sl(r, 16), spu_sl(g, 8)), b), rgb24 = spu_and(c, U(0x00FFFFFF));
    return spu_or(spu_sel(spu_sub(rgb24, d), spu_add(rgb24, d), up), U(0xFF000000));   /* no channel leaves its byte */
}

/* ---- a row put together ---------------------------------------------------------------------------------------- */
typedef struct { const vu *at; vb turn; uint32_t id; int prio; } Layer;   /* dot 0 of its row: at[0] turned by turn */
#define LAYER_ROOM (2 * TILES + 2)
static vu lay_mem[4][LAYER_ROOM];
static vu acc[64], und[64], aid[64], uid[64];

/* nothing to mix: the first of the sprite where its priority is not behind the layer's, the layer, the next layer..., the
   sprite, the backdrop. So from the last to the first, each over what is there. */
static void row_plain(const Layer *l, int n, vu back)
{
    if (o_any) for (int q = 0; q < 64; ++q) { const vu o = o_col[q + 2]; acc[q] = spu_sel(back, o, THERE(o)); }
    else for (int q = 0; q < 64; ++q) acc[q] = back;
    for (int k = n - 1; k >= 0; --k) {
        const vu *at = l[k].at;
        const vb turn = l[k].turn;
        vu a = at[0];
        if (o_any) {
            const vu p = U(l[k].prio);
            for (int q = 0; q < 64; ++q) {
                const vu b = at[q + 1], c = spu_shuffle(a, b, turn), o = o_col[q + 2];
                const vu near = spu_andc(THERE(o), spu_cmpgt(spu_and(o_att[q + 2], 0xFF), p));
                acc[q] = spu_sel(spu_sel(acc[q], c, THERE(c)), o, near);
                a = b;
            }
        } else
            for (int q = 0; q < 64; ++q) {
                const vu b = at[q + 1], c = spu_shuffle(a, b, turn);
                acc[q] = spu_sel(acc[q], c, THERE(c));
                a = b;
            }
    }
}

/* the sprites come in between two layers: those with lo < priority <= hi */
static void mix_sprites(int lo, int hi, int win)
{
    if (!o_any || lo >= hi) return;
    const vs vlo = S(lo), vhi = S(hi);
    for (int q = 0; q < 64; ++q) {
        const vu o = o_col[q + 2];
        const vs p = (vs)spu_and(o_att[q + 2], 0xFF);
        vu m = spu_andc(spu_and(THERE(o), spu_cmpgt(p, vlo)), spu_cmpgt(p, vhi));
        if (win) m = spu_and(m, spu_cmpeq(spu_and(may[q], 0x10), 0x10));
        und[q] = spu_sel(und[q], acc[q], m); uid[q] = spu_sel(uid[q], aid[q], m);
        acc[q] = spu_sel(acc[q], o, m); aid[q] = spu_sel(aid[q], U(0x10), m);
    }
}

/* the two nearest things of every dot, then the effects (the general walk of scan_fast) */
static void row_mixed(const uint32_t *w, const Layer *l, int n, vu back)
{
    const int win = (int)w[SJ_WIN_ANY], mode = (int)w[SJ_BL_MODE], fine = (int)w[SJ_BL_FINE];
    for (int q = 0; q < 64; ++q) { acc[q] = und[q] = back; aid[q] = uid[q] = U(0x20); }
    mix_sprites(n ? l[n - 1].prio : -1, 255, win);
    for (int k = n - 1; k >= 0; --k) {
        const vu *at = l[k].at;
        const vb turn = l[k].turn;
        const vu id = U(l[k].id);
        vu a = at[0];
        for (int q = 0; q < 64; ++q) {
            const vu b = at[q + 1], c = spu_shuffle(a, b, turn);
            vu m = THERE(c);
            if (win) m = spu_and(m, spu_cmpeq(spu_and(may[q], id), id));
            und[q] = spu_sel(und[q], acc[q], m); uid[q] = spu_sel(uid[q], aid[q], m);
            acc[q] = spu_sel(acc[q], c, m); aid[q] = spu_sel(aid[q], id, m);
            a = b;
        }
        mix_sprites(k ? l[k - 1].prio : -1, l[k].prio, win);
    }
    if (w[SJ_BL_OFF]) return;
    /* where a dot is mixed with the one below it (und), and where it is made brighter or darker (uid). The backdrop on its own
       has no effect: a first target only counts among the five others. */
    const vu first = U(w[SJ_BL_FIRST] & 0x1F), second = U(w[SJ_BL_SECOND]), zero = U(0);
    const vu mode1 = U(mode == 1 ? -1 : 0), lights = U((mode == 2 || mode == 3) && fine != 1 ? -1 : 0);
    vu any_mix = zero, any_light = zero;
    static vu mix_at[64], light_at[64];
    for (int q = 0; q < 64; ++q) {
        const vu is1 = spu_cmpgt(spu_and(aid[q], first), zero), is2 = spu_cmpgt(spu_and(uid[q], second), zero);
        vu semi = zero, eff = U(-1);
        if (o_any_semi) semi = spu_and(spu_cmpeq(aid[q], 0x10), spu_cmpgt(o_att[q + 2], 0xFF));
        if (win) eff = spu_cmpeq(spu_and(may[q], 0x20), 0x20);
        const vu m = spu_and(spu_and(eff, is2), spu_or(semi, spu_and(is1, mode1)));
        const vu t = spu_andc(spu_and(spu_and(eff, is1), lights), semi);
        mix_at[q] = m; light_at[q] = t;
        any_mix = spu_or(any_mix, m); any_light = spu_or(any_light, t);
    }
    if (spu_extract(spu_orx(any_mix), 0)) {
        const vu eva = U(w[SJ_BL_EVA]), evb = U(w[SJ_BL_EVB]);
        for (int q = 0; q < 64; ++q) acc[q] = spu_sel(acc[q], alpha(acc[q], und[q], eva, evb), mix_at[q]);
    }
    if (spu_extract(spu_orx(any_light), 0)) {
        const vu up = U(mode == 2 ? -1 : 0);
        if (fine == 2) { const vu n2 = U(w[SJ_BL_E256]); for (int q = 0; q < 64; ++q) acc[q] = spu_sel(acc[q], bright8(acc[q], n2, 12, up), light_at[q]); }
        else { const vu evy = U(w[SJ_BL_EVY]); for (int q = 0; q < 64; ++q) acc[q] = spu_sel(acc[q], bright5(acc[q], evy, up), light_at[q]); }
    }
}

void sub_run(uint64_t job_ea, uint32_t part, uint32_t parts)
{
    static const vb backwards = {12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3};
    static vu out[2][64 + 1] __attribute__((aligned(128)));
    Bg bg[4];
    Layer lay[4];
    dma_get(&job, job_ea, sizeof job);
    const uint32_t *w = job.w;

    g_vram = fetch(vram, VRAM, VRAM_SIZE);
    {
        const uint32_t e = (uint32_t)fetch(pal_mem, w[SJ_PAL], 1024) + 1020;
        vu at = {e, e - 4, e - 8, e - 12};
        for (int i = 0; i < 64; ++i, at = spu_sub(at, U(16))) pal32[i] = look32(at);
    }
    ext_all_of = 0;
    for (int i = 0; i < 4; ++i) {
        const uint32_t *g = w + SJ_BG + i * SJ_BG_WORDS;
        Bg *c = &bg[i];
        c->kind = (int)g[BGW_KIND]; c->prio = (int)g[BGW_PRIO]; c->screen = g[BGW_SCREEN]; c->chars = g[BGW_CHARS];
        c->bpp8 = (int)g[BGW_BPP8]; c->map_w = (int)g[BGW_MAP_W]; c->map_h = (int)g[BGW_MAP_H]; c->wrap = (int)g[BGW_WRAP];
        c->hofs = (int)g[BGW_HOFS]; c->vofs = (int)g[BGW_VOFS];
        c->pa = (int)g[BGW_PA]; c->pb = (int)g[BGW_PB]; c->pc = (int)g[BGW_PC]; c->pd = (int)g[BGW_PD];
        c->refx = (int)g[BGW_REFX]; c->refy = (int)g[BGW_REFY]; c->ext = g[BGW_EXT];
        c->n = i;
        for (int k = 0; k < EXT_KEPT; ++k) ext_tag[i][k] = 0xFFFFFFFFu;
    }
    if (w[SJ_WIN_ROWS_ON]) {
        g_rx1 = fetch(rows_mem[0], w[SJ_WIN_RX1], 384);
        g_rx2 = fetch(rows_mem[1], w[SJ_WIN_RX2], 384);
        g_rs = fetch(rows_mem[2], w[SJ_WIN_RS], 384);
    }

    const int nflat = (int)w[SJ_NFLAT];
    for (int k = 0; k < nflat; ++k) {
        const int b = (int)w[SJ_FLAT + k], dot = bg[b].kind == BG_TEXT ? bg[b].hofs & 7 : 0;
        const vb line = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
        lay[k].at = lay_mem[b] + (dot >> 2);
        lay[k].turn = (vb)spu_add((vu)line, U((dot & 3) * 0x04040404));
        lay[k].id = 1u << b;
        lay[k].prio = (int)w[SJ_FPRIO + k];
    }
    const vu back = U(w[SJ_BACKDROP]);
    const int simple = (int)w[SJ_SIMPLE], bl_off = (int)w[SJ_BL_OFF];
    const int br_mode = (int)w[SJ_BR_MODE], br_factor = (int)w[SJ_BR_FACTOR];
    obj_prepare(w, (int)part, (int)parts);

    int turn = 0;
    for (int y = (int)part; y < 192; y += (int)parts, turn ^= 1) {
        obj_row(y);
        for (int k = 0; k < nflat; ++k) {
            const int b = (int)w[SJ_FLAT + k];
            if (bg[b].kind == BG_TEXT) text_row(&bg[b], y, lay_mem[b]); else turned_row(&bg[b], y, lay_mem[b]);
        }
        if (simple && (bl_off || !o_any_semi)) row_plain(lay, nflat, back);
        else {
            if (w[SJ_WIN_ANY]) window_row(w, y);
            row_mixed(w, lay, nflat, back);
        }
        if (br_factor && (br_mode == 1 || br_mode == 2)) {
            const vu n = U(br_factor), up = U(br_mode == 1 ? -1 : 0);
            for (int q = 0; q < 64; ++q) acc[q] = bright8(acc[q], n, 4, up);
        }
        /* the row's picture, backwards as main memory holds it */
        const uint64_t ea = host_ea(w[SJ_FB] + y * 1024, 1024);
        vu *const o = out[turn];
        const int off = (int)(ea & 15);
        if (!off) for (int q = 0; q < 64; ++q) o[63 - q] = spu_shuffle(acc[q], acc[q], backwards);
        else {                             /* a picture that does not start on a line of 16 bytes: every word moved along */
            uint32_t *const to = (uint32_t *)o + (off >> 2);
            const uint32_t *const from = (const uint32_t *)acc;
            for (int x = 0; x < 256; ++x) to[255 - x] = from[x];
        }
        dma_put_end();                     /* the row before this one, from the other buffer */
        if (!off) dma_put_start(o, ea, 1024);
        else dma_put((uint8_t *)o + off, ea, 1024);
    }
    dma_put_end();
}
