/* port/wasm/host/gpu_host.cpp -- the 3D picture on the host's graphics chip.
 *
 * Takes the place of hal/gpu_raster.cpp (Direct3D 11) behind the same seam, gx_set_gpu_opaque in
 * ntr/gx.h: gx_render offers a frame, and answer 2 means it was drawn whole. The host does the
 * drawing from the triangle list as it lies in memory (port_host.h, gpu_draw), so nothing is
 * built twice; this file only says where things are. What the host can't do it refuses, and
 * gx_render draws that frame itself. */
#include <cstddef>
#include <cstring>

#include "ntr/gx.h"
#include "port_host.h"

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

int backend(const ntr::GxGpuFrame *f)
{
    /* no picture held on the card, no grids, nothing left pending */
    if (!f || f->planes || f->settle || f->finish || f->probe_grids || f->probe_defer) return 0;
    if (f->probe) return f->full_ok ? 2 : 0;
    if (!f->full_ok || f->ngrids) return 0;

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
    if (!port_host_gpu_draw(&g)) return 0;
    if (f->late && f->pre_read) f->pre_read(f->pre_arg);   /* the clears, while the chip works */
    port_host_gpu_read(f->fb, f->cover);
    return f->full_ok == 2 || f->out ? 2 : 1;
}

}  // namespace

extern "C" void port_gpu_raster_configure(void)
{
    if (port_host_gpu_ready()) ntr::gx_set_gpu_opaque(&backend);
}
