/* ps3_prof.c -- where the time goes in the PS3 program, by sampling it inside RPCS3.
 *
 *   cc -O2 -o ps3_prof port/wasm/debug/ps3_prof.c
 *   ps3_prof WAITFILE SECONDS OUT CMD [ARGS...]      (ps3_run.sh does it: PS3_PROF=SECONDS@PICTURE)
 *
 * Runs CMD (RPCS3) as a child, waits until WAITFILE exists, then stops every thread of the
 * console's main processor a thousand times a second for SECONDS and notes where it is. OUT gets
 * one line per place: samples, thread, guest address of the translated block (0: not in
 * translated code). ps3_prof.py puts names to them.
 *
 * RPCS3 keeps one pointer per guest instruction to the native code it made of it, at eight bytes
 * each from a fixed base; reading that table is how a native address becomes a guest one. Being
 * the parent is what lets this look at all (kernel.yama.ptrace_scope = 1). */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define GUEST_END 0x01400000u           /* the program's code lies below */
#define MAXT 16

typedef struct { uint64_t host; uint32_t guest; } Entry;
typedef struct { uint64_t pc; int thread; } Sample;

static Entry *map;
static size_t nmap;
static Sample *samp;
static size_t nsamp, csamp;

static int by_host(const void *a, const void *b)
{
    uint64_t x = ((const Entry *)a)->host, y = ((const Entry *)b)->host;
    return x < y ? -1 : x > y;
}

static void nap(long us) { struct timespec t = {us / 1000000, us % 1000000 * 1000}; nanosleep(&t, NULL); }

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* the process that holds the console: CMD's descendant with PPU threads */
static int ppu_threads(pid_t *pid, pid_t *tid, char name[][32])
{
    int n = 0;
    DIR *p = opendir("/proc");
    struct dirent *e;
    while (p && (e = readdir(p)) && !n) {
        pid_t q = atoi(e->d_name);
        if (q <= 0) continue;
        char path[300], comm[32];
        snprintf(path, sizeof path, "/proc/%d/task", q);
        DIR *t = opendir(path);
        struct dirent *f;
        while (t && (f = readdir(t)) && n < MAXT) {
            if (f->d_name[0] == '.') continue;
            snprintf(path, sizeof path, "/proc/%d/task/%s/comm", q, f->d_name);
            FILE *c = fopen(path, "r");
            if (!c) continue;
            if (fgets(comm, sizeof comm, c) && !strncmp(comm, "PPU[", 4)) {
                comm[strcspn(comm, "\n")] = 0;
                strcpy(name[n], comm);
                tid[n++] = atoi(f->d_name);
                *pid = q;
            }
            fclose(c);
        }
        if (t) closedir(t);
    }
    if (p) closedir(p);
    return n;
}

static void read_table(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/mem", pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror(path); return; }
    size_t len = GUEST_END * 2ull;
    uint64_t *t = malloc(len), best = 0;
    size_t most = 0;
    for (uint64_t base = 0x100000000ull; base < 0x4000000000ull; base += 0x100000000ull) {
        uint64_t v[256];
        size_t n = 0;
        if (pread(fd, v, sizeof v, (off_t)(base + 0x100000ull * 2)) != sizeof v) continue;
        for (int i = 0; i < 256; ++i) {
            uint64_t h = v[i] & 0xffffffffffffull;
            n += h > 0x10000 && h < 0x7fffffffffffull;
        }
        if (n > most) { most = n; best = base; }
    }
    fprintf(stderr, "ps3_prof: code table at %#llx (%zu of 256 entries look right)\n", (unsigned long long)best, most);
    if (!best) return;
    for (size_t at = 0; at < len; at += 1 << 16)
        if (pread(fd, (char *)t + at, 1 << 16, (off_t)(best + at)) != 1 << 16) memset((char *)t + at, 0, 1 << 16);
    map = malloc(sizeof *map * (GUEST_END / 4));
    for (uint32_t g = 0x10000; g < GUEST_END; g += 4) {
        uint64_t h = t[g / 4] & 0xffffffffffffull;
        if (h) map[nmap++] = (Entry){h, g};
    }
    qsort(map, nmap, sizeof *map, by_host);
    /* most instructions share the pointers of a few general routines: those are no block's start */
    size_t w = 0;
    for (size_t i = 0; i < nmap;) {
        size_t j = i;
        while (j < nmap && map[j].host == map[i].host) ++j;
        if (j - i <= 4) map[w++] = map[i];
        i = j;
    }
    nmap = w;
    fprintf(stderr, "ps3_prof: %zu translated blocks\n", nmap);
    free(t);
    close(fd);
}

static uint32_t guest_of(uint64_t pc)
{
    size_t lo = 0, hi = nmap;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (map[m].host <= pc) lo = m + 1; else hi = m;
    }
    return lo && pc - map[lo - 1].host < 0x8000 ? map[lo - 1].guest : 0;
}

typedef struct { int thread; uint32_t guest; uint64_t pc; } Key;
static int by_key(const void *a, const void *b) { return memcmp(a, b, sizeof(Key)); }

int main(int argc, char **argv)
{
    if (argc < 5) { fprintf(stderr, "usage: ps3_prof WAITFILE SECONDS OUT CMD [ARGS...]\n"); return 2; }
    double secs = atof(argv[2]);
    pid_t child = fork();
    if (!child) { execvp(argv[4], argv + 4); _exit(127); }
    int st, over = 0;
    struct stat sb;
    while (stat(argv[1], &sb) && !over) { over = waitpid(child, &st, WNOHANG) == child; nap(50000); }
    pid_t pid = 0, tid[MAXT];
    char name[MAXT][32];
    int n = over ? 0 : ppu_threads(&pid, tid, name);
    for (int i = 0; i < n; ++i)
        if (ptrace(PTRACE_SEIZE, tid[i], 0, 0)) { perror("ptrace"); n = 0; }
    if (n) {
        csamp = (size_t)(secs * 1100) * n + 16;
        samp = malloc(sizeof *samp * csamp);
        double end = now() + secs;
        while (now() < end && nsamp + n < csamp) {
            for (int i = 0; i < n; ++i) {
                struct user_regs_struct r;
                int s;
                if (ptrace(PTRACE_INTERRUPT, tid[i], 0, 0)) continue;
                if (waitpid(tid[i], &s, __WALL) != tid[i] || !WIFSTOPPED(s)) continue;
                if (!ptrace(PTRACE_GETREGS, tid[i], 0, &r)) samp[nsamp++] = (Sample){r.rip, i};
                int sig = s >> 16 == PTRACE_EVENT_STOP ? 0 : WSTOPSIG(s);
                ptrace(PTRACE_CONT, tid[i], 0, sig);
            }
            nap(900);
        }
        read_table(pid);
        for (int i = 0; i < n; ++i) {       /* let go: a thread can only be detached while it is stopped */
            int s;
            if (!ptrace(PTRACE_INTERRUPT, tid[i], 0, 0) && waitpid(tid[i], &s, __WALL) == tid[i])
                ptrace(PTRACE_DETACH, tid[i], 0, s >> 16 == PTRACE_EVENT_STOP ? 0 : WSTOPSIG(s));
        }
        Key *k = malloc(sizeof *k * nsamp);
        memset(k, 0, sizeof *k * nsamp);
        for (size_t i = 0; i < nsamp; ++i) {
            k[i].thread = samp[i].thread;
            k[i].guest = guest_of(samp[i].pc);
            k[i].pc = k[i].guest ? 0 : samp[i].pc & ~0xfffull;
        }
        qsort(k, nsamp, sizeof *k, by_key);
        FILE *o = fopen(argv[3], "w");
        for (int i = 0; i < n; ++i) fprintf(o, "thread %d %s\n", i, name[i]);
        for (size_t i = 0; i < nsamp;) {
            size_t j = i;
            while (j < nsamp && !memcmp(&k[i], &k[j], sizeof *k)) ++j;
            fprintf(o, "%zu %d 0x%08x 0x%llx\n", j - i, k[i].thread, k[i].guest, (unsigned long long)k[i].pc);
            i = j;
        }
        fclose(o);
        fprintf(stderr, "ps3_prof: %zu samples of %d threads\n", nsamp, n);
    }
    while (!over) over = waitpid(child, &st, 0) == child;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
