/* port/wasm/host_ps3/mem.c -- the module's memory on a console with 256 MB.
 *
 * The module has one fixed memory of 256 MB (wlink.py), because its addresses are spread
 * out: the DS's own from 0x02000000 to 0x07900000, the program's data and heap from
 * 0x08000000. Most of it is never touched. So the host takes 256 MB of addresses and puts
 * memory, in pages of 1 MB, only behind the parts the module uses (port/wasm/debug/
 * touched.py on the Linux host shows which). Touching any other address is a bug and stops
 * the program with an access violation there.
 *
 * wasm2c on a big endian machine counts addresses down from the end (hostmem.h), so the
 * module's address 0 is the last megabyte of the range. */
#include <stdbool.h>
#include <stdio.h>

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
    {0x08000000, 128, "program data and heap"},
};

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

void wasm_rt_allocate_memory(wasm_rt_memory_t *m, uint64_t pages, uint64_t max_pages, bool is64, uint32_t page_size)
{
    sys_mem_addr_t base = 0;
    u32 total, before, after, all = 0;
    if (pages * page_size != SPAN) host_fatal("the module's memory is %llu MB, not 256", (unsigned long long)(pages * page_size / MB));
    ps3_memory(&total, &before);
    s32 r = sysMMapperAllocateAddress(SPAN, SYS_MEMORY_PAGE_SIZE_1M | SYS_MEMORY_ACCESS_RIGHT_ANY, SPAN, &base);
    if (r) host_fatal("no room for the module's addresses: 0x%08x", (unsigned)r);
    for (size_t i = 0; i < sizeof g_parts / sizeof g_parts[0]; ++i) {
        u32 at = g_parts[i].at, mb = g_parts[i].mb;
        all += mb;
        r = back(base, at, mb);
        if (!r) continue;
        if (at != 0x08000000) host_fatal("no memory for %s (%u MB): 0x%08x", g_parts[i].what, (unsigned)mb, (unsigned)r);
        /* Less than that is free. The allocator takes from the bottom up, but it writes its
           end mark at the very top: back the last megabyte and as much as there is below. */
        u32 got = mb - 1;
        r = back(base, at + (mb - 1) * MB, 1);
        while (!r && got && back(base, at, got)) --got;
        if (r || got < 64) host_fatal("only %u MB free for %s", (unsigned)got, g_parts[i].what);
        host_log("[ps3] memory is short: %u of %u MB for %s\n", (unsigned)got + 1, (unsigned)mb, g_parts[i].what);
        all -= mb - 1 - got;
    }
    m->data = (uint8_t *)(uintptr_t)base;
    m->data_end = m->data + SPAN;
    m->page_size = page_size;
    m->pages = pages;
    m->max_pages = max_pages;
    m->size = SPAN;
    m->is64 = is64;
    ps3_memory(NULL, &after);
    host_log("[ps3] module memory: %u MB at 0x%08x; the console had %u of %u MB free, now %u\n", (unsigned)all,
             (unsigned)base, (unsigned)(before / MB), (unsigned)(total / MB), (unsigned)(after / MB));
}

bool wasm_rt_memory_is_default32(const wasm_rt_memory_t *m) { return m->page_size == WASM_DEFAULT_PAGE_SIZE && !m->is64; }

uint64_t wasm_rt_grow_memory(wasm_rt_memory_t *m, uint64_t delta) { return delta ? (uint64_t)-1 : m->pages; }

void wasm_rt_free_memory(wasm_rt_memory_t *m) { (void)m; }
