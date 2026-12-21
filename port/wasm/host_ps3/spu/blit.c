/* port/wasm/host_ps3/spu/blit.c -- the top screen's blit on an SPU (port/hal/message_compositor.cpp, the
   final blit with the 3D held on the graphics chip): each drawn cell of engine A's 256x192 plane is written
   into the picture as its block of pixels, marked in front of or behind the 3D, and into the brightness mask;
   the plane is copied to the tick's copy on the way. The same writes as the main processor's loop. The rows go
   in fours, and only fours with a row named in BJ_ROWS; the parts take them in turn, because what is drawn sits
   together (the counters at the top, a box at the bottom). A DS row's host rows belong to it alone. */
#include <spu_intrinsics.h>
#include <spu_mfcio.h>

#include "job.h"
#include "kernel.h"

#define ROW_BYTES 2048u              /* 256 cells of 8 bytes: color, hit, owner, prio, msgcur */
#define ROWS_AT_ONCE 4
#define MAX_STRIDE 1536              /* pixels a host row, at most */
static BlitJob job __attribute__((aligned(128)));
typedef char blit_fits[ROWS_AT_ONCE * ROW_BYTES + 16 + MAX_STRIDE * 4 + 16 + MAX_STRIDE + 16 + 800 + 256 * 5 <= ARENA_SIZE ? 1 : -1];

static inline uint64_t host_ea(uint32_t a, uint32_t n) { return job.mem_end - a - n; }

void blit_run(uint64_t job_ea, uint32_t part, uint32_t parts)
{
    dma_get(&job, job_ea, sizeof job);
    const uint32_t *w = job.w;

    /* the shared buffer: the cells of some rows, a span of one host row of the picture and of the mask, the row table */
    uint8_t *const cells_mem = arena;
    uint8_t *const fb_mem = cells_mem + ROWS_AT_ONCE * ROW_BYTES + 16;
    uint8_t *const bm_mem = fb_mem + MAX_STRIDE * 4 + 16;
    uint8_t *const rowy_mem = bm_mem + MAX_STRIDE + 16;
    /* a DS row's drawn cells: the pixel word and the mask bits (0: not drawn; a drawn cell always has 8 or 16) */
    uint32_t *const pix = (uint32_t *)(rowy_mem + 800);
    uint8_t *const mbits = rowy_mem + 800 + 256 * 4;

    int rowy[193];
    {
        const uint64_t ea = host_ea(w[BJ_ROWY], 193 * 4);
        uint8_t *p = rowy_mem + (ea & 15);
        dma_get(p, ea, 193 * 4);
        for (int i = 0; i <= 192; ++i) rowy[i] = *(const int32_t *)(p + 193 * 4 - 4 - i * 4);
    }
    const int sx = (int)w[BJ_SX], honour3d = (int)w[BJ_HONOUR3D], p3d = (int32_t)w[BJ_P3D];
    const uint32_t stride = w[BJ_STRIDE], bm = w[BJ_BM], first = w[BJ_FIRST], owner_obj = w[BJ_OWNER_OBJ];
    const uint32_t front_tag = w[BJ_FRONT] << 24, behind_tag = w[BJ_BEHIND] << 24;

    uint32_t hits = 0, behind = 0;
    uint32_t turn = 0;
    for (int base = 0; base < 192; base += ROWS_AT_ONCE) {
        const int rows = ROWS_AT_ONCE;
        const uint32_t todo = (w[BJ_ROWS + (base >> 5)] >> (base & 31)) & ((1u << ROWS_AT_ONCE) - 1);
        if (!todo || turn++ % parts != part) continue;
        const uint32_t n = (uint32_t)rows * ROW_BYTES, at = w[BJ_CELLS] + (uint32_t)base * ROW_BYTES;
        const uint64_t ea = host_ea(at, n);
        uint8_t *const p = cells_mem + (ea & 15);
        dma_get(p, ea, n);
        if (w[BJ_TICK]) dma_put(p, host_ea(w[BJ_TICK] + (uint32_t)base * ROW_BYTES, n), n);   /* same line offset: checked by the caller */
        for (int r = 0; r < rows; ++r) {
            const int y = base + r;
            if (!((todo >> r) & 1)) continue;
            int xlo = 256, xhi = -1;
            for (int x = 0; x < 256; ++x) {
                const uint8_t *c = p + n - 8 - (uint32_t)(r * (int)ROW_BYTES + x * 8);   /* backwards: byte k at c[7 - k] */
                if (!c[7 - 4]) { mbits[x] = 0; continue; }
                ++hits;
                const uint32_t color = *(const uint32_t *)(c + 4);
                const uint32_t owner = c[7 - 5], prio = c[7 - 6];
                const int is_behind = honour3d && (owner == owner_obj ? (int)prio > p3d : (int)prio >= p3d);
                if (is_behind) behind = 1;
                const uint32_t bmv = bm && ((first >> (owner & 31)) & 1) ? 4u : 0u;
                pix[x] = (color & 0x00FFFFFFu) | (is_behind ? behind_tag : front_tag);
                mbits[x] = (uint8_t)(bmv | (is_behind ? 16u : 8u));
                if (x < xlo) xlo = x;
                xhi = x;
            }
            if (xhi < 0) continue;
            const int hy0 = rowy[y], hy1 = rowy[y + 1];
            const uint32_t hx_lo = (uint32_t)(xlo * sx), span = (uint32_t)((xhi + 1 - xlo) * sx);
            if (!span || span > MAX_STRIDE) continue;
            for (int hy = hy0; hy < hy1; ++hy) {
                /* the picture's pixels hx_lo .. hx_lo + span of host row hy: pixel i at the block's end less 4 (i + 1) */
                const uint32_t fa = w[BJ_FB] + ((uint32_t)hy * stride + hx_lo) * 4u, fn = span * 4u;
                const uint64_t fea = host_ea(fa, fn);
                uint8_t *const f = fb_mem + (fea & 15);
                dma_get(f, fea, fn);
                uint8_t *m = 0;
                uint64_t mea = 0;
                if (bm) {
                    mea = host_ea(bm + (uint32_t)hy * stride + hx_lo, span);
                    m = bm_mem + (mea & 15);
                    dma_get(m, mea, span);
                }
                for (int x = xlo; x <= xhi; ++x) {
                    if (!mbits[x]) continue;
                    for (int dx = 0; dx < sx; ++dx) {
                        const uint32_t i = (uint32_t)((x - xlo) * sx + dx);
                        *(uint32_t *)(f + fn - 4 - 4 * i) = pix[x];
                        if (m) {
                            uint8_t *b = m + span - 1 - i;
                            *b = (uint8_t)((*b & 3u) | mbits[x]);
                        }
                    }
                }
                dma_put(f, fea, fn);
                if (m) dma_put(m, mea, span);
            }
        }
    }
    static uint32_t counts[4] __attribute__((aligned(16)));
    counts[3] = hits; counts[2] = behind; counts[1] = 0; counts[0] = 0;   /* backwards: word 0 at the end */
    dma_put(counts, host_ea(w[BJ_COUNTS] + part * 16, 16), 16);
}
