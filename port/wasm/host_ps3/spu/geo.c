/* port/wasm/host_ps3/spu/geo.c -- the geometry commands of a recorded frame -> the graphics chip's vertices (port_host.h,
   PortGpuGeo). One SPU does it alone: every command depends on the ones before it.

   The rules are ntr/gx.cpp's (exec_body, vertex_hot, emit_tri_near) and ../rsx_gx.c's (tri_put, and the triangles list_make
   drops), four numbers at a time. What it does not do it reports, and the module then makes the picture as before.

   It does not fit into an SPU beside the other kernels, so it is a program of its own: build.py links it for the arena's
   address and spu_main.c fetches it there. Its variables hold anything at all when it starts. */
#include <spu_intrinsics.h>

#include "job.h"
#include "kernel.h"

typedef vector float vf;
typedef vector signed int vi;
typedef vector unsigned int vu;
typedef vector unsigned char vb;
typedef struct { vf r[4]; } Mat;
#define rarely(x) __builtin_expect(!!(x), 0)
#define __ 0x80
#define SPL(v, i) spu_shuffle(v, v, (vb)spu_splats((uint32_t)(0x00010203 + 0x04040404 * (i))))

static GeoJob J __attribute__((aligned(128)));

/* ---- the lists. The module's memory lies backwards (hostmem.h), so a list is read from its high end down: its next word is
   p[-1]. Each comes through a buffer of its own; the fetches run past a list's end, which the host has checked. */
enum { EV, PAR, BIND, MTX, LISTS };
#define CHUNK 8192
#define SPARE 256          /* more than the longest command has */
static uint8_t in_buf[LISTS][CHUNK + SPARE] __attribute__((aligned(128)));
static uint64_t in_low[LISTS];

static __attribute__((noinline)) const uint32_t *more(int k, const uint32_t *p)
{
    vu *b = (vu *)in_buf[k];
    for (int i = 0; i < SPARE / 16; ++i) b[CHUNK / 16 + i] = b[i];
    in_low[k] -= CHUNK;
    dma_get(b, in_low[k], CHUNK);
    return p + CHUNK / 4;
}
static const uint32_t *list(int k, uint32_t at)
{
    const uint64_t end = J.mem_end - at;
    in_low[k] = (end + 127) & ~127ull;
    return more(k, (const uint32_t *)in_buf[k] - (uint32_t)(in_low[k] - end) / 4);
}
#define FILL(k, p) do { if (rarely((const uint8_t *)(p) < in_buf[k] + SPARE)) p = more(k, p); } while (0)

/* ---- the vertices: two buffers, one on its way while the other fills */
#define OUTB 12288
#define OVER 384           /* one command makes four triangles at most */
static vf out_buf[2][(OUTB + OVER) / 16] __attribute__((aligned(128)));
static uint32_t out_i, out_sent, bad;

static __attribute__((noinline)) uint32_t flush(uint32_t out)
{
    const uint32_t base = (uint32_t)out_buf[out_i], n = out - base, now = n < OUTB ? n : OUTB;
    dma_put_end();
    if (out_sent + n > J.room) { bad = GEO_ROOM; return base; }
    if (now) dma_put_start((void *)base, J.vtx + out_sent, now);
    out_sent += now;
    out_i ^= 1;
    const uint32_t next = (uint32_t)out_buf[out_i];
    for (uint32_t i = now; i < n; i += 16) *(vf *)(next + i - now) = *(vf *)(base + i);
    return next + n - now;
}

/* ---- matrices */
static inline vf row(vf a, const Mat *m)
{
    return spu_madd(SPL(a, 0), m->r[0], spu_madd(SPL(a, 1), m->r[1], spu_madd(SPL(a, 2), m->r[2], spu_mul(SPL(a, 3), m->r[3]))));
}
static __attribute__((noinline)) void mul(Mat *o, const Mat *a, const Mat *b)
{
    const vf r0 = row(a->r[0], b), r1 = row(a->r[1], b), r2 = row(a->r[2], b), r3 = row(a->r[3], b);
    o->r[0] = r0; o->r[1] = r1; o->r[2] = r2; o->r[3] = r3;
}
static void identity(Mat *m)
{
    m->r[0] = (vf){1, 0, 0, 0}; m->r[1] = (vf){0, 1, 0, 0}; m->r[2] = (vf){0, 0, 1, 0}; m->r[3] = (vf){0, 0, 0, 1};
}
static inline vu ldu(const uint32_t *p)
{
    const vu *q = (const vu *)((uint32_t)p & ~15u);
    const int s = (uint32_t)p & 15;
    return spu_or(spu_slqwbyte(q[0], s), spu_rlmaskqwbyte(q[1], s - 16));
}
/* the matrix whose first number is p[-1]: 16 numbers, 12 (no last column) or 9 (no last row either) */
static __attribute__((noinline)) void load(Mat *m, const uint32_t *p, int n)
{
    const vb all = {12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3}, three = {12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, __, __, __, __};
    const int step = n == 16 ? 4 : 3;
    const vf last = {0, 0, 0, 1};
    m->r[3] = last;
    for (int i = 0; i * step < n; ++i) {
        const vu v = ldu(p - step * i - 4);
        m->r[i] = (vf)spu_shuffle(v, v, n == 16 ? all : three);
    }
    if (n == 12) m->r[3] = spu_or(m->r[3], last);
}

/* ---- numbers */
static inline vf five(uint32_t w)       /* three fields of 5 bits, 0..1 */
{
    const vu v = spu_and(spu_rlmask(spu_splats(w), ((vi){0, -5, -10, 0})), ((vu){31, 31, 31, 0}));
    return spu_mul(spu_convtf(v, 0), spu_splats(1.f / 31.f));
}
static inline vi ten(uint32_t w)        /* three signed fields of 10 bits, each at the top of its word */
{
    return (vi)spu_and(spu_sl(spu_splats(w), ((vu){22, 12, 2, 0})), ((vu){0xFFC00000u, 0xFFC00000u, 0xFFC00000u, 0}));
}
#define TO_BYTES ((vb){__, __, __, __, __, __, __, __, 3, 7, 11, __, __, __, __, __})
static inline vu colour(vf c)           /* 0..1 -> bytes 8, 9, 10: where the chip's vertex has them */
{
    vi i = spu_convts(spu_madd(c, spu_splats(255.f), spu_splats(0.5f)), 0);
    i = spu_and(i, (vi)spu_cmpgt(i, 0));
    i = spu_sel(i, spu_splats(255), spu_cmpgt(i, 255));
    return (vu)spu_shuffle(i, i, TO_BYTES);
}
static inline vf unit(vf t, vf *l2)     /* t at length 1, and its length squared */
{
    const vf q = spu_mul(t, t);
    *l2 = SPL(spu_add(spu_add(q, spu_rlqwbyte(q, 4)), spu_rlqwbyte(q, 8)), 0);
    vf y = spu_rsqrte(*l2);
    y = spu_mul(y, spu_nmsub(spu_mul(*l2, y), spu_mul(y, spu_splats(0.5f)), spu_splats(1.5f)));
    return spu_mul(t, y);
}
/* 1/n, exact where n is a power of two: a texel's edge must not fall short */
static float over(uint32_t n)
{
    return n & (n - 1) ? 1.f / (float)n : spu_extract((vf)spu_splats((127 - (31 - spu_extract(spu_cntlz(spu_splats(n)), 0))) << 23), 0);
}

/* ---- lights: x, y and z of all four in one vector each */
static union { float f[4]; vf v; } l_dir[3];
static vf l_rgb[4];
static void light(uint32_t i, vf dir, vf rgb)
{
    for (int k = 0; k < 3; ++k) l_dir[k].f[i & 3] = spu_extract(dir, k);
    l_rgb[i & 3] = rgb;
}

/* ---- triangles. A corner is two vectors: its place (x, y, z, w), and u, v, the colour's bytes and all ones if it lies behind
   the near plane */
static vf near_z, near_c;               /* the distance from the near plane is z * near_z + w + near_c (gx.cpp, near_dist) */
static vf z_z, z_w, z_c;                /* the depth is z * z_z + w * z_w + z_c (rsx_gx.c, tri_put) */
static vu sides;                        /* word 0: the sides facing one way are drawn, word 1: the other */
static int eq_w;                        /* "equal" depth in a W-buffered picture: corner_eq */

static inline vf distance(vf p) { return spu_madd(spu_rlqwbyte(p, 12), near_z, spu_add(p, near_c)); }   /* word 3 */

/* tri_put's depth for POLYGON_ATTR bit 14 with W buffering: nearer by 255 of the steps the largest W has */
static __attribute__((noinline)) void corner_eq(vf *o)
{
    float m = 0;
    for (int k = 0; k < 6; k += 2) { const float w = __builtin_fabsf(spu_extract(o[k], 3)); if (w > m) m = w; }
    const float raw = m * 4096.f;
    const uint32_t r = raw >= 4294967040.f ? 0xFFFFFFFFu : (uint32_t)raw;
    const uint32_t size = (32 - spu_extract(spu_cntlz(spu_splats(r)), 0) + 3) & ~3u;
    const float q = 255.f / 4096.f * (float)(1u << (size > 16 ? size - 16 : 0));
    for (int k = 0; k < 6; k += 2) o[k] = spu_insert(GEO_WDEPTH * (1.f + q / spu_extract(o[k], 3)), o[k], 2);
}

/* the triangle at out, and the place behind it if it is drawn: which side it shows is the sign of (b x c) . a in x, y, w.
   Two products and a difference, each rounded: an object shrunk to a point has to give a plain 0, and is not drawn. */
static inline uint32_t put(uint32_t out, vf a, vf at, vf b, vf bt, vf c, vf ct)
{
    const vb yzx = {4, 5, 6, 7, 12, 13, 14, 15, 0, 1, 2, 3, 0, 1, 2, 3}, zxy = {12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3};
    const vb xyw = {0, 1, 2, 3, 4, 5, 6, 7, 12, 13, 14, 15, __, __, __, __}, xyzw = {0, 1, 2, 3, 4, 5, 6, 7, 24, 25, 26, 27, 12, 13, 14, 15};
    const vf m = spu_sub(spu_mul(spu_shuffle(b, b, yzx), spu_shuffle(c, c, zxy)), spu_mul(spu_shuffle(b, b, zxy), spu_shuffle(c, c, yzx)));
    const vf d = spu_mul(m, spu_shuffle(a, a, xyw)), s = spu_add(spu_add(d, spu_rlqwbyte(d, 4)), spu_rlqwbyte(d, 8));
    const vf zero = spu_splats(0.f);
    vu k = (vu)spu_shuffle(spu_cmpgt(s, zero), spu_cmpgt(zero, s), ((vb){0, 1, 2, 3, 16, 17, 18, 19, __, __, __, __, __, __, __, __}));
    k = spu_and(k, sides);
    vf *o = (vf *)out;
#define DEPTH(p) spu_shuffle(p, spu_madd(p, z_z, spu_madd(SPL(p, 3), z_w, z_c)), xyzw)
    o[0] = DEPTH(a); o[1] = at;
    o[2] = DEPTH(b); o[3] = bt;
    o[4] = DEPTH(c); o[5] = ct;
    if (rarely(eq_w)) corner_eq(o);
    return out + (spu_extract(spu_or(k, spu_rlqwbyte(k, 4)), 0) & 96);
}

/* emit_tri_near: what is left of a triangle in front of the near plane, as a fan */
static __attribute__((noinline)) uint32_t clip(uint32_t out, const vf *p, const vf *t)
{
    const vb open = {__, __, __, 8, __, __, __, 9, __, __, __, 10, __, __, __, 11}, close = {0, 1, 2, 3, 4, 5, 6, 7, 19, 23, 27, 31, __, __, __, __};
    vf q[4], u[4];
    int n = 0;
    for (int i = 0; i < 3; ++i) {
        const int j = i == 2 ? 0 : i + 1;
        const float da = spu_extract(distance(p[i]), 3), db = spu_extract(distance(p[j]), 3);
        if (da >= 0) { q[n] = p[i]; u[n++] = t[i]; }
        if ((da >= 0) != (db >= 0)) {
            const vf f = spu_splats(da / (da - db));
            const vf ca = spu_convtf((vi)spu_shuffle(t[i], t[i], open), 0), cb = spu_convtf((vi)spu_shuffle(t[j], t[j], open), 0);
            const vi c = spu_convts(spu_madd(spu_sub(cb, ca), f, ca), 0);
            q[n] = spu_madd(spu_sub(p[j], p[i]), f, p[i]);
            u[n++] = (vf)spu_shuffle((vu)spu_madd(spu_sub(t[j], t[i]), f, t[i]), (vu)c, close);
        }
    }
    for (int i = 2; i < n; ++i) out = put(out, q[0], u[0], q[i - 1], u[i - 1], q[i], u[i]);
    return out;
}

/* ---- the picture */
static vu runs[GEO_RUNS + 2];           /* what is drawn alike (job.h) */
static Mat pos_st[32], vec_st[32];

void geo_run(uint64_t job_ea)
{
    const vf zero = spu_splats(0.f);
    dma_get(&J, job_ea, sizeof J);
    const uint32_t *ev = list(EV, J.ev), *par = list(PAR, J.par), *tex_of = list(BIND, J.binds), *mtx = list(MTX, J.mtx);

    /* what gx_reset leaves; the projection and the lights stay from picture to picture */
    Mat pos, vec, proj, tex, proj_st, tex_st, place, to_clip;
    identity(&pos);
    vec = tex = proj_st = tex_st = pos;
    for (int i = 0; i < 32; ++i) pos_st[i] = vec_st[i] = pos;
    for (int i = 0; i < 4; ++i) {
        const float *l = J.light[i];
        proj.r[i] = *(const vf *)J.proj[i];
        light(i, (vf){l[0], l[1], l[2], 0}, (vf){l[3], l[4], l[5], 0});
    }
    uint32_t mode = 1, sp = 0, proj_sp = 0, tex_sp = 0, attr = 0x80, bind = ~0u, texgen = 0, lmask = J.light_mask, vp = 0, vp_seen = 0;
    int prim = -1, n = 0, lit = 0, n_runs = 0, seen = 0;
    enum { PRIM = 1, POS = 2, PROJ = 4, RUN = 8 };      /* what the next vertex has to look at first */
    int look = PRIM | POS | PROJ | RUN;
    vf diffuse = {1, 1, 1, 0}, ambient = zero, emission = zero, l_dif[4], l_base = zero;
    vi xyz = spu_splats(0);
    vf raw = zero, uv = zero, scale = zero, texel = zero;     /* TEXCOORD as sent, over the texture's size, 1 / that size, in texels */
    vu col = {0, 0, 0xFFFFFF00u, 0}, alpha = {0, 0, 31, 0};
    vf p0, p1, p2, p3, t0, t1, t2, t3;
    p0 = p1 = p2 = p3 = t0 = t1 = t2 = t3 = zero;
    out_i = out_sent = bad = 0;
    uint32_t out = (uint32_t)out_buf[0];

    for (uint32_t left = J.nev; left && !bad; --left) {
        FILL(EV, ev);
        FILL(PAR, par);
        const uint32_t head = ev[-1], *in = par;              /* mode, words, command, kind; the words are in[-1], in[-2] ... */
        ev -= 3;
        par -= head >> 16 & 255;
        switch (head & 255 ? 0x100 | (head & 255) : head >> 8 & 255) {
        case 0x10: mode = in[-1] & 3; break;
        case 0x11:
            if (mode == 0) { if (!proj_sp) { proj_st = proj; proj_sp = 1; } }
            else if (mode == 3) { if (!tex_sp) { tex_st = tex; tex_sp = 1; } }
            else if (sp < 31) { pos_st[sp] = pos; vec_st[sp] = vec; ++sp; }
            break;
        case 0x12:
            if (mode == 0) { if (proj_sp) { proj = proj_st; proj_sp = 0; } }
            else if (mode == 3) { if (tex_sp) { tex = tex_st; tex_sp = 0; } }
            else {
                const int to = (int)sp - ((int32_t)(in[-1] << 26) >> 26);
                sp = to < 0 ? 0 : (uint32_t)to;
                if (sp < 31) { pos = pos_st[sp]; vec = vec_st[sp]; }
            }
            goto moved;
        case 0x13:
            if (mode == 0) proj_st = proj;
            else if (mode == 3) tex_st = tex;
            else { pos_st[in[-1] & 31] = pos; vec_st[in[-1] & 31] = vec; }
            break;
        case 0x14:
            if (mode == 0) proj = proj_st;
            else if (mode == 3) tex = tex_st;
            else { pos = pos_st[in[-1] & 31]; vec = vec_st[in[-1] & 31]; }
            goto moved;
        case 0x15:
            if (mode == 2) identity(&vec);
            identity(mode == 0 ? &proj : mode == 3 ? &tex : &pos);
            goto moved;
        case 0x16: case 0x17: case 0x18: case 0x19: case 0x1A: {
            const int words = head >> 16 & 255;
            Mat m, *to = mode == 0 ? &proj : mode == 3 ? &tex : &pos;
            FILL(MTX, mtx);
            load(&m, mtx, words);
            mtx -= words;
            if (head >> 8 & 8) {                              /* 18, 19, 1A: a product */
                mul(to, &m, to);
                if (mode == 2) mul(&vec, &m, &vec);
            } else {
                *to = m;
                if (mode == 2) vec = m;
            }
            goto moved;
        }
        case 0x1B: case 0x1C: {                               /* a scale, a shift */
            Mat *to = mode == 0 ? &proj : mode == 3 ? &tex : &pos;
            FILL(MTX, mtx);
            const vf s = (vf)ldu(mtx - 3), x = SPL(s, 2), y = SPL(s, 1), z = SPL(s, 0);
            mtx -= 3;
            if (head >> 8 & 4) {
                to->r[3] = spu_madd(x, to->r[0], spu_madd(y, to->r[1], spu_madd(z, to->r[2], to->r[3])));
                if (mode == 2) vec.r[3] = spu_madd(x, vec.r[0], spu_madd(y, vec.r[1], spu_madd(z, vec.r[2], vec.r[3])));
            } else {
                to->r[0] = spu_mul(x, to->r[0]); to->r[1] = spu_mul(y, to->r[1]); to->r[2] = spu_mul(z, to->r[2]);
            }
        }
        moved:
            look |= mode == 0 ? PROJ | POS : POS;
            break;

        case 0x20: {
            const vu c = spu_and(spu_rlmask(spu_splats(in[-1]), ((vi){0, -5, -10, 0})), ((vu){31, 31, 31, 0}));
            const vu e = spu_or(spu_sl(c, 3), spu_rlmask(c, -2));
            col = spu_shuffle(e, e, TO_BYTES);
            break;
        }
        case 0x21: {
            const vf m = spu_convtf(ten(in[-1]), 31);
            if (rarely(texgen == 2)) {
                texel = spu_madd(spu_madd(SPL(m, 0), tex.r[0], spu_madd(SPL(m, 1), tex.r[1], spu_mul(SPL(m, 2), tex.r[2]))), spu_splats(0.0625f), raw);
                uv = spu_mul(texel, scale);
            }
            if (rarely(!lit)) {
                lit = 1;
                l_base = emission;
                for (int i = 0; i < 4; ++i) {
                    const vu on = spu_splats((attr | lmask) >> i & 1 ? ~0u : 0u);
                    l_dif[i] = (vf)spu_and((vu)spu_mul(diffuse, l_rgb[i]), on);
                    l_base = spu_add(l_base, (vf)spu_and((vu)spu_mul(ambient, l_rgb[i]), on));
                }
            }
            vf l2, k = unit(spu_madd(SPL(m, 0), vec.r[0], spu_madd(SPL(m, 1), vec.r[1], spu_mul(SPL(m, 2), vec.r[2]))), &l2);
            k = spu_sel(k, ((vf){0, 0, 1, 0}), spu_cmpgt(spu_splats(1e-12f), l2));
            vf d = spu_madd(SPL(k, 0), l_dir[0].v, spu_madd(SPL(k, 1), l_dir[1].v, spu_mul(SPL(k, 2), l_dir[2].v)));
            d = spu_and(spu_sub(zero, d), (vf)spu_cmpgt(zero, d));
            col = colour(spu_madd(l_dif[0], SPL(d, 0), spu_madd(l_dif[1], SPL(d, 1), spu_madd(l_dif[2], SPL(d, 2), spu_madd(l_dif[3], SPL(d, 3), l_base)))));
            break;
        }
        case 0x22: {
            const vu v = spu_splats(in[-1]);
            texel = raw = spu_convtf((vi)spu_shuffle(v, v, ((vb){2, 3, __, __, 0, 1, __, __, __, __, __, __, __, __, __, __})), 20);
            if (rarely(texgen == 1))
                texel = spu_madd(SPL(raw, 0), tex.r[0], spu_madd(SPL(raw, 1), tex.r[1], spu_mul(spu_add(tex.r[2], tex.r[3]), spu_splats(0.0625f))));
            uv = spu_mul(texel, scale);
            break;
        }

        /* a place: 4.12 numbers in the high halves of xyz's words, so a sum wraps as the DS's does */
#define HALVES(...) (vi)spu_shuffle(spu_splats(in[-1]), (vu)xyz, ((vb){__VA_ARGS__, __, __, __, __}))
        case 0x23: {
            const vu v = ldu(in - 2);
            xyz = (vi)spu_shuffle(v, v, ((vb){6, 7, __, __, 4, 5, __, __, 2, 3, __, __, __, __, __, __}));
            goto vertex;
        }
        case 0x24: xyz = ten(in[-1]); goto vertex;
        case 0x25: xyz = HALVES(2, 3, __, __, 0, 1, __, __, 24, 25, __, __); goto vertex;
        case 0x26: xyz = HALVES(2, 3, __, __, 20, 21, __, __, 0, 1, __, __); goto vertex;
        case 0x27: xyz = HALVES(16, 17, __, __, 2, 3, __, __, 0, 1, __, __); goto vertex;
        case 0x28: xyz = spu_add(xyz, spu_rlmaska(ten(in[-1]), -6));
        vertex: {
            if (rarely(look)) {
                if (prim < 0) break;                          /* between END and BEGIN: only the place is kept */
                if (look & PROJ) {                            /* with the viewport in it: x' = place[0] * x + place[1] * w */
                    const vf w = {spu_extract(proj.r[0], 3), spu_extract(proj.r[1], 3), spu_extract(proj.r[2], 3), 0};
                    const int persp = spu_extract(spu_gather(spu_cmpeq(w, zero)), 0) != 15;
                    const vf k = {J.place[0] * (persp ? J.widen : 1.f), J.place[2], 1, 1}, s = {J.place[1], J.place[3], 0, 0};
                    for (int i = 0; i < 4; ++i) place.r[i] = spu_madd(proj.r[i], k, spu_mul(SPL(proj.r[i], 3), s));
                    near_z = spu_splats(persp ? 1.f : 0.f);
                    near_c = spu_splats(persp ? 0.f : -1e-3f);
                }
                if (look & POS) mul(&to_clip, &pos, &place);
                if (look & RUN) {
                    const uint32_t a = attr >> 16 & 31, eq = attr >> 14 & 1 && (attr >> 4 & 3) != 3;
                    if (n) bad = GEO_INSIDE;                  /* a primitive's corners under two materials */
                    if (n_runs == GEO_RUNS) { bad = GEO_MANY; break; }
                    runs[++n_runs] = (vu){(out_sent + out - (uint32_t)out_buf[out_i]) / 32, attr, bind, seen};
                    alpha = (vu){0, 0, a ? a : 31, 0};
                    sides = (vu){attr >> 7 & 1 ? ~0u : 0u, attr >> 6 & 1 ? ~0u : 0u, 0, 0};
                    eq_w = eq && J.wdepth;
                    z_z = spu_splats(J.wdepth ? 0.f : 0.25f);
                    z_w = spu_splats(J.wdepth ? 0.f : eq ? 0.25f - 512.f / 16777216.f : 0.25f);
                    z_c = spu_splats(J.wdepth ? GEO_WDEPTH : 0.f);
                }
                look = 0;
            }
            const vf m = spu_convtf(xyz, 28);
            p0 = p1; p1 = p2; p2 = p3; t0 = t1; t1 = t2; t2 = t3; ++n;
            p3 = spu_madd(SPL(m, 0), to_clip.r[0], spu_madd(SPL(m, 1), to_clip.r[1], spu_madd(SPL(m, 2), to_clip.r[2], to_clip.r[3])));
            t3 = (vf)spu_or(spu_or((vu)uv, col), spu_or(alpha, spu_and(spu_cmpgt(zero, distance(p3)), ((vu){0, 0, 0, ~0u}))));

            vf a, b, c, d = p2, at, bt, ct, dt = t2;          /* the triangle, and d: a second one, a c d */
            int second = 0;
            if (prim == 0) {
                if (n < 3) break;
                n = 0;
                a = p1; at = t1; b = p2; bt = t2; c = p3; ct = t3;
            } else if (prim == 2) {                           /* a strip: every other one the other way round */
                if (n < 3) break;
                if (n & 1) { a = p1; at = t1; b = p2; bt = t2; } else { a = p2; at = t2; b = p1; bt = t1; }
                c = p3; ct = t3;
            } else {                                          /* four corners: 0 1 2 3, in a strip 0 1 3 2 */
                if (n < 4 || (prim == 3 && (n & 1))) break;
                a = p0; at = t0; b = p1; bt = t1; c = p3; ct = t3;
                if (prim == 1) { n = 0; c = p2; ct = t2; d = p3; dt = t3; }
                second = 1;
            }
            for (;;) {
                ++seen;
                if (rarely(spu_extract(spu_or(spu_or((vu)at, (vu)bt), (vu)ct), 3))) {
                    const vf p[3] = {a, b, c}, t[3] = {at, bt, ct};
                    if (spu_extract(spu_and(spu_and((vu)at, (vu)bt), (vu)ct), 3)) --seen;      /* all of it is behind */
                    else out = clip(out, p, t);
                } else out = put(out, a, at, b, bt, c, ct);
                if (!second) break;
                second = 0;
                b = c; bt = ct; c = d; ct = dt;
            }
            if (rarely(out >= (uint32_t)out_buf[out_i] + OUTB)) out = flush(out);
            break;
        }

        case 0x29: attr = in[-1]; lit = 0; look |= RUN; break;
        case 0x30:
            diffuse = five(in[-1]);
            ambient = five(in[-1] >> 16);
            if (in[-1] >> 15 & 1) col = colour(diffuse);
            lit = 0;
            break;
        case 0x31: emission = five(in[-1] >> 16); lit = 0; break;
        case 0x32: light(in[-1] >> 30, spu_convtf(ten(in[-1]), 31), l_rgb[in[-1] >> 30]); break;
        case 0x33: l_rgb[in[-1] >> 30] = five(in[-1]); lit = 0; break;
        case 0x40: prim = in[-1] & 3; n = 0; break;
        case 0x41: prim = -1; n = 0; look |= PRIM; break;
        case 0x60:                                            /* the host has put the picture's one viewport into J.place */
            if (vp_seen ? vp != in[-1] : n_runs) bad = GEO_VIEWPORT;
            vp = in[-1];
            vp_seen = 1;
            break;
        /* what the recorder adds (gx.cpp, IPK_*) */
        case 0x101: {                                         /* a texture: its texels, width, height, wrap | scale << 8, id, TEXIMAGE_PARAM */
            FILL(BIND, tex_of);
            const uint32_t w = tex_of[-2], h = tex_of[-3], s = tex_of[-4] >> 8 & 255;
            const float k = (float)(s ? s : 1);
            bind = ev[1];
            texgen = tex_of[-6] >> 30;
            scale = tex_of[-1] && (int32_t)w > 0 && (int32_t)h > 0 ? (vf){k * over(w), k * over(h), 0, 0} : zero;
            tex_of -= 7;
            uv = spu_mul(texel, scale);
            look |= RUN;
            break;
        }
        case 0x102: {                                         /* a light: its number, direction, colour */
            const vf d = (vf)ldu(in - 4), dir = spu_shuffle(d, d, ((vb){8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3, __, __, __, __}));
            vf l2, one = unit(dir, &l2);
            light(in[-1], spu_sel(one, dir, spu_cmpgt(spu_splats(1e-12f), l2)), five(in[-5]));
            lit = 0;
            break;
        }
        case 0x103: lmask = in[-1] & 15; lit = 0; break;
        case 0x104: load(&pos_st[in[-1] & 31], in - 1, 16); vec_st[in[-1] & 31] = pos_st[in[-1] & 31]; break;
        case 0x105: case 0x106: bad = GEO_EVENT; break;
        }
    }
    if (!bad) out = flush(out);
    dma_put_end();
    runs[0] = (vu){n_runs, out_sent / 32, bad, 0};
    runs[n_runs + 1] = (vu){out_sent / 32, 0, 0, seen};       /* where the last one ends */
    dma_put(runs, J.runs, 16 * (n_runs + 2));
}
