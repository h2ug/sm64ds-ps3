/* port/wasm/host_ps3/spu_pool.c -- the SPUs, started once and kept: ps3_spu_run() gives each of them
   one part of a job, ps3_spu_wait() waits for all of them. */
#include <string.h>

#include <ppu-lv2.h>
#include <sys/spu.h>
#include <sys/systime.h>

#include "host.h"
#include "ps3.h"
#include "spu/job.h"

#define SPUS 5   /* a game gets six; one stays free for the system's sake */

extern const u8 spu_kernels_elf[], spu_geo_bin[];   /* build.py, spu_program */
extern const u32 spu_geo_bin_size;

static SpuSlot g_slot[SPUS] __attribute__((aligned(128)));
static sys_spu_thread_t g_thread[SPUS];
static sys_spu_group_t g_group;
static int g_spus;
static u32 g_seq;

static inline u64 ticks(void) { return __builtin_ppc_get_timebase(); }

/* how long the jobs take from the start signal to the last SPU's answer, by kind; logged at the end */
static struct { u64 ticks, worst; u32 jobs; } g_time[8];
static u64 g_started;

/* A JOB LEFT ON ITS WAY (ps3_spu_start_job): nobody has waited for it yet. Any other job, or another start, waits for it first
   (one job at a time, and the parameters are reused); what that wait said is kept, by the job's kind, for its owner's own. */
static u32 g_open;
static int g_open_ok[8];
static void open_collect(void)
{
    const u32 k = g_open;
    g_open = 0;
    if (k) g_open_ok[k] = ps3_spu_wait();
}

void ps3_spu_run(u32 kernel, u32 arg, const void *job, u32 job_size)
{
    open_collect();
    ++g_seq;
    g_started = ticks();
    for (int i = 0; i < g_spus; ++i) {
        SpuCtl *c = &g_slot[i].ctl;
        c->kernel = kernel; c->part = (u32)i; c->parts = (u32)g_spus; c->arg = arg;
        c->job_ea = (u64)(uintptr_t)job; c->job_size = job_size;
        c->geo = (u32)(uintptr_t)spu_geo_bin; c->geo_size = spu_geo_bin_size;
        __asm__ volatile("sync");
        sysSpuThreadWriteSignal(g_thread[i], 0, g_seq);
    }
}

/* 0 if an SPU did not answer within five seconds (the emulator translates a program the first time; it is not asked again) */
int ps3_spu_wait(void)
{
    const u64 end = ticks() + 5 * 79800000ull;
    u32 left = (1u << g_spus) - 1;
    meter_wait_begin();
    while (left) {
        const u64 now = ticks();
        for (int i = 0; i < g_spus; ++i)
            if ((left >> i & 1) && g_slot[i].done.done == g_seq) {
                left &= ~(1u << i);
                /* for the meter: the SPU's own count of its job (its decrementer, timebase ticks), or when its answer was seen.
                   The seen time is late for a job nobody waited for at once. */
                const u64 seen = now - g_started, own = g_slot[i].done.ticks;
                meter_spu(i, own && own <= seen ? own : seen);
            }
        if (left && now > end) {
            const int i = __builtin_ctz(left);
            host_log("[spu] SPU %d does not answer job %u (kind %u): the SPUs are left alone from here on\n", i, (unsigned)g_seq,
                     (unsigned)g_slot[i].ctl.kernel);
            g_spus = 0;
            meter_wait_end();
            return 0;
        }
    }
    meter_wait_end();
    __asm__ volatile("lwsync");
    if (g_spus) {
        const u64 took = ticks() - g_started;
        const u32 k = g_slot[0].ctl.kernel & 7;
        g_time[k].ticks += took;
        ++g_time[k].jobs;
        if (took > g_time[k].worst) g_time[k].worst = took;
    }
    return 1;
}

int ps3_spu_count(void) { return g_spus; }

void ps3_spu_start_job(u32 kernel, const void *job, u32 job_size)
{
    ps3_spu_run(kernel, 0, job, job_size);
    g_open = kernel;
}

int ps3_spu_finish_job(u32 kernel)
{
    if (g_open == kernel) open_collect();
    const int ok = g_open_ok[kernel];
    g_open_ok[kernel] = 0;
    return ok;
}

void ps3_spu_stop(void)
{
    static int stopped;
    if (!g_group || stopped) return;
    stopped = 1;
    static const char *const name[] = {[SPU_JOB_SUB] = "bottom screen", [SPU_JOB_MIX] = "sound", [SPU_JOB_BLIT] = "top screen's blit",
                                       [SPU_JOB_GEO] = "geometry"};
    for (int k = SPU_JOB_SUB; k <= SPU_JOB_GEO; ++k)
        if (g_time[k].jobs)
            host_log("[spu] %s: %u jobs, mean %.0f microseconds, worst %.0f, %.0f ms in all\n",
                     name[k], (unsigned)g_time[k].jobs,
                     (double)g_time[k].ticks / g_time[k].jobs / 79.8, (double)g_time[k].worst / 79.8,
                     (double)g_time[k].ticks / 79800.0);
    g_spus = 0;
    u32 cause, status;
    sysSpuThreadGroupTerminate(g_group, 0);
    sysSpuThreadGroupJoin(g_group, &cause, &status);
    sysSpuThreadGroupDestroy(g_group);
}

void ps3_spu_start(void)
{
    static sysSpuImage image;
    sysSpuThreadAttribute attr;
    sysSpuThreadGroupAttribute group;
    sysSpuThreadArgument arg;
    memset(g_slot, 0, sizeof g_slot);
    sysSpuInitialize(6, 0);
    s32 r = sysSpuImageImport(&image, spu_kernels_elf, 0);
    if (r) { host_log("[spu] the SPU program was refused: %08x\n", (unsigned)r); return; }
    sysSpuThreadGroupAttributeInitialize(group);
    sysSpuThreadGroupAttributeName(group, "sm64ds");
    r = sysSpuThreadGroupCreate(&g_group, SPUS, 100, &group);
    if (r) { host_log("[spu] no thread group: %08x\n", (unsigned)r); return; }
    for (int i = 0; i < SPUS; ++i) {
        sysSpuThreadAttributeInitialize(attr);
        sysSpuThreadAttributeName(attr, "kernel");
        sysSpuThreadArgumentInitialize(arg);
        arg.arg0 = (u64)(uintptr_t)&g_slot[i];
        r = sysSpuThreadInitialize(&g_thread[i], g_group, (u32)i, &image, &attr, &arg);
        if (r) { host_log("[spu] thread %d: %08x\n", i, (unsigned)r); return; }
    }
    r = sysSpuThreadGroupStart(g_group);
    if (r) { host_log("[spu] the group does not start: %08x\n", (unsigned)r); return; }
    g_spus = SPUS;
    /* the start-up test, and what one job's round trip costs */
    u64 t = 0;
    for (int n = 0; n <= 100; ++n) {
        if (n == 1) t = ticks();
        ps3_spu_run(SPU_JOB_PING, 1000, NULL, 0);
        if (!ps3_spu_wait()) return;
    }
    t = ticks() - t;
    int bad = 0;
    for (int i = 0; i < SPUS; ++i) bad += g_slot[i].done.result != 1000u + (u32)i;
    host_log("[spu] %d SPUs %s; a job for all of them and back: %.1f microseconds\n", SPUS,
             bad ? "ANSWER WRONGLY" : "answer", (double)t / 100.0 / 79.8);
    if (bad) g_spus = 0;
}

/* port/ntr/ppu_sub.cpp, spu_rows: the bottom screen's rows. */
static SubJob g_subjob __attribute__((aligned(128)));

/* the words into g_subjob; 0 if they cannot be a job */
static int sub_job_take(u32 at, u32 n)
{
    SubJob *j = &g_subjob;
    if (!g_spus || n != SJ_WORDS || !mem_ok(at, 4ull * n)) return 0;
    for (u32 i = 0; i < n; ++i) j->w[i] = ld32(at + 4 * i);
    j->mem_end = (u64)(uintptr_t)g_inst.w2c_memory.data_end;
    return (j->mem_end & 15) == 0;   /* the SPUs' transfers count on it */
}

/* the same job, left on its way: port_spu_sub_wait takes it (ntr/ppu_sub.cpp, SubPend) */
u32 w2c_port_spu_sub_start(struct w2c_port *p, u32 at, u32 n)
{
    (void)p;
    open_collect();
    g_open_ok[SPU_JOB_SUB] = 0;
    if (!sub_job_take(at, n)) return 0;
    ps3_spu_start_job(SPU_JOB_SUB, &g_subjob, sizeof g_subjob);
    return 1;
}

u32 w2c_port_spu_sub_wait(struct w2c_port *p) { (void)p; return (u32)ps3_spu_finish_job(SPU_JOB_SUB); }

u32 w2c_port_spu_sub(struct w2c_port *p, u32 at, u32 n)
{
    static SubJob job __attribute__((aligned(128)));
    (void)p;
    open_collect();
    if (!g_spus || n != SJ_WORDS) return 0;
    if (!mem_ok(at, 4ull * n)) return 0;
    for (u32 i = 0; i < n; ++i) job.w[i] = ld32(at + 4 * i);
    job.mem_end = (u64)(uintptr_t)g_inst.w2c_memory.data_end;
    if (job.mem_end & 15) return 0;   /* the SPUs' transfers count on it */
    ps3_spu_run(SPU_JOB_SUB, 0, &job, sizeof job);
    return (u32)ps3_spu_wait();
}

/* port/hal/message_compositor.cpp: the top screen's blit, as BlitJob's w. The parts it was cut into (each left its
   counts at its line of BJ_COUNTS), or 0: not done, nothing to read (the module then does it all itself). */
u32 w2c_port_spu_blit(struct w2c_port *p, u32 at, u32 n)
{
    static BlitJob job __attribute__((aligned(128)));
    (void)p;
    open_collect();
    if (!g_spus || n != BJ_WORDS || !mem_ok(at, 4ull * n)) return 0;
    for (u32 i = 0; i < n; ++i) job.w[i] = ld32(at + 4 * i);
    const u32 *w = job.w;
    const u64 plane = 192ull * 256 * 8, stride = w[BJ_STRIDE];
    /* blit.c's buffers: a host row of at most 1536 pixels; every host row the table names inside the picture */
    if (w[BJ_SX] < 1 || 256ull * w[BJ_SX] > 1536 || 256ull * w[BJ_SX] > stride || !mem_ok(w[BJ_CELLS], plane) ||
        !mem_ok(w[BJ_ROWY], 193 * 4) || !mem_ok(w[BJ_COUNTS], 16ull * (u32)g_spus) || (w[BJ_COUNTS] & 15))
        return 0;
    const u32 last = ld32(w[BJ_ROWY] + 192 * 4);   /* host rows 0 .. last */
    if (!mem_ok(w[BJ_FB], 4ull * stride * last) || (w[BJ_BM] && !mem_ok(w[BJ_BM], stride * last))) return 0;
    for (u32 i = 0; i < 192; ++i)
        if ((int32_t)ld32(w[BJ_ROWY] + 4 * i) < 0 || ld32(w[BJ_ROWY] + 4 * i) > ld32(w[BJ_ROWY] + 4 * i + 4)) return 0;
    if (w[BJ_TICK] && (!mem_ok(w[BJ_TICK], plane) || ((w[BJ_TICK] - w[BJ_CELLS]) & 15))) return 0;
    job.mem_end = (u64)(uintptr_t)g_inst.w2c_memory.data_end;
    if (job.mem_end & 15) return 0;
    ps3_spu_run(SPU_JOB_BLIT, 0, &job, sizeof job);
    return ps3_spu_wait() ? (u32)g_spus : 0;
}

/* port/hal/sdat/mixer.cpp: stretches of the mix, as MixJobWords' w. n = 0 only asks whether there are SPUs. */
u32 w2c_port_spu_mix(struct w2c_port *p, u32 at, u32 n, u32 stretches)
{
    static MixJobWords job __attribute__((aligned(128)));
    (void)p;
    open_collect();
    if (!g_spus) return 0;
    if (!n) return 1;
    if (n > MIX_MAX_WORDS || !mem_ok(at, 4ull * n)) return 0;
    for (u32 i = 0; i < n; ++i) job.w[i] = ld32(at + 4 * i);
    /* every stretch inside what was sent, with an output in the module's memory */
    for (u32 s = 0, i = 0; s < stretches; ++s) {
        if (i + 3 > n) return 0;
        const u32 out = job.w[i], frames = job.w[i + 1], nv = job.w[i + 2];
        if (nv > MIX_MAX_VOICES || frames > MIX_MAX_FRAMES || (out & 3) || !mem_ok(out, 4ull * frames)) return 0;
        i += 3 + nv * MIX_VOICE_WORDS;
        if (i > n) return 0;
    }
    job.stretches = stretches;
    job.words = n;
    job.mem_end = (u64)(uintptr_t)g_inst.w2c_memory.data_end;
    if (job.mem_end & 15) return 0;
    ps3_spu_run(SPU_JOB_MIX, 0, &job, (16 + 4 * n + 15) & ~15u);
    return (u32)ps3_spu_wait();
}
