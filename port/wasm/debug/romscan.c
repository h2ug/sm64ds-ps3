/* port/wasm/debug/romscan.c -- does a file hold a piece of the cartridge? For romscan.py.
 *   romscan CART.list FILE...      CART.list: lines "name<TAB>path", the cartridge's parts, unpacked
 * Every WIN bytes of the files (at every place) are looked for in every place of the parts: as they are, with the bytes of each
 * 16 or 32 bit number turned round, and backwards (the PS3 keeps the module's memory that way). Places that say nothing (few
 * different bytes: zeros, ramps, patterns) do not count. Prints each stretch found once, the longest first. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIN = 24, LEAST = 32, MODES = 4 };
static const char *const mode_name[MODES] = {"", " (bytes of 16-bit numbers turned)", " (bytes of 32-bit numbers turned)", " (backwards)"};

typedef struct { uint8_t *p; size_t n; char name[256]; } Blob;
typedef struct { uint64_t h; uint32_t file, at; } Slot;
static Slot *g_slot;
static uint64_t g_mask;

static Blob whole(const char *path, const char *name)
{
    Blob b = {0};
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "romscan: %s: not there\n", path); exit(2); }
    fseek(f, 0, SEEK_END);
    b.n = (size_t)ftell(f);
    rewind(f);
    b.p = malloc(b.n + 1);
    if (fread(b.p, 1, b.n, f) != b.n) exit(2);
    fclose(f);
    snprintf(b.name, sizeof b.name, "%s", name);
    return b;
}

static int says_something(const uint8_t *p)
{
    uint8_t seen[32] = {0};
    int n = 0, small = 0, steps = 0;
    for (int i = 0; i < WIN; ++i) {
        if (!(seen[p[i] >> 3] & 1 << (p[i] & 7))) ++n;
        seen[p[i] >> 3] |= (uint8_t)(1 << (p[i] & 7));
        small += p[i] < 4 || p[i] == 0xff;
        /* counting up (or down, or not at all) in numbers of 8, 16 or 32 bits */
        for (int k = 1; k <= 4; k *= 2)
            if (i >= 2 * k && (uint8_t)(p[i] - p[i - k]) == (uint8_t)(p[i - k] - p[i - 2 * k])) { ++steps; break; }
    }
    return n >= 9 && small <= WIN * 5 / 8 && steps < WIN * 5 / 8;
}

static uint64_t hash(const uint8_t *p)
{
    uint64_t a, b, c;
    memcpy(&a, p, 8);
    memcpy(&b, p + 8, 8);
    memcpy(&c, p + 16, 8);
    a = (a ^ b * 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull;
    a = (a ^ a >> 29 ^ c) * 0x94D049BB133111EBull;
    return (a ^ a >> 32) | 1;
}

typedef struct { uint32_t file, at, part, from, n, mode; } Hit;
static int longer(const void *a, const void *b) { return (int)((const Hit *)b)->n - (int)((const Hit *)a)->n; }

int main(int argc, char **argv)
{
    const int files = argc - 2;
    if (files < 1) return fprintf(stderr, "romscan CART.list FILE...\n"), 2;
    Blob *f = calloc((size_t)files, sizeof *f), *part = NULL;
    size_t total = 0, parts = 0, checked = 0, hits = 0, room = 0;
    for (int i = 0; i < files; ++i) total += (f[i] = whole(argv[2 + i], argv[2 + i])).n;
    for (g_mask = 1024; g_mask < total * 2; g_mask *= 2) {}
    g_slot = calloc(g_mask, sizeof *g_slot);
    --g_mask;
    uint8_t **covered = calloc((size_t)files, sizeof *covered);
    for (int i = 0; i < files; ++i) {
        covered[i] = calloc(1, f[i].n + 1);
        for (size_t at = 0; at + WIN <= f[i].n; ++at) {
            if (!says_something(f[i].p + at)) continue;
            const uint64_t h = hash(f[i].p + at);
            uint64_t s = h & g_mask;
            while (g_slot[s].h && g_slot[s].h != h) s = (s + 1) & g_mask;
            if (!g_slot[s].h) g_slot[s] = (Slot){h, (uint32_t)i, (uint32_t)at};
            ++checked;
        }
    }
    FILE *l = fopen(argv[1], "r");
    char line[2048];
    Hit *hit = NULL;
    size_t bytes = 0;
    while (l && fgets(line, sizeof line, l)) {
        line[strcspn(line, "\n")] = 0;
        char *path = strchr(line, '\t');
        if (!path) continue;
        *path++ = 0;
        part = realloc(part, (parts + 1) * sizeof *part);
        Blob b = part[parts] = whole(path, line);
        bytes += b.n;
        uint8_t *q = malloc(b.n + 8);
        for (uint32_t mode = 0; mode < MODES; ++mode) {
            for (size_t i = 0; i < b.n; ++i) {
                const size_t j = mode == 3 ? b.n - 1 - i : mode == 0 ? i : i ^ (mode == 1 ? 1 : 3);
                q[i] = j < b.n ? b.p[j] : 0;
            }
            for (size_t at = 0; at + WIN <= b.n; ++at) {
                const uint64_t h = hash(q + at);
                uint64_t s = h & g_mask;
                while (g_slot[s].h && g_slot[s].h != h) s = (s + 1) & g_mask;
                if (!g_slot[s].h) continue;
                const Blob *o = &f[g_slot[s].file];
                size_t a = g_slot[s].at, e = 0, before = 0;
                if (memcmp(o->p + a, q + at, WIN)) continue;
                while (a + e < o->n && at + e < b.n && o->p[a + e] == q[at + e]) ++e;
                while (before < a && before < at && o->p[a - before - 1] == q[at - before - 1]) ++before;
                a -= before;
                e += before;
                if (e >= LEAST) {
                    size_t fresh = 0;
                    for (size_t i = 0; i < e; ++i) fresh += !covered[g_slot[s].file][a + i];
                    if (fresh >= WIN) {
                        if (hits == room) hit = realloc(hit, (room = room * 2 + 256) * sizeof *hit);
                        hit[hits++] = (Hit){g_slot[s].file, (uint32_t)a, (uint32_t)parts, (uint32_t)(at - before), (uint32_t)e, mode};
                        memset(covered[g_slot[s].file] + a, 1, e);
                    }
                    at += e - before - WIN;
                }
            }
        }
        free(q);
        ++parts;
    }
    if (hits) qsort(hit, hits, sizeof *hit, longer);
    size_t sum = 0;
    for (size_t i = 0; i < hits; ++i) {
        const Hit *h = &hit[i];
        sum += h->n;
        printf("%u\t%s\t0x%x\t%s\t0x%x%s\t", (unsigned)h->n, f[h->file].name, (unsigned)h->at, part[h->part].name, (unsigned)h->from, mode_name[h->mode]);
        for (int k = 0; k < 16; ++k) printf("%02x", f[h->file].p[h->at + (uint32_t)k]);
        printf("\n");
    }
    fprintf(stderr, "%d files, %.1f MB, %zu places that say something; %zu parts of the cartridge, %.1f MB, each in %d ways: %zu stretches, %zu bytes\n", files,
            total / 1e6, checked, parts, bytes / 1e6, MODES, hits, sum);
    return hits != 0;
}
