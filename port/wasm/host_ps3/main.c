/* port/wasm/host_ps3/main.c -- start the module on a PS3; log, traps, fibers, threads, exit.
 *
 * The module sees the program's own folder (USRDIR) as "/": the extracted assets, settings,
 * save/. Two files there are the host's:
 *
 *   sm64ds.log   everything the program says, also on the console's TTY. Places in the code
 *                are bare addresses: port/wasm/debug/ps3_names.py puts names to them. The
 *                log of the run before is sm64ds.log.old.
 *   options.txt  optional, for tests: KEY=VALUE lines that stand for the environment a desktop
 *                program has (SM64DS_*, SM64_HOST_*: host_common/testaid.c). '#' starts a
 *                comment. SM64_HOST_TRACE=1 logs file opens and fiber switches. */
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ppu-asm.h>
#include <ppu-lv2.h>
#include <sys/process.h>
#include <sys/sem.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <sys/tty.h>
#include <sysutil/sysutil.h>

#include "first.h"
#include "host.h"
#include "ps3.h"
#include "testaid.h"
#include "wasm-rt.h"

/* The game does not run on this stack but on one of its own (fiber 0). */
SYS_PROCESS_PARAM(1001, 0x40000);

w2c_sm64 g_inst;
int g_trace;
static struct w2c_port g_port;
static struct w2c_wasi__snapshot__preview1 g_wasi;
char g_ps3_dir[512];

/* ------------------------------------------------------------------------ log */
static int g_log = -1;

static void say(const void *text, size_t n)
{
    u32 done;
    sysTtyWrite(1, text, (u32)n, &done);
    if (g_log >= 0 && write(g_log, text, n) < 0) g_log = -1;
}

static void log_open(void)
{
    char now[600], old[600];
    snprintf(now, sizeof now, "%s/sm64ds.log", g_ps3_dir);
    snprintf(old, sizeof old, "%s/sm64ds.log.old", g_ps3_dir);
    unlink(old);
    rename(now, old);
    g_log = open(now, O_WRONLY | O_CREAT | O_TRUNC, 0666);
}

static void vlog(const char *fmt, va_list ap)
{
    char b[2300];
    int n = vsnprintf(b, sizeof b, fmt, ap);
    if (n > 0) say(b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
}

void host_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
}

void host_console(int fd, const void *text, size_t n)
{
    (void)fd;
    say(text, n);
}

void host_log_sync(void)
{
    if (g_log >= 0) fsync(g_log);
}

/* ---------------------------------------------------------------------- clocks */
uint64_t host_clock_ns(int realtime)
{
    static u64 hz;
    if (realtime) {
        u64 sec = 0, nsec = 0;
        sysGetCurrentTime(&sec, &nsec);
        return sec * 1000000000ull + nsec;
    }
    if (!hz) hz = sysGetTimebaseFrequency();
    u64 t = __gettime();
    return t / hz * 1000000000ull + t % hz * 1000000000ull / hz;
}

static double g_slept;   /* ms, all of them: the speed test takes the game's pacing out of its work */

void host_sleep_ns(uint64_t ns)
{
    u64 t = host_clock_ns(0);
    meter_wait_begin();
    for (; ns >= 1000000000ull; ns -= 1000000000ull) sysUsleep(1000000);
    if (ns >= 1000) sysUsleep((u32)(ns / 1000));
    else sysThreadYield();
    meter_wait_end();
    g_slept += (double)(host_clock_ns(0) - t) / 1e6;
}

double host_slept_ms(void) { return g_slept; }

/* ------------------------------------------------------------------ end of the run */
const char *host_place(const void *pc, char *buf, size_t cap)
{
    snprintf(buf, cap, "0x%08x", (unsigned)(uintptr_t)pc);
    return buf;
}

/* Every frame starts with the address of the one that called it, and a function's return
   address is in its caller's frame. */
static const u64 *up_one(const u64 *frame)
{
    const u64 *up = frame ? (const u64 *)(uintptr_t)frame[0] : NULL;
    return up > frame && ((uintptr_t)up & 15) == 0 ? up : NULL;
}

__attribute__((noinline)) const void *host_caller(int up)
{
    const u64 *f = __builtin_frame_address(0);
    for (int i = 0; f && i < up + 2; ++i) f = up_one(f);
    return f ? (const void *)(uintptr_t)f[2] : NULL;
}

static int g_cur;   /* the fiber that runs */

static __attribute__((noinline)) void backtrace_here(void)
{
    const u64 *f = __builtin_frame_address(0);
    host_log("[host] called from (fiber %d; names: port/wasm/debug/ps3_names.py):", g_cur);
    for (int i = 0; i < 48 && (f = up_one(f)); ++i)
        if (f[2]) host_log("%s 0x%08x", i % 8 ? "" : "\n[host]  ", (unsigned)f[2]);
    host_log("\n");
}

static __attribute__((noreturn)) void leave(int code)
{
    ps3_shutdown();
    if (g_log >= 0) {
        fsync(g_log);
        close(g_log);
        g_log = -1;
    }
    sysProcessExit(code);
    for (;;) sysUsleep(1000000);
}

static __attribute__((noreturn)) void stop(const char *what)
{
    static int again;
    if (again++) leave(72);
    backtrace_here();
    if (g_log >= 0) fsync(g_log);
    if (!speed_end(what)) ps3_dialog(what);
    leave(71);
}

/* wasm-rt-impl.c is built with WASM_RT_TRAP_HANDLER=host_trap: a trap reports here, with the
   faulting stack still in place. */
void host_trap(wasm_rt_trap_t code)
{
    char b[200];
    host_log("\n[host] wasm trap: %s\n", wasm_rt_strerror(code));
    snprintf(b, sizeof b, "The game stopped: %s.\nsm64ds.log says where.", wasm_rt_strerror(code));
    stop(b);
}

void host_fatal(const char *fmt, ...)
{
    char b[700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    host_log("\n[host] fatal: %s\n", b);
    stop(b);
}

static void fibers_report(void);
static void par_report(void);

void host_exit(int code)
{
    fibers_report();
    rsx_gx_report();
    par_report();
    u32 left;
    ps3_memory(NULL, &left);
    host_log("[ps3] memory: the program's data and heap came to %u MB; %u MB are free\n", (unsigned)ps3_heap_mb(), (unsigned)(left >> 20));
    host_log("[ps3] the program ends (%d)\n", code);
    speed_end(code ? "the game ended with an error" : NULL);
    ps3_spu_stop();
    leave(code);
}

/* ------------------------------------------------------------------ the module's registers
 * Its code finds the end of its memory in r14 and its stack pointer in r15 (w2c_ps3.h). Each
 * thread and each coroutine that enters it has to have them set. A --checked build keeps the
 * stack pointer in the instance instead, so that one is set as well. */
static inline void module_registers(u32 sp)
{
    __asm__ volatile("mr 14,%0\n\tmr 15,%1" : : "r"((u64)(uintptr_t)g_inst.w2c_memory.data_end), "r"((u64)sp));
}

/* ------------------------------------------------------------------------ fibers
 * port_host.h: fiber 0 is the thread the module started on. Each fiber gets a native stack
 * (the C code wasm2c made runs on it) and keeps its own wasm __stack_pointer (its shadow
 * stack, which the module allocated). fiber.S does the switch. */
#define MAX_FIBERS 16
#define FIBER_NATIVE_STACK (256u << 10)   /* the most ever used is 29 KB; switches check it */
#define PAINT 0x5AFE57AC5AFE57ACull   /* unused stack, to see how much was ever needed */

extern void fiber_swap(u64 *from, u64 to);
extern void fiber_first(void);

typedef struct {   /* what fiber_swap leaves on a stack */
    u64 back, cr, lr, system[3], args[8];
    u64 r2, r14[18], f14[18], vrsave;
    u64 v20[24];
} FiberFrame;

typedef struct {
    int used;
    u64 ctx;
    u64 *stack;
    u32 entry, arg, sp;
} HostFiber;

static HostFiber g_fib[MAX_FIBERS];

static void fiber_main(void)
{
    HostFiber *f = &g_fib[g_cur];
    if (!g_cur) {
        w2c_sm64_0x5Fstart(&g_inst);
        host_exit(0);
    }
    wasm_rt_funcref_table_t *t = &g_inst.w2c_0x5F_indirect_function_table;
    u32 slot = f->entry - SM64_TABLE_BIAS;   /* a function pointer is slot + bias */
    if (slot >= t->size || !t->data[slot].func)
        host_fatal("fiber %d: entry 0x%08x is not a function", g_cur, (unsigned)f->entry);
    wasm_rt_funcref_t *fr = &t->data[slot];
    ((void (*)(void *, u32))fr->func)(fr->module_instance, f->arg);
    host_fatal("fiber %d's start routine returned (on Windows that ends its thread)", g_cur);
}

static int fiber_make(int i, u32 entry, u32 arg, u32 sp)
{
    HostFiber *f = &g_fib[i];
    memset(f, 0, sizeof *f);
    f->stack = memalign(16, FIBER_NATIVE_STACK);
    if (!f->stack) return 0;
    for (u32 k = 0; k < FIBER_NATIVE_STACK / 8; ++k) f->stack[k] = PAINT;
    /* the outermost frame, with no caller, and under it what fiber_swap takes back */
    u64 *top = f->stack + FIBER_NATIVE_STACK / 8 - 32;
    FiberFrame *s = (FiberFrame *)top - 1;
    memset(s, 0, sizeof *s + 32 * 8);
    s->back = (u64)(uintptr_t)top;
    s->r14[0] = (u64)(uintptr_t)g_inst.w2c_memory.data_end;   /* r14 and r15: module_registers */
    s->r14[1] = sp;
    s->r14[2] = (u64)(uintptr_t)fiber_main;                   /* r16: its descriptor */
    top[2] = (u64)(uintptr_t)host_code(fiber_first);    /* where fiber_swap "returns" to */
    f->ctx = (u64)(uintptr_t)s;
    f->entry = entry;
    f->arg = arg;
    f->sp = sp;
    f->used = 1;
    return 1;
}

u32 w2c_port_fiber_create(struct w2c_port *p, u32 entry, u32 arg, u32 stack_top)
{
    (void)p;
    for (int i = 1; i < MAX_FIBERS; ++i) {
        if (g_fib[i].used) continue;
        if (!fiber_make(i, entry, arg, stack_top)) return 0;
        if (g_trace) host_log("[host] fiber_create -> %d (entry 0x%08x, stack top 0x%x)\n", i, (unsigned)entry, (unsigned)stack_top);
        return (u32)i;
    }
    return 0;
}

void w2c_port_fiber_switch(struct w2c_port *p, u32 id)
{
    (void)p;
    if (id >= MAX_FIBERS || !g_fib[id].used) host_fatal("fiber_switch to unknown fiber %u", (unsigned)id);
    if ((int)id == g_cur) return;
    HostFiber *from = &g_fib[g_cur];
    HostFiber *to = &g_fib[id];
    if (from->stack[0] != PAINT) host_fatal("fiber %d ran out of its %u KB of stack", g_cur, FIBER_NATIVE_STACK >> 10);
    from->sp = g_inst.w2c_0x5F_stack_pointer;
    g_inst.w2c_0x5F_stack_pointer = to->sp;
    g_cur = (int)id;
    fiber_swap(&from->ctx, to->ctx);
}

void w2c_port_fiber_delete(struct w2c_port *p, u32 id)
{
    (void)p;
    if (id == 0 || id >= MAX_FIBERS || !g_fib[id].used) return;
    if ((int)id == g_cur) host_fatal("fiber_delete of the running fiber %u", (unsigned)id);
    free(g_fib[id].stack);
    memset(&g_fib[id], 0, sizeof g_fib[id]);
}

static void fibers_report(void)
{
    for (int i = 0; i < MAX_FIBERS; ++i) {
        if (!g_fib[i].used) continue;
        u32 k = 0;
        while (k < FIBER_NATIVE_STACK / 8 && g_fib[i].stack[k] == PAINT) ++k;
        host_log("[ps3] fiber %d used %u of %u KB of stack\n", i, (unsigned)((FIBER_NATIVE_STACK - k * 8) >> 10),
                 FIBER_NATIVE_STACK >> 10);
    }
}

/* ----------------------------------------------------------------- worker threads
 * port_host.h run_parallel(): native threads that run the module's code side by side on the
 * one linear memory. wasm2c passes the module's state along as `instance`, so each worker
 * has a copy of it: same memory, same table, a __stack_pointer of its own. The console's main
 * processor runs two threads at a time. SM64_HOST_THREADS=1 leaves everything to one. */
#define MAX_WORKERS 2

typedef struct {
    int id;
    sys_ppu_thread_t th;
    sys_sem_t go;
    w2c_sm64 inst;
} Worker;

static Worker g_wk[MAX_WORKERS];
static int g_wk_started = 1;   /* id 0 is the caller */
static sys_sem_t g_wk_done;
static struct {
    wasm_rt_funcref_t *fn;
    u32 ctx, stacks, stack_size;
    int n;
} g_job;

/* The load meter for the two threads: ticks of the time base that each spent running a job, and ticks the caller
   spent waiting for the other one to finish. */
static struct { u64 jobs, run[MAX_WORKERS], wait; } g_par;

static void par_report(void)
{
    if (!g_par.jobs) return;
    double ms = 1000.0 / (double)sysGetTimebaseFrequency() / (double)g_par.jobs;
    host_log("[ps3] two threads, %u jobs: the caller ran %.2f ms a job, the second thread %.2f ms, the caller waited %.2f ms for it\n",
             (unsigned)g_par.jobs, (double)g_par.run[0] * ms, (double)g_par.run[1] * ms, (double)g_par.wait * ms);
}


static void job_run(w2c_sm64 *inst, int id)
{
    u64 t0 = __gettime();
    ((void (*)(void *, u32, u32, u32))g_job.fn->func)(inst, g_job.ctx, (u32)id, (u32)g_job.n);
    g_par.run[id] += __gettime() - t0;   /* each thread adds to its own cell */
}

static int sem_make(sys_sem_t *s)
{
    sys_sem_attr_t a;
    memset(&a, 0, sizeof a);
    a.attr_protocol = SYS_SEM_ATTR_PROTOCOL;
    a.attr_pshared = SYS_SEM_ATTR_PSHARED;
    return sysSemCreate(s, &a, 0, MAX_WORKERS) == 0;
}

static void worker_main(void *arg)
{
    Worker *w = arg;
    for (;;) {
        if (sysSemWait(w->go, 0)) continue;
        __sync_synchronize();
        w->inst = g_inst;
        u32 sp = g_job.stacks + (u32)w->id * g_job.stack_size;   /* it grows down */
        w->inst.w2c_0x5F_stack_pointer = sp;
        module_registers(sp);
        const u64 t0 = __gettime();
        job_run(&w->inst, w->id);
        meter_work(METER_RASTER, t0, __gettime());
        __sync_synchronize();
        sysSemPost(g_wk_done, 1);
    }
}

u32 w2c_port_worker_count(struct w2c_port *p)
{
    (void)p;
    static int n;
    if (!n) {
        const char *e = getenv("SM64_HOST_THREADS");
        n = e ? atoi(e) : MAX_WORKERS;
        if (n < 1) n = 1;
        if (n > MAX_WORKERS) n = MAX_WORKERS;
        if (n > 1 && !sem_make(&g_wk_done)) n = 1;
    }
    return (u32)n;
}

void w2c_port_run_parallel(struct w2c_port *p, u32 fn, u32 ctx, u32 n, u32 stacks, u32 stack_size)
{
    (void)p;
    wasm_rt_funcref_table_t *t = &g_inst.w2c_0x5F_indirect_function_table;
    u32 slot = fn - SM64_TABLE_BIAS;
    if (slot >= t->size || !t->data[slot].func) host_fatal("run_parallel: 0x%08x is not a function", (unsigned)fn);
    if (n > MAX_WORKERS) host_fatal("run_parallel: %u workers asked for, %d is the most", (unsigned)n, MAX_WORKERS);
    for (; g_wk_started < (int)n; ++g_wk_started) {
        Worker *w = &g_wk[g_wk_started];
        w->id = g_wk_started;
        if (!sem_make(&w->go) || sysThreadCreate(&w->th, worker_main, w, 1001, 0x40000, 0, "raster"))
            host_fatal("run_parallel: no thread for worker %d", w->id);
    }
    g_job.fn = &t->data[slot];
    g_job.ctx = ctx;
    g_job.n = (int)n;
    g_job.stacks = stacks;
    g_job.stack_size = stack_size;
    __sync_synchronize();
    for (u32 i = 1; i < n; ++i) sysSemPost(g_wk[i].go, 1);
    job_run(&g_inst, 0);
    u64 w0 = __gettime();
    meter_wait_begin();
    for (u32 i = 1; i < n; ++i)
        while (sysSemWait(g_wk_done, 0)) {
        }
    meter_wait_end();
    g_par.wait += __gettime() - w0;
    ++g_par.jobs;
    __sync_synchronize();
}

u32 w2c_port_atomic_add(struct w2c_port *p, u32 counter, u32 step)
{
    (void)p;
    return __sync_fetch_and_add((u32 *)mem_at(counter, 4), step);
}

/* -------------------------------------------------------------------------- main */
/* The game speaks the console's language where the cartridge has it; anything else gets English (its default). What the player
   chose (settings.json: the first start, first.c, or the options menu) goes before it, and options.txt may say
   SM64DS_LANGUAGE=eng|frn|gmn|itl|spn over both. */
static void language_read(void)
{
    s32 lang = -1;
    if (sysUtilGetSystemParamInt(SYSUTIL_SYSTEMPARAM_ID_LANG, &lang) != 0) return;
    const char *v = lang == SYSUTIL_LANG_SPANISH ? "spn" : lang == SYSUTIL_LANG_FRENCH ? "frn" :
                    lang == SYSUTIL_LANG_GERMAN ? "gmn" : lang == SYSUTIL_LANG_ITALIAN ? "itl" : "eng";
    setenv("SM64DS_SYSTEM_LANGUAGE", v, 1);
    host_log("[ps3] system language %d: %s\n", (int)lang, v);
}

static void options_read(void)
{
    /* At the DS's own resolution the port's corner map covers the character: the small one. */
    setenv("SM64DS_IMPROVED_MINIMAP", "0", 1);
    setenv("SM64DS_SUB_SCALE", "4", 1);
    /* a checksum of the captured 3D, for test reports only (ntr/ppu.cpp) */
    setenv("SM64DS_CAPTURE_HASH", "0", 1);
    char path[600];
    snprintf(path, sizeof path, "%s/options.txt", g_ps3_dir);
    int f = open(path, O_RDONLY);
    if (f < 0) return;
    static char text[16384];
    ssize_t n = read(f, text, sizeof text - 1);
    close(f);
    char *save = NULL;
    if (n <= 0) return;
    for (char *l = strtok_r(text, "\r\n", &save); l; l = strtok_r(NULL, "\r\n", &save)) {
        char *eq = strchr(l, '=');
        if (*l == '#' || !eq) continue;
        *eq = 0;
        setenv(l, eq + 1, 1);
        host_log("[ps3] option %s=%s\n", l, eq + 1);
    }
}

/* The speed test starts the same way every time (speedtest.c, build.py PACKAGES): SM64_HOST_SETTINGS_FROM=FILE
   puts that file of the folder over settings.json first (a run may change the settings it saves), and
   SM64_HOST_FRESH=1 takes the save away. */
static void fresh_start(void)
{
    char a[700], b[700];
    const char *from = getenv("SM64_HOST_SETTINGS_FROM");
    if (from && *from) {
        snprintf(a, sizeof a, "%s/%s", g_ps3_dir, from);
        snprintf(b, sizeof b, "%s/settings.json", g_ps3_dir);
        static char text[16384];
        int f = open(a, O_RDONLY);
        ssize_t n = f >= 0 ? read(f, text, sizeof text) : -1;
        if (f >= 0) close(f);
        int t = n > 0 ? open(b, O_WRONLY | O_CREAT | O_TRUNC, 0666) : -1;
        if (t >= 0) {
            if (write(t, text, (size_t)n) != n) n = -1;
            close(t);
        }
        host_log("[ps3] settings.json %s %s\n", t >= 0 && n > 0 ? "made from" : "could not be made from", from);
    }
    const char *e = getenv("SM64_HOST_FRESH");
    if (e && atoi(e)) {
        snprintf(a, sizeof a, "%s/save/sm64ds.sav", g_ps3_dir);
        if (!unlink(a)) host_log("[ps3] the save is taken away for a fresh start\n");
    }
}

int main(int argc, const char *argv[])
{
    /* installed: /dev_hdd0/game/<id>/USRDIR; started by itself: the folder it is in */
    snprintf(g_ps3_dir, sizeof g_ps3_dir, "%s", argc > 0 && argv[0] && argv[0][0] == '/' ? argv[0] : PS3_HOME "/EBOOT.BIN");
    char *slash = strrchr(g_ps3_dir, '/');
    if (slash) *slash = 0;
    log_open();
    host_log("[ps3] folder %s (started as %s)\n", g_ps3_dir, argc > 0 && argv[0] ? argv[0] : "?");
    options_read();
    ps3_spu_start();
    fresh_start();
    speed_on();   /* says what the speed test's parts are, if this is one */
    g_trace = getenv("SM64_HOST_TRACE") && atoi(getenv("SM64_HOST_TRACE"));
    aid_init();
#ifdef PS3_PUBLIC
    if (!first_start(g_ps3_dir)) host_exit(0);
#endif
    language_read();
    if (!wasi_init(g_ps3_dir)) host_fatal("The folder %s cannot be read.", g_ps3_dir);
    ps3_video_open();
    wasm_rt_init();
    wasm2c_sm64_instantiate(&g_inst, &g_port, &g_wasi);
    if (!fiber_make(0, 0, 0, g_inst.w2c_0x5F_stack_pointer)) host_fatal("no memory for the main stack");
    u64 here;
    fiber_swap(&here, g_fib[0].ctx);   /* never comes back: fiber_main ends the program */
    return 0;
}
