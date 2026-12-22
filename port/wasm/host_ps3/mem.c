/* port/wasm/host_ps3/mem.c -- the module's memory on a console with 256 MB.
 *
 * The module's addresses go up to 256 MB (wlink.py), because they are spread out: the DS's
 * own from 0x02000000 to 0x07900000, the program's data and then its heap from 0x08000000.
 * Most of that is never touched. So the host takes 256 MB of addresses and puts memory, in
 * pages of 1 MB, only behind the parts the module uses (port/wasm/debug/touched.py on the
 * Linux host shows which) and behind the heap as it grows (wasm_rt_grow_memory). Touching any other address is a bug and stops
 * the program with an access violation there.
 *
 * wasm2c on a big endian machine counts addresses down from the end (hostmem.h), so the
 * module's address 0 is the last megabyte of the range. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include <sys/memory.h>
#include <ppu-lv2.h>

#include "host.h"
#include "ps3.h"
#include "wasm-rt.h"

#define MB 0x100000u
#define SPAN 0x10000000u

static const struct { u32 at, mb; const char *what; } g_parts[] = {
    {0x00000000, 1, "stack"},
    {0x02000000, 5, "DS main memory, program image and overlays"},
    {0x02700000, 1, "DS shared words"},
    {0x04000000, 1, "DS registers"},
    {0x05000000, 1, "DS palettes"},
    {0x06000000, 9, "DS video memory"},
    {0x07000000, 1, "DS sprite tables"},
};
#define PROGRAM 0x08000000u   /* data, then the heap up to the memory's end, which moves */
static u32 g_base, g_backed;   /* what is backed from PROGRAM on ends at the module's address g_backed */

void ps3_memory(u32 *total, u32 *free_now)
{
    struct { u32 total, avail; } m = {0, 0};
    lv2syscall1(352, (u64)(uintptr_t)&m);   /* sys_memory_get_user_memory_size */
    if (total) *total = m.total;
    if (free_now) *free_now = m.avail;
}

static s32 back(u32 base, u32 at, u32 mb)
{
    sys_mem_id_t id;
    s32 r = sysMMapperAllocateMemory((size_t)mb * MB, SYS_MEMORY_PAGE_SIZE_1M, &id);
    if (r) return r;
    r = sysMMapperMapMemory(base + (SPAN - at - mb * MB), id, SYS_MEMORY_PROT_READ_WRITE);
    if (r) sysMMapperFreeMemory(id);
    return r;
}

/* memory behind the program's part up to `end`; 0 if there is not that much */
static int back_to(u32 end)
{
    if (end <= g_backed) return 1;
    u32 mb = (end - g_backed + MB - 1) / MB;
    if (back(g_base, g_backed, mb)) return 0;
    g_backed += mb * MB;
    return 1;
}

void wasm_rt_allocate_memory(wasm_rt_memory_t *m, uint64_t pages, uint64_t max_pages, bool is64, uint32_t page_size)
{
    sys_mem_addr_t base = 0;
    u32 total, before, after, all = 0;
    u64 size = pages * page_size;
    if (size <= PROGRAM || size > SPAN || max_pages * page_size != SPAN)
        host_fatal("the module's memory is %llu of %llu MB", (unsigned long long)(size / MB), (unsigned long long)(max_pages * page_size / MB));
    ps3_memory(&total, &before);
    s32 r = sysMMapperAllocateAddress(SPAN, SYS_MEMORY_PAGE_SIZE_1M | SYS_MEMORY_ACCESS_RIGHT_ANY, SPAN, &base);
    if (r) host_fatal("no room for the module's addresses: 0x%08x", (unsigned)r);
    g_base = base;
    g_backed = PROGRAM;
    for (size_t i = 0; i < sizeof g_parts / sizeof g_parts[0]; ++i) {
        all += g_parts[i].mb;
        r = back(base, g_parts[i].at, g_parts[i].mb);
        if (r) host_fatal("no memory for %s (%u MB): 0x%08x", g_parts[i].what, (unsigned)g_parts[i].mb, (unsigned)r);
    }
    if (!back_to((u32)size)) host_fatal("no memory for the program's data");
    all += (g_backed - PROGRAM) / MB;
    m->data = (uint8_t *)(uintptr_t)base;
    m->data_end = m->data + SPAN;   /* address 0: it stays where it is when the memory grows */
    m->page_size = page_size;
    m->pages = pages;
    m->max_pages = max_pages;
    m->size = size;
    m->is64 = is64;
    ps3_memory(NULL, &after);
    host_log("[ps3] module memory: %u MB at 0x%08x to start with; the console had %u of %u MB free, now %u\n", (unsigned)all,
             (unsigned)base, (unsigned)(before / MB), (unsigned)(total / MB), (unsigned)(after / MB));
}

bool wasm_rt_memory_is_default32(const wasm_rt_memory_t *m) { return m->page_size == WASM_DEFAULT_PAGE_SIZE && !m->is64; }

u32 ps3_heap_mb(void) { return g_backed < PROGRAM ? 0 : (g_backed - PROGRAM) / MB; }   /* 0: left before the game was there */

/* The module's malloc wants more. Nothing is ever given back, so the program's part is as large
   as it ever had to be. */
uint64_t wasm_rt_grow_memory(wasm_rt_memory_t *m, uint64_t delta)
{
    uint64_t old = m->pages;
    if (!delta) return old;
    if (delta > m->max_pages - old || !back_to((u32)((old + delta) * m->page_size))) {
        u32 left;
        ps3_memory(NULL, &left);
        host_log("[ps3] memory: the game wants %u KB more, %u KB are free\n", (unsigned)(delta * m->page_size >> 10), (unsigned)(left >> 10));
        return (uint64_t)-1;
    }
    m->pages = old + delta;
    m->size = m->pages * m->page_size;
    if (getenv("SM64_HOST_MEM_LOG"))
        host_log("[ps3] memory: %u KB more, the program has %u MB now\n", (unsigned)(delta * m->page_size >> 10), (unsigned)ps3_heap_mb());
    return old;
}


void wasm_rt_free_memory(wasm_rt_memory_t *m) { (void)m; }
