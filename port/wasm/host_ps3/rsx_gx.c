/* port/wasm/host_ps3/rsx_gx.c -- the game's 3D picture, drawn by the console's graphics chip.
 *
 * The module hands over its triangle list (port_host.h, gpu_draw; wasm/host/gpu_host.cpp). The
 * rules are those of ntr/gx.cpp gx_render, the arrangement is that of hal/gpu_raster.cpp: an
 * opaque pass, then the translucent and shadow polygons in the order the game sent them. The
 * picture is drawn into the chip's own memory, copied to main memory, and from there its
 * covered pixels go into the module's framebuffer, over which the game then puts its 2D.
 *
 * ALPHA of the target says where the 3D drew anything (0: nowhere). THE STENCIL, 8 bits:
 *   bit 7      the shadow mask
 *   bits 0-6   0x40 | polygon ID where a translucent polygon drew last, which then may not draw
 *              there again; the bare ID of the opaque polygon otherwise (only kept up in a
 *              picture with shadows, which must not fall on the polygon that casts them)
 * D3D has the opaque ID in a target of its own and so still knows it under a translucent
 * pixel. Here a shadow can fall on its own caster where something translucent is in between.
 *
 * DEPTH: a W picture stores 1 / (256 w), nearer is larger, in the 24-bit float format, which
 * keeps far things apart; a Z picture stores z in fixed point. */
#include <altivec.h>
#include <malloc.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <ppu-asm.h>
#include <ppu-lv2.h>
#include <rsx/rsx.h>
#include <sys/systime.h>

#include "host.h"
#include "ps3.h"
#include "testaid.h"
#include "rsx_shaders.h"   /* build.py: gx.vcg and gx.fcg */
#include "spu/job.h"

#define MAX_W 1376
#define MAX_H 768
#define VERTS 49152                /* 16,384 triangles */
#define QUAD (VERTS - 24)          /* the last vertices: the two triangles that cover the picture (compose), 8 for the present's
                                      and 8 for each held target's (QUAD + 8 * slot: gpu_compose), so no compose rewrites a quad the chip
                                      may still have to draw */
#define LABEL 200
#define WDEPTH GEO_WDEPTH
#define GEO_AT (VERTS / 2)         /* an SPU's vertices (gpu_geo): behind most pictures' own, which the chip may still be drawing */
#define TEX_MAX 2048               /* a power of two */

/* GxTriangle and GxVertex (gpu_host.cpp checks these) */
enum { VERTEX = 56, TRI = 204, T_TEX = 168, T_TW = 172, T_TH = 176, T_SCALE = 180, T_ID = 184, T_CULL = 188, T_ALPHA,
       T_WRAP, T_TL, T_MODE, T_POLYID, T_EQ, T_FOG, T_DTL };

typedef struct { float x, y, z, w, u, v; u8 r, g, b, a; u32 pad; } Vert;   /* 32 bytes */
typedef struct { u32 id, off, w, h; void *mem; int solid; } Tex;   /* solid: no texel is a hole */
typedef struct {
    u32 tris, count, fb, cover;
    s32 stride, w, h, clip[4], wdepth;
    u32 clear;
    s32 filter;
    u32 gen;
    s32 toon;
    u32 toon_rgb, toon_blend;
    s32 fog;
    u32 fog_wscale;
    s32 fog_shift;
    u32 fog_offset, fog_rgb[3], fog_tab, retired;
    s32 nretired;
    s32 keep;
    s32 geo;
} Frame;

enum { P_OPAQUE, P_TL, P_TLOP, P_SHADOW };
typedef struct {
    const rsxFragmentProgram *fp;
    u32 off;
    const rsxProgramConst *fogp, *fogc;
    u32 seen;                      /* the picture its constants were set for */
} Prog;

static gcmContextData *c;
static int g_state;                /* 0 not tried, 1 ready, -1 no */
/* The targets lie in tiles, so that a triangle's pixels are near each other in the chip's memory. Measured on the console at 1024x768,
   2026-12-24, with the programs without a discard (Tex.solid): the 3D 6.15 -> 4.24 ms in Bob-omb Battlefield, the longest 11.5 -> 9.8.
   A packed depth and depth culling gave 0.1 to 0.5 ms more and were left out: the shadows count on every pixel being looked at. */
#define TILE_PITCH 0x1800
#define TILE_SIZE ((TILE_PITCH * MAX_H + 0xffffu) & ~0xffffu)
static u32 g_col_at, g_zs_at, g_pitch = TILE_PITCH;
static Vert *g_vtx;
static u32 g_vtx_at;
static u32 *g_back;                /* the finished picture, in main memory */
static u32 g_back_at;
static u32 *g_tables, g_tables_at; /* 32 toon entries, FOG_LINE fog entries, 1 white texel */
#define FOG_LINE 4096
#define WHITE (32 + FOG_LINE)
static Prog g_solid[5][2];          /* P_OPAQUE for a texture without holes */
static Prog g_prog[4][5][2];       /* pass; no toon, toon, smooth toon, highlight, smooth highlight; fog */
static void *g_vp_code;
static Tex g_tex[TEX_MAX];
static u32 g_ntex, g_gen, g_tex_bytes;
static u32 g_label, g_frame, g_top; /* g_top: where the last picture's vertices end */
/* THE PICTURE KEPT ON THE CHIP (port_host.h, PortGpuCard). on: the 3D of the last picture lies in the target, nothing was copied back,
   and the target stays as it was drawn until the next picture: every present composes from it again, and a settle reads it. */
static struct { int on; s32 w, h; u32 clear; s32 hd; } g_keep;
/* HD (2026-12-24). A picture that stays on the chip is drawn `hd` times as fine as the module's own, across and down: the corners come
   in clip space, so only the target's size changes, and the processor does nothing more than before. The overlay keeps the module's
   size and is enlarged by the compose. What comes back to the processor (a settle, the test aid's pictures) is every hd-th pixel;
   a picture that does not stay on the chip is drawn at the module's size. SM64_HOST_HD=1 to 4: at most that much; 4 unless said. */
#define HD_MOST 4
static s32 hd_for(s32 w, s32 h)
{
    static s32 want;
    if (!want) {
        const char *e = getenv("SM64_HOST_HD");
        want = e ? atoi(e) : HD_MOST;
        if (want < 1) want = 1;
        if (want > HD_MOST) want = HD_MOST;
    }
    s32 k = want;
    while (k > 1 && (w * k > MAX_W || h * k > MAX_H)) --k;
    return k;
}
static int g_pending;              /* the last picture's label has not been waited for */
static u32 *g_ovl, g_ovl_at;       /* the overlay the module's 2D made, in the chip's memory */
static u32 g_cmp_at;               /* the finished picture (comp.fcg), the same size and pitch as the 3D target */
static Prog g_comp[3];             /* by comp.fcg's HOW */
static s32 g_w, g_h, g_stride;
static struct { u32 n, tris, draws, refused, uploads; u64 build, wait, copy, wait_max, compose; u32 kept, settled, composed_n, held[2], shown_held; } g_st;

/* THE CHIP'S OWN CLOCK (SM64_HOST_GPU_CLOCK=1). What the processor waits for the chip says little about how long the chip works, so
   the chip itself notes the time before and after each part of a picture. Read a while later, when it has surely been there.
   (Every report carries the time. PSL1GHT's rsxSetTimeStamp puts its argument one word too far and derails the chip.) */
#define CLK_RING 256
static struct { int on; u32 n; u8 kind[CLK_RING]; struct { u32 n, over; u64 sum, worst; } k[CLK_KINDS]; } g_clk = {.on = -1};
void rsx_clock_begin(int kind)
{
    if (g_clk.on < 0) g_clk.on = getenv("SM64_HOST_GPU_CLOCK") ? 1 : 0;
    if (!g_clk.on || !c) return;
    if (g_clk.n >= CLK_RING / 2) {
        const u32 i = (g_clk.n - CLK_RING / 2) % CLK_RING;
        const u64 a = gcmGetTimeStamp(2 * i), b = gcmGetTimeStamp(2 * i + 1), ns = b > a ? b - a : 0;
        const int k = g_clk.kind[i];
        ++g_clk.k[k].n;
        g_clk.k[k].sum += ns;
        g_clk.k[k].over += ns > 8000000;
        if (ns > g_clk.k[k].worst) g_clk.k[k].worst = ns;
    }
    g_clk.kind[g_clk.n % CLK_RING] = (u8)kind;
    ps3_room(64);
    rsxSetWaitForIdle(c);
    rsxSetReport(c, GCM_ZPASS_PIXEL_CNT, 2 * (g_clk.n % CLK_RING));
}
void rsx_clock_end(void)
{
    if (g_clk.on <= 0 || !c) return;
    ps3_room(64);
    rsxSetWaitForIdle(c);
    rsxSetReport(c, GCM_ZPASS_PIXEL_CNT, 2 * (g_clk.n++ % CLK_RING) + 1);
}
static void clock_say(void)
{
    static const char *const name[CLK_KINDS] = {"the 3D", "the compose", "to the screen"};
    if (g_clk.on <= 0) return;
    for (int k = 0; k < CLK_KINDS; ++k)
        if (g_clk.k[k].n)
            host_log("[rsx] the chip's clock, %s: %u times, %.2f ms on average, %.2f the longest, %u over 8 ms\n", name[k], (unsigned)g_clk.k[k].n,
                     (double)g_clk.k[k].sum / g_clk.k[k].n / 1e6, (double)g_clk.k[k].worst / 1e6, (unsigned)g_clk.k[k].over);
    memset(g_clk.k, 0, sizeof g_clk.k);
}

static inline float f32at(u32 a) { float v; memcpy(&v, mem_at(a, 4), 4); return v; }
static inline float bits(u32 u) { float v; memcpy(&v, &u, 4); return v; }

/* --------------------------------------------------------------------- start */
static int prog_load(Prog *p, const u8 *obj)
{
    void *code;
    u32 size;
    p->fp = (const rsxFragmentProgram *)obj;
    rsxFragmentProgramGetUCode(p->fp, &code, &size);
    void *mem = rsxMemalign(64, size);
    if (!mem) return 0;
    memcpy(mem, code, size);
    rsxAddressToOffset(mem, &p->off);
    p->fogp = rsxFragmentProgramGetConst(p->fp, "fogp");
    p->fogc = rsxFragmentProgramGetConst(p->fp, "fogc");
    return 1;
}

/* a target of the picture's size, in its own tile (0 to 4); bank: another one for what is drawn at the same time */
static void *target_new(u8 tile, u8 bank, u32 *at)
{
    void *m = rsxMemalign(0x10000, TILE_SIZE);
    if (!m) return NULL;
    rsxAddressToOffset(m, at);
    if (gcmSetTileInfo(tile, GCM_LOCATION_RSX, *at, TILE_SIZE, TILE_PITCH, GCM_COMPMODE_DISABLED, 0, bank) || gcmBindTile(tile))
        host_log("[rsx] tile %u refused: that target stays in rows\n", tile);
    return m;
}

static int start(void)
{
    const char *e = getenv("SM64_HOST_GPU");
    if (e && !atoi(e)) return 0;
    u32 size;
    c = ps3_rsx();
    if (!c) return 0;
    void *col = target_new(0, 0, &g_col_at), *zs = target_new(1, 2, &g_zs_at);
    g_tables = rsxMemalign(128, (WHITE + 1) * 4);
    u32 io = (VERTS * sizeof(Vert) + g_pitch * MAX_H + 0xfffff) & ~0xfffffu;
    u8 *mem = memalign(0x100000, io);
    u32 io_at;
    if (!col || !zs || !g_tables || !mem || gcmMapMainMemory(mem, io, &io_at)) return 0;
    rsxAddressToOffset(g_tables, &g_tables_at);
    g_vtx = (Vert *)mem;
    g_vtx_at = io_at;
    g_back = (u32 *)(mem + VERTS * sizeof(Vert));
    g_back_at = io_at + VERTS * sizeof(Vert);
    g_ovl = rsxMemalign(128, ((MAX_W * 4 + 63) & ~63u) * MAX_H);
    void *cmp = target_new(2, 1, &g_cmp_at);
    if (!g_ovl || !cmp) return 0;
    rsxAddressToOffset(g_ovl, &g_ovl_at);
    rsxVertexProgramGetUCode((const rsxVertexProgram *)gx_vpo, &g_vp_code, &size);
    if (!prog_load(&g_comp[0], gx_cfpo0) || !prog_load(&g_comp[1], gx_cfpo1) || !prog_load(&g_comp[2], gx_cfpo2)) return 0;
    for (int p = 0; p < 4; ++p)
        for (int t = 0; t < 5; ++t)
            for (int f = 0; f < 2; ++f)
                if (!prog_load(&g_prog[p][t][f], gx_fpo[p][t][f])) return 0;
    for (int t = 0; t < 5; ++t)
        for (int f = 0; f < 2; ++f)
            if (!prog_load(&g_solid[t][f], gx_fpo[4][t][f])) return 0;
    *(vu32 *)gcmGetLabelAddress(LABEL) = 0;
    host_log("[rsx] the graphics chip draws the 3D picture\n");
    return 1;
}

/* ------------------------------------------------------------------- textures */
static Tex *tex_slot(u32 id)
{
    u32 i = id * 2654435761u >> 21;
    while (g_tex[i].id && g_tex[i].id != id) i = (i + 1) & (TEX_MAX - 1);
    return &g_tex[i];
}

static void tex_free(Tex *t)
{
    rsxFree(t->mem);
    g_tex_bytes -= t->w * t->h * 4;
    --g_ntex;
    memset(t, 0, sizeof *t);
}

static void tex_forget(u32 id)
{
    Tex *t = tex_slot(id);
    if (!t->id) return;
    tex_free(t);
    /* whoever was pushed past this place by it moves up */
    for (u32 i = (u32)(t - g_tex + 1) & (TEX_MAX - 1); g_tex[i].id; i = (i + 1) & (TEX_MAX - 1)) {
        Tex m = g_tex[i];
        memset(&g_tex[i], 0, sizeof m);
        *tex_slot(m.id) = m;
    }
}

static void tex_forget_all(void)
{
    for (u32 i = 0; i < TEX_MAX; ++i)
        if (g_tex[i].id) tex_free(&g_tex[i]);
}

static inline int pow2(u32 n) { return (n & (n - 1)) == 0; }

/* The chip is fastest with texels in Z order: the low bits of x and y alternate, x first, and
   what the longer side has more goes on top. */
static Tex *tex_get(u32 id, u32 at, u32 w, u32 h)
{
    Tex *t = tex_slot(id);
    if (t->id) return t;
    if (g_ntex > TEX_MAX * 3 / 4 || w > 4096 || h > 4096 || !mem_ok(at, 4ull * w * h)) return NULL;
    u32 *mem = rsxMemalign(128, w * h * 4);
    if (!mem) return NULL;
    const u32 *s = (const u32 *)(const void *)mem_at(at, 4);
    if (pow2(w) && pow2(h)) {
        u32 *tmp = malloc(w * h * 4);
        if (!tmp) { rsxFree(mem); return NULL; }
        u32 mx = 0, my = 0, bit = 1;
        for (u32 k = 1; k < w || k < h; k <<= 1) {
            if (k < w) { mx |= bit; bit <<= 1; }
            if (k < h) { my |= bit; bit <<= 1; }
        }
        for (u32 y = 0, zy = 0; y < h; ++y, zy = (zy - my) & my)
            for (u32 x = 0, zx = 0; x < w; ++x, zx = (zx - mx) & mx) tmp[zx | zy] = *s--;
        memcpy(mem, tmp, w * h * 4);
        free(tmp);
    } else {
        for (u32 i = 0; i < w * h; ++i) mem[i] = *s--;
    }
    t->solid = 1;
    s = (const u32 *)(const void *)mem_at(at, 4);
    for (u32 i = 0; i < w * h && t->solid; ++i) t->solid = *s-- >> 24 != 0;
    t->id = id;
    t->w = w;
    t->h = h;
    t->mem = mem;
    rsxAddressToOffset(mem, &t->off);
    ++g_ntex;
    g_tex_bytes += w * h * 4;
    ++g_st.uploads;
    return t;
}

static void tex_bind_p(u8 unit, u32 off, u32 w, u32 h, int swizzled, u8 ws, u8 wt, u8 filter, u32 pitch)
{
    gcmTexture t;
    memset(&t, 0, sizeof t);
    t.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | (swizzled ? 0 : GCM_TEXTURE_FORMAT_LIN);
    t.mipmap = 1;
    t.dimension = GCM_TEXTURE_DIMS_2D;
    t.cubemap = GCM_FALSE;
    t.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
              (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
              (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
              (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
              (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
              (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
              (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
              (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT);
    t.width = (u16)w;
    t.height = (u16)h;
    t.depth = 1;
    t.location = GCM_LOCATION_RSX;
    t.pitch = swizzled ? 0 : pitch;
    t.offset = off;
    rsxLoadTexture(c, unit, &t);
    rsxTextureControl(c, unit, GCM_TRUE, 0, 0, GCM_TEXTURE_MAX_ANISO_1);
    rsxTextureFilter(c, unit, 0, filter, filter, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
    rsxTextureWrapMode(c, unit, ws, wt, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
}

static void tex_bind(u8 unit, u32 off, u32 w, u32 h, int swizzled, u8 ws, u8 wt, u8 filter)
{
    tex_bind_p(unit, off, w, h, swizzled, ws, wt, filter, w * 4);
}

/* -------------------------------------------------------------------- picture */
/* How much fog there is, 0..128, by depth: ntr/gx.cpp's fog_density on the whole depth range, 1024 of its steps to a texel (one step at
   the largest shift, the middle one of them at the others), so that a pixel only looks it up. Made again when the game changes its fog. */
static void fog_line(const Frame *f)
{
    static struct { u32 shift, offset, tab[34]; } was;
    u32 tab[34];
    for (u32 i = 0; i < 34; ++i) tab[i] = ld32(f->fog_tab + 4 * i);
    if (g_tables[32] >> 24 && was.shift == f->fog_shift && was.offset == f->fog_offset && !memcmp(was.tab, tab, sizeof tab)) return;
    was.shift = f->fog_shift;
    was.offset = f->fog_offset;
    memcpy(was.tab, tab, sizeof tab);
    const u32 step = 1u << (f->fog_shift < 10 ? f->fog_shift : 10);
    const u64 last = f->fog_offset > 0xFFFFFFu ? 0 : (u64)((0xFFFFFFu - f->fog_offset) >> 2) << f->fog_shift;
    for (u32 i = 0; i < FOG_LINE; ++i) {
        u64 z = i < FOG_LINE - 1 ? 1024 * i + (1024 - step) / 2 : 32 << 17;     /* the last one: all that lies beyond, too */
        if (z > last) z = last;
        const u32 id = z >> 17 < 32 ? (u32)(z >> 17) : 32, part = id < 32 ? (u32)z & 0x1FFFF : 0;
        const u32 d = (u32)(((u64)tab[id] * (0x20000 - part) + (u64)tab[id + 1] * part) >> 17);
        g_tables[32 + i] = 0xFF000000u | (d >= 127 ? 128 : d) << 16;
    }
}

static void tables_set(const Frame *f)
{
    /* the last picture is finished: nothing reads them now */
    g_tables[WHITE] = 0xFFFFFFFFu;
    if (f->toon)
        for (u32 i = 0; i < 32; ++i) {
            u32 k = f->toon_rgb + 12 * i;
            u32 on = f->toon_blend && f32at(f->toon_blend + 4 * i) > 0.5f;
            g_tables[i] = (on ? 0xFF000000u : 0) | (u32)(f32at(k) + 0.5f) << 16 | (u32)(f32at(k + 4) + 0.5f) << 8 |
                          (u32)(f32at(k + 8) + 0.5f);
        }
    if (f->fog) fog_line(f);
}

/* rsxSetFragmentProgramParameter, which hands the halves of each number over swapped, as the chip wants them, but as a float: 64 or 165
   are then too small for one and the processor made them 0. Until 2026-12-24 no picture of the chip's had any fog for that. */
static void prog_const(const Prog *p, const rsxProgramConst *k, const float v[4])
{
    const rsxConstOffsetTable *at = rsxFragmentProgramGetConstOffsetTable(p->fp, k->index);
    u32 w[4];
    memcpy(w, v, sizeof w);
    for (int i = 0; i < 4; ++i) w[i] = w[i] << 16 | w[i] >> 16;
    for (u32 i = 0; i < at->num; ++i) rsxInlineTransfer(c, p->off + at->offset[i], w, 4, GCM_LOCATION_RSX);
}

static void prog_use(const Frame *f, Prog *p)
{
    if (p->fogp && p->seen != g_frame) {
        const float s = (float)(1u << f->fog_shift) / 16777216.0f, w = bits(f->fog_wscale);
        float a[4] = {w > 0 ? w * s : 0, w > 0 ? 0 : 33554430.0f * s, (float)f->fog_offset * -s, 0};
        float b[4] = {bits(f->fog_rgb[0]), bits(f->fog_rgb[1]), bits(f->fog_rgb[2]), 0};
        prog_const(p, p->fogp, a);
        prog_const(p, p->fogc, b);
        p->seen = g_frame;
    }
    rsxLoadFragmentProgramLocation(c, p->fp, p->off, GCM_LOCATION_RSX);
}

static void surface_set(u32 col_at, s32 w, s32 h, int wdepth)
{
    gcmSurface s;
    memset(&s, 0, sizeof s);
    s.colorFormat = GCM_SURFACE_A8R8G8B8;
    s.colorTarget = GCM_SURFACE_TARGET_0;
    for (int i = 0; i < 4; ++i) {
        s.colorLocation[i] = GCM_LOCATION_RSX;
        s.colorPitch[i] = i ? 64 : g_pitch;
    }
    s.colorOffset[0] = col_at;
    s.depthFormat = GCM_SURFACE_ZETA_Z24S8;
    s.depthLocation = GCM_LOCATION_RSX;
    s.depthOffset = g_zs_at;
    s.depthPitch = g_pitch;
    s.type = GCM_SURFACE_TYPE_LINEAR;
    s.antiAlias = GCM_SURFACE_CENTER_1;
    s.width = (u16)w;
    s.height = (u16)h;
    rsxSetSurface(c, &s);
    rsxSetDepthFormat(c, wdepth ? GCM_DEPTH_FORMAT_FLOAT : GCM_DEPTH_FORMAT_FIXED);

    float fw = (float)w, fh = (float)h;
    float scale[4] = {fw * 0.5f, fh * -0.5f, 1, 0}, offset[4] = {fw * 0.5f, fh * 0.5f, 0, 0};
    rsxSetViewport(c, 0, 0, (u16)w, (u16)h, 0, 1, scale, offset);
    for (u8 i = 0; i < 8; ++i) rsxSetViewportClip(c, i, (u16)w, (u16)h);
    rsxSetScissor(c, 0, 0, (u16)w, (u16)h);
    rsxSetZMinMaxControl(c, GCM_FALSE, GCM_TRUE, GCM_FALSE);
    rsxSetUserClipPlaneControl(c, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
                               GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE);
    rsxSetShadeModel(c, GCM_SHADE_MODEL_SMOOTH);
    rsxSetCullFaceEnable(c, GCM_FALSE);
    rsxSetAlphaTestEnable(c, GCM_FALSE);
    rsxSetLogicOpEnable(c, GCM_FALSE);
    rsxSetColorMaskMrt(c, 0);
    rsxSetBlendFunc(c, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA, GCM_ONE, GCM_ONE);
    rsxSetBlendEquation(c, GCM_FUNC_ADD, GCM_FUNC_ADD);

}

static void target_set(const Frame *f, s32 hd)
{
    surface_set(g_col_at, f->w * hd, f->h * hd, f->wdepth);
    rsxSetColorMask(c, GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | GCM_COLOR_MASK_A);
    rsxSetDepthWriteEnable(c, GCM_TRUE);
    rsxSetStencilMask(c, 0xFF);
    rsxSetClearColor(c, f->clear & 0xFFFFFF);
    rsxSetClearDepthStencil(c, f->wdepth ? 0 : 0xFFFFFF00u);
    rsxClearSurface(c, GCM_CLEAR_M);
    rsxSetScissor(c, (u16)(f->clip[0] * hd), (u16)(f->clip[1] * hd), (u16)((f->clip[2] - f->clip[0]) * hd), (u16)((f->clip[3] - f->clip[1]) * hd));
    rsxSetDepthTestEnable(c, GCM_TRUE);

    rsxInvalidateVertexCache(c);
    rsxInvalidateTextureCache(c, GCM_INVALIDATE_TEXTURE);
    rsxLoadVertexProgram(c, (const rsxVertexProgram *)gx_vpo, g_vp_code);
    rsxBindVertexArrayAttrib(c, GCM_VERTEX_ATTRIB_POS, 0, g_vtx_at, sizeof(Vert), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_CELL);
    rsxBindVertexArrayAttrib(c, GCM_VERTEX_ATTRIB_TEX0, 0, g_vtx_at + 16, sizeof(Vert), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_CELL);
    rsxBindVertexArrayAttrib(c, GCM_VERTEX_ATTRIB_COLOR0, 0, g_vtx_at + 24, sizeof(Vert), 4, GCM_VERTEX_DATA_TYPE_U8, GCM_LOCATION_CELL);
    tex_bind(1, g_tables_at, 32, 1, 0, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_NEAREST);
    tex_bind(2, g_tables_at + 128, FOG_LINE, 1, 0, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_NEAREST);
}

static void stencil(u32 func, u32 ref, u32 read, u32 write, u32 fail, u32 zfail, u32 pass)
{
    rsxSetStencilTestEnable(c, GCM_TRUE);
    rsxSetStencilFunc(c, func, ref, read);
    rsxSetStencilOp(c, fail, zfail, pass);
    rsxSetStencilMask(c, write);
}

/* the tolerance of the "equal" depth test: hal/gpu_raster.cpp, eq_w_step */
static float w_step(u32 t)
{
    float m = 0;
    for (u32 k = 0; k < 3; ++k) {
        float w = fabsf(f32at(t + VERTEX * k + 12));
        if (w > m) m = w;
    }
    float raw = m * 4096.0f;
    u32 r = raw >= 4294967040.0f ? 0xFFFFFFFFu : (u32)raw, size = 0;
    while (size < 32 && r >> size) size += 4;
    return (float)(1u << (size > 16 ? size - 16 : 0)) * (1.0f / 4096.0f);
}

typedef struct { u8 kind, prog, fog, eq, dw, pid, wrap; u32 tex, first, count; const Tex *t; } Draw;
enum { K_OPAQUE, K_TL, K_TLOP, K_MASK, K_SHADOW, K_CLEAR };   /* K_TL: no pixel can be opaque; K_TLOP: some can */

static void tri_put(const Frame *f, u32 t, Vert *o, const Tex *x, int eq, int mask, float iw, float ih)
{
    float tu = 0, tv = 0, q = eq && f->wdepth ? 255.0f * w_step(t) : 0;
    u8 pa = ld8(t + T_ALPHA);
    if (pa == 0 || pa > 31) pa = 31;
    if (x) {
        u8 s = ld8(t + T_SCALE);
        tu = (float)(s ? s : 1) / (float)x->w;
        tv = (float)(s ? s : 1) / (float)x->h;
    }
    for (u32 k = 0; k < 3; ++k, ++o, t += VERTEX) {
        /* the record lies backwards: word i is p[-i] */
        const float *p = (const float *)(const void *)mem_at(t, 4);
        float w = p[-3];
        u32 col = ((const u32 *)p)[-6];
        o->x = (p[0] * iw - 1.0f) * w;
        o->y = (1.0f - p[-1] * ih) * w;
        o->z = f->wdepth ? (eq ? WDEPTH * (1.0f + q / w) : WDEPTH) : (p[-2] * 0.5f - (eq ? 512.0f / 16777216.0f : 0)) * w;
        o->w = w;
        o->u = p[-4] * tu;
        o->v = p[-5] * tv;
        o->r = (u8)(col >> 16);
        o->g = (u8)(col >> 8);
        o->b = (u8)col;
        o->a = pa;
    }
    (void)mask;
}

static u8 wrap_of(int rep, int flip) { return rep ? flip ? GCM_TEXTURE_MIRRORED_REPEAT : GCM_TEXTURE_REPEAT : GCM_TEXTURE_CLAMP_TO_EDGE; }

static void tex_of(const Draw *d)
{
    if (d->t)
        tex_bind(0, d->t->off, d->t->w, d->t->h, pow2(d->t->w) && pow2(d->t->h), wrap_of(d->wrap & 1, d->wrap & 4),
                 wrap_of(d->wrap & 2, d->wrap & 8), GCM_TEXTURE_NEAREST);
    else
        tex_bind(0, g_tables_at + WHITE * 4, 1, 1, 0, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_NEAREST);
}

#define ALL_COLOURS (GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | GCM_COLOR_MASK_A)

static void draw_run(const Frame *f, const Draw *d, int shadows)
{
    u32 nearer = f->wdepth ? d->eq ? GCM_GEQUAL : GCM_GREATER : d->eq ? GCM_LEQUAL : GCM_LESS;
    Prog *p = (d->t && d->t->solid ? g_solid : g_prog[P_OPAQUE])[d->prog] + d->fog;
    rsxSetDepthFunc(c, nearer);
    switch (d->kind) {
    case K_OPAQUE:
        tex_of(d);
        prog_use(f, p);
        if (shadows) stencil(GCM_ALWAYS, d->pid, 0xFF, 0x7F, GCM_KEEP, GCM_KEEP, GCM_REPLACE);
        rsxDrawVertexArray(c, GCM_TYPE_TRIANGLES, d->first, d->count);
        break;
    case K_TL:
    case K_TLOP:
        tex_of(d);
        prog_use(f, g_prog[P_TL][d->prog] + d->fog);
        rsxSetBlendEnable(c, GCM_TRUE);
        rsxSetDepthWriteEnable(c, d->dw);
        stencil(GCM_NOTEQUAL, 0x40 | d->pid, 0x7F, 0x7F, GCM_KEEP, GCM_KEEP, GCM_REPLACE);
        rsxDrawVertexArray(c, GCM_TYPE_TRIANGLES, d->first, d->count);
        if (d->kind == K_TLOP) {
            prog_use(f, g_prog[P_TLOP][d->prog] + d->fog);
            rsxSetBlendEnable(c, GCM_FALSE);
            rsxSetDepthWriteEnable(c, GCM_TRUE);
            stencil(GCM_ALWAYS, d->pid, 0xFF, 0x7F, GCM_KEEP, GCM_KEEP, GCM_REPLACE);
            rsxDrawVertexArray(c, GCM_TYPE_TRIANGLES, d->first, d->count);
        }
        break;
    case K_MASK:
        tex_of(d);
        prog_use(f, p);
        rsxSetColorMask(c, 0);
        rsxSetDepthWriteEnable(c, GCM_FALSE);
        stencil(GCM_ALWAYS, 0x80, 0xFF, 0x80, GCM_KEEP, GCM_REPLACE, GCM_KEEP);
        rsxDrawVertexArray(c, GCM_TYPE_TRIANGLES, d->first, d->count);
        rsxSetColorMask(c, ALL_COLOURS);
        break;
    case K_SHADOW:
        /* first take the mask off the caster itself, then draw where it is left and take it off there */
        tex_of(d);
        rsxSetDepthWriteEnable(c, GCM_FALSE);
        rsxSetColorMask(c, 0);
        rsxSetDepthFunc(c, GCM_ALWAYS);
        prog_use(f, p);
        stencil(GCM_EQUAL, d->pid, 0x7F, 0x80, GCM_KEEP, GCM_ZERO, GCM_ZERO);
        rsxDrawVertexArray(c, GCM_TYPE_TRIANGLES, d->first, d->count);
        rsxSetColorMask(c, ALL_COLOURS);
        rsxSetDepthFunc(c, nearer);
        prog_use(f, g_prog[P_SHADOW][0]);
        rsxSetBlendEnable(c, GCM_TRUE);
        stencil(GCM_EQUAL, 0x80, 0x80, 0x80, GCM_KEEP, GCM_ZERO, GCM_ZERO);
        rsxDrawVertexArray(c, GCM_TYPE_TRIANGLES, d->first, d->count);
        break;
    case K_CLEAR:   /* the mask, everywhere */
        tex_of(d);
        prog_use(f, p);
        rsxSetColorMask(c, 0);
        rsxSetDepthWriteEnable(c, GCM_FALSE);
        rsxSetDepthFunc(c, GCM_ALWAYS);
        stencil(GCM_ALWAYS, 0, 0xFF, 0x80, GCM_ZERO, GCM_ZERO, GCM_ZERO);
        rsxDrawVertexArray(c, GCM_TYPE_TRIANGLES, d->first, d->count);
        rsxSetColorMask(c, ALL_COLOURS);
        break;
    }
    ++g_st.draws;
}

static Draw *g_draw;
static u32 g_ndraw, g_cdraw;

static Draw *draw_new(void)
{
    if (g_ndraw == g_cdraw) {
        u32 n = g_cdraw ? g_cdraw * 2 : 1024;
        Draw *d = realloc(g_draw, n * sizeof *d);
        if (!d) return NULL;
        g_draw = d;
        g_cdraw = n;
    }
    memset(&g_draw[g_ndraw], 0, sizeof *g_draw);
    return &g_draw[g_ndraw++];
}

/* The draw that triangles with this state belong to, from vertex n on: d, the last one, if it is drawn alike and ends there,
   or a new one. plain: no shadow and nothing translucent has been met, so nobody asks for an opaque one's ID. */
static inline Draw *draw_for(const Frame *f, Draw *d, u32 n, int pass, int mode, int pid, int alpha, int eq, int fog, int dw, int wrap,
                             const Tex *x, int plain)
{
    const int mask = mode == 3 && !pid;
    u8 kind = !pass ? K_OPAQUE : mode == 3 ? mask ? K_MASK : K_SHADOW : alpha == 0 || alpha >= 31 ? K_TLOP : K_TL;
    u8 toon = mode == 2 && f->toon ? f->toon == 1 ? 1 : 3 : 0;
    if (toon && f->toon_blend && f32at(f->toon_blend + 31 * 4) > 0.5f) ++toon;
    fog = f->fog && kind <= K_TLOP && fog;
    eq = mode != 3 && eq;
    dw = kind <= K_TLOP && dw;
    if (!x) wrap = 0;
    if (kind == K_OPAQUE && plain) pid = 0;
    if (d && d->kind == kind && d->prog == toon && d->fog == fog && d->eq == eq && d->dw == dw && d->pid == pid && d->wrap == wrap && d->t == x &&
        d->first + d->count == n)
        return d;
    if (!(d = draw_new())) return NULL;
    d->kind = kind; d->prog = toon; d->fog = (u8)fog; d->eq = (u8)eq; d->dw = (u8)dw; d->pid = (u8)pid; d->wrap = (u8)wrap;
    d->t = x;
    d->first = n;
    return d;
}

/* the mask taken off the whole picture: a triangle that covers it, at vertex n */
static int draw_clear(u32 n)
{
    static const float big[3][2] = {{-1, 1}, {3, 1}, {-1, -3}};
    Draw *d = draw_new();
    if (!d) return 0;
    for (int k = 0; k < 3; ++k) {
        Vert v = {big[k][0], big[k][1], 0.5f, 1, 0, 0, 0, 0, 0, 31, 0};
        g_vtx[n + k] = v;
    }
    d->kind = K_CLEAR;
    d->first = n;
    d->count = 3;
    return 1;
}

/* The list as vertices and runs of triangles that are drawn alike; 0 if it can't be drawn here. */
static int list_make(const Frame *f, int *shadows)
{
    u32 n = 0;
    int was_mask = 0, groups = 0, later = 0;
    const float iw = 2.0f / (float)f->w, ih = 2.0f / (float)f->h;
    g_ndraw = 0;
    for (int pass = 0; pass < 2; ++pass) {
        Draw *d = NULL;
        if (pass && !later) break;
        for (u32 i = 0, t = f->tris; i < f->count; ++i, t += TRI) {
            /* the list comes from memory, and nothing is fetched ahead unless asked (backwards: the module's memory is) */
            const u8 *ahead = (const u8 *)mem_at(t, 4) - 3 * TRI;
            __asm__ volatile("dcbt 0,%0" : : "r"(ahead));
            __asm__ volatile("dcbt 0,%0" : : "r"(ahead - 128));
            if (!pass) __asm__ volatile("dcbtst 0,%0" : : "r"(&g_vtx[n] + 9));
            int tl = ld8(t + T_TL) != 0;
            int mode = ld8(t + T_MODE), pid = ld8(t + T_POLYID) & 63;
            if (tl != pass) {
                later |= tl;
                if (tl && mode == 3) *shadows = 1;
                continue;
            }
            if (!pass && mode == 3) continue;
            int mask = mode == 3 && !pid;
            if (pass) {
                if (mask && !was_mask && groups++) {
                    if (n + 3 > QUAD || !draw_clear(n)) return 0;
                    n += 3;
                    d = NULL;
                }
                was_mask = mask;
            }
            const float *a = (const float *)(const void *)mem_at(t, 4), *b = a - VERTEX / 4, *e = b - VERTEX / 4;
            float area = (b[0] - a[0]) * (e[-1] - a[-1]) - (b[-1] - a[-1]) * (e[0] - a[0]);
            int cull = ld8(t + T_CULL);
            if (fabsf(area) < 1e-6f || !(cull & (area > 0 ? 1 : 2))) continue;
            u32 tex = mask ? 0 : ld32(t + T_TEX), id = 0;
            const Tex *x = NULL;
            if (tex) {
                u32 w = ld32(t + T_TW), h = ld32(t + T_TH);
                if ((s32)w > 0 && (s32)h > 0) {
                    id = ld32(t + T_ID);
                    x = id ? tex_get(id, tex, w, h) : NULL;
                    if (!x) return 0;
                }
            }
            const int eq = mode != 3 && ld8(t + T_EQ);
            d = draw_for(f, d, n, pass, mode, pid, ld8(t + T_ALPHA), eq, ld8(t + T_FOG), ld8(t + T_DTL), ld8(t + T_WRAP), x, !*shadows && !later);
            if (!d || n + 3 > QUAD) return 0;
            tri_put(f, t, &g_vtx[n], x, eq, mask, iw, ih);
            n += 3;
            d->count += 3;
        }
    }
    g_st.tris += n / 3;
    g_top = n;
    return 1;
}

/* ---- the vertices an SPU made (port_host.h, PortGpuGeo; spu/geo.c) */
typedef struct { u32 first, attr, bind, seen; } Run;
static Run g_run[GEO_RUNS + 2] __attribute__((aligned(128)));
static GeoJob g_geo __attribute__((aligned(128)));
static struct { u32 n, refused[GEO_ROOM + 1], tris, far, none; float px, w, uv, z; int col; } g_gst;

/* list_make for them: whole runs of triangles, in the order they were sent, so the same draws in the same order */
static int geo_make(const Frame *f, int *shadows)
{
    const u32 n = g_run[0].first;
    int was_mask = 0, groups = 0, later = 0;
    g_ndraw = 0;
    for (int pass = 0; pass < 2; ++pass) {
        Draw *d = NULL;
        if (pass && !later) break;
        for (const Run *r = g_run + 1; r <= g_run + n; ++r) {
            if (r[1].seen == r->seen) continue;                /* all behind the camera: the list has none of them */
            const u32 a = r->attr, b = r->bind == ~0u ? 0 : g_geo.binds + 28 * r->bind, count = r[1].first - r->first;   /* b: IpBind */
            const u32 tex = b ? ld32(b) : 0, fmt = b ? ld32(b + 20) >> 26 & 7 : 0;
            const int mode = a >> 4 & 3, pid = a >> 24 & 63, alpha = a >> 16 & 31, mask = mode == 3 && !pid;
            const int tl = (alpha >= 1 && alpha <= 30) || (tex && (fmt == 1 || fmt == 6)) || mode == 3;   /* gx.cpp, fill_tri_state */
            if (tl != pass) {
                later |= tl;
                if (tl && mode == 3) *shadows = 1;
                continue;
            }
            if (mask && !was_mask && groups++ && !draw_clear(QUAD - 3)) return 0;
            was_mask = mask;
            if (!count) continue;
            const Tex *x = NULL;
            if (tex && !mask && (s32)ld32(b + 4) > 0 && (s32)ld32(b + 8) > 0) {
                const u32 id = ld32(b + 16);
                if (!id || !(x = tex_get(id, tex, ld32(b + 4), ld32(b + 8)))) return 0;
            }
            d = draw_for(f, d, GEO_AT + r->first, pass, mode, pid, alpha, a >> 14 & 1, a >> 15 & 1, a >> 11 & 1, b ? ld8(b + 12) : 0, x,
                         !*shadows && !later);
            if (!d) return 0;
            d->count += count;
        }
    }
    g_st.tris += g_run[0].attr / 3;
    g_top = GEO_AT + g_run[0].attr;
    return 1;
}

/* SM64DS_GEO=2: both ways have made the picture. The same triangles, drawn alike, in the same order? One that only one of them
   drops for having no area is passed over. */
typedef struct { const Draw *d, *end; u32 i; } Walk;
static const Vert *walk(Walk *w)                /* the next triangle */
{
    while (w->d < w->end && w->i >= w->d->count) ++w->d, w->i = 0;
    return w->d < w->end ? g_vtx + w->d->first + w->i : NULL;
}
static float walk_area(const Vert *v, float sx, float sy)      /* twice its pixels, as seen from the eye (walk_same) */
{
    double c[3][3];
    for (int k = 0; k < 3; ++k) {
        const double big = fmaxf(fabsf(v[k].w), fmaxf(fabsf(v[k].x), fabsf(v[k].y)));
        c[k][0] = v[k].x / big; c[k][1] = v[k].y / big; c[k][2] = v[k].w / big;
    }
    return (float)fabs(c[0][0] * (c[1][1] * c[2][2] - c[1][2] * c[2][1]) - c[0][1] * (c[1][0] * c[2][2] - c[1][2] * c[2][0]) +
                       c[0][2] * (c[1][0] * c[2][1] - c[1][1] * c[2][0])) * sx * sy;
}
/* are two triangles as good as the same? With note, the worst difference of those that are */
static int walk_same(const Walk *a, const Vert *v, const Walk *b, const Vert *u, float sx, int note)
{
    if (!v || !u) return !v && !u;
    const Draw *d = a->d, *e = b->d;
    if (d->kind != e->kind || d->prog != e->prog || d->fog != e->fog || d->eq != e->eq || d->dw != e->dw || d->pid != e->pid || d->wrap != e->wrap || d->t != e->t) return 0;
    float px = 0, w = 0, uv = 0, z = 0;
    int col = 0;
    for (int k = 0; k < 3; ++k) {
        const Vert *p = v + k, *q = u + k;
        /* how far the corner has turned as seen from the eye, in pixels: on the screen that is its shift there, and one close to
           the eye's own plane, whose place on the screen is thousands of pixels away, counts for what its edges move */
        const float big = fmaxf(fabsf(p->w), fmaxf(fabsf(p->x), fabsf(p->y)));
        px = fmaxf(px, fmaxf(fabsf(p->w - q->w), fmaxf(fabsf(p->x - q->x), fabsf(p->y - q->y))) / big * sx);
        w = fmaxf(w, fabsf(p->w - q->w) / big);
        z = fmaxf(z, fabsf(p->z - q->z) / fmaxf(fabsf(p->z), 1e-6f));
        if (d->t) uv = fmaxf(uv, fmaxf(fabsf(p->u - q->u) * (float)d->t->w, fabsf(p->v - q->v) * (float)d->t->h));
        for (int c = 0; c < 4; ++c) { const int x = abs((&p->r)[c] - (&q->r)[c]); if (x > col) col = x; }
    }
    if (px > 0.25f || uv > 0.25f || z > 0.001f || col > 4) return 0;
    if (note) {
        g_gst.px = fmaxf(g_gst.px, px); g_gst.w = fmaxf(g_gst.w, w); g_gst.uv = fmaxf(g_gst.uv, uv); g_gst.z = fmaxf(g_gst.z, z);
        if (col > g_gst.col) g_gst.col = col;
    }
    return 1;
}
static const Vert *walk_on(Walk *w, int n) { const Vert *v = walk(w); while (n-- > 0 && v) { w->i += 3; v = walk(w); } return v; }
static void walk_log(const char *who, const Walk *w, const Vert *p, float sx, float sy)
{
    static int said;
    if (!p || said++ > 60) return;
    host_log("[geo] picture %u, %s: kind %d id %d texture %u eq %d, %.3g pixels:", (unsigned)g_gst.n, who, w->d->kind, w->d->pid,
             (unsigned)(w->d->t ? w->d->t->id : 0), w->d->eq, (double)walk_area(p, sx, sy) / 2);
    for (int c = 0; c < 3; ++c)
        host_log(" (%.6g %.6g %.6g %.6g | %.4g %.4g | %d %d %d %d)", (double)p[c].x, (double)p[c].y, (double)p[c].z, (double)p[c].w, (double)p[c].u, (double)p[c].v,
                 p[c].r, p[c].g, p[c].b, p[c].a);
    host_log("\n");
}
static void geo_compare(const Frame *f)
{
    static Draw *old;
    const float sx = (float)f->w / 2, sy = (float)f->h / 2;
    int sh = 0, sh2 = 0;
    if (!list_make(f, &sh)) return;
    const u32 n = g_ndraw;
    free(old);
    old = malloc(n * sizeof *old + 1);
    if (!old) return;
    memcpy(old, g_draw, n * sizeof *old);
    if (!geo_make(f, &sh2)) return;
    if (sh != sh2) host_log("[geo] picture %u: only one of the two has shadows\n", (unsigned)g_gst.n), ++g_gst.far;
    Walk a = {old, old + n, 0}, b = {g_draw, g_draw + g_ndraw, 0};
    for (;; ++g_gst.tris) {
        const Vert *v = walk(&a), *u = walk(&b);
        if (!v && !u) break;
        if (!walk_same(&a, v, &b, u, sx, 1)) {
            int i = 0, j = 0;              /* the nearest place where they agree again: i further in the list, j in the SPU's */
            for (int far = 1; far < 80 && !(i | j); ++far)
                for (int k = 0; k <= far; ++k) {
                    Walk x = a, y = b;
                    const Vert *p = walk_on(&x, k), *q = walk_on(&y, far - k);
                    if (walk_same(&x, p, &y, q, sx, 0)) { i = k; j = far - k; break; }
                }
            if (!(i | j)) {
                walk_log("from here on not the same, the list's", &a, v, sx, sy);
                walk_log("from here on not the same, the SPU's ", &b, u, sx, sy);
                ++g_gst.far;
                return;
            }
            for (int k = 0; k < i + j; ++k) {
                Walk *w = k < i ? &a : &b;
                const Vert *p = walk(w);
                if (!p) continue;
                if (walk_area(p, sx, sy) < 0.02f) ++g_gst.none;
                else ++g_gst.far, walk_log(k < i ? "only in the list" : "only from the SPU", w, p, sx, sy);
                w->i += 3;
            }
            v = walk(&a); u = walk(&b);
            if (!v || !u) break;
            walk_same(&a, v, &b, u, sx, 1);
        }
        a.i += 3;
        b.i += 3;
    }
}

/* until the chip has reached the label of the last picture it was given */
static void label_wait(void)
{
    vu32 *label = (vu32 *)gcmGetLabelAddress(LABEL);
    meter_wait_begin();
    for (u32 i = 0; *label != g_label; ++i) {
        if (i == 100000) ps3_chip_dead();
        if (i == 100000) host_fatal("the graphics chip has not finished a picture for seconds (%u, not %u)", (unsigned)*label, (unsigned)g_label);
        sysUsleep(30);
    }
    meter_wait_end();
    __sync_synchronize();
    g_pending = 0;
}

u32 w2c_port_gpu_ready(struct w2c_port *p)
{
    (void)p;
    if (!g_state && (g_state = start() ? 1 : -1) < 0) host_log("[rsx] the game draws its 3D picture itself\n");
    return g_state > 0;
}

static u32 refuse(const char *why)
{
    if (!g_st.refused++) host_log("[rsx] a picture is drawn by the game itself: %s\n", why);
    return 0;
}

u32 w2c_port_gpu_geo(struct w2c_port *p, u32 at)
{
    (void)p;
    GeoJob *j = &g_geo;
    if (g_state <= 0 || !ps3_spu_count() || !mem_ok(at, 4 * GEO_WORDS)) return 0;
    ps3_spu_finish_job(SPU_JOB_GEO);             /* one nobody asked for still reads the job */
    for (u32 i = 0; i < GEO_WORDS; ++i) ((u32 *)j)[i] = ld32(at + 4 * i);
    if (!mem_ok(j->ev, 12ull * j->nev + GEO_PAST) || !mem_ok(j->par, 4ull * j->npar + GEO_PAST) ||
        !mem_ok(j->binds, 28ull * j->nbinds + GEO_PAST) || !mem_ok(j->mtx, 4ull * j->nmtx + GEO_PAST)) return 0;
    if (g_pending && g_top > GEO_AT) label_wait();                 /* the chip still reads the vertices there */
    j->mem_end = (u64)(uintptr_t)g_inst.w2c_memory.data_end;
    j->vtx = (u64)(uintptr_t)(g_vtx + GEO_AT);
    j->room = (QUAD - 3 - GEO_AT) * sizeof(Vert);
    j->runs = (u64)(uintptr_t)g_run;
    ps3_spu_start_job(SPU_JOB_GEO, j, sizeof *j);
    return 1;
}

u32 w2c_port_gpu_draw(struct w2c_port *p, u32 at)
{
    (void)p;
    Frame f;
    u64 t0 = __gettime();
    if (g_state <= 0 || !mem_ok(at, sizeof f)) return 0;
    for (u32 i = 0; i < sizeof f / 4; ++i) ((u32 *)&f)[i] = ld32(at + 4 * i);
    g_keep.on = 0;   /* whatever was held is dropped by a new picture */
    if (f.w <= 0 || f.h <= 0 || f.w > MAX_W || f.h > MAX_H) return refuse("its size");
    if (f.filter) return refuse("texture filtering");
    if (!mem_ok(f.tris, (u64)f.count * TRI)) return refuse("its list");
    if (f.geo) {
        if (!ps3_spu_finish_job(SPU_JOB_GEO)) return refuse("no answer from the SPU that makes its vertices");
        const u32 why = g_run[0].bind;
        if (why) { ++g_gst.refused[why <= GEO_ROOM ? why : 0]; return 0; }
        ++g_gst.n;
    }
    /* a picture that stayed on the chip may still be drawing: its vertices, tables and textures are in use until its label */
    if (g_pending) label_wait();
    /* the module waited for the last picture, so the chip uses nothing of it any more */
    if (f.gen != g_gen) {
        tex_forget_all();
        g_gen = f.gen;
    }
    for (s32 i = 0; i < f.nretired; ++i) tex_forget(ld32(f.retired + 4 * (u32)i));
    int shadows = 0;
    int (*const make)(const Frame *, int *) = f.geo ? geo_make : list_make;
    if (f.geo == 2) geo_compare(&f);
    if (!make(&f, &shadows)) {
        /* too much at once: start over with no texture kept, once */
        tex_forget_all();
        shadows = 0;
        if (!make(&f, &shadows)) return refuse("too many triangles or textures");
    }
    if (!ps3_room(4096 + g_ndraw * 160)) return refuse("too many draws");
    ++g_frame;
    if (getenv("SM64_HOST_GPU_LOG") && (int)g_frame == atoi(getenv("SM64_HOST_GPU_LOG")))
        for (u32 i = 0; i < g_ndraw; ++i) {   /* which draws one picture is made of */
            const Draw *d = &g_draw[i];
            const Vert *v = &g_vtx[d->first];
            host_log("[rsx] draw %u: kind %u toon %u fog %u eq %u dw %u id %u wrap %u, %u corners, texture %u (%ux%u); first %.1f %.1f %.4f %.4f colour %u %u %u %u\n",
                     (unsigned)i, d->kind, d->prog, d->fog, d->eq, d->dw, d->pid, d->wrap, (unsigned)d->count, (unsigned)(d->t ? d->t->id : 0),
                     (unsigned)(d->t ? d->t->w : 0), (unsigned)(d->t ? d->t->h : 0), (double)v->x, (double)v->y, (double)v->z, (double)v->w, v->r, v->g, v->b, v->a);
        }
    tables_set(&f);
    /* the last picture's compose and the transfer to the screen read the 3D target: they are over before it is cleared */
    rsxSetWaitForIdle(c);
    const s32 hd = f.keep ? hd_for(f.w, f.h) : 1;
    rsx_clock_begin(CLK_3D);
    target_set(&f, hd);
    rsxSetBlendEnable(c, GCM_FALSE);
    rsxSetStencilTestEnable(c, GCM_FALSE);
    for (u32 i = 0; i < g_ndraw; ++i) {
        if (g_draw[i].kind != K_OPAQUE && i && g_draw[i - 1].kind != K_OPAQUE) rsxSetBlendEnable(c, GCM_FALSE);
        draw_run(&f, &g_draw[i], shadows);
    }
    rsx_clock_end();
    if (f.keep) {
        /* the picture stays in the target: no copy back, the label only says when the chip is through with the vertices */
        rsxSetWriteBackendLabel(c, LABEL, ++g_label);
        meter_flush(c);
        g_keep.on = 1;
        g_keep.w = f.w;
        g_keep.h = f.h;
        g_keep.clear = f.clear;
        g_keep.hd = hd;
        ++g_st.kept;
    } else {
        u32 pitch = ((u32)f.w * 4 + 63) & ~63u;
        rsxSetWaitForIdle(c);
        rsxSetTransferImage(c, GCM_TRANSFER_LOCAL_TO_MAIN, g_back_at, pitch, 0, 0, g_col_at, g_pitch, 0, 0, (u32)f.w, (u32)f.h, 4);
        rsxSetWriteBackendLabel(c, LABEL, ++g_label);
        meter_flush(c);
    }
    g_pending = 1;
    g_w = f.w;
    g_h = f.h;
    g_stride = f.stride;
    ++g_st.n;
    g_st.build += __gettime() - t0;
    return 1;
}

/* A row of the picture: its covered pixels to fb, 1 or 0 for each to cover. */
static void row_read(const u32 *s, u32 fb, u32 cover, u32 n)
{
    u32 *d = (u32 *)(void *)mem_at(fb, 4);       /* they go down from here */
    u8 *v = mem_at(cover, 1);
    u32 x = 0;
    if (((uintptr_t)(d + 1) & 15) == 0 && ((uintptr_t)(v + 1) & 15) == 0) {
        const vector unsigned char turn = {12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3};
        const vector unsigned int top = {0xFF000000u, 0xFF000000u, 0xFF000000u, 0xFF000000u};
        const vector unsigned int none = {0, 0, 0, 0};
        const vector unsigned char one = vec_splat_u8(1);
        for (; x + 16 <= n; x += 16) {
            vector bool int m[4];
            for (u32 k = 0; k < 4; ++k) {
                vector unsigned int a = vec_ld(0, s + x + 4 * k);
                a = (vector unsigned int)vec_perm((vector unsigned char)a, (vector unsigned char)a, turn);
                u32 *to = d - x - 4 * k - 3;
                m[k] = vec_cmpgt(vec_and(a, top), none);
                vec_st(vec_sel(vec_ld(0, to), vec_or(a, top), m[k]), 0, to);
            }
            vector bool short lo = vec_pack(m[1], m[0]), hi = vec_pack(m[3], m[2]);
            vec_st(vec_and((vector unsigned char)vec_pack(hi, lo), one), 0, v - x - 15);
        }
    }
    for (; x < n; ++x) {
        u32 a = s[x];
        if (a >> 24) d[-(s32)x] = a | 0xFF000000u;
        v[-(s32)x] = a >> 24 != 0;
    }
}

void w2c_port_gpu_read(struct w2c_port *p, u32 fb, u32 cover)
{
    (void)p;
    u64 t0 = __gettime(), t1;
    label_wait();
    t1 = __gettime();
    u32 pitch = ((u32)g_w * 4 + 63) & ~63u;
    for (s32 y = 0; y < g_h; ++y)
        row_read(g_back + (u32)y * (pitch / 4), fb + (u32)(y * g_stride) * 4, cover + (u32)(y * g_stride), (u32)g_w);
    g_st.wait += t1 - t0;
    if (t1 - t0 > g_st.wait_max) g_st.wait_max = t1 - t0;
    g_st.copy += __gettime() - t1;
    if (g_st.n >= 900) rsx_gx_report();
}


/* ============================================================== the picture kept on the chip */
/* The frame's 3D stays in its target. A present uploads the module's overlay (port_host.h, PortGpuCard) and draws the finished picture
   into a target of its own in one pass (comp.fcg), which then goes to the screen like any picture; a present of the same frame again
   composes again. A settle reads the 3D target back and puts the picture together on the processor (comp_px, the same rule).
   SM64_HOST_CARD_VERIFY=1 compares what the chip made with comp_px on every present. */
#define OV_PITCH(w) ((((u32)(w)) * 4 + 63) & ~63u)

/* two triangles over the whole picture; the fade rides in their colour (comp.fcg) */
static void quad_set(u32 at, s32 fade, int white)
{
    static const float xy[6][2] = {{-1, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}};
    static const float uv[6][2] = {{0, 0}, {0, 1}, {1, 1}, {0, 0}, {1, 1}, {1, 0}};
    Vert *q = g_vtx + at;
    for (int i = 0; i < 6; ++i) {
        q[i].x = xy[i][0];
        q[i].y = xy[i][1];
        q[i].z = 0;
        q[i].w = 1;
        q[i].u = uv[i][0];
        q[i].v = uv[i][1];
        q[i].r = (u8)(fade & 255);
        q[i].g = (u8)(fade >> 8);
        q[i].b = white ? 255 : 0;
        q[i].a = 255;
    }
}

/* the module's overlay into the chip's memory. m: the brightness mask, its stride, shown3d, clear_opaque (port_host.h); with one, each
   pixel's alpha becomes what comp.fcg needs to know: the rule is comp_px's. Returns which program that is for. */
static int overlay_up(u32 *to, u32 fb, u32 stride, s32 w, s32 h, const u32 *m)
{
    const u32 pitch4 = OV_PITCH(w) / 4;
    if (!m[0] || !mem_ok(m[0], (u64)m[1] * (u32)h)) {
        for (s32 y = 0; y < h; ++y) ps3_row_copy(to + (size_t)y * pitch4, fb + (u32)y * stride * 4, (u32)w);
        return 0;
    }
    u32 say[4][8];                                      /* by the overlay's verdict (0, -, FE, FF) and the mask's three bits */
    for (u32 o = 0; o < 4; ++o)
        for (u32 k = 0; k < 8; ++k) {
            const u32 drew = k >> (m[2] || m[3] ? 0 : 1) & 1, bare = k >> (m[3] ? 0 : 1) & 1, flat = k >> 2 & 1;
            say[o][k] = ((o == 3) << 3 | (o == 3 ? flat : drew) << 2 | (o >= 2) << 1 | (o >= 2 ? flat : bare)) * 17u << 24;
        }
    for (s32 y = 0; y < h; ++y) {
        const u32 *o = (const u32 *)(const void *)mem_at(fb + (u32)y * stride * 4, 4);
        const u8 *k = (const u8 *)mem_at(m[0] + (u32)y * m[1], 1);
        u32 *d = to + (size_t)y * pitch4;
        for (s32 x = 0; x < w; ++x) {
            const u32 v = o[-x], a = v >> 24;
            d[x] = (v & 0x00FFFFFFu) | say[a < 0xFEu ? 0 : a - 0xFCu][k[-x] & 7];
        }
    }
    return 1;
}

static void compose_draw_to(u32 quad, u32 ovl_at, u32 cmp_at, s32 w, s32 h, s32 fade, int white, int masked)
{
    const s32 hd = g_keep.hd;
    rsx_clock_begin(CLK_COMPOSE);
    ps3_room(1024);
    quad_set(quad, fade < 0 ? 0 : (fade > 4096 ? 4096 : fade), white);
    rsxSetWaitForIdle(c);   /* the 3D is all in its target before it is read as a texture */
    surface_set(cmp_at, w * hd, h * hd, 0);
    rsxSetColorMask(c, ALL_COLOURS);
    rsxSetDepthTestEnable(c, GCM_FALSE);
    rsxSetDepthWriteEnable(c, GCM_FALSE);
    rsxSetStencilTestEnable(c, GCM_FALSE);
    rsxSetBlendEnable(c, GCM_FALSE);
    rsxInvalidateVertexCache(c);
    rsxInvalidateTextureCache(c, GCM_INVALIDATE_TEXTURE);
    rsxLoadVertexProgram(c, (const rsxVertexProgram *)gx_vpo, g_vp_code);
    rsxBindVertexArrayAttrib(c, GCM_VERTEX_ATTRIB_POS, 0, g_vtx_at, sizeof(Vert), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_CELL);
    rsxBindVertexArrayAttrib(c, GCM_VERTEX_ATTRIB_TEX0, 0, g_vtx_at + 16, sizeof(Vert), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_CELL);
    rsxBindVertexArrayAttrib(c, GCM_VERTEX_ATTRIB_COLOR0, 0, g_vtx_at + 24, sizeof(Vert), 4, GCM_VERTEX_DATA_TYPE_U8, GCM_LOCATION_CELL);
    tex_bind_p(0, ovl_at, (u32)w, (u32)h, 0, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_NEAREST, OV_PITCH(w));
    tex_bind_p(1, g_col_at, (u32)(w * hd), (u32)(h * hd), 0, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_NEAREST, g_pitch);
    const Prog *p = &g_comp[masked ? 2 : fade > 0];
    rsxLoadFragmentProgramLocation(c, p->fp, p->off, GCM_LOCATION_RSX);
    rsxDrawVertexArray(c, GCM_TYPE_TRIANGLES, quad, 6);
    rsx_clock_end();
    ++g_st.draws;
}

/* a target's picture (at, pitch) in main memory (g_back, rows OV_PITCH(w) apart), once the chip has got there; hd: the target is that
   many times as large, and of each hd x hd pixels one in the middle is taken */
static const u32 *target_read(u32 at, u32 pitch, s32 w, s32 h, s32 hd)
{
    ps3_room(64);
    rsxSetWaitForIdle(c);
    if (hd < 2) {
        rsxSetTransferImage(c, GCM_TRANSFER_LOCAL_TO_MAIN, g_back_at, OV_PITCH(w), 0, 0, at, pitch, 0, 0, (u32)w, (u32)h, 4);
    } else {
        gcmTransferScale s;
        gcmTransferSurface to;
        memset(&s, 0, sizeof s);
        s.conversion = GCM_TRANSFER_CONVERSION_TRUNCATE;
        s.format = GCM_TRANSFER_SCALE_FORMAT_A8R8G8B8;
        s.operation = GCM_TRANSFER_OPERATION_SRCCOPY;
        s.origin = GCM_TRANSFER_ORIGIN_CORNER;
        s.interp = GCM_TRANSFER_INTERPOLATOR_NEAREST;
        s.clipW = s.outW = (u16)w;
        s.clipH = s.outH = (u16)h;
        s.ratioX = s.ratioY = hd << 20;
        s.inW = (u16)(w * hd);
        s.inH = (u16)(h * hd);
        s.inX = s.inY = (u16)((hd / 2) << 4);
        s.offset = at;
        s.pitch = (u16)pitch;
        to.format = GCM_TRANSFER_SURFACE_FORMAT_A8R8G8B8;
        to.pitch = (u16)OV_PITCH(w);
        to.offset = g_back_at;
        rsxSetTransferScaleMode(c, GCM_TRANSFER_LOCAL_TO_MAIN, GCM_TRANSFER_SURFACE);
        rsxSetTransferScaleSurface(c, &s, &to);
    }
    rsxSetWriteBackendLabel(c, LABEL, ++g_label);
    meter_flush(c);
    g_pending = 1;
    label_wait();
    return g_back;
}

/* a finished picture for the test aid (testaid.h); SM64_HOST_SHOTS_HD=1: as fine as the chip drew it. part 0: a whole one; 1 and 2:
   the left and the right half of one (two players) */
static uint32_t aid_of(u32 at, u32 from, s32 w, s32 h, s32 hd, int part)
{
    static u32 *copy;
    if (part == 1) copy = NULL;
    if (!aid_wants()) return part == 1 ? 0 : aid_present(NULL, part ? 2 * w : w, h, 0);
    static int fine = -1;
    if (fine < 0) fine = getenv("SM64_HOST_SHOTS_HD") ? 1 : 0;
    if (fine) { w *= hd; h *= hd; hd = 1; }
    const s32 row = part ? 2 * w : w;
    const u32 pitch = OV_PITCH(w);
    const u32 *fin = target_read(at, from, w, h, hd);
    if (part < 2) copy = memalign(16, (size_t)row * h * 4);
    if (copy)
        for (s32 y = 0; y < h; ++y) memcpy(copy + (size_t)y * row + (part == 2 ? w : 0), fin + (size_t)y * (pitch / 4), (size_t)w * 4);
    if (part == 1) return 0;
    const uint32_t r = aid_present(copy, row, h, row * 4);
    free(copy);
    return r;
}

/* THE RULE on the processor: cp_combine, the brightness mask's take, cp_fade (hal/gpu_raster.cpp); comp.fcg is the same on the chip.
   o: the overlay pixel; src: the 3D target's; base: what shows where neither does. code: the mask's byte, or -1 for none. */
static inline u32 comp_px(u32 o, u32 src, u32 base, int fade, int white, int code, int shown3d, int clear_opaque, int *cov)
{
    const int cv = (src >> 24) != 0;
    const u32 mode = o >> 24;
    u32 p;
    *cov = cv;
    if (cv) base = 0xFF000000u | (src & 0x00FFFFFFu);
    if (mode == 0xFFu) p = 0xFF000000u | (o & 0x00FFFFFFu);
    else if (mode == 0xFEu) p = cv ? base : (0xFF000000u | (o & 0x00FFFFFFu));
    else p = base;
    if (fade > 0) {
        int take = 1;
        if (code >= 0) {
            const int is3d = clear_opaque || (shown3d && cv);
            const int def = (code & (is3d ? 1 : 2)) != 0;
            if (mode == 0xFFu) take = (code >> 2) & 1;
            else if (mode == 0xFEu) take = cv ? def : ((code >> 2) & 1);
            else take = def;
        }
        if (take) {
            int r = (int)((p >> 16) & 0xFF), g = (int)((p >> 8) & 0xFF), b = (int)(p & 0xFF);
            if (white) {
                r += ((255 - r) * fade) >> 12;
                g += ((255 - g) * fade) >> 12;
                b += ((255 - b) * fade) >> 12;
            } else {
                r -= (r * fade) >> 12;
                g -= (g * fade) >> 12;
                b -= (b * fade) >> 12;
            }
            p = 0xFF000000u | ((u32)r << 16) | ((u32)g << 8) | (u32)b;
        }
    }
    return p;
}

/* SM64_HOST_CARD_VERIFY=1: the chip's finished picture against comp_px on the same 3D and the same overlay */
static struct { u32 n, bad, shown; int worst; } g_ver;

static void verify(u32 fb, s32 stride, s32 w, s32 h, s32 fade, int white, const u32 *m, u32 cmp_at)
{
    const s32 hd = g_keep.hd;
    w *= hd;
    h *= hd;
    const size_t n4 = OV_PITCH(w) / 4;
    u32 *three = malloc(n4 * 4 * (size_t)h);
    if (!three) return;
    memcpy(three, target_read(g_col_at, g_pitch, w, h, 1), n4 * 4 * (size_t)h);
    const u32 *chip = target_read(cmp_at, g_pitch, w, h, 1);
    u32 bad_here = 0;
    ++g_ver.n;
    for (s32 y = 0; y < h; ++y) {
        const u32 *o = (const u32 *)(const void *)mem_at(fb + (u32)(y / hd * stride) * 4, 4);
        const u8 *k = m[0] ? (const u8 *)mem_at(m[0] + (u32)(y / hd) * m[1], 1) : NULL;
        for (s32 x = 0; x < w; ++x) {
            int cov;
            const u32 want = comp_px(o[-(x / hd)], three[(size_t)y * n4 + x], 0xFF000000u | g_keep.clear, fade, white, k ? k[-(x / hd)] : -1,
                                     (int)m[2], (int)m[3], &cov);
            const u32 got = chip[(size_t)y * n4 + x];
            int d = 0;
            for (int sh = 0; sh < 24; sh += 8) {
                int k = (int)((want >> sh) & 255) - (int)((got >> sh) & 255);
                if (k < 0) k = -k;
                if (k > d) d = k;
            }
            if (!d) continue;
            if (d > g_ver.worst) g_ver.worst = d;
            ++g_ver.bad;
            if (++bad_here <= 2 && g_ver.shown < 12) {
                ++g_ver.shown;
                host_log("[card] verify: picture %u pixel %d,%d overlay %08x 3D %08x want %08x got %08x (fade %d white %d)\n", (unsigned)g_ver.n, x, y,
                         o[-(x / hd)], three[(size_t)y * n4 + x], want, got, fade, white);
            }
        }
    }
    free(three);
    if (g_ver.n % 100 == 1 || (bad_here && g_ver.n < 40))
        host_log("[card] verify: %u pictures, %u pixels differ, the worst by %d\n", (unsigned)g_ver.n, (unsigned)g_ver.bad, g_ver.worst);
}

u32 w2c_port_gpu_card_ok(struct w2c_port *p)
{
    const char *e = getenv("SM64_HOST_CARD");
    if ((e && !atoi(e)) || speed_old()) return 0;
    return w2c_port_gpu_ready(p);
}

/* port_host.h, gpu_present: the microseconds waited, or -1 */
u32 w2c_port_gpu_present(struct w2c_port *p, u32 at)
{
    (void)p;
    u32 a[14];
    if (g_state <= 0 || !g_keep.on || !mem_ok(at, sizeof a)) return (u32)-1;
    for (u32 i = 0; i < 14; ++i) a[i] = ld32(at + 4 * i);
    const u32 fb = a[0], stride = a[1];
    const s32 w = (s32)a[2], h = (s32)a[3];
    if (w != g_keep.w || h != g_keep.h || w <= 0 || h <= 0 || !fb || !mem_ok(fb, 4ull * stride * (u32)h)) return (u32)-1;
    static int verify_on = -1;
    if (verify_on < 0) verify_on = getenv("SM64_HOST_CARD_VERIFY") ? 1 : 0;
    const double waited = ps3_flip_wait();   /* the chip is through with the last picture: the overlay, the composite and the quad are free */
    if (ps3_chip_gone()) host_fatal("the screen stopped refreshing, so the program ends instead of hanging");
    const u64 t0 = __gettime();
    const int masked = overlay_up(g_ovl, fb, stride, w, h, a + 10);
    compose_draw_to(QUAD, g_ovl_at, g_cmp_at, w, h, (s32)a[8], (int)a[9], masked);
    ++g_st.composed_n;
    if (verify_on) verify(fb, (s32)stride, w, h, (s32)a[8], (int)a[9], a + 10, g_cmp_at);
    const s32 hd = g_keep.hd;
    const uint32_t aid = aid_of(g_cmp_at, g_pitch, w, h, hd, 0);
    ps3_show_surface(g_cmp_at, g_pitch, (u32)(w * hd), (u32)(h * hd), (s32)a[4], (s32)a[5], (s32)a[6], (s32)a[7], SHOW_IDLE);
    ps3_out_note(waited);
    g_st.compose += __gettime() - t0;
    return host_turbo() ? aid : aid + (u32)(waited * 1000.0);
}

/* SMOOTHMOTION ON THE CHIP (port_host.h, gpu_compose / gpu_show; 2026-12-20). At 60 pictures a second a level's tick is composed
   into held target 1 right after its 2D is done, and each picture between two ticks (its 3D drawn again with the moving things
   blended, and kept) with the same tick's overlay into held target 2; a picture is put on the screen from its target. Nothing is
   read back and nothing is put together on the processor. Each target has its own overlay and its own quad, made the first time. */
static struct { u32 *ovl; u32 ovl_at, cmp_at; s32 w, h, hd; int full, flat; u32 label; } g_slot[3];   /* flat: the picture is ovl itself */
/* each held target has a label of its own (LABEL + slot), written after its compose: before the processor writes the target's
   overlay and quad again it waits for that one only, not for everything the chip was given since (the tick's 3D, a moment ago) */
static void slot_wait(int k)
{
    vu32 *label = (vu32 *)gcmGetLabelAddress(LABEL + k);
    if (*label == g_slot[k].label) return;
    meter_wait_begin();
    for (u32 i = 0; *label != g_slot[k].label; ++i) {
        if (i == 100000) ps3_chip_dead();
        if (i == 100000) host_fatal("the graphics chip has not finished a held picture for seconds (%u, not %u)", (unsigned)*label, (unsigned)g_slot[k].label);
        sysUsleep(30);
    }
    meter_wait_end();
    __sync_synchronize();
}

static int slots_make(void)
{
    static int failed;
    if (failed) return 0;
    for (int k = 1; k <= 2; ++k) {
        if (g_slot[k].ovl) continue;
        u32 *o = rsxMemalign(128, OV_PITCH(MAX_W) * MAX_H);
        rsxFinish(c, 0x5500 + (u32)k);      /* tiles are set while the chip rests */
        void *t = target_new((u8)(2 + k), 1, &g_slot[k].cmp_at);
        if (!o || !t) {
            failed = 1;
            host_log("[rsx] no room on the chip for the held pictures: the pictures between two ticks are made by the processor\n");
            return 0;
        }
        g_slot[k].ovl = o;
        g_slot[k].label = 0;
        *(vu32 *)gcmGetLabelAddress(LABEL + k) = 0;
        rsxAddressToOffset(o, &g_slot[k].ovl_at);
    }
    return 1;
}

/* port_host.h, gpu_compose: 1 or 0 */
u32 w2c_port_gpu_compose(struct w2c_port *p, u32 at)
{
    (void)p;
    u32 a[11];
    if (g_state <= 0 || !mem_ok(at, sizeof a)) return 0;
    for (u32 i = 0; i < 11; ++i) a[i] = ld32(at + 4 * i);
    const u32 fb = a[0], stride = a[1];
    const s32 w = (s32)a[2], h = (s32)a[3], fade = (s32)a[4];
    const int white = (int)a[5], k = (int)(a[6] & 0xff), flat = a[6] >> 8 & 1;      /* PORT_GPU_FINISHED */
    if (k < 1 || k > 2 || w <= 0 || h <= 0 || w > MAX_W || h > MAX_H || !fb || !mem_ok(fb, 4ull * stride * (u32)h)) return 0;
    if (!flat && (!g_keep.on || w != g_keep.w || h != g_keep.h)) return 0;
    if (!slots_make()) return 0;
    static int verify_on = -1;
    if (verify_on < 0) verify_on = getenv("SM64_HOST_CARD_VERIFY") ? 1 : 0;
    /* this target's last compose read its overlay and quad: it is over (a show of the target only reads the target, and the 3D
       being drawn now is waited for on the chip itself, compose_draw_to's wait for idle) */
    slot_wait(k);
    const u64 t0 = __gettime();
    const int masked = overlay_up(g_slot[k].ovl, fb, stride, w, h, a + 7);
    g_slot[k].w = w;
    g_slot[k].h = h;
    g_slot[k].hd = flat ? 1 : g_keep.hd;
    g_slot[k].flat = flat;
    g_slot[k].full = 1;
    if (flat) return 1;
    compose_draw_to(QUAD + 8 * (u32)k, g_slot[k].ovl_at, g_slot[k].cmp_at, w, h, fade, white, masked);
    rsxSetWriteBackendLabel(c, LABEL + (u8)k, ++g_slot[k].label);
    meter_flush(c);
    ++g_st.composed_n;
    ++g_st.held[k - 1];
    if (verify_on) verify(fb, (s32)stride, w, h, fade, white, a + 7, g_slot[k].cmp_at);
    g_st.compose += __gettime() - t0;
    return 1;
}

/* port_host.h, gpu_show: the microseconds waited, or -1 */
u32 w2c_port_gpu_show(struct w2c_port *p, u32 at)
{
    (void)p;
    u32 a[7];
    if (g_state <= 0 || !mem_ok(at, sizeof a)) return (u32)-1;
    for (u32 i = 0; i < 7; ++i) a[i] = ld32(at + 4 * i);
    static int second;                                  /* the first of two is on its way */
    const int k = (int)(a[0] & 0xff), more = a[0] >> 8 & 1;     /* PORT_GPU_MORE */
    const s32 w = (s32)a[1], h = (s32)a[2];
    if (k < 1 || k > 2 || !g_slot[k].full || w != g_slot[k].w || h != g_slot[k].h) return (u32)-1;
    const double waited = second ? 0 : ps3_flip_wait();
    if (ps3_chip_gone()) host_fatal("the screen stopped refreshing, so the program ends instead of hanging");
    const s32 hd = g_slot[k].hd;
    const u32 from = g_slot[k].flat ? g_slot[k].ovl_at : g_slot[k].cmp_at, pitch = g_slot[k].flat ? OV_PITCH(w) : g_pitch;
    const uint32_t aid = aid_of(from, pitch, w, h, hd, more ? 1 : second ? 2 : 0);
    ps3_show_surface(from, pitch, (u32)(w * hd), (u32)(h * hd), (s32)a[3], (s32)a[4], (s32)a[5], (s32)a[6], more ? SHOW_IDLE | SHOW_MORE : SHOW_IDLE);
    if (g_slot[k].flat) {                               /* the processor writes it again only once the chip has read it (slot_wait) */
        rsxSetWaitForIdle(c);
        rsxSetWriteBackendLabel(c, LABEL + (u8)k, ++g_slot[k].label);
        meter_flush(c);
    }
    if (!second) ps3_out_note(waited);
    second = more;
    ++g_st.shown_held;
    return host_turbo() ? aid : aid + (u32)(waited * 1000.0);
}

/* port_host.h, gpu_settle: the finished picture into the module's framebuffer (which holds the overlay), the 3D's coverage into its
   plane. The 3D target is as it was drawn whether or not the frame was presented. */
u32 w2c_port_gpu_settle(struct w2c_port *p, u32 at)
{
    (void)p;
    u32 a[16];
    if (g_state <= 0 || !g_keep.on || !mem_ok(at, sizeof a)) return 0;
    for (u32 i = 0; i < 16; ++i) a[i] = ld32(at + 4 * i);
    const u32 fb = a[0], cover = a[1], stride = a[2];
    const s32 w = (s32)a[3], h = (s32)a[4];
    if (w != g_keep.w || h != g_keep.h || !mem_ok(fb, 4ull * stride * (u32)h) || (cover && !mem_ok(cover, (u64)stride * (u32)h))) return 0;
    const s32 rx = (s32)a[5], ry = (s32)a[6], rw = (s32)a[7], rh = (s32)a[8];
    const u32 outside = a[9];
    const s32 fade = (s32)a[10] < 0 ? 0 : ((s32)a[10] > 4096 ? 4096 : (s32)a[10]);
    const int white = (int)a[11];
    const u32 mask = a[12], mstride = a[13];
    const int shown3d = (int)a[14], clear_opaque = (int)a[15];
    if (mask && !mem_ok(mask, (u64)mstride * (u32)h)) return 0;
    const u32 pitch4 = OV_PITCH(w) / 4;
    const u32 *src = target_read(g_col_at, g_pitch, w, h, g_keep.hd);
    ++g_st.settled;
    for (s32 y = 0; y < h; ++y) {
        u32 *d = (u32 *)(void *)mem_at(fb + y * stride * 4, 4);
        u8 *cv = cover ? mem_at(cover + y * stride, 1) : NULL;
        const u8 *mk = mask ? mem_at(mask + y * mstride, 1) : NULL;
        const u32 *s = src + (size_t)y * pitch4;
        for (s32 x = 0; x < w; ++x) {
            int cov;
            const int inside = x >= rx && x < rx + rw && y >= ry && y < ry + rh;
            const u32 base = inside ? 0xFF000000u | g_keep.clear : outside;
            d[-x] = comp_px(d[-x], s[x], base, fade, white, mk ? mk[-x] : -1, shown3d, clear_opaque, &cov);
            if (cv) cv[-x] = (u8)cov;
        }
    }
    g_keep.on = 0;
    return 1;
}

void rsx_gx_report(void)
{
    if (!g_st.n) return;
    double ms = 1000.0 / (double)sysGetTimebaseFrequency() / g_st.n;
    host_log("[rsx] %u pictures: %u triangles and %u draws each; list %.2f ms, wait %.2f ms, copy %.2f ms; "
             "%u textures, %.1f MB, %u new; %u pictures refused\n", (unsigned)g_st.n, (unsigned)(g_st.tris / g_st.n),
             (unsigned)(g_st.draws / g_st.n), (double)g_st.build * ms, (double)g_st.wait * ms, (double)g_st.copy * ms,
             (unsigned)g_ntex, g_tex_bytes / 1048576.0, (unsigned)g_st.uploads, (unsigned)g_st.refused);
    if (g_st.kept) host_log("[card] %u pictures stayed on the chip, %u shown from it (%.2f ms each on the processor), %u read back\n", (unsigned)g_st.kept,
                            (unsigned)g_st.composed_n, (double)g_st.compose * ms * g_st.n / (g_st.composed_n ? g_st.composed_n : 1), (unsigned)g_st.settled);
    if (g_st.held[0] || g_st.held[1])
        host_log("[card] SmoothMotion on the chip: %u ticks and %u pictures between ticks composed there, %u pictures shown from them\n",
                 (unsigned)g_st.held[0], (unsigned)g_st.held[1], (unsigned)g_st.shown_held);
    clock_say();
    const u32 *no = g_gst.refused;
    if (g_gst.n || no[0] + no[1] + no[2] + no[3] + no[4] + no[5])
        host_log("[geo] the vertices of %u pictures made by an SPU; not made by it: %u for a command it does not know, %u for the viewport, "
                 "%u for a material changed inside a primitive, %u for too many materials, %u for too many vertices\n", (unsigned)g_gst.n, (unsigned)no[GEO_EVENT],
                 (unsigned)no[GEO_VIEWPORT], (unsigned)no[GEO_INSIDE], (unsigned)no[GEO_MANY], (unsigned)no[GEO_ROOM]);
    if (g_gst.tris)
        host_log("[geo] %u triangles compared: %u only one way has, and %u without a surface; the others differ at most by %.4f pixels, %.2g of w, %.2g of the depth, "
                 "%.4f texels and %d of 255 in a colour\n", (unsigned)g_gst.tris, (unsigned)g_gst.far, (unsigned)g_gst.none, (double)g_gst.px, (double)g_gst.w,
                 (double)g_gst.z, (double)g_gst.uv, g_gst.col);
    host_log("[rsx] the processor's slowest wait for the chip: %.2f ms (the mean above is the chip's time less what the processor did meanwhile)\n",
             (double)g_st.wait_max * ms * g_st.n);
    memset(&g_st, 0, sizeof g_st);
}
