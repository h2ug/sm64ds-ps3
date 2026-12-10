/* port/wasm/host_linux/wasi.c -- the WASI preview 1 calls the module imports.
 *
 * One preopened directory, fd 3, named "/": the module's whole file system, mapped to
 * the host directory given with --root (the folder the Windows build's .exe lives in).
 * The port was written for Windows, so path components that are not found as spelled
 * are matched case-insensitively, and '\' is accepted as a separator.
 *
 * Layouts and constants: wasi-sdk's wasi/wasip1.h (snapshot preview 1). */
#define _GNU_SOURCE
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
#include <time.h>
#include <unistd.h>

#include "host.h"

typedef struct w2c_wasi__snapshot__preview1 W;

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
    uint64_t ino;
    uint8_t type;
} DirEnt;

typedef struct {
    int used;
    int host;             /* host descriptor */
    int is_dir;
    char *path;           /* host path, for directories (paths resolve under it) */
    const char *preopen;  /* guest name of a preopened directory */
    DirEnt *ents;         /* listing for fd_readdir, taken when it starts at cookie 0 */
    size_t nents;
} Fd;

#define MAX_FDS 1024
static Fd g_fd[MAX_FDS];
static char g_root[PATH_MAX];
static size_t g_root_len;

static Fd *fd_get(u32 fd) { return fd < MAX_FDS && g_fd[fd].used ? &g_fd[fd] : NULL; }

static void free_listing(Fd *f)
{
    for (size_t i = 0; i < f->nents; ++i) free(f->ents[i].name);
    free(f->ents);
    f->ents = NULL;
    f->nents = 0;
}

/* ------------------------------------------------------------------ environment */
static char **g_env;
static int g_nenv;

static void env_add(const char *kv)
{
    g_env = realloc(g_env, sizeof *g_env * (size_t)(g_nenv + 1));
    g_env[g_nenv++] = strdup(kv);
}

int wasi_init(const char *root)
{
    extern char **environ;
    if (!realpath(root, g_root)) {
        fprintf(stderr, "[host] --root %s: %s\n", root, strerror(errno));
        return 0;
    }
    g_root_len = strlen(g_root);
    for (int i = 0; i < 3; ++i) {
        g_fd[i].used = 1;
        g_fd[i].host = i;
    }
    int d = open(g_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (d < 0) {
        fprintf(stderr, "[host] --root %s: %s\n", g_root, strerror(errno));
        return 0;
    }
    g_fd[3].used = 1;
    g_fd[3].host = d;
    g_fd[3].is_dir = 1;
    g_fd[3].path = strdup(g_root);
    g_fd[3].preopen = "/";
    /* the module asks GetModuleFileName for its own path and finds its data beside it */
    env_add("PORT_WASM_EXE_PATH=/walk_window.exe");
    /* What the kit's launcher passes walk_window.exe: the asset root (its own folder,
       here "/"), and launch.sh --safe's picture path -- the software renderer, the plain
       present, no presenter thread -- the only one this host has. Overridable from the
       host environment (SM64DS_* is passed through). */
    static const char *defaults[] = {"SM64DS_ASSET_ROOT=/", "SM64DS_RENDERER=0", "SM64DS_PRESENT_BACKEND=0",
                                     "SM64DS_PRESENTER=0"};
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; ++i) {
        char key[64];
        size_t k = (size_t)(strchr(defaults[i], '=') - defaults[i]);
        memcpy(key, defaults[i], k);
        key[k] = 0;
        if (!getenv(key)) env_add(defaults[i]);
    }
    for (char **e = environ; *e; ++e)
        if ((!strncmp(*e, "PORT_", 5) || !strncmp(*e, "SM64DS_", 7)) && strncmp(*e, "PORT_WASM_EXE_PATH=", 19))
            env_add(*e);
    if (g_trace) fprintf(stderr, "[host] / is %s\n", g_root);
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
        memcpy(mem_ptr(at), g_env[i], n);
        st32(ptrs + 4u * (u32)i, at);
        at += n;
    }
    return E_SUCCESS;
}

/* ----------------------------------------------------------------------- clocks */
static int clock_of(u32 id, clockid_t *c)
{
    switch (id) {
    case 0: *c = CLOCK_REALTIME; return 1;
    case 1: *c = CLOCK_MONOTONIC; return 1;
    case 2: *c = CLOCK_PROCESS_CPUTIME_ID; return 1;
    case 3: *c = CLOCK_THREAD_CPUTIME_ID; return 1;
    }
    return 0;
}

/* SM64_HOST_TURBO=1 (testaid.c): a wait does not sleep, it moves the clock on by that
   much, so an unattended run goes as fast as the machine can and still sees the same
   passing of time between its pictures. */
static int g_turbo = -1;
static uint64_t g_skipped_ns;

int host_turbo(void)
{
    if (g_turbo < 0) {
        const char *v = getenv("SM64_HOST_TURBO");
        g_turbo = v && *v && strcmp(v, "0") != 0;
    }
    return g_turbo;
}

static uint64_t now_ns(clockid_t c)
{
    struct timespec ts;
    clock_gettime(c, &ts);
    uint64_t t = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    return c == CLOCK_REALTIME || c == CLOCK_MONOTONIC ? t + g_skipped_ns : t;
}

uint64_t host_now_ns(void) { return now_ns(CLOCK_MONOTONIC); }

u32 w2c_wasi__snapshot__preview1_clock_time_get(W *w, u32 id, u64 precision, u32 out)
{
    (void)w;
    (void)precision;
    clockid_t c;
    if (!clock_of(id, &c)) return E_INVAL;
    CHECK(out, 8);
    st64(out, now_ns(c));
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
        uint8_t tag = *mem_ptr(s + 8);
        if (tag == 0) {
            clockid_t c;
            if (!clock_of(ld32(s + 16), &c)) c = CLOCK_MONOTONIC;
            int64_t t = (int64_t)ld64(s + 24);
            if (ld16(s + 40) & 1) t -= (int64_t)now_ns(c);   /* absolute deadline */
            if (t < 0) t = 0;
            if (!have_clock || t < wait) {
                wait = t;
                clock_ud = ud;
                have_clock = 1;
            }
        } else if (tag == 1 || tag == 2) {
            u32 e = out + 32u * nev++;
            memset(mem_ptr(e), 0, 32);
            st64(e, ud);
            st8(e + 10, tag);   /* files and pipes are always ready */
        }
    }
    if (!nev && have_clock) {
        if (host_turbo()) {
            g_skipped_ns += (uint64_t)wait;
        } else {
            struct timespec ts = {(time_t)(wait / 1000000000), (long)(wait % 1000000000)};
            while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
            }
        }
        u32 e = out;
        memset(mem_ptr(e), 0, 32);
        st64(e, clock_ud);
        nev = 1;
    }
    st32(nevents, nev);
    return E_SUCCESS;
}

void w2c_wasi__snapshot__preview1_proc_exit(W *w, u32 code)
{
    (void)w;
    if (g_trace) fprintf(stderr, "[host] proc_exit(%u)\n", code);
    host_exit((int)code);
}

/* ------------------------------------------------------------------ fd calls */
static void put_filestat(u32 buf, const struct stat *st)
{
    memset(mem_ptr(buf), 0, 64);
    st64(buf + 0, (uint64_t)st->st_dev);
    st64(buf + 8, (uint64_t)st->st_ino);
    st8(buf + 16, ftype(st->st_mode));
    st64(buf + 24, (uint64_t)st->st_nlink);
    st64(buf + 32, (uint64_t)st->st_size);
    st64(buf + 40, (uint64_t)st->st_atim.tv_sec * 1000000000ull + (uint64_t)st->st_atim.tv_nsec);
    st64(buf + 48, (uint64_t)st->st_mtim.tv_sec * 1000000000ull + (uint64_t)st->st_mtim.tv_nsec);
    st64(buf + 56, (uint64_t)st->st_ctim.tv_sec * 1000000000ull + (uint64_t)st->st_ctim.tv_nsec);
}

u32 w2c_wasi__snapshot__preview1_fd_close(W *w, u32 fd)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    if (fd <= 2) return E_SUCCESS;   /* keep the host's stdio */
    close(f->host);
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
    if (fstat(f->host, &st) != 0) return werr(errno);
    int fl = fcntl(f->host, F_GETFL);
    uint16_t flags = (uint16_t)(((fl & O_APPEND) ? 1 : 0) | ((fl & O_NONBLOCK) ? 4 : 0));
    uint64_t rights = ALL_RIGHTS;
    if (S_ISCHR(st.st_mode)) rights &= ~(RIGHT_FD_SEEK | RIGHT_FD_TELL);   /* what isatty() looks for */
    memset(mem_ptr(buf), 0, 24);
    st8(buf, ftype(st.st_mode));
    st16(buf + 2, flags);
    st64(buf + 8, rights);
    st64(buf + 16, ALL_RIGHTS);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_fdstat_set_flags(W *w, u32 fd, u32 flags)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    int fl = fcntl(f->host, F_GETFL);
    fl &= ~(O_APPEND | O_NONBLOCK);
    if (flags & 1) fl |= O_APPEND;
    if (flags & 4) fl |= O_NONBLOCK;
    return fcntl(f->host, F_SETFL, fl) == 0 ? E_SUCCESS : werr(errno);
}

u32 w2c_wasi__snapshot__preview1_fd_filestat_get(W *w, u32 fd, u32 buf)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    CHECK(buf, 64);
    struct stat st;
    if (fstat(f->host, &st) != 0) return werr(errno);
    put_filestat(buf, &st);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_prestat_get(W *w, u32 fd, u32 buf)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f || !f->preopen) return E_BADF;
    CHECK(buf, 8);
    memset(mem_ptr(buf), 0, 8);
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
    memcpy(mem_ptr(path), f->preopen, n);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_fd_read(W *w, u32 fd, u32 iovs, u32 n, u32 nread)
{
    (void)w;
    Fd *f = fd_get(fd);
    if (!f) return E_BADF;
    CHECK(iovs, 8ull * n);
    CHECK(nread, 4);
    u32 total = 0;
    for (u32 i = 0; i < n; ++i) {
        u32 buf = ld32(iovs + 8 * i), len = ld32(iovs + 8 * i + 4);
        if (!len) continue;
        CHECK(buf, len);
        ssize_t r = read(f->host, mem_ptr(buf), len);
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
    CHECK(iovs, 8ull * n);
    CHECK(nwritten, 4);
    u32 total = 0;
    for (u32 i = 0; i < n; ++i) {
        u32 buf = ld32(iovs + 8 * i), len = ld32(iovs + 8 * i + 4);
        if (!len) continue;
        CHECK(buf, len);
        ssize_t r = write(f->host, mem_ptr(buf), len);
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
    CHECK(out, 8);
    int wh = whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : whence == 2 ? SEEK_END : -1;
    if (wh < 0) return E_INVAL;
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
    return fsync(f->host) == 0 ? E_SUCCESS : werr(errno);
}

static int list_dir(Fd *f)
{
    free_listing(f);
    int d = dup(f->host);
    if (d < 0) return 0;
    DIR *dir = fdopendir(d);
    if (!dir) {
        close(d);
        return 0;
    }
    rewinddir(dir);
    size_t cap = 0;
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (f->nents == cap) {
            cap = cap ? cap * 2 : 32;
            f->ents = realloc(f->ents, cap * sizeof *f->ents);
        }
        DirEnt *de = &f->ents[f->nents++];
        de->name = strdup(e->d_name);
        de->ino = (uint64_t)e->d_ino;
        struct stat st;
        /* follow links (and fill DT_UNKNOWN): the module sees what the link names */
        if (fstatat(dirfd(dir), e->d_name, &st, 0) == 0) de->type = ftype(st.st_mode);
        else de->type = e->d_type == DT_DIR ? FT_DIR : e->d_type == DT_REG ? FT_REG : FT_UNKNOWN;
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
    u32 used = 0;
    for (uint64_t i = cookie; i < f->nents; ++i) {
        DirEnt *e = &f->ents[i];
        u32 nl = (u32)strlen(e->name);
        uint8_t hdr[24];
        memset(hdr, 0, sizeof hdr);
        uint64_t next = i + 1;
        memcpy(hdr + 0, &next, 8);
        memcpy(hdr + 8, &e->ino, 8);
        memcpy(hdr + 16, &nl, 4);
        hdr[20] = e->type;
        u32 take = buf_len - used < 24 ? buf_len - used : 24;
        memcpy(mem_ptr(buf + used), hdr, take);
        used += take;
        if (take < 24) break;
        take = buf_len - used < nl ? buf_len - used : nl;
        memcpy(mem_ptr(buf + used), e->name, take);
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
    memcpy(rel, mem_ptr(path), len);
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
            if (n > g_root_len) {
                char *s = memrchr(out, '/', n);
                n = s ? (size_t)(s - out) : g_root_len;
                if (n < g_root_len) n = g_root_len;
                out[n] = 0;
            }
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
    return E_SUCCESS;
}

static const char *guest_path(const char *host)
{
    return strncmp(host, g_root, g_root_len) ? host : host[g_root_len] ? host + g_root_len : "/";
}

u32 w2c_wasi__snapshot__preview1_path_open(W *w, u32 fd, u32 dirflags, u32 path, u32 path_len, u32 oflags,
                                           u64 rights, u64 rights_inh, u32 fdflags, u32 out)
{
    (void)w;
    (void)rights_inh;
    char hp[PATH_MAX];
    u32 e = resolve(fd, path, path_len, hp);
    if (e) return e;
    CHECK(out, 4);
    int rd = (rights & RIGHT_FD_READ) != 0, wr = (rights & RIGHT_FD_WRITE) != 0;
    int fl = O_CLOEXEC;
    if (oflags & 2) fl |= O_DIRECTORY | O_RDONLY;
    else fl |= wr ? (rd ? O_RDWR : O_WRONLY) : O_RDONLY;
    if (oflags & 1) fl |= O_CREAT;
    if (oflags & 4) fl |= O_EXCL;
    if (oflags & 8) fl |= O_TRUNC;
    if (fdflags & 1) fl |= O_APPEND;
    if (fdflags & 4) fl |= O_NONBLOCK;
    if (fdflags & 2) fl |= O_DSYNC;
    if (fdflags & (8 | 16)) fl |= O_SYNC;
    if (!(dirflags & 1)) fl |= O_NOFOLLOW;
    int h = open(hp, fl, 0666);
    if (h < 0 && errno == EISDIR && !(oflags & 2)) h = open(hp, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (h < 0) {
        int err = errno;
        if (g_trace) fprintf(stderr, "[host] open %s (%s%s): %s\n", guest_path(hp), wr ? "w" : "r",
                             (oflags & 1) ? "+create" : "", strerror(err));
        return werr(err);
    }
    int slot = -1;
    for (int i = 4; i < MAX_FDS; ++i)
        if (!g_fd[i].used) {
            slot = i;
            break;
        }
    if (slot < 0) {
        close(h);
        return E_MFILE;
    }
    struct stat st;
    fstat(h, &st);
    Fd *f = &g_fd[slot];
    memset(f, 0, sizeof *f);
    f->used = 1;
    f->host = h;
    f->is_dir = S_ISDIR(st.st_mode);
    f->path = f->is_dir ? strdup(hp) : NULL;
    st32(out, (u32)slot);
    if (g_trace) fprintf(stderr, "[host] open %s (%s%s) -> fd %d\n", guest_path(hp), wr ? "w" : "r",
                         f->is_dir ? ", dir" : "", slot);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_path_filestat_get(W *w, u32 fd, u32 flags, u32 path, u32 len, u32 buf)
{
    (void)w;
    char hp[PATH_MAX];
    u32 e = resolve(fd, path, len, hp);
    if (e) return e;
    CHECK(buf, 64);
    struct stat st;
    if (((flags & 1) ? stat(hp, &st) : lstat(hp, &st)) != 0) return werr(errno);
    put_filestat(buf, &st);
    return E_SUCCESS;
}

u32 w2c_wasi__snapshot__preview1_path_create_directory(W *w, u32 fd, u32 path, u32 len)
{
    (void)w;
    char hp[PATH_MAX];
    u32 e = resolve(fd, path, len, hp);
    if (e) return e;
    return mkdir(hp, 0777) == 0 ? E_SUCCESS : werr(errno);
}

u32 w2c_wasi__snapshot__preview1_path_remove_directory(W *w, u32 fd, u32 path, u32 len)
{
    (void)w;
    char hp[PATH_MAX];
    u32 e = resolve(fd, path, len, hp);
    if (e) return e;
    return rmdir(hp) == 0 ? E_SUCCESS : werr(errno);
}

u32 w2c_wasi__snapshot__preview1_path_unlink_file(W *w, u32 fd, u32 path, u32 len)
{
    (void)w;
    char hp[PATH_MAX];
    u32 e = resolve(fd, path, len, hp);
    if (e) return e;
    return unlink(hp) == 0 ? E_SUCCESS : werr(errno);
}

u32 w2c_wasi__snapshot__preview1_path_rename(W *w, u32 fd, u32 old_path, u32 old_len, u32 new_fd, u32 new_path,
                                             u32 new_len)
{
    (void)w;
    char a[PATH_MAX], b[PATH_MAX];
    u32 e = resolve(fd, old_path, old_len, a);
    if (e) return e;
    e = resolve(new_fd, new_path, new_len, b);
    if (e) return e;
    return rename(a, b) == 0 ? E_SUCCESS : werr(errno);
}
