/* port/wasm/host/gpu_host.cpp -- the 3D picture on the host's graphics chip.
 *
 * Takes the place of hal/gpu_raster.cpp (Direct3D 11) behind the same seam, gx_set_gpu_opaque in
 * ntr/gx.h: gx_render offers a frame, and answer 2 means it was drawn whole. The host does the
 * drawing from the triangle list as it lies in memory (port_host.h, gpu_draw), so nothing is
 * built twice; this file only says where things are. What the host can't do it refuses, and
 * gx_render draws that frame itself. */
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "hal/gpu_raster.h"
#include "hal/gpu_present.h"
#include "ntr/gx.h"
#include "port_host.h"

extern "C" int port_wasm_present_card(const PortGpuCard *c);   /* win32_shim.cpp */
extern "C" int port_wasm_present_held(const PortGpuShow *s);   /* win32_shim.cpp */

namespace {

using ntr::GxTriangle;
using ntr::GxVertex;
/* the host reads the records at these places (host_ps3/rsx_gx.c) */
static_assert(sizeof(GxVertex) == PORT_GPU_VERTEX && sizeof(GxTriangle) == PORT_GPU_TRI, "update port_host.h");
static_assert(offsetof(GxVertex, u) == 16 && offsetof(GxVertex, color) == 24, "update rsx_gx.c");
static_assert(offsetof(GxTriangle, tex) == 168 && offsetof(GxTriangle, tw) == 172 && offsetof(GxTriangle, th) == 176 &&
              offsetof(GxTriangle, tex_scale) == 180 && offsetof(GxTriangle, tex_id) == 184 &&
              offsetof(GxTriangle, cull) == 188 && offsetof(GxTriangle, alpha) == 189 &&
              offsetof(GxTriangle, wrap) == 190 && offsetof(GxTriangle, translucent) == 191 &&
              offsetof(GxTriangle, mode) == 192 && offsetof(GxTriangle, polyid) == 193 &&
              offsetof(GxTriangle, depth_eq) == 194 && offsetof(GxTriangle, fog) == 195 &&
              offsetof(GxTriangle, depth_tl) == 196, "update rsx_gx.c");

/* THE PICTURE ON THE CHIP (ntr/gx.h, THE PICTURE NEVER COMES BACK TO THE PROCESSOR). What the 2D layers say about the frame
   being held, recorded by port_gpu_card_set_fade / _mask while the compositor works and used by the present or the settle. */
struct Card {
    int e256, white;                    /* engine A's fade, EVY * 256 */
    const unsigned char *mask;          /* the brightness mask or null */
    int mask_stride, shown3d, clear_opaque;
};
Card g_card;
int g_kept;                             /* this frame's 3D is held on the chip (drawn with keep, not settled) */
int g_kept_w, g_kept_h;

/* asked again for every frame: the PS3's speed test turns the chip's part off for a while to compare (host_ps3/speedtest.c);
   the host's answer changes only between two pictures, so a frame's probe and its draw hear the same */
int card_ok()
{
    return port_host_gpu_card_ok() ? 1 : 0;
}

template <class T> void mask_in(T &to, const Card &from)
{
    to.mask = from.mask;
    to.mask_stride = from.mask_stride;
    to.shown3d = from.shown3d;
    to.clear_opaque = from.clear_opaque;
}

int backend(const ntr::GxGpuFrame *f)
{
    if (!f) return 0;
    if (f->settle == 1) {
        /* the overlay is in fb: make it the finished picture, in place */
        if (!g_kept) return 0;
        PortGpuSettle s;
        std::memset(&s, 0, sizeof s);
        s.fb = f->fb;
        s.cover = f->cover;
        s.stride = f->stride;
        s.w = f->cw;
        s.h = f->ch;
        s.rect[0] = f->px0; s.rect[1] = f->py0; s.rect[2] = f->pw; s.rect[3] = f->ph;
        s.outside_argb = f->outside_argb;
        s.fade = g_card.e256;
        s.white = g_card.white;
        mask_in(s, g_card);
        const int ok = port_host_gpu_settle(&s);
        g_kept = 0;
        std::memset(&g_card, 0, sizeof g_card);
        if (f->out) f->out->pre_valid = 0;
        return ok ? 1 : 0;
    }
    /* the capture picture, a settled tick and the rest: the processor settles first and asks for none of it */
    if (f->planes || f->settle || f->finish || f->probe_grids || f->probe_defer) return 0;
    if (f->probe) {
        if (!f->full_ok) return 0;
        /* yes to keeping only a frame the draw below keeps (ntr/gx.cpp clear_fill_impl fills in what the frame will be) */
        return (f->keep && card_ok() && !f->aa_mode && f->px0 == 0 && f->py0 == 0 && f->pw == f->cw && f->ph == f->ch) ? 3 : 2;
    }
    if (!f->full_ok || f->ngrids) return 0;
    if (f->keep) {
        /* kept only when nothing wants the pixels on the processor and the picture is the whole of the present rectangle;
           a frame offered with keep that is not kept is left to the software raster (the transparent fill is not its fill) */
        if (!card_ok() || f->aa_mode || f->pre || f->pre_needed || f->px0 != 0 || f->py0 != 0 || f->pw != f->cw || f->ph != f->ch) {
            static int said;
            if (!said++) std::fprintf(stderr, "[gpu] a picture offered to stay on the chip is drawn by the processor: card %d aa %d pre %d need %d rect %d,%d %dx%d of %dx%d\n",
                                      card_ok(), f->aa_mode, f->pre != 0, f->pre_needed, f->px0, f->py0, f->pw, f->ph, f->cw, f->ch);
            return 0;
        }
    }
    g_kept = 0;
    std::memset(&g_card, 0, sizeof g_card);

    static uint32_t retired[256];
    PortGpuFrame g;
    std::memset(&g, 0, sizeof g);
    g.tris = f->tris;
    g.count = (uint32_t)f->count;
    g.fb = f->fb;
    g.cover = f->cover;
    g.stride = f->stride;
    g.w = f->cw;
    g.h = f->ch;
    g.clip[0] = f->clip_x0 > f->px0 ? f->clip_x0 : f->px0;
    g.clip[1] = f->clip_y0 > f->py0 ? f->clip_y0 : f->py0;
    g.clip[2] = f->clip_x1 < f->px0 + f->pw ? f->clip_x1 : f->px0 + f->pw;
    g.clip[3] = f->clip_y1 < f->py0 + f->ph ? f->clip_y1 : f->py0 + f->ph;
    if (f->clip_x1 <= f->clip_x0 || f->clip_y1 <= f->clip_y0) {
        g.clip[0] = f->px0; g.clip[1] = f->py0;
        g.clip[2] = f->px0 + f->pw; g.clip[3] = f->py0 + f->ph;
    }
    g.wdepth = f->wdepth;
    g.clear_argb = f->clear_argb;
    g.tex_filter = f->tex_filter;
    g.tex_generation = f->tex_generation;
    g.toon_shade = f->toon_shade;
    g.toon_rgb = f->toon_rgb;
    g.toon_blend = f->toon_blend;
    g.fog_on = f->fog_on;
    g.fog_wscale = f->fog_wscale;
    g.fog_shift = f->fog_shift;
    g.fog_offset = f->fog_offset;
    for (int i = 0; i < 3; ++i) g.fog_rgb[i] = f->fog_rgb[i];
    g.fog_tab = f->fog_tab;
    g.retired = retired;
    g.nretired = ntr::gx_take_retired_textures(retired, 256);
    g.keep = f->keep ? 1 : 0;
    g.geo = f->geo;
    if (!port_host_gpu_draw(&g)) return 0;
    if (g.keep) {
        g_kept = 1;
        g_kept_w = f->cw;
        g_kept_h = f->ch;
        if (f->out) f->out->kept = 1;
        return 2;
    }
    if (f->late && f->pre_read) f->pre_read(f->pre_arg);   /* the clears, while the chip works */
    port_host_gpu_read(f->fb, f->cover);
    return f->full_ok == 2 || f->out ? 2 : 1;
}

}  // namespace

extern "C" void port_gpu_raster_configure(void)
{
    if (port_host_gpu_ready()) ntr::gx_set_gpu_opaque(&backend);
}

/* ---- the entries the 2D compositor and the present call (hal/gpu_raster.h, hal/gpu_present.h) --------------------------- */
extern "C" int port_gpu_present_enabled(void) { return card_ok(); }

extern "C" void port_gpu_card_set_fade(int evy, int white)
{
    if (!g_kept) return;
    g_card.e256 = (evy < 0 ? 0 : (evy > 16 ? 16 : evy)) * 256;
    g_card.white = white ? 1 : 0;
}

extern "C" void port_gpu_card_set_fade256(int e256, int white)
{
    if (!g_kept) return;
    g_card.e256 = e256 < 0 ? 0 : (e256 > 4096 ? 4096 : e256);
    g_card.white = white ? 1 : 0;
}

extern "C" void port_gpu_card_set_mask(const unsigned char *mask, int stride, int shown3d, int clear_opaque)
{
    if (!g_kept) return;
    g_card.mask = mask;
    g_card.mask_stride = stride;
    g_card.shown3d = shown3d ? 1 : 0;
    g_card.clear_opaque = clear_opaque ? 1 : 0;
}

extern "C" int port_gpu_card_fade_recorded(void) { return g_kept && g_card.e256 > 0 ? 1 : 0; }

/* the held picture with this overlay, shown: 1 when it went up, 0 when it could not (the caller settles it and presents it as
   usual). The frame stays held: a second present of it composes again, a settle still has the 3D and the fade recorded for it. */
extern "C" int port_gpu_present_card_frame(void *, const void *fb, int stride, int w, int h, int dx, int dy, int dw, int dh, int, int,
                                           double, int)
{
    if (!g_kept || !fb || w != g_kept_w || h != g_kept_h) return 0;
    PortGpuCard c;
    std::memset(&c, 0, sizeof c);
    c.fb = (const uint32_t *)fb;
    c.stride = stride;
    c.w = w;
    c.h = h;
    c.dst[0] = dx; c.dst[1] = dy; c.dst[2] = dw; c.dst[3] = dh;
    c.fade = g_card.e256;
    c.white = g_card.white;
    mask_in(c, g_card);
    return port_wasm_present_card(&c);
}

/* ---- SMOOTHMOTION ON THE CHIP (port_host.h, gpu_compose / gpu_show; 2026-12-20) -----------------------------------------------
   hal/gpu_raster.h's held pictures (runs CARDSM1 and GPUINTERP1 of the PC's card): a level's tick held on the chip is composed into
   held target 1 as soon as its 2D is done (port_tests walk_window ip_retire_tick), each picture between two ticks into target 2 with
   the same tick's overlay, and a picture is shown from its target. A view is the slot number. What the chip here does not do (the
   HUD's glide, a dialogue box's line scroll or its opening) is refused, and the module does that picture on the
   processor as before. */
namespace {
struct Held {
    int ok[3];                          /* the target holds this tick's / this picture's composite */
    Card tick;                          /* the tick's own fade and mask, for the pictures between */
    int inter_on, inter_e256, inter_white;
    int refuse_cut, refuse_glide, refuse_scroll;
};
Held g_held;

void *held_compose(const unsigned int *overlay, int stride_px, int slot, const Card &say)
{
    if (!g_kept || !overlay) return nullptr;
    PortGpuCompose c;
    std::memset(&c, 0, sizeof c);
    c.fb = (const uint32_t *)overlay;
    c.stride = stride_px;
    c.w = g_kept_w;
    c.h = g_kept_h;
    c.fade = say.e256;
    c.white = say.white;
    c.slot = slot;
    mask_in(c, say);
    if (!port_host_gpu_compose(&c)) return nullptr;
    g_held.ok[slot] = 1;
    return (void *)(uintptr_t)slot;
}
}  // namespace

extern "C" void *port_gpu_card_compose(const unsigned int *overlay, int stride_px)
{
    g_held.ok[1] = g_held.ok[2] = 0;
    if (!card_ok()) return nullptr;
    g_held.tick = g_card;
    return held_compose(overlay, stride_px, 1, g_card);
}

extern "C" void *port_gpu_card_retained_view(int slot)
{
    return (slot == 1 || slot == 2) && g_held.ok[slot] ? (void *)(uintptr_t)slot : nullptr;
}

extern "C" void *port_gpu_card_compose_inter(const unsigned int *overlay, int stride_px)
{
    g_held.ok[2] = 0;
    if (!card_ok() || !g_held.ok[1] || g_held.refuse_cut || g_held.refuse_glide || g_held.refuse_scroll) return nullptr;
    Card say = g_held.tick;
    if (g_held.inter_on) {
        say.e256 = g_held.inter_e256;
        say.white = g_held.inter_white;
    }
    return held_compose(overlay, stride_px, 2, say);
}

extern "C" void port_gpu_card_inter_fade(int evy, int white)
{
    g_held.inter_on = 1;
    g_held.inter_e256 = (evy < 0 ? 0 : (evy > 16 ? 16 : evy)) * 256;
    g_held.inter_white = white ? 1 : 0;
}
extern "C" void port_gpu_card_inter_fade256(int e256, int white)
{
    g_held.inter_on = 1;
    g_held.inter_e256 = e256 < 0 ? 0 : (e256 > 4096 ? 4096 : e256);
    g_held.inter_white = white ? 1 : 0;
}
extern "C" void port_gpu_card_inter_fade_off(void) { g_held.inter_on = 0; }
extern "C" void port_gpu_card_inter_cut(const int outer[4], const int inner[4]) { g_held.refuse_cut = outer && inner ? 1 : 0; }
extern "C" void port_gpu_card_inter_cut_closing(int) {}
extern "C" void port_gpu_card_inter_glide(int n, const int *, const int *, const int *, const int *, const int *) { g_held.refuse_glide = n > 0; }
extern "C" void port_gpu_card_inter_tick(unsigned) {}
extern "C" void port_gpu_card_inter_scroll(const int rect[4], int d) { g_held.refuse_scroll = rect && d > 0 ? 1 : 0; }

/* a held picture shown: 1 when it went up, 0 when it could not (the caller reads it back and presents it as usual) */
extern "C" int port_gpu_present_retained_frame(void *, const void *view, int src_w, int src_h, int dst_x, int dst_y, int dst_w,
                                               int dst_h, int, int, double, int)
{
    const int slot = (int)(uintptr_t)view;
    if ((slot != 1 && slot != 2) || !g_held.ok[slot]) return 0;
    PortGpuShow sh;
    std::memset(&sh, 0, sizeof sh);
    sh.slot = slot;
    sh.w = src_w;
    sh.h = src_h;
    sh.dst[0] = dst_x; sh.dst[1] = dst_y; sh.dst[2] = dst_w; sh.dst[3] = dst_h;
    return port_wasm_present_held(&sh);
}

/* ---- TWO PLAYERS (tests/walk_window.cpp two_second_view) --------------------------------------------------------------------------
   Each step's two pictures wait in the held targets, player 1's in 1 and player 2's in 2, and go up side by side in one swap.
   finished 0: the 2D of a picture whose 3D is on the chip; 1: a whole picture, which the processor finished. 0 when the host has no
   such targets, or this picture is the processor's work. */
extern "C" int port_gpu_two_hold(const unsigned int *fb, int stride_px, int w, int h, int slot, int finished)
{
    g_held.ok[slot] = 0;
    if (!card_ok() || !fb || (slot != 1 && slot != 2)) return 0;
    if (!finished) return held_compose(fb, stride_px, slot, g_card) ? 1 : 0;
    PortGpuCompose c;
    std::memset(&c, 0, sizeof c);
    c.fb = (const uint32_t *)fb;
    c.stride = stride_px;
    c.w = w;
    c.h = h;
    c.slot = slot | PORT_GPU_FINISHED;
    if (!port_host_gpu_compose(&c)) return 0;
    g_held.ok[slot] = 1;
    return 1;
}

extern "C" int port_gpu_two_show(int w, int h, const int left[4], const int right[4])
{
    if (!g_held.ok[1] || !g_held.ok[2]) return 0;
    PortGpuShow sh;
    std::memset(&sh, 0, sizeof sh);
    sh.w = w;
    sh.h = h;
    sh.slot = 1 | PORT_GPU_MORE;
    for (int i = 0; i < 4; ++i) sh.dst[i] = left[i];
    if (!port_wasm_present_held(&sh)) return 0;
    sh.slot = 2;
    for (int i = 0; i < 4; ++i) sh.dst[i] = right[i];
    return port_wasm_present_held(&sh);
}

/* whether a level's tick may stay on the chip with SmoothMotion on (walk_window). Only the PS3's host keeps pictures on its chip
   (card_ok), and it has gpu_compose / gpu_show. SM64DS_HELD=0 turns it off: the processor's way, as before, to compare. */
extern "C" int port_gpu_held_ok(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SM64DS_HELD");
        on = (e && e[0] == '0') ? 0 : 1;
    }
    return on && card_ok();
}
