/* port/wasm/host_common/wasi.c -- the WASI preview 1 calls the module imports.
 *
 * One preopened directory, fd 3, named "/": the module's whole file system, mapped to
 * the host directory given to wasi_init (the folder the Windows build's .exe lives in).
 * The port was written for Windows, so path components that are not found as spelled
 * are matched case-insensitively, and '\' is accepted as a separator.
 *
 * Only plain POSIX calls that the PS3 SDK's C library has as well: a directory is kept as
 * its path and never opened, and what a file was opened with is remembered here.
 *
 * Two kinds of files are answered for from memory: the game's own (pack.h), and on the PS3
 * settings.json (THE KEPT FILE below).
 *
 * Layouts and constants: wasi-sdk's wasi/wasip1.h (snapshot preview 1). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "host.h"
#include "pack.h"

typedef struct w2c_wasi__snapshot__preview1 W;

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif
/* the PS3's file system has no links, and its SDK no calls about them */
#ifdef HOST_PS3
#define lstat stat
#define O_NOFOLLOW 0
#define O_CLOEXEC 0
#endif

enum {
    E_SUCCESS = 0, E_2BIG = 1, E_ACCES = 2, E_AGAIN = 6, E_BADF = 8, E_BUSY = 10, E_EXIST = 20,
    E_FAULT = 21, E_FBIG = 22, E_INTR = 27, E_INVAL = 28, E_IO = 29, E_ISDIR = 31, E_LOOP = 32,
    E_MFILE = 33, E_NAMETOOLONG = 37, E_NOENT = 44, E_NOMEM = 48, E_NOSPC = 51, E_NOSYS = 52,
    E_NOTDIR = 54, E_NOTEMPTY = 55, E_NOTSUP = 58, E_PERM = 63, E_ROFS = 69, E_SPIPE = 70,
    E_XDEV = 75,
};

enum { FT_UNKNOWN = 0, FT_BLOCK = 1, FT_CHAR = 2, FT_DIR = 3, FT_REG = 4, FT_SOCK = 6, FT_LINK = 7 };

#define RIGHT_FD_READ (1ull << 1)
#define RIGHT_FD_SEEK (1ull << 2)
#define RIGHT_FD_TELL (1ull << 5)
#define RIGHT_FD_WRITE (1ull << 6)
#define ALL_RIGHTS 0x1FFFFFFFull

#define CHECK(a, n)                     \
    do {                                \
        if (!mem_ok((a), (n))) return E_FAULT; \
    } while (0)

static u32 werr(int e)
{
    switch (e) {
    case 0: return E_SUCCESS;
    case E2BIG: return E_2BIG;
    case EACCES: return E_ACCES;
    case EAGAIN: return E_AGAIN;
    case EBADF: return E_BADF;
    case EBUSY: return E_BUSY;
    case EEXIST: return E_EXIST;
    case EFAULT: return E_FAULT;
    case EFBIG: return E_FBIG;
    case EINTR: return E_INTR;
    case EINVAL: return E_INVAL;
    case EISDIR: return E_ISDIR;
    case ELOOP: return E_LOOP;
    case EMFILE: case ENFILE: return E_MFILE;
    case ENAMETOOLONG: return E_NAMETOOLONG;
    case ENOENT: return E_NOENT;
    case ENOMEM: return E_NOMEM;
    case ENOSPC: return E_NOSPC;
    case ENOSYS: return E_NOSYS;
    case ENOTDIR: return E_NOTDIR;
    case ENOTEMPTY: return E_NOTEMPTY;
    case EOPNOTSUPP: return E_NOTSUP;
    case EPERM: return E_PERM;
    case EROFS: return E_ROFS;
    case ESPIPE: return E_SPIPE;
    case EXDEV: return E_XDEV;
    default: return E_IO;
    }
}

static uint8_t ftype(mode_t m)
{
    if (S_ISDIR(m)) return FT_DIR;
    if (S_ISREG(m)) return FT_REG;
    if (S_ISCHR(m)) return FT_CHAR;
    if (S_ISBLK(m)) return FT_BLOCK;
    if (S_ISLNK(m)) return FT_LINK;
    if (S_ISSOCK(m)) return FT_SOCK;
    return FT_UNKNOWN;
}

/* ------------------------------------------------------------------ descriptors */
typedef struct {
    char *name;
    uint8_t type;
} DirEnt;

typedef struct {
    int used;
    int host;             /* host descriptor; -1: a directory */
    int is_dir;
    int append;
    char *path;           /* host path (paths resolve under a directory's) */
    const char *preopen;  /* guest name of a preopened directory */
    DirEnt *ents;         /* listing for fd_readdir, taken when it starts at cookie 0 */
    size_t nents;
    const uint8_t *mem;   /* a file in memory: its bytes (host is -1 then), how many, and where the next read starts */
    uint8_t *own;         /* what to free when it is closed */
    uint32_t size, pos;
    uint64_t date;        /* seconds */
} Fd;

#define MAX_FDS 1024
#define PACK_DATE 1700000000u   /* the pack's files say this one: they do not change */
static Fd g_fd[MAX_FDS];
static char g_root[PATH_MAX];
static size_t g_root_len;

static Fd *fd_get(u32 fd) { return fd < MAX_FDS && g_fd[fd].used ? &g_fd[fd] : NULL; }

static int fd_free(void)
{
    for (int i = 4; i < MAX_FDS; ++i)
        if (!g_fd[i].used) return i;
    return -1;
}

static void free_listing(Fd *f)
{
    for (size_t i = 0; i < f->nents; ++i) free(f->ents[i].name);
    free(f->ents);
    f->ents = NULL;
    f->nents = 0;
}

#ifndef HOST_PS3
#include "coop.h"
void wasi_second_player(void)
{
    char from[PATH_MAX + 32], to[PATH_MAX + 32], buf[4096];
    snprintf(from, sizeof from, "%s/settings.json", g_root);
    snprintf(to, sizeof to, "%s/settings-p2.json", g_root);
    FILE *a = fopen(from, "rb"), *b = a ? fopen(to, "wb") : NULL;
    size_t n;
    while (b && (n = fread(buf, 1, sizeof buf, a)) > 0) fwrite(buf, 1, n, b);
    if (a) fclose(a);
    if (b) fclose(b);
}

int wasi_reopen(void)
{
    for (int i = 4; i < MAX_FDS; ++i) {
        if (!g_fd[i].used || g_fd[i].host < 0) continue;
        const off_t at = lseek(g_fd[i].host, 0, SEEK_CUR);
        const int fl = fcntl(g_fd[i].host, F_GETFL);
        const int h = open(g_fd[i].path, (fl & O_ACCMODE) | O_CLOEXEC);
        if (h < 0) return 0;
        lseek(h, at, SEEK_SET);
        dup2(h, g_fd[i].host);
        close(h);
    }
    return 1;
}
#endif

/* ------------------------------------------------------------------ environment */
static char **g_env;
static int g_nenv;

static void env_add(const char *kv)
{
    g_env = realloc(g_env, sizeof *g_env * (size_t)(g_nenv + 1));
    g_env[g_nenv++] = strdup(kv);
}

/* root: an absolute path with no '/' at its end */
int wasi_init(const char *root)
{
    extern char **environ;
    struct stat st;
    if (strlen(root) >= sizeof g_root || stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) {
        host_log("[host] no folder %s: %s\n", root, strerror(errno));
        return 0;
    }
    strcpy(g_root, root);
    g_root_len = strlen(g_root);
    for (int i = 0; i < 3; ++i) {
        g_fd[i].used = 1;
        g_fd[i].host = i;
    }
    g_fd[3].used = 1;
    g_fd[3].host = -1;
    g_fd[3].is_dir = 1;
    g_fd[3].path = strdup(g_root);
    g_fd[3].preopen = "/";
    /* the module asks GetModuleFileName for its own path and finds its data beside it */
    env_add("PORT_WASM_EXE_PATH=/walk_window.exe");
    /* What the kit's launcher passes walk_window.exe: the asset root (its own folder,
       here "/"), and launch.sh --safe's picture path -- the software renderer, the plain
       present, no presenter thread -- the only one the hosts have. Overridable from the
       host's environment (SM64DS_* is passed through). */
    static const char *defaults[] = {"SM64DS_ASSET_ROOT=/", "SM64DS_RENDERER=0", "SM64DS_PRESENT_BACKEND=0",
                                     "SM64DS_PRESENTER=0"};
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; ++i) {
        char key[64];
        size_t k = (size_t)(strchr(defaults[i], '=') - defaults[i]);
        memcpy(key, defaults[i], k);
        key[k] = 0;
        if (!getenv(key)) env_add(defaults[i]);
    }
    for (char **e = environ; e && *e; ++e)
        if ((!strncmp(*e, "PORT_", 5) || !strncmp(*e, "SM64DS_", 7)) && strncmp(*e, "PORT_WASM_EXE_PATH=", 19))
            env_add(*e);
    if (g_trace) host_log("[host] / is %s\n", g_root);
    pack_start(g_root);
    return 1;
}

u32 w2c_wasi__snapshot__preview1_environ_sizes_get(W *w, u32 count, u32 size)
{
    (void)w;
    CHECK(count, 4);
    CHECK(size, 4);
    u32 total = 0;
    for (int i = 0; i < g_nenv; ++i) total += (u32)strlen(g_env[i]) + 1;
    st32(count, (u32)g_nenv);
    st32(size, total);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_environ_get(W *w, u32 ptrs, u32 buf)
{
    (void)w;
    u32 at = buf;
    CHECK(ptrs, 4ull * (u32)g_nenv);
    for (int i = 0; i < g_nenv; ++i) {
        u32 n = (u32)strlen(g_env[i]) + 1;
        CHECK(at, n);
        mem_out(at, g_env[i], n);
        st32(ptrs + 4u * (u32)i, at);
        at += n;
    }
    return E_SUCCESS;
}

/* ----------------------------------------------------------------------- clocks */
/* SM64_HOST_TURBO=1 (testaid.c): a wait does not sleep, it moves the clock on by that
   much, so an unattended run goes as fast as the machine can and still sees the same
   passing of time between its pictures. 2: the machine's own clock is not used at all,
   time passes only in waits and by a microsecond at every look at it. Two such runs
   show the same pictures to the last pixel, on any host. */
static int g_turbo = -1;
static uint64_t g_skipped_ns;

int host_turbo(void)
{
    if (g_turbo < 0) {
        const char *v = getenv("SM64_HOST_TURBO");
        g_turbo = v ? atoi(v) : 0;
    }
    return g_turbo;
}

uint64_t host_now_ns(void)
{
    if (host_turbo() != 2) return host_clock_ns(0) + g_skipped_ns;
    g_skipped_ns += 1000;
    return 1000000000ull + g_skipped_ns;
}

/* 0: the time of day; 1: one that only goes forward, which also stands in for the two
   that count processor time (2, 3) */
static int clock_now(u32 id, uint64_t *t)
{
    if (id > 3) return 0;
    if (id == 0 && host_turbo() != 2) *t = host_clock_ns(1) + g_skipped_ns;
    else *t = host_now_ns() + (id == 0 ? 1700000000000000000ull : 0);
    return 1;
}

u32 w2c_wasi__snapshot__preview1_clock_time_get(W *w, u32 id, u64 precision, u32 out)
{
    (void)w;
    (void)precision;
    uint64_t t;
    if (!clock_now(id, &t)) return E_INVAL;
    CHECK(out, 8);
    st64(out, t);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_poll_oneoff(W *w, u32 in, u32 out, u32 nsubs, u32 nevents)
{
    (void)w;
    if (!nsubs) return E_INVAL;
    CHECK(in, 48ull * nsubs);
    CHECK(out, 32ull * nsubs);
    CHECK(nevents, 4);
    u32 nev = 0;
    int have_clock = 0;
    int64_t wait = 0;
    uint64_t clock_ud = 0;
    for (u32 i = 0; i < nsubs; ++i) {
        u32 s = in + 48u * i;
        uint64_t ud = ld64(s);
        uint8_t tag = ld8(s + 8);
        if (tag == 0) {
            int64_t t = (int64_t)ld64(s + 24);
            uint64_t now;
            if (!clock_now(ld32(s + 16), &now)) now = host_now_ns();
            if (ld16(s + 40) & 1) t -= (int64_t)now;   /* absolute deadline */
            if (t < 0) t = 0;
            if (!have_clock || t < wait) {
                wait = t;
                clock_ud = ud;
                have_clock = 1;
            }
        } else if (tag == 1 || tag == 2) {
            u32 e = out + 32u * nev++;
            mem_zero(e, 32);
            st64(e, ud);
            st8(e + 10, tag);   /* files and pipes are always ready */
        }
    }
    if (!nev && have_clock) {
        if (host_turbo()) g_skipped_ns += (uint64_t)wait;
        else host_sleep_ns((uint64_t)wait);
        u32 e = out;
        mem_zero(e, 32);
        st64(e, clock_ud);
        nev = 1;
    }
    st32(nevents, nev);
    return E_SUCCESS;
}

void w2c_wasi__snapshot__preview1_proc_exit(W *w, u32 code)
{
    (void)w;
    if (g_trace) host_log("[host] proc_exit(%u)\n", code);
    host_exit((int)code);
}

/* ------------------------------------------------------------------ fd calls */
/* what stat would say of a file or a folder that is answered for from memory */
static void mem_stat(struct stat *st, int dir, uint32_t size, uint64_t date)
{
    memset(st, 0, sizeof *st);
    st->st_mode = dir ? S_IFDIR | 0555 : S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = size;
    st->st_atime = st->st_mtime = st->st_ctime = (time_t)date;
}

/* what stat says of an open file; a descriptor of the host's console is a terminal */
static int fd_stat(u32 fd, const Fd *f, struct stat *st)
{
    if (f->is_dir) return stat(f->path, st);
    if (f->mem) {
        mem_stat(st, 0, f->size, f->date);
        return 0;
    }
#ifdef HOST_PS3
    if (fd <= 2) {
        memset(st, 0, sizeof *st);
        st->st_mode = S_IFCHR;
        return 0;
    }
#else
    (void)fd;
#endif
    return fstat(f->host, st);
}

/* A file's number: the host's, or one made from its path where the host has none (PS3). */
static uint64_t file_number(const struct stat *st, const char *path)
{
    uint64_t h = 1469598103934665603ull;
    if (st->st_ino) return (uint64_t)st->st_ino;
    for (; path && *path; ++path) h = (h ^ (uint8_t)*path) * 1099511628211ull;
    return h | 1;
}

#ifdef HOST_PS3
#define STAT_NS(st, which) ((uint64_t)(st)->st_##which##time * 1000000000ull)
#else
#define STAT_NS(st, which) ((uint64_t)(st)->st_##which##tim.tv_sec * 1000000000ull + (uint64_t)(st)->st_##which##tim.tv_nsec)
#endif

static void put_filestat(u32 buf, const struct stat *st, const char *path)
{
    mem_zero(buf, 64);
    st64(buf + 0, (uint64_t)st->st_dev);
    st64(buf + 8, file_number(st, path));
    st8(buf + 16, ftype(st->st_mode));
    st64(buf + 24, st->st_nlink ? (uint64_t)st->st_nlink : 1);
    st64(buf + 32, (uint64_t)st->st_size);
    st64(buf + 40, STAT_NS(st, a));
    st64(buf + 48, STAT_NS(st, m));
    st64(buf + 56, STAT_NS(st, c));
}

u32 w2c_wasi__snapshot__preview1_fd_close(W *w, u32 fd)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    if (fd <= 2) return E_SUCCESS;   /* keep the host's stdio */
    if (f->host >= 0) close(f->host);
    free(f->own);
    free(f->path);
    free_listing(f);
    memset(f, 0, sizeof *f);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_fdstat_get(W *w, u32 fd, u32 buf)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    CHECK(buf, 24);
    struct stat st;
    if (fd_stat(fd, f, &st) != 0) return werr(errno);
    uint64_t rights = ALL_RIGHTS;
    if (S_ISCHR(st.st_mode)) rights &= ~(RIGHT_FD_SEEK | RIGHT_FD_TELL);   /* what isatty() looks for */
    mem_zero(buf, 24);
    st8(buf, ftype(st.st_mode));
    st16(buf + 2, f->append ? 1 : 0);
    st64(buf + 8, rights);
    st64(buf + 16, ALL_RIGHTS);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_fdstat_set_flags(W *w, u32 fd, u32 flags)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    f->append = (flags & 1) != 0;   /* fd_write goes to the end itself; "do not wait" means nothing for a file */
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_filestat_get(W *w, u32 fd, u32 buf)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    CHECK(buf, 64);
    struct stat st;
    if (fd_stat(fd, f, &st) != 0) return werr(errno);
    put_filestat(buf, &st, f->path);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_prestat_get(W *w, u32 fd, u32 buf)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f || !f->preopen) return E_BADF;
    CHECK(buf, 8);
    mem_zero(buf, 8);
    st32(buf + 4, (u32)strlen(f->preopen));
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_prestat_dir_name(W *w, u32 fd, u32 path, u32 len)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f || !f->preopen) return E_BADF;
    u32 n = (u32)strlen(f->preopen);
    if (len < n) return E_NAMETOOLONG;
    CHECK(path, n);
    mem_out(path, f->preopen, n);
    return E_SUCCESS;
}

/* Bytes between a file and the module. Where its memory is turned round they pass through
   a buffer, a piece at a time; like read() and write(), fewer than asked is an answer. */
#if HOST_BIG_ENDIAN
static uint8_t g_piece[65536] __attribute__((aligned(16)));
#endif

static int64_t file_to_mem(int h, u32 at, u32 len)
{
#if HOST_BIG_ENDIAN
    u32 done = 0;
    while (done < len) {
        u32 n = len - done < sizeof g_piece ? len - done : (u32)sizeof g_piece;
        ssize_t r = read(h, g_piece, n);
        if (r < 0) return done ? (int64_t)done : -1;
        mem_out(at + done, g_piece, (size_t)r);
        done += (u32)r;
        if ((u32)r < n) break;
    }
    return done;
#else
    return read(h, mem_at(at, len), len);
#endif
}

static int64_t mem_to_fd(u32 fd, int h, u32 at, u32 len)
{
#if HOST_BIG_ENDIAN
    u32 done = 0;
    while (done < len) {
        u32 n = len - done < sizeof g_piece ? len - done : (u32)sizeof g_piece;
        mem_in(g_piece, at + done, n);
        ssize_t r = n;
        if (fd <= 2) host_console((int)fd, g_piece, n);
        else r = write(h, g_piece, n);
        if (r < 0) return done ? (int64_t)done : -1;
        done += (u32)r;
        if ((u32)r < n) break;
    }
    return done;
#else
    if (fd <= 2) {
        host_console((int)fd, mem_at(at, len), len);
        return len;
    }
    return write(h, mem_at(at, len), len);
#endif
}

u32 w2c_wasi__snapshot__preview1_fd_read(W *w, u32 fd, u32 iovs, u32 n, u32 nread)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    if (f->is_dir) return E_ISDIR;
    CHECK(iovs, 8ull * n);
    CHECK(nread, 4);
    u32 total = 0;
    for (u32 i = 0; i < n; ++i) {
        u32 buf = ld32(iovs + 8 * i), len = ld32(iovs + 8 * i + 4);
        if (!len) continue;
        CHECK(buf, len);
        if (f->mem) {
            const u32 left = f->size > f->pos ? f->size - f->pos : 0, k = len < left ? len : left;
            mem_out(buf, f->mem + f->pos, k);
            f->pos += k;
            total += k;
            if (k < len) break;
            continue;
        }
        int64_t r = file_to_mem(f->host, buf, len);
        if (r < 0) {
            if (total) break;
            return werr(errno);
        }
        total += (u32)r;
        if ((u32)r < len) break;
    }
    st32(nread, total);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_write(W *w, u32 fd, u32 iovs, u32 n, u32 nwritten)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    if (f->is_dir) return E_ISDIR;
    if (f->mem) return E_BADF;
    CHECK(iovs, 8ull * n);
    CHECK(nwritten, 4);
    if (f->append && fd > 2) lseek(f->host, 0, SEEK_END);
    u32 total = 0;
    for (u32 i = 0; i < n; ++i) {
        u32 buf = ld32(iovs + 8 * i), len = ld32(iovs + 8 * i + 4);
        if (!len) continue;
        CHECK(buf, len);
        int64_t r = mem_to_fd(fd, f->host, buf, len);
        if (r < 0) {
            if (total) break;
            return werr(errno);
        }
        total += (u32)r;
        if ((u32)r < len) break;
    }
    st32(nwritten, total);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_seek(W *w, u32 fd, u64 offset, u32 whence, u32 out)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    if (f->is_dir) return E_ISDIR;
    if (fd <= 2) return E_SPIPE;
    CHECK(out, 8);
    int wh = whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : whence == 2 ? SEEK_END : -1;
    if (wh < 0) return E_INVAL;
    if (f->mem) {
        const int64_t to = (int64_t)offset + (wh == SEEK_CUR ? f->pos : wh == SEEK_END ? f->size : 0);
        if (to < 0 || to > 0x7FFFFFFF) return E_INVAL;
        f->pos = (uint32_t)to;
        st64(out, (uint64_t)to);
        return E_SUCCESS;
    }
    off_t r = lseek(f->host, (off_t)(int64_t)offset, wh);
    if (r < 0) return werr(errno);
    st64(out, (uint64_t)r);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_sync(W *w, u32 fd)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    if (f->is_dir || f->mem || fd <= 2) return E_SUCCESS;
    return fsync(f->host) == 0 ? E_SUCCESS : werr(errno);
}

static int list_dir(Fd *f)
{
    free_listing(f);
    DIR *dir = opendir(f->path);
    if (!dir) return 0;
    size_t cap = 0;
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (f->nents == cap) {
            cap = cap ? cap * 2 : 32;
            f->ents = realloc(f->ents, cap * sizeof *f->ents);
        }
        DirEnt *de = &f->ents[f->nents++];
        de->name = strdup(e->d_name);
        /* follow links: the module sees what the link names */
        char p[PATH_MAX];
        struct stat st;
        de->type = FT_UNKNOWN;
        if ((size_t)snprintf(p, sizeof p, "%s/%s", f->path, e->d_name) < sizeof p && stat(p, &st) == 0)
            de->type = ftype(st.st_mode);
    }
    closedir(dir);
    return 1;
}

u32 w2c_wasi__snapshot__preview1_fd_readdir(W *w, u32 fd, u32 buf, u32 buf_len, u64 cookie, u32 bufused)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    if (!f->is_dir) return E_NOTDIR;
    CHECK(buf, buf_len);
    CHECK(bufused, 4);
    if ((cookie == 0 || !f->ents) && !list_dir(f)) return werr(errno);
    static const struct stat no_number;
    u32 used = 0;
    for (uint64_t i = cookie; i < f->nents; ++i) {
        DirEnt *e = &f->ents[i];
        u32 nl = (u32)strlen(e->name);
        uint8_t hdr[24];
        uint64_t ino = file_number(&no_number, e->name);
        memset(hdr, 0, sizeof hdr);
        for (int b = 0; b < 8; ++b) {   /* little endian, as the module reads it */
            hdr[b] = (uint8_t)((i + 1) >> (8 * b));
            hdr[8 + b] = (uint8_t)(ino >> (8 * b));
        }
        for (int b = 0; b < 4; ++b) hdr[16 + b] = (uint8_t)(nl >> (8 * b));
        hdr[20] = e->type;
        u32 take = buf_len - used < 24 ? buf_len - used : 24;
        mem_out(buf + used, hdr, take);
        used += take;
        if (take < 24) break;
        take = buf_len - used < nl ? buf_len - used : nl;
        mem_out(buf + used, e->name, take);
        used += take;
        if (take < nl) break;
    }
    st32(bufused, used);
    return E_SUCCESS;
}

/* ------------------------------------------------------------------ path calls */
/* Joins directory `dirfd`'s host path with a guest path relative to it. A component
   that does not exist as spelled is matched case-insensitively in its parent. ".."
   never climbs above the root. */
static u32 resolve(u32 dirfd, u32 path, u32 len, char *out)
{
    Fd *d = fd_get(dirfd);
    if (!d) return E_BADF;
    if (!d->is_dir || !d->path) return E_NOTDIR;
    CHECK(path, len);
    if (len >= PATH_MAX) return E_NAMETOOLONG;
    char rel[PATH_MAX];
    mem_in(rel, path, len);
    rel[len] = 0;
    if (strlen(rel) != len) return E_INVAL;
    for (char *p = rel; *p; ++p)
        if (*p == '\\') *p = '/';
    size_t n = strlen(d->path);
    if (n >= PATH_MAX) return E_NAMETOOLONG;
    memcpy(out, d->path, n + 1);
    char *save = NULL;
    for (char *tok = strtok_r(rel, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
        if (!strcmp(tok, ".")) continue;
        if (!strcmp(tok, "..")) {
            while (n > g_root_len && out[--n] != '/') {
            }
            out[n] = 0;
            continue;
        }
        size_t tl = strlen(tok);
        if (n + 1 + tl >= PATH_MAX) return E_NAMETOOLONG;
        out[n] = '/';
        memcpy(out + n + 1, tok, tl + 1);
        struct stat st;
        if (lstat(out, &st) != 0 && errno == ENOENT) {
            out[n] = 0;
            DIR *dir = opendir(n ? out : "/");
            out[n] = '/';
            if (dir) {
                struct dirent *e;
                while ((e = readdir(dir)))
                    if (strlen(e->d_name) == tl && !strcasecmp(e->d_name, tok)) {
                        memcpy(out + n + 1, e->d_name, tl);
                        break;
                    }
                closedir(dir);
            }
        }
        n += 1 + tl;
    }
    out[n] = 0;
#ifndef HOST_PS3
    char own[PATH_MAX];
    if (coop_path(out, own, sizeof own)) strcpy(out, own);
#endif
    return E_SUCCESS;
}

static const char *guest_path(const char *host)
{
    return strncmp(host, g_root, g_root_len) ? host : host[g_root_len] ? host + g_root_len : "/";
}

/* ---- files in memory */
/* The name of a guest path from the root, without a '/' in front, taken from its letters alone. */
static int guest_name(u32 dirfd, u32 path, u32 len, char *out)
{
    Fd *d = fd_get(dirfd);
    if (!d || !d->is_dir || !d->path || len >= PATH_MAX || !mem_ok(path, len)) return 0;
    char rel[PATH_MAX];
    mem_in(rel, path, len);
    rel[len] = 0;
    if (strlen(rel) != len) return 0;
    for (char *p = rel; *p; ++p)
        if (*p == '\\') *p = '/';
    const char *base = guest_path(d->path) + 1;
    size_t n = strlen(base);
    if (n >= PATH_MAX) return 0;
    memcpy(out, base, n + 1);
    char *save = NULL;
    for (char *tok = strtok_r(rel, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
        if (!strcmp(tok, ".")) continue;
        if (!strcmp(tok, "..")) {
            while (n && out[--n] != '/') {
            }
            out[n] = 0;
            continue;
        }
        const size_t tl = strlen(tok);
        if (n + 1 + tl >= PATH_MAX) return 0;
        if (n) out[n++] = '/';
        memcpy(out + n, tok, tl + 1);
        n += tl;
    }
    return n > 0;
}

/* THE KEPT FILE: settings.json. The game looks once a second whether it was changed (the PC version's player may edit
   it meanwhile): two trips to the disk each time. On the PS3 only the game writes it, through the calls here, so its bytes
   and its date are kept from the first look until then. SM64_HOST_KEEP=1 does it elsewhere, 0 nowhere. */
static struct {
    uint8_t *bytes;
    struct stat st;
    int valid;
} g_kept;

static int kept(const char *name)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SM64_HOST_KEEP");
#ifdef HOST_PS3
        on = e ? atoi(e) != 0 : 1;
#else
        on = e && atoi(e) != 0;
#endif
    }
    if (!on || strcasecmp(name, "settings.json")) return 0;
    if (g_kept.valid) return 1;
    char p[PATH_MAX];
    if ((size_t)snprintf(p, sizeof p, "%s/settings.json", g_root) >= sizeof p) return 0;
    const int h = open(p, O_RDONLY | O_CLOEXEC);
    if (h < 0) return 0;
    if (fstat(h, &g_kept.st) == 0 && S_ISREG(g_kept.st.st_mode) && g_kept.st.st_size > 0 && g_kept.st.st_size < 1 << 20) {
        const size_t n = (size_t)g_kept.st.st_size;
        free(g_kept.bytes);
        g_kept.bytes = malloc(n);
        size_t at = 0;
        while (g_kept.bytes && at < n) {
            const ssize_t r = read(h, g_kept.bytes + at, n - at);
            if (r <= 0) break;
            at += (size_t)r;
        }
        g_kept.valid = at == n;
    }
    close(h);
    return g_kept.valid;
}

/* something is about to change at this path */
static void changes(u32 dirfd, u32 path, u32 len)
{
    char name[PATH_MAX];
    if (!guest_name(dirfd, path, len, name)) {
        g_kept.valid = 0;
        return;
    }
    if (pack_covers(name)) pack_drop(name);
    if (!strcasecmp(name, "settings.json")) g_kept.valid = 0;
}

static u32 open_failed(const char *hp, int wr, u32 oflags, int err)
{
    if (g_trace) host_log("[host] open %s (%s%s): %s\n", guest_path(hp), wr ? "w" : "r",
                          (oflags & 1) ? "+create" : "", strerror(err));
    return werr(err);
}

u32 w2c_wasi__snapshot__preview1_path_open(W *w, u32 fd, u32 dirflags, u32 path, u32 path_len, u32 oflags,
                                           u64 rights, u64 rights_inh, u32 fdflags, u32 out)
{
    (void)w;
    (void)rights_inh;
    char hp[PATH_MAX];
    CHECK(out, 4);
    int rd = (rights & RIGHT_FD_READ) != 0, wr = (rights & RIGHT_FD_WRITE) != 0;
    if (wr || (oflags & 9)) changes(fd, path, path_len);
    else if (guest_name(fd, path, path_len, hp)) {
        const PackFile *pf = pack_find(hp);
        if (pf || kept(hp)) {
            if (oflags & 2) return E_NOTDIR;
            uint8_t *own = NULL;
            const uint8_t *b = pf ? pack_bytes(pf, &own) : g_kept.bytes;
            const u32 size = pf ? pf->size : (u32)g_kept.st.st_size;
            if (!pf && (b = own = malloc(size))) memcpy(own, g_kept.bytes, size);
            if (b) {
                const int slot = fd_free();
                if (slot < 0) {
                    free(own);
                    return E_MFILE;
                }
                Fd *f = &g_fd[slot];
                memset(f, 0, sizeof *f);
                f->used = 1;
                f->host = -1;
                f->mem = b;
                f->own = own;
                f->size = size;
                f->date = pf ? PACK_DATE : (uint64_t)g_kept.st.st_mtime;
                char full[PATH_MAX + 1];
                snprintf(full, sizeof full, "%.*s/%.*s", (int)g_root_len, g_root, (int)(PATH_MAX - g_root_len - 1), hp);
                f->path = strdup(full);
                st32(out, (u32)slot);
                if (g_trace) host_log("[host] open /%s (r, in memory) -> fd %d\n", hp, slot);
                return E_SUCCESS;
            }
        } else if (pack_covers(hp) && !pack_is_dir(hp)) {
            if (g_trace) host_log("[host] open /%s (r): not in the pack\n", hp);
            return E_NOENT;
        }
    }
    u32 e = resolve(fd, path, path_len, hp);
    if (e) return e;
    struct stat st;
    int there = stat(hp, &st) == 0, dir = there && S_ISDIR(st.st_mode);
    int h = -1;
    if (!there && errno != ENOENT) return open_failed(hp, wr, oflags, errno);
    if (!there && !(oflags & 1)) return open_failed(hp, wr, oflags, ENOENT);
    if (there && (oflags & 5) == 5) return open_failed(hp, wr, oflags, EEXIST);
    if ((oflags & 2) && there && !dir) return open_failed(hp, wr, oflags, ENOTDIR);
    if (!dir) {
        int fl = O_CLOEXEC | (wr ? (rd ? O_RDWR : O_WRONLY) : O_RDONLY);
        if (oflags & 1) fl |= O_CREAT;
        if (oflags & 8) fl |= O_TRUNC;
        if (!(dirflags & 1)) fl |= O_NOFOLLOW;
        h = open(hp, fl, 0666);
        if (h < 0) return open_failed(hp, wr, oflags, errno);
    }
    const int slot = fd_free();
    if (slot < 0) {
        if (h >= 0) close(h);
        return E_MFILE;
    }
    Fd *f = &g_fd[slot];
    memset(f, 0, sizeof *f);
    f->used = 1;
    f->host = h;
    f->is_dir = dir;
    f->append = (fdflags & 1) != 0;
    f->path = strdup(hp);
    st32(out, (u32)slot);
    if (g_trace) host_log("[host] open %s (%s%s) -> fd %d\n", guest_path(hp), wr ? "w" : "r",
                          f->is_dir ? ", dir" : "", slot);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_path_filestat_get(W *w, u32 fd, u32 flags, u32 path, u32 len, u32 buf)
{
    (void)w;
    char hp[PATH_MAX];
    struct stat st;
    CHECK(buf, 64);
    if (guest_name(fd, path, len, hp)) {
        const PackFile *pf = pack_find(hp);
        const int dir = !pf && pack_is_dir(hp);
        if (pf || dir || kept(hp)) {
            if (pf || dir) mem_stat(&st, dir, pf ? pf->size : 0, PACK_DATE);
            else st = g_kept.st;
            put_filestat(buf, &st, hp);
            if (g_trace) host_log("[host] stat /%s (in memory)\n", hp);
            return E_SUCCESS;
        }
        if (pack_covers(hp)) {
            if (g_trace) host_log("[host] stat /%s: not in the pack\n", hp);
            return E_NOENT;
        }
    }
    u32 e = resolve(fd, path, len, hp);
    if (e) return e;
    if (((flags & 1) ? stat(hp, &st) : lstat(hp, &st)) != 0) {
        e = werr(errno);
        if (g_trace) host_log("[host] stat %s: not there\n", guest_path(hp));
        return e;
    }
    if (g_trace) host_log("[host] stat %s\n", guest_path(hp));
    put_filestat(buf, &st, hp);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_path_create_directory(W *w, u32 fd, u32 path, u32 len)
{
    (void)w;
    char hp[PATH_MAX];
    changes(fd, path, len);
    u32 e = resolve(fd, path, len, hp);
    if (e) return e;
    return mkdir(hp, 0777) == 0 ? E_SUCCESS : werr(errno);
}

u32 w2c_wasi__snapshot__preview1_path_remove_directory(W *w, u32 fd, u32 path, u32 len)
{
    (void)w;
    char hp[PATH_MAX];
    changes(fd, path, len);
    u32 e = resolve(fd, path, len, hp);
    if (e) return e;
    return rmdir(hp) == 0 ? E_SUCCESS : werr(errno);
}

u32 w2c_wasi__snapshot__preview1_path_unlink_file(W *w, u32 fd, u32 path, u32 len)
{
    (void)w;
    char hp[PATH_MAX];
    changes(fd, path, len);
    u32 e = resolve(fd, path, len, hp);
    if (e) return e;
    return unlink(hp) == 0 ? E_SUCCESS : werr(errno);
}

u32 w2c_wasi__snapshot__preview1_path_rename(W *w, u32 fd, u32 old_path, u32 old_len, u32 new_fd, u32 new_path,
                                             u32 new_len)
{
    (void)w;
    char a[PATH_MAX], b[PATH_MAX];
    changes(fd, old_path, old_len);
    changes(new_fd, new_path, new_len);
    u32 e = resolve(fd, old_path, old_len, a);
    if (e) return e;
    e = resolve(new_fd, new_path, new_len, b);
    if (e) return e;
#ifdef HOST_PS3
    /* The PS3 does not rename onto a file that is there. The old one is moved out of the way
       first and put back if the new one cannot take its place. */
    struct stat st;
    if (strcmp(a, b) != 0 && stat(a, &st) == 0 && stat(b, &st) == 0 && S_ISREG(st.st_mode)) {
        char old[PATH_MAX];
        if ((size_t)snprintf(old, sizeof old, "%s.old", b) >= sizeof old) return E_NAMETOOLONG;
        unlink(old);
        if (rename(b, old) != 0) return werr(errno);
        if (rename(a, b) != 0) {
            int err = errno;
            rename(old, b);
            return werr(err);
        }
        unlink(old);
        return E_SUCCESS;
    }
#endif
    return rename(a, b) == 0 ? E_SUCCESS : werr(errno);
}
