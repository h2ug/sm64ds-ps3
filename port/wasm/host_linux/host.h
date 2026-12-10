/* port/wasm/host_linux/host.h -- shared by the Linux (SDL2) host's files.
 *
 * The host runs the wasm2c output of the port (module name "sm64") and implements
 * its imports: WASI preview 1 (wasi.c) and the "port" module of port_host.h
 * (port_sdl.c, fibers in main.c). No game data lives here.
 *
 * Linear memory: this host is little endian, so a wasm address range is the same bytes
 * at g_inst.w2c_memory.data + addr. Every access goes through the helpers below; the
 * PS3 host (big endian, where wasm2c keeps memory byte-reversed) supplies its own. */
#ifndef PORT_WASM_HOST_LINUX_HOST_H
#define PORT_WASM_HOST_LINUX_HOST_H

#include <stdint.h>
#include <string.h>

#include "sm64.h"
#include "sm64-bias.h"   /* SM64_TABLE_BIAS: function pointer = table slot + bias */

struct w2c_port {
    int unused;
};
struct w2c_wasi__snapshot__preview1 {
    int unused;
};

extern w2c_sm64 g_inst;
extern int g_trace;      /* --trace: log file opens and other host calls */

static inline int mem_ok(uint32_t a, uint64_t n)
{
    return (uint64_t)a + n <= g_inst.w2c_memory.size;
}
static inline uint8_t *mem_ptr(uint32_t a) { return g_inst.w2c_memory.data + a; }

static inline uint16_t ld16(uint32_t a) { uint16_t v; memcpy(&v, mem_ptr(a), 2); return v; }
static inline uint32_t ld32(uint32_t a) { uint32_t v; memcpy(&v, mem_ptr(a), 4); return v; }
static inline uint64_t ld64(uint32_t a) { uint64_t v; memcpy(&v, mem_ptr(a), 8); return v; }
static inline void st8(uint32_t a, uint8_t v) { *mem_ptr(a) = v; }
static inline void st16(uint32_t a, uint16_t v) { memcpy(mem_ptr(a), &v, 2); }
static inline void st32(uint32_t a, uint32_t v) { memcpy(mem_ptr(a), &v, 4); }
static inline void st64(uint32_t a, uint64_t v) { memcpy(mem_ptr(a), &v, 8); }

/* Copies a NUL-terminated guest string (at most cap-1 bytes) into buf. */
static inline const char *mem_cstr(uint32_t a, char *buf, size_t cap)
{
    size_t n = 0;
    while (n + 1 < cap && mem_ok(a + (uint32_t)n, 1) && *mem_ptr(a + (uint32_t)n)) {
        buf[n] = (char)*mem_ptr(a + (uint32_t)n);
        ++n;
    }
    buf[n] = 0;
    return buf;
}

/* main.c */
__attribute__((noreturn, format(printf, 1, 2))) void host_fatal(const char *fmt, ...);
__attribute__((noreturn)) void host_exit(int code);
void fibers_init(void);

/* wasi.c */
int wasi_init(const char *root);
int host_turbo(void);            /* waits move the clock on instead of sleeping */
uint64_t host_now_ns(void);      /* the module's monotonic clock */

/* port_sdl.c */
void port_sdl_shutdown(void);

#endif
