/* port/wasm/host_linux/main.c -- start the module; traps, fibers, exit.
 *
 * usage: sm64ds-linux [--root DIR] [--trace]
 *   --root DIR  the directory the module sees as "/" (its .exe's folder: settings,
 *               save/, the extracted assets). Default: $SM64_WASM_ROOT, else ".".
 *   --trace     log file opens and fiber switches to stderr.
 * Unattended runs (pictures to files, scripted input, no sleeping): testaid.c.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include "host.h"
#include "testaid.h"
#include "wasm-rt.h"

w2c_sm64 g_inst;
int g_trace;
static struct w2c_port g_port;
static struct w2c_wasi__snapshot__preview1 g_wasi;

static void backtrace_here(void)
{
    void *pcs[64];
    int n = backtrace(pcs, 64);
    fprintf(stderr, "[host] native backtrace (%d frames; game functions are named w2c_sm64_*):\n", n);
    backtrace_symbols_fd(pcs, n, 2);
}

/* wasm-rt-impl.c is built with WASM_RT_TRAP_HANDLER=host_trap: a trap reports here,
   with the faulting stack still in place, instead of unwinding to a setjmp. */
void host_trap(wasm_rt_trap_t code)
{
    fprintf(stderr, "\n[host] wasm trap: %s\n", wasm_rt_strerror(code));
    backtrace_here();
    fflush(stderr);
    port_sdl_shutdown();
    _exit(70);
}

void host_fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "\n[host] fatal: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    backtrace_here();
    fflush(stderr);
    port_sdl_shutdown();
    _exit(71);
}

void host_exit(int code)
{
    fflush(stdout);
    fflush(stderr);
    port_sdl_shutdown();
    _exit(code);
}

/* --------------------------------------------------------- relaxed call_indirect
 * The port was written for x86, where calling a function through a pointer of another
 * type works as long as the callee only uses what it was given. wasm traps on that, so
 * the build patches wasm2c's check (build.py: relax) to call through anyway and report
 * each table slot once here. The x86-64 and PPC64 calling conventions pass arguments in
 * registers, so a spare argument or an ignored result costs nothing there. What does
 * matter is marked "LOOK": an argument the callee reads and nobody passed, int against
 * float, or a result the caller may use and the callee never set. */
#include "sm64-types.h"
#define X(i, n) extern const char *const w2c_sm64_t##i;
SM64_FUNC_TYPES(X)
#undef X

static const char *type_name(const void *t)
{
#define X(i, n) if (t == (const void *)w2c_sm64_t##i || (t && !memcmp(t, w2c_sm64_t##i, 32))) return n;
    SM64_FUNC_TYPES(X)
#undef X
    return "?";
}

static const char *verdict(const char *call, const char *fn)
{
    const char *cr = strchr(call, '_'), *fr = strchr(fn, '_');
    if (!cr || !fr) return "LOOK: unknown type";
    size_t nc = (size_t)(cr - call), nf = (size_t)(fr - fn);
    for (size_t i = 0; i < nf; ++i) {
        if (i >= nc) return "LOOK: the function takes an argument nobody passed";
        if (call[i] != fn[i]) return "LOOK: an argument changes type";
    }
    if (strcmp(cr, "_v") && !strcmp(fr, "_v")) return "LOOK: the caller expects a result";
    if (strcmp(cr, "_v") && strcmp(cr, fr)) return "LOOK: the result changes type";
    return nc > nf ? "harmless: spare argument" : "harmless: ignored result";
}

void w2c_host_relaxed_call(uint32_t index, const void *expected, const void *actual)
{
    static uint8_t *seen;
    static uint32_t seen_n;
    if (!seen) {
        seen_n = g_inst.w2c_0x5F_indirect_function_table.size;
        seen = calloc((seen_n + 7) / 8 + 1, 1);
    }
    if (index < seen_n) {
        if (seen[index / 8] & (1u << (index % 8))) return;
        seen[index / 8] |= (uint8_t)(1u << (index % 8));
    }
    /* who called (the frame above wasm2c's check) and what: both are exported symbols */
    void *pcs[4] = {0};
    Dl_info who = {0}, what = {0};
    if (backtrace(pcs, 4) >= 3) dladdr(pcs[2], &who);
    if (index < seen_n) dladdr((void *)g_inst.w2c_0x5F_indirect_function_table.data[index].func, &what);
    const char *c = type_name(expected), *f = type_name(actual);
    fprintf(stderr, "[host] call_indirect type mismatch at table slot %u: %s (%s), called as %s by %s -- %s\n", index,
            what.dli_sname ? what.dli_sname : "?", f, c, who.dli_sname ? who.dli_sname : "?", verdict(c, f));
    if (getenv("SM64_WASM_TRAP_MISMATCH")) host_fatal("call_indirect type mismatch at slot %u", index);
}

/* build.py arm_division(): a zero divisor in the module gets the cartridge's answer. Each
 * place is named once, like the Windows build's [div0] lines. */
void w2c_host_div0(void)
{
    static void *seen[256];
    static int n;
    void *pc = __builtin_return_address(0);
    for (int i = 0; i < n; ++i)
        if (seen[i] == pc) return;
    if (n == (int)(sizeof seen / sizeof seen[0])) return;
    seen[n++] = pc;
    Dl_info who = {0};
    dladdr(pc, &who);
    fprintf(stderr, "[div0] division by zero in %s+0x%lx -> cartridge answer (first hit at this place)\n",
            who.dli_sname ? who.dli_sname : "?", who.dli_saddr ? (unsigned long)((char *)pc - (char *)who.dli_saddr) : 0ul);
}

/* ------------------------------------------------------------------------ fibers
 * port_host.h: fiber 0 is the thread the module started on. Each fiber gets a native
 * stack (the C code wasm2c made runs on it) and keeps its own wasm __stack_pointer
 * (its shadow stack, which the module allocated). */
#define MAX_FIBERS 64
#define FIBER_NATIVE_STACK (8u << 20)

typedef struct {
    int used;
    ucontext_t ctx;
    void *stack;
    uint32_t entry, arg, sp;
} HostFiber;

static HostFiber g_fib[MAX_FIBERS];
static int g_cur;

void fibers_init(void)
{
    memset(g_fib, 0, sizeof g_fib);
    g_fib[0].used = 1;
    g_cur = 0;
}

static void fiber_main(void)
{
    HostFiber *f = &g_fib[g_cur];
    wasm_rt_funcref_table_t *t = &g_inst.w2c_0x5F_indirect_function_table;
    uint32_t slot = f->entry - SM64_TABLE_BIAS;   /* a function pointer is slot + bias */
    if (slot >= t->size || !t->data[slot].func)
        host_fatal("fiber %d: entry 0x%08x is not a function", g_cur, f->entry);
    wasm_rt_funcref_t *fr = &t->data[slot];
    ((void (*)(void *, uint32_t))fr->func)(fr->module_instance, f->arg);
    host_fatal("fiber %d's start routine returned (on Windows that ends its thread)", g_cur);
}

u32 w2c_port_fiber_create(struct w2c_port *p, u32 entry, u32 arg, u32 stack_top)
{
    (void)p;
    for (int i = 1; i < MAX_FIBERS; ++i) {
        HostFiber *f = &g_fib[i];
        if (f->used) continue;
        void *mem = mmap(NULL, FIBER_NATIVE_STACK, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (mem == MAP_FAILED) return 0;
        mprotect(mem, 4096, PROT_NONE);   /* overflow faults instead of corrupting */
        getcontext(&f->ctx);
        f->ctx.uc_stack.ss_sp = mem;
        f->ctx.uc_stack.ss_size = FIBER_NATIVE_STACK;
        f->ctx.uc_link = NULL;
        makecontext(&f->ctx, fiber_main, 0);
        f->stack = mem;
        f->entry = entry;
        f->arg = arg;
        f->sp = stack_top;
        f->used = 1;
        if (g_trace) fprintf(stderr, "[host] fiber_create -> %d (entry %u, stack top 0x%x)\n", i, entry, stack_top);
        return (u32)i;
    }
    return 0;
}

void w2c_port_fiber_switch(struct w2c_port *p, u32 id)
{
    (void)p;
    if (id >= MAX_FIBERS || !g_fib[id].used) host_fatal("fiber_switch to unknown fiber %u", id);
    if ((int)id == g_cur) return;
    HostFiber *from = &g_fib[g_cur];
    HostFiber *to = &g_fib[id];
    from->sp = g_inst.w2c_0x5F_stack_pointer;
    g_inst.w2c_0x5F_stack_pointer = to->sp;
    g_cur = (int)id;
    swapcontext(&from->ctx, &to->ctx);
}

void w2c_port_fiber_delete(struct w2c_port *p, u32 id)
{
    (void)p;
    if (id == 0 || id >= MAX_FIBERS || !g_fib[id].used) return;
    if ((int)id == g_cur) host_fatal("fiber_delete of the running fiber %u", id);
    munmap(g_fib[id].stack, FIBER_NATIVE_STACK);
    memset(&g_fib[id], 0, sizeof g_fib[id]);
}

/* ----------------------------------------------------------------- worker threads
 * port_host.h run_parallel(): native threads that run the module's code side by side on
 * the one linear memory. wasm2c passes the module's state along as `instance`, so each
 * worker has a copy of it: same memory, same table, a __stack_pointer of its own.
 * SM64_HOST_THREADS=N sets how many may work at once (1 = none but the caller). */
#define MAX_WORKERS 8

typedef struct {
    int id;
    pthread_t th;
    w2c_sm64 inst;
} Worker;

static Worker g_wk[MAX_WORKERS];
static int g_wk_started = 1;   /* id 0 is the caller */
static pthread_mutex_t g_wk_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wk_go = PTHREAD_COND_INITIALIZER, g_wk_done = PTHREAD_COND_INITIALIZER;
static unsigned g_wk_gen;      /* one per job */
static int g_wk_left;          /* workers still busy with it */
static struct {
    wasm_rt_funcref_t *fn;
    u32 ctx, stacks, stack_size;
    int n;
} g_job;

static void job_run(w2c_sm64 *inst, int id)
{
    ((void (*)(void *, u32, u32, u32))g_job.fn->func)(inst, g_job.ctx, (u32)id, (u32)g_job.n);
}

static void *worker_main(void *arg)
{
    Worker *w = arg;
    unsigned seen = 0;
    wasm_rt_init_thread();
    pthread_mutex_lock(&g_wk_lock);
    for (;;) {
        while (g_wk_gen == seen) pthread_cond_wait(&g_wk_go, &g_wk_lock);
        seen = g_wk_gen;
        if (w->id >= g_job.n) continue;
        pthread_mutex_unlock(&g_wk_lock);
        w->inst = g_inst;
        w->inst.w2c_0x5F_stack_pointer = g_job.stacks + (u32)w->id * g_job.stack_size;   /* it grows down */
        job_run(&w->inst, w->id);
        pthread_mutex_lock(&g_wk_lock);
        if (--g_wk_left == 0) pthread_cond_signal(&g_wk_done);
    }
    return NULL;
}

u32 w2c_port_worker_count(struct w2c_port *p)
{
    (void)p;
    static int n;
    if (!n) {
        const char *e = getenv("SM64_HOST_THREADS");
        cpu_set_t set;
        n = e ? atoi(e) : !sched_getaffinity(0, sizeof set, &set) ? CPU_COUNT(&set) : 1;
        if (n < 1) n = 1;
        if (n > MAX_WORKERS) n = MAX_WORKERS;
    }
    return (u32)n;
}

void w2c_port_run_parallel(struct w2c_port *p, u32 fn, u32 ctx, u32 n, u32 stacks, u32 stack_size)
{
    (void)p;
    wasm_rt_funcref_table_t *t = &g_inst.w2c_0x5F_indirect_function_table;
    u32 slot = fn - SM64_TABLE_BIAS;
    if (slot >= t->size || !t->data[slot].func) host_fatal("run_parallel: 0x%08x is not a function", fn);
    if (n > MAX_WORKERS) host_fatal("run_parallel: %u workers asked for, %d is the most", n, MAX_WORKERS);
    pthread_mutex_lock(&g_wk_lock);
    for (; g_wk_started < (int)n; ++g_wk_started) {
        Worker *w = &g_wk[g_wk_started];
        w->id = g_wk_started;
        if (pthread_create(&w->th, NULL, worker_main, w)) host_fatal("run_parallel: no thread for worker %d", w->id);
    }
    g_job.fn = &t->data[slot];
    g_job.ctx = ctx;
    g_job.n = (int)n;
    g_job.stacks = stacks;
    g_job.stack_size = stack_size;
    g_wk_left = (int)n - 1;
    ++g_wk_gen;
    pthread_cond_broadcast(&g_wk_go);
    pthread_mutex_unlock(&g_wk_lock);
    job_run(&g_inst, 0);
    pthread_mutex_lock(&g_wk_lock);
    while (g_wk_left > 0) pthread_cond_wait(&g_wk_done, &g_wk_lock);
    pthread_mutex_unlock(&g_wk_lock);
}

u32 w2c_port_atomic_add(struct w2c_port *p, u32 counter, u32 step)
{
    (void)p;
    return __atomic_fetch_add((u32 *)mem_ptr(counter), step, __ATOMIC_SEQ_CST);
}

/* -------------------------------------------------------------------------- main */
int main(int argc, char **argv)
{
    const char *root = getenv("SM64_WASM_ROOT");
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--root") && i + 1 < argc) {
            root = argv[++i];
        } else if (!strcmp(argv[i], "--trace")) {
            g_trace = 1;
        } else {
            fprintf(stderr, "usage: %s [--root DIR] [--trace]\n", argv[0]);
            return 2;
        }
    }
    if (!root) root = ".";
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (!wasi_init(root)) return 1;
    aid_init();
    wasm_rt_init();
    wasm2c_sm64_instantiate(&g_inst, &g_port, &g_wasi);
    fibers_init();
    w2c_sm64_0x5Fstart(&g_inst);
    host_exit(0);
}
