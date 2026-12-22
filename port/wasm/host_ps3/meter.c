/* port/wasm/host_ps3/meter.c -- how busy each of the console's processors is, for the on-screen meter
   (the module asks through port_core_meter, port/tests/walk_window.cpp draws it under the fps counter).

   - The PPU threads: the main thread (the game, all its fibers), the second worker of run_parallel ("raster") and the
     sound thread. Busy = the window's length less the time the thread is known to wait: the main thread's waits are
     marked by meter_wait_begin/end around every place it blocks or spins (the game's own sleep, the screen swap, the
     chip's label, the SPUs' answer, the other worker's end); the two others mark their work instead.
   - The SPUs: each one from the start signal to the moment its answer is seen (spu_pool.c polls them all).
   - The RSX: a report's time stamp at both ends of every command batch handed to the chip (meter_flush, used in
     place of rsxFlushBuffer). A batch is busy from when the chip reaches its start (or finishes the one before)
     to its end. The reports are read once a window; a batch not finished yet is counted in the next one.

   The times are the timebase (79.8 MHz) on the PPU and the chip's nanoseconds on the RSX. */
#include <string.h>

#include <ppu-lv2.h>
#include <rsx/rsx.h>
#include <sys/systime.h>

#include "host.h"
#include "ps3.h"

static inline u64 ticks(void) { return __builtin_ppc_get_timebase(); }

/* ------------------------------------------------------------------------------------------------ PPU threads */
static u64 g_wait[METER_THREADS];      /* main: ticks waited; others: ticks worked; summed since the start */
static u64 g_since[METER_THREADS];     /* the main thread's wait that is going on, 0 if none */
static int g_depth;                    /* nested waits on the main thread count once */

void meter_wait_begin(void)
{
    if (!g_depth++) g_since[METER_MAIN] = ticks();
}

void meter_wait_end(void)
{
    if (g_depth > 0 && !--g_depth) {
        g_wait[METER_MAIN] += ticks() - g_since[METER_MAIN];
        g_since[METER_MAIN] = 0;
    }
}

void meter_work(int thread, u64 from, u64 to)
{
    if (thread > METER_MAIN && thread < METER_THREADS && to > from) __sync_fetch_and_add(&g_wait[thread], to - from);
}

/* ------------------------------------------------------------------------------------------------ SPUs */
static u64 g_spu[METER_SPUS];

void meter_spu(int spu, u64 ticks_busy)
{
    if (spu >= 0 && spu < METER_SPUS) g_spu[spu] += ticks_busy;
}

/* ------------------------------------------------------------------------------------------------ RSX */
/* Batch b's start stamp is report 2*(b % SLOTS) + BASE, its end the next one. A batch is open from the flush before
   it to its own flush, so its start stamp goes in first and reaches the chip with its commands. */
#define REPORT_BASE 512
#define SLOTS 64
static u32 g_open, g_read;             /* batches: the one being written, the oldest not read yet */
static int g_rsx_on = -1;              /* -1 not started, 0 off (no room or a stamp that makes no sense), 1 on */
static u64 g_rsx_busy, g_rsx_last_end; /* nanoseconds */

static void rsx_harvest(void);

static void stamp(gcmContextData *c, u32 index)
{
    /* NV4097_GET_REPORT of type 1 (ZPASS_PIXEL_CNT): every report carries the chip's time; only that is read.
       (rsxSetTimeStamp in this PSL1GHT leaves its argument word unwritten.) */
    gcmGetReportDataAddress(index)->timer = 0;
    __sync_synchronize();
    c->current[0] = (1u << 18) | 0x1800u;   /* one word for method 0x1800 */
    c->current[1] = 0x01000000u | (index << 4);
    c->current += 2;
}

void meter_flush(gcmContextData *c)
{
    if (g_rsx_on < 0) {
        g_rsx_on = 1;
        if (ps3_room(8)) stamp(c, REPORT_BASE + 2 * (g_open % SLOTS));
        else g_rsx_on = 0;
    }
    if (g_rsx_on > 0 && g_open - g_read >= SLOTS / 2) rsx_harvest();   /* the meter is not shown: keep the ring going */
    if (g_rsx_on > 0 && g_open - g_read >= SLOTS - 1) g_rsx_on = 0;   /* the chip is that far behind: give up */
    if (g_rsx_on > 0 && ps3_room(8)) {
        stamp(c, REPORT_BASE + 2 * (g_open % SLOTS) + 1);
        rsxFlushBuffer(c);
        ++g_open;
        if (ps3_room(8)) stamp(c, REPORT_BASE + 2 * (g_open % SLOTS));   /* goes with the next batch */
        return;
    }
    rsxFlushBuffer(c);
}

/* the start stamp once more: the later one is what the report keeps */
void meter_restart(gcmContextData *c)
{
    if (g_rsx_on > 0 && ps3_room(8)) stamp(c, REPORT_BASE + 2 * (g_open % SLOTS));
}

static void rsx_harvest(void)
{
    for (; g_rsx_on > 0 && g_read != g_open; ++g_read) {
        const u32 i = REPORT_BASE + 2 * (g_read % SLOTS);
        const u64 a = gcmGetReportDataAddress(i)->timer, b = gcmGetReportDataAddress(i + 1)->timer;
        if (!a || !b) break;   /* the chip is not there yet */
        if (b < a) continue;
        const u64 from = a > g_rsx_last_end ? a : g_rsx_last_end;
        if (b > from) g_rsx_busy += b - from;
        if (b > g_rsx_last_end) g_rsx_last_end = b;
    }
}

/* ------------------------------------------------------------------------------------------------ the window */
/* out[]: tenths of a percent, METER_VALUES of them (main, raster, sound, SPU 0..4, RSX; 0xFFFFFFFF where not known),
   over the time since the last call. Returns how many it filled; 0 the first time (no window yet). */
u32 w2c_port_core_meter(struct w2c_port *p, u32 at, u32 n)
{
    static u64 t0, w0[METER_THREADS], s0[METER_SPUS], r0, rt0;
    (void)p;
    if (n < METER_VALUES || !mem_ok(at, 4ull * METER_VALUES)) return 0;
    rsx_harvest();
    const u64 now = ticks();
    u64 w[METER_THREADS];
    memcpy(w, (const void *)g_wait, sizeof w);
    if (g_since[METER_MAIN] && g_depth) w[METER_MAIN] += now - g_since[METER_MAIN];   /* a wait going on now */
    const u64 rnow = g_rsx_last_end;
    u32 v[METER_VALUES];
    int ok = t0 != 0;
    const double span = (double)(now - t0);
    for (int k = 0; k < METER_THREADS; ++k) {
        const double d = (double)(w[k] - w0[k]) / span;
        const double busy = k == METER_MAIN ? 1.0 - d : d;
        v[k] = busy <= 0 ? 0 : busy >= 1 ? 1000 : (u32)(busy * 1000 + 0.5);
    }
    for (int s = 0; s < METER_SPUS; ++s) {
        const double busy = s < ps3_spu_count() || g_spu[s] != s0[s] ? (double)(g_spu[s] - s0[s]) / span : -1;
        v[METER_THREADS + s] = busy < 0 ? 0xFFFFFFFFu : busy >= 1 ? 1000 : (u32)(busy * 1000 + 0.5);
    }
    /* the chip's own clock for its window: from the last batch end read before to the last one read now */
    if (g_rsx_on > 0 && rt0 && rnow > rt0) {
        const double busy = (double)(g_rsx_busy - r0) / (double)(rnow - rt0);
        v[METER_THREADS + METER_SPUS] = busy >= 1 ? 1000 : (u32)(busy * 1000 + 0.5);
    } else
        v[METER_THREADS + METER_SPUS] = 0xFFFFFFFFu;
    if (rnow > rt0) { rt0 = rnow; r0 = g_rsx_busy; }
    t0 = now;
    memcpy(w0, w, sizeof w);
    memcpy(s0, g_spu, sizeof s0);
    if (!ok) return 0;
    for (int k = 0; k < METER_VALUES; ++k) st32(at + 4 * (u32)k, v[k]);
    return METER_VALUES;
}
