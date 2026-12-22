/* port/wasm/host_common/pack.c -- see pack.h */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "cart.h"
#include "host.h"
#include "pack.h"

#ifdef HOST_PS3
#include <lv2/sysfs.h>
#include <sys/file.h>
#include <sys/systime.h>
#include <sys/thread.h>
#else
#include <pthread.h>
#endif

enum { HEAD = 28, PIECE = 1 << 20 };

static PackFile *g_file;
static char *g_names;
static uint32_t g_files, g_start, g_size;
static char g_path[1024];
static const char *g_what;              /* its name, for the log */
static uint8_t *g_data;                 /* NULL: no room for it, every file is read when it is asked for */
static volatile uint32_t g_ready;       /* so many bytes of it are there */
static volatile int g_failed;
static uint64_t g_t0;

/* ---- the reader's own way to the disk: no C library in its thread */
#ifdef HOST_PS3
typedef s32 File;
static int file_open(const char *p, File *f) { return sysLv2FsOpen(p, SYS_O_RDONLY, f, 0, NULL, 0) == 0; }
static int64_t file_read(File f, void *to, uint32_t n)
{
    u64 got = 0;
    return sysLv2FsRead(f, to, n, &got) ? -1 : (int64_t)got;
}
static int file_seek(File f, uint32_t at)
{
    u64 now = 0;
    return sysLv2FsLSeek64(f, at, 0, &now) == 0 && now == at;
}
static void file_close(File f) { sysLv2FsClose(f); }
#else
typedef int File;
static int file_open(const char *p, File *f) { return (*f = open(p, O_RDONLY | O_CLOEXEC)) >= 0; }
static int64_t file_read(File f, void *to, uint32_t n) { return read(f, to, n); }
static int file_seek(File f, uint32_t at) { return lseek(f, (off_t)at, SEEK_SET) == (off_t)at; }
static void file_close(File f) { close(f); }
#endif

static int read_all(File f, uint8_t *to, uint32_t n)
{
    while (n) {
        int64_t r = file_read(f, to, n);
        if (r <= 0) return 0;
        to += r;
        n -= (uint32_t)r;
    }
    return 1;
}

static uint64_t g_done_ns;
static void reader(void *arg)
{
    (void)arg;
    File f;
    int ok = file_open(g_path, &f);
    if (ok) {
        ok = file_seek(f, g_start);
        while (ok && g_ready < g_size) {
            uint32_t n = g_size - g_ready < PIECE ? g_size - g_ready : PIECE;
            ok = read_all(f, g_data + g_ready, n);
            __sync_synchronize();
            if (ok) g_ready += n;
        }
        file_close(f);
    }
    g_done_ns = host_clock_ns(0);
    __sync_synchronize();
    if (!ok) g_failed = 1;
#ifdef HOST_PS3
    sysThreadExit(0);
#endif
}

#ifndef HOST_PS3
static void *reader_main(void *a)
{
    reader(a);
    return NULL;
}
#endif

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static int list_read(File f)
{
    uint8_t h[HEAD];
    if (!read_all(f, h, HEAD) || memcmp(h, "SM64PACK", 8) || le32(h + 8) != 1) return 0;
    const uint32_t files = le32(h + 12), names = le32(h + 16);
    g_start = le32(h + 20);
    g_size = le32(h + 24);
    if (!files || files > 65536 || !names || names > 16u << 20 || g_start != HEAD + files * 12 + names) return 0;
    uint8_t *t = malloc(files * 12);
    g_names = malloc(names);
    g_file = malloc(files * sizeof *g_file);
    int ok = t && g_names && g_file && read_all(f, t, files * 12) && read_all(f, (uint8_t *)g_names, names) && !g_names[names - 1];
    for (uint32_t i = 0; ok && i < files; ++i) {
        const uint32_t name = le32(t + 12 * i), at = le32(t + 12 * i + 4), size = le32(t + 12 * i + 8);
        ok = name < names && at <= g_size && size <= g_size - at;
        g_file[i].name = g_names + (ok ? name : 0);
        g_file[i].at = at;
        g_file[i].size = size;
        if (ok && i && strcasecmp(g_file[i - 1].name, g_file[i].name) >= 0) ok = 0;
    }
    free(t);
    if (ok) g_files = files;
    return ok;
}

static int by_name(const void *a, const void *b) { return strcasecmp(((const PackFile *)a)->name, ((const PackFile *)b)->name); }

/* The same list out of the cartridge itself (cart.h): its files lie next to each other, so that stretch of it is the data. */
static int cart_read(File f)
{
    static const char top[] = "extracted/dsd/files/";
    uint8_t h[0x200];
    if (!read_all(f, h, sizeof h)) return 0;
    const uint32_t fnt = le32(h + 0x40), fnts = le32(h + 0x44), fat = le32(h + 0x48), fats = le32(h + 0x4c), used = le32(h + 0x80);
    if (fnts > 1u << 20 || fats > 1u << 20) return 0;
    CartList l = {0};
    uint8_t *t = malloc(fnts + fats);
    int ok = t && file_seek(f, fnt) && read_all(f, t, fnts) && file_seek(f, fat) && read_all(f, t + fnts, fats) &&
             cart_list(t, fnts, t + fnts, fats, used, &l) == CART_OK;
    free(t);
    if (!ok) return 0;
    g_names = malloc(l.names_size + l.files * (sizeof top - 1));
    g_file = malloc(l.files * sizeof *g_file);
    ok = g_names && g_file;
    uint32_t first = 0xffffffffu, last = 0;
    char *n = g_names;
    for (uint32_t i = 0; ok && i < l.files; ++i) {
        const CartFile *c = &l.file[i];
        g_file[i].name = n;
        n += sprintf(n, "%s%s", top, l.names + c->name) + 1;
        g_file[i].at = c->at;
        g_file[i].size = c->size;
        if (c->at < first) first = c->at;
        if (c->at + c->size > last) last = c->at + c->size;
    }
    if (ok) qsort(g_file, l.files, sizeof *g_file, by_name);
    for (uint32_t i = 0; ok && i < l.files; ++i) {
        g_file[i].at -= first;
        if (i && !by_name(&g_file[i - 1], &g_file[i])) ok = 0;
    }
    g_start = first;
    g_size = last - first;
    if (ok) g_files = l.files;
    free(l.file);
    free(l.names);
    return ok;
}

static int list_from(const char *root, const char *name, int (*list)(File))
{
    File f;
    if ((size_t)snprintf(g_path, sizeof g_path, "%s/%s", root, name) >= sizeof g_path || !file_open(g_path, &f)) return 0;
    g_what = name;
    const int ok = list(f);
    file_close(f);
    if (!ok) host_log("[host] %s is not one this program can read\n", name);
    return ok;
}

void pack_start(const char *root)
{
    const char *off = getenv("SM64_HOST_PACK");
    if (off && !strcmp(off, "0")) return;
    g_t0 = host_clock_ns(0);
    if (!list_from(root, "files.pack", list_read) && !list_from(root, CART_NAME, cart_read)) return;   /* the loose files are used */
    g_data = malloc(g_size ? g_size : 1);
    int started = 0;
    if (g_data) {
#ifdef HOST_PS3
        sys_ppu_thread_t th;
        started = sysThreadCreate(&th, reader, NULL, 1500, 0x4000, 0, "files") == 0;
#else
        pthread_t th;
        started = pthread_create(&th, NULL, reader_main, NULL) == 0;
        if (started) pthread_detach(th);
#endif
        if (!started) {
            free(g_data);
            g_data = NULL;
        }
    }
    host_log("[host] %s: %u files, %.1f MB, the list took %.1f ms%s\n", g_what, (unsigned)g_files, g_size / 1e6,
             (double)(host_clock_ns(0) - g_t0) / 1e6, g_data ? "" : "; not kept in memory");
}

/* the first file whose name is not before the first n letters of name */
static uint32_t lower(const char *name, size_t n)
{
    uint32_t a = 0, b = g_files;
    while (a < b) {
        const uint32_t m = (a + b) / 2;
        if (strncasecmp(g_file[m].name, name, n) < 0) a = m + 1;
        else b = m;
    }
    return a;
}

const PackFile *pack_find(const char *name)
{
    if (!g_files) return NULL;
    const uint32_t i = lower(name, strlen(name) + 1);
    return i < g_files && !strcasecmp(g_file[i].name, name) ? &g_file[i] : NULL;
}

int pack_is_dir(const char *name)
{
    char s[1024];
    const size_t n = strlen(name);
    if (!g_files || !n || n + 2 > sizeof s) return 0;
    memcpy(s, name, n);
    s[n] = '/';
    s[n + 1] = 0;
    const uint32_t i = lower(s, n + 1);
    return i < g_files && !strncasecmp(g_file[i].name, s, n + 1);
}

int pack_covers(const char *name)
{
    /* the folders at the top are packed whole */
    char top[256];
    const char *s = strchr(name, '/');
    const size_t n = s ? (size_t)(s - name) : 0;
    if (!n || n >= sizeof top) return 0;
    memcpy(top, name, n);
    top[n] = 0;
    return pack_is_dir(top);
}

const uint8_t *pack_bytes(const PackFile *f, uint8_t **own)
{
    *own = NULL;
    if (g_data) {
        static int told;
        const uint64_t t0 = host_clock_ns(0);
        int waited = 0;
        uint32_t had = g_ready;
        uint64_t moved = t0;
        while (g_ready < f->at + f->size && !g_failed) {
            const uint64_t now = host_clock_ns(0);
            if (g_ready != had) {
                had = g_ready;
                moved = now;
            } else if (now - moved > 5000000000ull) {   /* five seconds without a piece: this file straight from the disk */
                host_log("[host] %s: the reader has stopped at %.1f MB\n", g_what, had / 1e6);
                break;
            }
#ifdef HOST_PS3
            sysUsleep(200);
#else
            usleep(200);
#endif
            waited = 1;
        }
        __sync_synchronize();
        if (waited && g_trace) host_log("[host] waited %.1f ms for %s\n", (double)(host_clock_ns(0) - t0) / 1e6, f->name);
        if (!told && (g_ready == g_size || g_failed)) {
            told = 1;
            host_log("[host] %s: %.1f of %.1f MB in memory %.0f ms after the start\n", g_what, g_ready / 1e6, g_size / 1e6,
                     (double)(g_done_ns - g_t0) / 1e6);
        }
        if (g_ready >= f->at + f->size) return g_data + f->at;
    }
    File h;
    uint8_t *b = malloc(f->size ? f->size : 1);
    if (!b || !file_open(g_path, &h)) {
        free(b);
        return NULL;
    }
    const int ok = file_seek(h, g_start + f->at) && read_all(h, b, f->size);
    file_close(h);
    if (!ok) {
        free(b);
        return NULL;
    }
    return *own = b;
}

void pack_drop(const char *why)
{
    if (!g_files) return;
    host_log("[host] %s is not used any more: %s is written\n", g_what, why);
    g_files = 0;      /* its bytes stay: a file that is open may be reading them */
}
