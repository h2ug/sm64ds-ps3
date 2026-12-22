/* port/wasm/host_common/cart.c -- see cart.h */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef HOST_PS3
#include <lv2/sysfs.h>
#include <sysmodule/sysmodule.h>
#else
#include <sys/statvfs.h>
#endif

#include "cart.h"
#ifdef HOST_PS3
#include "host.h"
#endif

enum { MB = 1 << 20, PIECE = 256 << 10, LAYOUT = 1 };   /* LAYOUT: another number makes every console make its tables again */

/* The European cartridge (No-Intro: 16 MB, SHA-1 1367529f...): the SHA-256 of where its parts lie (header 0x20..0x5f), its
   length (0x80) and everything from 0x8000 to that length. Left out is what differs between two good dumps: the secure area,
   which some programs write encrypted, the rest of the header, and what follows the cartridge's end. */
static const char g_right[] = "4e2f6b30611c57358c005bc05d52a4961fc53d233bd33a1ffd18244939b3a6e9";

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }

const char *cart_said(int r)
{
    static const char *const t[] = {"all is well", "the file cannot be read", "not a DS cartridge", "another game", "another region's cartridge",
                                    "the file is shorter than the cartridge", "its contents are not the shop's cartridge's",
                                    "not enough room on the disk", "the disk did not take it", "the package's romdata lists are missing or damaged",
                                    "not enough memory", "stopped"};
    return r >= 0 && r < (int)(sizeof t / sizeof t[0]) ? t[r] : "?";
}

/* ------------------------------------------------------------------ SHA-256 */
typedef struct {
    uint32_t h[8];
    uint64_t n;
    uint8_t part[64];
} Sha;

static void sha_start(Sha *s)
{
    static const uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, h, sizeof h);
    s->n = 0;
}

static void sha_block(uint32_t *h, const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
        0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
        0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
        0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
        0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
        0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; ++i) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))
    for (int i = 16; i < 64; ++i)
        w[i] = w[i - 16] + w[i - 7] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ w[i - 15] >> 3) + (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10);
    memcpy(v, h, sizeof v);
    for (int i = 0; i < 64; ++i) {
        const uint32_t a = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
        const uint32_t b = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof *v);
        v[4] += a;
        v[0] = a + b;
    }
#undef ROR
    for (int i = 0; i < 8; ++i) h[i] += v[i];
}

static void sha_add(Sha *s, const uint8_t *p, size_t n)
{
    size_t have = s->n & 63;
    s->n += n;
    if (have) {
        const size_t take = n < 64 - have ? n : 64 - have;
        memcpy(s->part + have, p, take);
        p += take;
        n -= take;
        if (have + take < 64) return;
        sha_block(s->h, s->part);
    }
    for (; n >= 64; p += 64, n -= 64) sha_block(s->h, p);
    memcpy(s->part, p, n);
}

static void sha_end(Sha *s, char hex[65])
{
    const uint64_t bits = s->n * 8;
    uint8_t tail[72] = {0x80};
    const size_t pad = (s->n & 63) < 56 ? 56 - (s->n & 63) : 120 - (s->n & 63);
    for (int i = 0; i < 8; ++i) tail[pad + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_add(s, tail, pad + 8);
    for (int i = 0; i < 8; ++i) snprintf(hex + 8 * i, 9, "%08x", (unsigned)s->h[i]);
}

/* ------------------------------------------------------------------ files */
static int read_all(int f, void *to, size_t n)
{
    uint8_t *p = to;
    while (n) {
        const ssize_t r = read(f, p, n);
        if (r <= 0) return 0;
        p += r;
        n -= (size_t)r;
    }
    return 1;
}

static int write_all(int f, const void *from, size_t n)
{
    const uint8_t *p = from;
    while (n) {
        const ssize_t r = write(f, p, n);
        if (r <= 0) return 0;
        p += r;
        n -= (size_t)r;
    }
    return 1;
}

static int path_of(char out[1024], const char *root, const char *name)
{
    return (size_t)snprintf(out, 1024, "%s/%s", root, name) < 1024;
}

/* the PS3 does not rename over a file that is there */
static int put_in_place(const char *made, const char *name)
{
    unlink(name);
    return rename(made, name) == 0;
}

/* under another name until it is on the disk whole */
static int file_make(const char *root, const char *name, const void *data, size_t n)
{
    char path[1024], made[1024 + 8];
    if (!path_of(path, root, name)) return CART_WRITE;
    snprintf(made, sizeof made, "%s.new", path);
    const int f = open(made, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (f < 0) return CART_WRITE;
    int ok = write_all(f, data, n) && fsync(f) == 0;
    ok = close(f) == 0 && ok;
    if (ok) ok = put_in_place(made, path);
    if (!ok) unlink(made);
    return ok ? CART_OK : CART_WRITE;
}

/* a whole small file, with a 0 behind it; NULL: it is not there */
static uint8_t *file_whole(const char *root, const char *name, size_t *size)
{
    char path[1024];
    struct stat st;
    if (!path_of(path, root, name) || stat(path, &st) || st.st_size < 0 || st.st_size > 64 * MB) return NULL;
    const int f = open(path, O_RDONLY);
    if (f < 0) return NULL;
    uint8_t *p = malloc((size_t)st.st_size + 1);
    if (p && !read_all(f, p, (size_t)st.st_size)) {
        free(p);
        p = NULL;
    }
    close(f);
    if (p) p[*size = (size_t)st.st_size] = 0;
    return p;
}

static int room_for(const char *root, uint64_t bytes)
{
#ifdef HOST_PS3
    char disk[64];
    u32 block = 0;
    u64 blocks = 0;
    const char *end = strchr(root + 1, '/');
    snprintf(disk, sizeof disk, "%.*s", end ? (int)(end - root) : (int)strlen(root), root);
    /* what cannot be found out counts as enough: writing will tell */
    const s32 in = sysModuleLoad(SYSMODULE_FS);
    if (in && in != (s32)0x80012001) return 1;                         /* that one: it is loaded already */
    if (sysFsGetFreeSize(disk, &block, &blocks) || !block) return 1;
    host_log("[ps3] %s has %u MB free\n", disk, (unsigned)(blocks * block >> 20));
    return blocks * block >= bytes;
#else
    struct statvfs s;
    return statvfs(root, &s) || (uint64_t)s.f_bavail * s.f_frsize >= bytes;
#endif
}

static int stopped(CartWork *w) { return w->step && w->step(w); }

/* ------------------------------------------------------------------ text that grows */
typedef struct {
    char *p;
    size_t n, room;
    int bad;
} Text;

static void put(Text *t, const char *fmt, ...)
{
    va_list ap;
    if (t->bad) return;
    if (t->room - t->n < 1024) {
        char *p = realloc(t->p, t->room = t->room * 2 + 65536);
        if (!p) {
            t->bad = 1;
            return;
        }
        t->p = p;
    }
    va_start(ap, fmt);
    const int n = vsnprintf(t->p + t->n, 1024, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= 1024) t->bad = 1;
    else t->n += (size_t)n;
}

static int put_file(Text *t, const char *root, const char *name)
{
    const int r = t->bad ? CART_MEMORY : file_make(root, name, t->p, t->n);
    free(t->p);
    memset(t, 0, sizeof *t);
    return r;
}

/* ------------------------------------------------------------------ the cartridge's list of files */
int cart_list(const uint8_t *fnt, uint32_t fnt_size, const uint8_t *fat, uint32_t fat_size, uint32_t used, CartList *out)
{
    typedef struct { uint16_t dir; uint32_t base; } Todo;      /* base: its path in names, without a / at the end */
    enum { DIRS = 0x1000 };
    const uint32_t ids = fat_size / 8;
    uint32_t todo = 1, at = 0, room = 0, n = 0;
    Todo *q = calloc(DIRS, sizeof *q);
    uint8_t *seen = calloc(DIRS, 1);
    CartFile *by_id = calloc(ids ? ids : 1, sizeof *by_id);
    char *names = NULL;
    int r = CART_CHANGED;
    memset(out, 0, sizeof *out);
    if (!q || !seen || !by_id) r = CART_MEMORY;
    else seen[0] = 1;
    n = 1;                                                      /* names[0] is the top folder's empty path */
    for (; r != CART_MEMORY && at < todo; ++at) {
        const uint32_t e = q[at].dir * 8u;
        if (e + 8 > fnt_size) goto done;
        uint32_t o = le32(fnt + e), id = le16(fnt + e + 4);
        for (;;) {
            if (o >= fnt_size) goto done;
            const uint32_t t = fnt[o++], len = t & 0x7f;
            if (!t) break;
            if (o + len + (t & 0x80 ? 2 : 0) > fnt_size) goto done;
            if (room - n < 1024 || !names) {
                char *p = realloc(names, room += 65536);
                if (!p) {
                    r = CART_MEMORY;
                    goto done;
                }
                if (!names) p[0] = 0;
                names = p;
            }
            const uint32_t name = n;
            const size_t base = strlen(names + q[at].base);
            if (base + len + 2 > 1024) goto done;
            memcpy(names + n, names + q[at].base, base);
            n += (uint32_t)base;
            if (base) names[n++] = '/';
            memcpy(names + n, fnt + o, len);
            n += len;
            names[n++] = 0;
            o += len;
            if (t & 0x80) {
                const uint32_t d = le16(fnt + o) & 0xfff;
                o += 2;
                if (!seen[d]) {
                    seen[d] = 1;
                    q[todo].dir = (uint16_t)d;
                    q[todo++].base = name;
                }
                continue;
            }
            if (id >= ids) goto done;
            const uint32_t from = le32(fat + id * 8), to = le32(fat + id * 8 + 4);
            if (to < from || to > used) goto done;
            by_id[id].id = id;
            by_id[id].name = name;
            by_id[id].at = from;
            by_id[id].size = to - from;
            ++id;
        }
    }
    if (r != CART_MEMORY) {
        for (uint32_t i = 0; i < ids; ++i)
            if (by_id[i].name) by_id[out->files++] = by_id[i];
        r = out->files ? CART_OK : CART_CHANGED;
    }
done:
    free(q);
    free(seen);
    if (r != CART_OK) {
        free(names);
        free(by_id);
        out->files = 0;
        return r;
    }
    out->file = by_id;
    out->names = names;
    out->names_size = n;
    return r;
}

/* ------------------------------------------------------------------ the cartridge's programs, packed from the end */
static uint8_t *expand(const uint8_t *d, uint32_t n, uint32_t *size)
{
    const uint32_t extra = n >= 8 ? le32(d + n - 4) : 0;
    uint8_t *all;
    if (!extra) {                       /* marked as packed, but it is not */
        if ((all = malloc(n ? n : 1))) memcpy(all, d, n);
        *size = n;
        return all;
    }
    const uint32_t head = d[n - 5];
    uint32_t packed = le32(d + n - 8) & 0xffffff;
    if (head < 8 || head > n || packed > n || packed < head || extra > 16 * MB) return NULL;
    const uint32_t plain = n - packed, len = n + extra - plain;
    if (!(all = malloc((size_t)plain + len))) return NULL;
    memcpy(all, d, plain);
    uint8_t *const end = all + plain + len - 1;                 /* done bytes lie behind end - done */
    const uint8_t *const from = d + plain + packed - head - 1;
    const uint32_t have = packed - head;
    uint32_t got = 0, done = 0, flags = 0, mask = 1;
    while (done < len) {
        if (mask == 1) {
            if (got >= have) goto bad;
            flags = from[-(int32_t)got++];
            mask = 0x80;
        } else {
            mask >>= 1;
        }
        if (flags & mask) {
            if (got + 2 > have) goto bad;
            const uint32_t a = from[-(int32_t)got], b = from[-(int32_t)got - 1];
            uint32_t count = (a >> 4) + 3, back = ((a & 15) << 8 | b) + 3;
            got += 2;
            if (back > done) {
                if (done < 2) goto bad;
                back = 2;
            }
            if (count > len - done) goto bad;
            for (; count; --count, ++done) end[-(int32_t)done] = end[(int32_t)back - (int32_t)done];
        } else {
            if (got >= have) goto bad;
            end[-(int32_t)done++] = from[-(int32_t)got++];
        }
    }
    *size = plain + len;
    return all;
bad:
    free(all);
    return NULL;
}

/* ------------------------------------------------------------------ what the port wants besides the files */
static const char *kind_of(const char *path)
{
    static const char *const k[][2] = {{".bca", "animation"}, {".bmd", "model"}, {".btp", "texture-sequence"}, {".kcl", "collision"},
                                       {".narc", "archive"}, {".sdat", "sound-archive"}, {".bin", "data"}};
    const char *file = strrchr(path, '/'), *ext = strrchr(path, '.');
    if (ext && ext > (file ? file + 1 : path))
        for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
            if (!strcasecmp(ext, k[i][0])) return k[i][1];
    return "file";
}

static const char *g_sort_names;
static int by_name(const void *a, const void *b)
{
    return strcmp(g_sort_names + (*(const CartFile *const *)a)->name, g_sort_names + (*(const CartFile *const *)b)->name);
}

/* the program's number (0..) for an "arm9", "arm7" or "ov012"; images holds them once they are needed */
enum { ARM9, ARM7, OV0, IMAGES = OV0 + 256 };
typedef struct {
    const uint8_t *rom;
    uint32_t used;
    uint32_t fat, fats, ovt, ovts;          /* where, and how many */
    uint8_t *p[IMAGES];
    uint32_t n[IMAGES];
    CartWork *work;
} Programs;

static int program(Programs *g, int i)
{
    const uint8_t *h = g->rom, *d;
    uint32_t at, n, packed = 1;
    if (g->p[i]) return CART_OK;
    if (i == ARM9) {
        at = le32(h + 0x20);
        n = le32(h + 0x2c);
    } else if (i == ARM7) {
        at = le32(h + 0x30);
        n = le32(h + 0x3c);
        packed = 0;
        if (!n) return CART_CHANGED;
    } else {
        uint32_t k = 0;
        while (k < g->ovts && le32(h + g->ovt + 32 * k) != (uint32_t)(i - OV0)) ++k;
        if (k == g->ovts) return CART_CHANGED;
        d = h + g->ovt + 32 * k;
        const uint32_t id = le32(d + 24);
        packed = d[31] & 1;
        if (id >= g->fats) return CART_CHANGED;
        at = le32(h + g->fat + 8 * id);
        n = le32(h + g->fat + 8 * id + 4) - at;
    }
    if (at > g->used || n > g->used - at) return CART_CHANGED;
    if (packed) g->p[i] = expand(h + at, n, &g->n[i]);
    else if ((g->p[i] = malloc(n ? n : 1))) memcpy(g->p[i], h + at, g->n[i] = n);
    g->work->done += n;
    return g->p[i] ? CART_OK : CART_CHANGED;
}

static int number(char **p, uint32_t *v)
{
    char *end;
    errno = 0;
    const unsigned long long x = **p >= '0' && **p <= '9' ? strtoull(*p, &end, 10) : (end = *p, 0);
    if (end == *p || errno || x > 0xffffffffu || (*end && *end != '\t' && *end != '\n' && *end != '\r')) return 0;
    *v = (uint32_t)x;
    *p = *end == '\t' ? end + 1 : end;
    return 1;
}

/* the recipe's first line: the blob's check sum and length */
static int recipe_head(const char *t, char sum[65], uint32_t *total)
{
    unsigned n = 0;
    if (sscanf(t, "# romdata-recipe v1 %64[0-9a-f] %u", sum, &n) != 2 || strlen(sum) != 64 || !n || n > 64u * MB) return 0;
    *total = n;
    return 1;
}

/* romdata.bin: each line of the recipe is a place in it, a length, a program and a place in that */
static int romdata(Programs *g, const char *root)
{
    size_t size;
    char sum[65], got[65], manifest[128];
    uint32_t total;
    char *text = (char *)file_whole(root, "romdata.recipe.tsv", &size);
    uint8_t *blob = NULL;
    int r = CART_PACKAGE;
    if (!text || !recipe_head(text, sum, &total)) goto done;
    if (!(blob = calloc(1, total))) {
        r = CART_MEMORY;
        goto done;
    }
    for (char *l = text, *next; l && *l; l = next) {
        if ((next = strchr(l, '\n'))) ++next;
        if (*l == '#' || *l == '\n' || *l == '\r') continue;
        uint32_t at, n, from, ov = 0;
        char *s = l;
        int i;
        if (!number(&s, &at) || !number(&s, &n)) goto done;
        if (!strncmp(s, "arm9\t", 5)) i = ARM9;
        else if (!strncmp(s, "arm7\t", 5)) i = ARM7;
        else if (sscanf(s, "ov%3u\t", (unsigned *)&ov) == 1 && ov < IMAGES - OV0) i = OV0 + (int)ov;
        else goto done;
        if (!(s = strchr(s, '\t'))) goto done;
        ++s;
        if (!number(&s, &from) || at > total || n > total - at) goto done;
        if (!g->p[i]) {
            if ((r = program(g, i)) != CART_OK) goto done;
            r = CART_STOPPED;
            if (stopped(g->work)) goto done;
        }
        r = CART_PACKAGE;
        if (from < g->n[i]) memcpy(blob + at, g->p[i] + from, n < g->n[i] - from ? n : g->n[i] - from);   /* beyond it: zeros */
    }
    Sha sha;
    sha_start(&sha);
    sha_add(&sha, blob, total);
    sha_end(&sha, got);
    if (strcmp(got, sum)) goto done;        /* the cartridge was checked before: it is the recipe */
    r = file_make(root, "build/assets/romdata.bin", blob, total);
    /* the game reads no more of it than this line (hal/romdata_loader.cpp) */
    snprintf(manifest, sizeof manifest, "# romdata-manifest v1 %s %u\n", sum, (unsigned)total);
    if (r == CART_OK) r = file_make(root, "build/assets/romdata.manifest", manifest, strlen(manifest));
done:
    free(text);
    free(blob);
    return r;
}

static int tables(const uint8_t *rom, uint32_t used, const char *root, CartWork *work)
{
    const uint32_t fnt = le32(rom + 0x40), fnts = le32(rom + 0x44), fat = le32(rom + 0x48), fats = le32(rom + 0x4c), ovt = le32(rom + 0x50),
                   ovts = le32(rom + 0x54), ovt7 = le32(rom + 0x58), ovt7s = le32(rom + 0x5c);
    enum { HANDLES_AT = 0x020BD4B8, HANDLES = 0x80A };          /* overlay 0's list of files by handle */
    char path[1024];
    CartList list;
    Text t = {0};
    static Programs g;
    int r = cart_list(rom + fnt, fnts, rom + fat, fats, used, &list);
    if (r != CART_OK) return r;
    memset(&g, 0, sizeof g);
    g.rom = rom;
    g.used = used;
    g.fat = fat;
    g.fats = fats / 8;
    g.ovt = ovt;
    g.ovts = ovts / 32;
    g.work = work;
    const CartFile **sorted = malloc(list.files * sizeof *sorted);
    if (!sorted) {
        r = CART_MEMORY;
        goto done;
    }
    if (path_of(path, root, "build")) mkdir(path, 0777);
    if (path_of(path, root, "build/assets")) mkdir(path, 0777);

    put(&t, "file_id\thex_id\tpath\tkind\tsize\n");
    for (uint32_t i = 0; i < list.files; ++i) {
        const CartFile *f = &list.file[i];
        const char *name = list.names + f->name;
        sorted[i] = f;
        put(&t, "%u\t0x%04x\t%s\t%s\t%u\n", (unsigned)f->id, (unsigned)f->id, name, kind_of(name), (unsigned)f->size);
    }
    if ((r = put_file(&t, root, "build/assets/files.tsv")) != CART_OK) goto done;

    g_sort_names = list.names;
    qsort(sorted, list.files, sizeof *sorted, by_name);
    if ((r = program(&g, OV0)) != CART_OK) goto done;
    uint32_t ram = 0;
    for (uint32_t k = 0; k < g.ovts; ++k)
        if (!le32(rom + ovt + 32 * k)) ram = le32(rom + ovt + 32 * k + 4);
    r = CART_CHANGED;
    const uint8_t *ov = g.p[OV0];
    const uint32_t ovn = g.n[OV0], at = HANDLES_AT - ram;
    if (HANDLES_AT < ram || at > ovn || HANDLES * 4 > ovn - at) goto done;
    put(&t, "handle\thex_handle\tfile_id\thex_file_id\tpath\tkind\tsize\n");
    for (uint32_t h = 0; h < HANDLES; ++h) {
        const uint32_t s = le32(ov + at + 4 * h) - ram;
        if (s >= ovn || !memchr(ov + s, 0, ovn - s)) goto done;
        const char *name = (const char *)ov + s;
        uint32_t a = 0, b = list.files;
        while (a < b) {
            const uint32_t m = (a + b) / 2;
            if (strcmp(list.names + sorted[m]->name, name) < 0) a = m + 1;
            else b = m;
        }
        if (a == list.files || strcmp(list.names + sorted[a]->name, name)) goto done;
        put(&t, "%u\t0x%04x\t%u\t0x%04x\t%s\t%s\t%u\n", (unsigned)h, (unsigned)h, (unsigned)sorted[a]->id, (unsigned)sorted[a]->id, name, kind_of(name),
            (unsigned)sorted[a]->size);
    }
    if ((r = put_file(&t, root, "build/assets/handles.tsv")) != CART_OK) goto done;

    put(&t, "key\tvalue\nfnt_offset\t%u\nfnt_size\t%u\nfat_offset\t%u\nfat_size\t%u\novt9_offset\t%u\novt9_size\t%u\novt7_offset\t%u\novt7_size\t%u\n",
        (unsigned)fnt, (unsigned)fnts, (unsigned)fat, (unsigned)fats, (unsigned)ovt, (unsigned)ovts, (unsigned)ovt7, (unsigned)ovt7s);
    r = put_file(&t, root, "build/assets/nitrofs.tsv");
    if (r == CART_OK) r = file_make(root, "build/assets/nitrofs_fnt.bin", rom + fnt, fnts);
    if (r == CART_OK) r = file_make(root, "build/assets/nitrofs_fat.bin", rom + fat, fats);
    if (r == CART_OK) r = file_make(root, "build/assets/nitrofs_ovt9.bin", rom + ovt, ovts);
    if (r == CART_OK && ovt7s) r = file_make(root, "build/assets/nitrofs_ovt7.bin", rom + ovt7, ovt7s);
    if (r == CART_OK) r = romdata(&g, root);
done:
    for (int i = 0; i < IMAGES; ++i) free(g.p[i]);
    free(t.p);
    free((void *)sorted);
    free(list.file);
    free(list.names);
    return r;
}

/* ------------------------------------------------------------------ the whole of it */
static int inside(uint32_t at, uint32_t n, uint32_t used, uint32_t least) { return at && n >= least && at <= used && n <= used - at; }

static int head_look(const uint8_t *h, uint64_t size, CartInfo *info)
{
    memset(info, 0, sizeof *info);
    info->size = size;
    if (size < 0x8000 || size > 512ull * MB) return CART_NOT_NDS;
    memcpy(info->code, h + 0x0c, 4);
    /* every DS cartridge carries the same picture in its header; its check sum stands at 0x15c */
    if (memcmp(h, "S.MARIO64DS", 12) || memcmp(h + 0x0c, "ASM", 3)) return le16(h + 0x15c) == 0xcf56 ? CART_OTHER_GAME : CART_NOT_NDS;
    if (h[0x0f] != 'P') return CART_OTHER_REGION;
    const uint32_t used = info->used = le32(h + 0x80);
    if (used < 0x8000 || used > 64u * MB) return CART_CHANGED;
    if (used > size) return CART_SHORT;
    if (!inside(le32(h + 0x20), le32(h + 0x2c), used, 1) || !inside(le32(h + 0x30), le32(h + 0x3c), used, 1) ||
        !inside(le32(h + 0x40), le32(h + 0x44), used, 8) || !inside(le32(h + 0x48), le32(h + 0x4c), used, 8) ||
        !inside(le32(h + 0x50), le32(h + 0x54), used, 32) || (le32(h + 0x5c) && !inside(le32(h + 0x58), le32(h + 0x5c), used, 1)))
        return CART_CHANGED;
    return CART_OK;
}

int cart_look(const char *path, CartInfo *info)
{
    uint8_t h[0x200];
    struct stat st;
    memset(info, 0, sizeof *info);
    if (stat(path, &st)) return CART_READ;
    if (st.st_size < (off_t)sizeof h) return CART_NOT_NDS;
    const int f = open(path, O_RDONLY);
    if (f < 0) return CART_READ;
    const int ok = read_all(f, h, sizeof h);
    close(f);
    return ok ? head_look(h, (uint64_t)st.st_size, info) : CART_READ;
}

/* what a finished folder says: which tables they are, and how long the two large files have to be */
static int stamp(char out[256], const char *root, uint64_t cart)
{
    char path[1024], head[160] = "", sum[65];
    uint32_t total;
    if (!path_of(path, root, "romdata.recipe.tsv")) return 0;
    const int f = open(path, O_RDONLY);
    if (f < 0) return 0;
    const ssize_t n = read(f, head, sizeof head - 1);
    close(f);
    if (n <= 0 || !recipe_head(head, sum, &total)) return 0;
    snprintf(out, 256, "tables %d\nromdata %s %u\ncartridge %llu\n", LAYOUT, sum, (unsigned)total, (unsigned long long)cart);
    return 1;
}

int cart_ready(const char *root)
{
    char path[1024], want[256], have[256];
    struct stat st;
    if (!path_of(path, root, CART_NAME) || stat(path, &st) || !stamp(want, root, (uint64_t)st.st_size)) return 0;
    if (!path_of(path, root, "build/assets/made.txt")) return 0;
    const int f = open(path, O_RDONLY);
    if (f < 0) return 0;
    const ssize_t n = read(f, have, sizeof have - 1);
    close(f);
    return n == (ssize_t)strlen(want) && !memcmp(have, want, (size_t)n);
}

int cart_install(const char *from, const char *root, CartWork *work)
{
    char name[1024], made[1024 + 8], sum[65], text[256];
    uint8_t h[0x200];
    struct stat st;
    CartInfo info;
    int in = -1, out = -1, r = CART_READ;
    uint8_t *rom = NULL;
    const size_t rn = strlen(root);
    const int here = !strncmp(from, root, rn) && from[rn] == '/';

    if (!path_of(name, root, CART_NAME)) return CART_WRITE;
    snprintf(made, sizeof made, "%s.new", name);
    work->done = 0;
    work->total = 1;
    if ((in = open(from, O_RDONLY)) < 0 || fstat(in, &st)) goto done;
    if (st.st_size < (off_t)sizeof h) {
        r = CART_NOT_NDS;
        goto done;
    }
    if (!read_all(in, h, sizeof h)) goto done;
    if ((r = head_look(h, (uint64_t)st.st_size, &info)) != CART_OK) goto done;
    work->total = (uint32_t)info.size + 3 * MB;                 /* the programs' tables take about as long as so much of the file */
    if (!stamp(text, root, info.size)) {
        r = CART_PACKAGE;
        goto done;
    }
    if (!room_for(root, (here ? 0 : info.size) + 8 * MB)) {
        r = CART_NO_ROOM;
        goto done;
    }
    if (!(rom = malloc((size_t)info.size))) {
        r = CART_MEMORY;
        goto done;
    }
    if (!here && (out = open(made, O_WRONLY | O_CREAT | O_TRUNC, 0666)) < 0) {
        r = CART_WRITE;
        goto done;
    }
    Sha sha;
    sha_start(&sha);
    memcpy(rom, h, sizeof h);
    sha_add(&sha, rom + 0x20, 0x40);
    sha_add(&sha, rom + 0x80, 4);
    for (uint32_t at = 0; at < info.size;) {
        const uint32_t n = info.size - at < PIECE ? (uint32_t)info.size - at : PIECE, skip = at ? 0 : sizeof h;
        r = CART_READ;
        if (!read_all(in, rom + at + skip, n - skip)) goto done;
        const uint32_t a = at < 0x8000 ? 0x8000 : at, b = at + n < info.used ? at + n : info.used;
        if (a < b) sha_add(&sha, rom + a, b - a);
        r = CART_WRITE;
        if (out >= 0 && !write_all(out, rom + at, n)) goto done;
        at += n;
        work->done = at;
        r = CART_STOPPED;
        if (stopped(work)) goto done;
    }
    sha_end(&sha, sum);
    r = CART_CHANGED;
    if (strcmp(sum, g_right)) goto done;
    r = CART_WRITE;
    /* from here on the old tables, if there are any, do not count */
    char old[1024];
    if (path_of(old, root, "build/assets/made.txt")) unlink(old);
    if (out >= 0) {
        int ok = fsync(out) == 0;
        ok = close(out) == 0 && ok;
        out = -1;
        if (!ok || !put_in_place(made, name)) goto done;
    } else if (strcmp(from, name)) {
        close(in);
        in = -1;
        if (!put_in_place(from, name)) goto done;
    }
    r = tables(rom, info.used, root, work);
    if (r == CART_OK) r = file_make(root, "build/assets/made.txt", text, strlen(text));
    if (r == CART_OK) work->done = work->total;
done:
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    if (r != CART_OK && !here) unlink(made);
    free(rom);
    return r;
}
