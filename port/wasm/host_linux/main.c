/* port/wasm/host_linux/main.c -- start the module; traps, fibers, exit.
 *
 * usage: sm64ds-linux [--root DIR] [--trace]
 *   --root DIR  the directory the module sees as "/" (its .exe's folder: settings,
 *               save/, the extracted assets). Default: $SM64_WASM_ROOT, else ".".
 *   --trace     log file opens and fiber switches to stderr.
 */
#define _GNU_SOURCE
#include <execinfo.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include "host.h"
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
 * the build patches wasm2c's check (relax_call_indirect.py) to call through anyway and
 * report each table slot once here. The x86-64 and PPC64 calling conventions pass
 * arguments in registers, which tolerate the same arity mismatches. */
void w2c_host_relaxed_call(uint32_t index, const void *expected, const void *actual)
{
    static uint8_t *seen;
    static uint32_t seen_n;
    (void)expected;
    if (!seen) {
        seen_n = g_inst.w2c_0x5F_indirect_function_table.size;
        seen = calloc((seen_n + 7) / 8 + 1, 1);
    }
    if (index < seen_n) {
        if (seen[index / 8] & (1u << (index % 8))) return;
        seen[index / 8] |= (uint8_t)(1u << (index % 8));
    }
    fprintf(stderr, "[host] call_indirect type mismatch at table slot %u%s (called anyway)\n", index,
            actual ? "" : " (no type)");
    if (getenv("SM64_WASM_TRAP_MISMATCH")) host_fatal("call_indirect type mismatch at slot %u", index);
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
    wasm_rt_init();
    wasm2c_sm64_instantiate(&g_inst, &g_port, &g_wasi);
    fibers_init();
    w2c_sm64_0x5Fstart(&g_inst);
    host_exit(0);
}
