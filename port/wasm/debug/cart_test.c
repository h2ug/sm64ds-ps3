/* port/wasm/debug/cart_test.c -- cart.c and pack.c by themselves, for cart_test.py.
 *   cart_test look FILE            cart_test install FILE ROOT [STOP]            cart_test ready ROOT
 *   cart_test files ROOT           every file the game would be given: name, length, a sum of its bytes */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cart.h"
#include "host.h"
#include "pack.h"

int g_trace;
void host_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}
uint64_t host_clock_ns(int realtime)
{
    struct timespec t;
    clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int no(CartWork *w) { return w->done > w->total / 2; }

static int each_file(const char *root)
{
    char line[1024], name[1100];
    pack_start(root);
    while (fgets(line, sizeof line, stdin)) {          /* the names to ask for, one a line, as files.tsv has them */
        line[strcspn(line, "\n")] = 0;
        snprintf(name, sizeof name, "extracted/dsd/files/%s", line);
        const PackFile *f = pack_find(name);
        uint8_t *own = NULL;
        const uint8_t *b = f ? pack_bytes(f, &own) : NULL;
        uint64_t sum = 14695981039346656037ull;
        for (uint32_t i = 0; b && i < f->size; ++i) sum = (sum ^ b[i]) * 1099511628211ull;
        printf("%s\t%u\t%016llx\t%d\n", line, f ? (unsigned)f->size : 0, (unsigned long long)sum, b != NULL);
        free(own);
    }
    printf("folder %d, other folder %d, no such file %d\n", pack_is_dir("extracted/dsd/files/data"), pack_is_dir("extracted/dsd/nothing"),
           pack_find("extracted/dsd/files/data/nothing.bin") != NULL);
    return 0;
}

int main(int argc, char **argv)
{
    CartInfo info;
    CartWork work = {0};
    int r;
    if (argc == 3 && !strcmp(argv[1], "look")) {
        r = cart_look(argv[2], &info);
        printf("%d %s | code %s, %u of %llu bytes\n", r, cart_said(r), info.code, (unsigned)info.used, (unsigned long long)info.size);
        return r;
    }
    if (argc == 3 && !strcmp(argv[1], "ready")) return printf("%d\n", cart_ready(argv[2])), 0;
    if (argc == 3 && !strcmp(argv[1], "files")) return each_file(argv[2]);
    if (argc >= 4 && !strcmp(argv[1], "install")) {
        const uint64_t t = host_clock_ns(0);
        if (argc > 4) work.step = no;
        r = cart_install(argv[2], argv[3], &work);
        printf("%d %s | %.0f ms, %u of %u\n", r, cart_said(r), (double)(host_clock_ns(0) - t) / 1e6, (unsigned)work.done, (unsigned)work.total);
        return r;
    }
    return fprintf(stderr, "cart_test look|install|ready|files ...\n"), 99;
}
