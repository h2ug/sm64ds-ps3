/* port/wasm/host_ps3/prof.c -- where the main thread's time goes, on the console itself.
 *
 * build.py --profile numbers every function of the module's C at its start and end and links this
 * in. Each entry and return charges the time since the one before to whatever was running. The
 * numbers go to the log with their ticks; port/wasm/debug/prof_report.py puts names to them. Time
 * in the host's own functions and in waits counts for the module function that called.
 *
 * SM64DS_PS3_PROF="name:from-to,..." counts pictures shown (at most 8 windows). Only the thread
 * that shows the pictures is measured. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "ps3.h"

#define FNS 32768u
#define OUTSIDE (FNS - 1)   /* before the first mark of a window */

static struct { u64 ticks; u32 calls; } g_fn[FNS];
static u64 g_owner;        /* r13 of the measured thread, 0 while no window is open */
static u32 g_cur = OUTSIDE;
static u64 g_last, g_start;

static inline u64 thread_id(void) { register u64 r13 __asm__("r13"); return r13; }
static inline u64 ticks(void) { return __builtin_ppc_get_timebase(); }

static inline void charge(u32 next)
{
    g_fn[g_cur].ticks += ticks() - g_last;
    g_cur = next;
    g_last = ticks();      /* the bookkeeping itself is charged to nothing */
}

/* at the start of a function: returns what was running, which the end hands back. No stack, as the
   module's coroutines switch under it. */
unsigned ps3_prof_in(unsigned fn)
{
    const u32 up = g_cur;
    if (g_owner == thread_id()) {
        charge(fn);
        ++g_fn[fn].calls;
    }
    return up;
}

void ps3_prof_out(unsigned up)
{
    if (g_owner == thread_id()) charge(up);
}

static void dump(const char *name, u32 pictures)
{
    const u64 all = ticks() - g_start;
    host_log("[prof] window %s: %u pictures, %llu ticks, timebase 79800000\n", name, (unsigned)pictures,
             (unsigned long long)all);
    for (u32 i = 0; i < FNS; ++i)
        if (g_fn[i].ticks > all / 5000)
            host_log("[prof] %u %llu %u\n", (unsigned)i, (unsigned long long)g_fn[i].ticks, (unsigned)g_fn[i].calls);
    host_log("[prof] end %s\n", name);
    host_log_sync();
}

/* from flip() (port_ps3.c), once for every picture shown */
void ps3_prof_picture(u32 picture)
{
    static struct { char name[16]; u32 from, to; } win[8];
    static int n = -1, on = -1;
    if (n < 0) {
        const char *e = getenv("SM64DS_PS3_PROF");
        n = 0;
        while (e && n < 8 && sscanf(e, "%15[^:]:%u-%u", win[n].name, &win[n].from, &win[n].to) == 3) {
            ++n;
            e = strchr(e, ',');
            if (e) ++e;
        }
    }
    if (picture % 60 == 0) {   /* a console that freezes leaves the log as far as here */
        host_log("[prof] at picture %u\n", (unsigned)picture);
        host_log_sync();
    }
    if (on >= 0 && picture >= win[on].to) {
        g_owner = 0;
        dump(win[on].name, win[on].to - win[on].from);
        on = -1;
    }
    for (int i = 0; on < 0 && i < n; ++i)
        if (picture >= win[i].from && picture < win[i].to) {
            on = i;
            memset(g_fn, 0, sizeof g_fn);
            g_cur = OUTSIDE;
            g_start = g_last = ticks();
            g_owner = thread_id();
        }
}
