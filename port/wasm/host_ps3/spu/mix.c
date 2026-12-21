/* port/wasm/host_ps3/spu/mix.c -- stretches of the sound mix on an SPU: the loop of mix_band
   (port/hal/sdat/mixer.cpp), four output frames at a time in single precision.

   NOT the module's numbers to the bit: an SPU's single precision rounds toward zero and the voices are
   stepped in 32.32 fixed point, so a sample can come out a step or so beside the module's (the user chose
   this over double precision, which was as slow as the main processor, 2026-12-12). SM64DS_SPU_VERIFY=1
   says how often and by how much. Loop wraps, voice ends, the order of the voices and the clamp after
   each one are the module's. */
#include <spu_intrinsics.h>
#include <string.h>

#include "job.h"
#include "kernel.h"

#ifndef as_int4   /* the host test's stand-in for the intrinsics defines these itself */
#define as_int4(v) ((vec_int4)(v))
#define as_uint4(v) ((vec_uint4)(v))
#endif

#define LINE 512u
#define LINES 64u
#define WIN 2048u                                  /* samples of one voice held at a time */
#define GROUPS (MIX_MAX_FRAMES / 4 + 1)

#define OUT_AT (LINES * (LINE + 16))               /* 33792; everything below is on a 128-byte line */
#define JOB_AT (OUT_AT + MIX_MAX_FRAMES * 4 + 128)
#define WIN_AT (JOB_AT + ((sizeof(MixJobWords) + 127u) & ~127u))
#define ACC_AT (WIN_AT + WIN * 2 + 128)
#define line_mem ((uint8_t (*)[LINE + 16])arena)
#define out_mem (arena + OUT_AT)
#define job (*(MixJobWords *)(arena + JOB_AT))
#define win_mem (arena + WIN_AT)
#define acc_l ((vec_int4 *)(arena + ACC_AT))
#define acc_r (acc_l + GROUPS)
typedef char mix_fits[ARENA_SIZE >= ACC_AT + 2 * GROUPS * 16 ? 1 : -1];

static uint32_t line_tag[LINES];
static uint8_t *line_at[LINES];

/* the module's 16-bit sample at address a, through a small cache (emptied for every job): for the few frames
   at the edges of a sample */
static int pcm16(uint32_t a)
{
    const uint32_t line = a / LINE, i = line % LINES, o = a % LINE;
    if (line_tag[i] != line) {
        const uint64_t ea = job.mem_end - (uint64_t)(line * LINE) - LINE;
        line_at[i] = line_mem[i] + (ea & 15);
        dma_get(line_at[i], ea, LINE);
        line_tag[i] = line;
    }
    return *(const int16_t *)(line_at[i] + LINE - 2 - o);
}

typedef struct { uint32_t pcm, total, loop_start, loop, hold; uint32_t stepi, stepf; float gl, gr; uint64_t pos; double dstep, dpos; } Voice;

/* idx at or past the end of a looping voice, brought back into the loop: the module's fmod, on whole samples */
static uint32_t wrap(const Voice *c, uint32_t idx)
{
    return c->loop_start + (idx - c->loop_start) % (c->total - c->loop_start);
}

static int pcm_at(const Voice *c, int i)
{
    if (i < 0) return pcm16(c->pcm);
    if ((uint32_t)i >= c->total) {
        if (c->loop && c->total > c->loop_start)
            i = (int)(c->loop_start + ((uint32_t)i - c->total) % (c->total - c->loop_start));
        else
            return pcm16(c->pcm + (c->total - 1) * 2);
    }
    return pcm16(c->pcm + (uint32_t)i * 2);
}

static inline double dbl(const uint32_t *w)
{
    union { uint64_t u; double d; } v;
    v.u = (uint64_t)w[0] << 32 | w[1];
    return v.d;
}

/* 32.32: the whole sample and the fraction of the next */
static uint64_t fixed(double x)
{
    const uint32_t i = (uint32_t)x;
    return (uint64_t)i << 32 | (uint32_t)((x - (double)i) * 4294967296.0);
}

static inline float hermite(float ym1, float y0, float y1, float y2, float f)
{
    const float c1 = 0.5f * (y1 - ym1);
    const float c2 = ym1 - 2.5f * y0 + 2.0f * y1 - 0.5f * y2;
    const float c3 = 0.5f * (y2 - ym1) + 1.5f * (y0 - y1);
    return ((c3 * f + c2) * f + c1) * f + y0;
}

static inline int clamp16(int v) { return v < -32768 ? -32768 : (v > 32767 ? 32767 : v); }

/* one frame of one voice the plain way, into lane k of group g */
static void one_frame(const Voice *c, uint32_t idx, uint32_t frac, int g, int k)
{
    float s;
    if (idx >= c->total) return;                   /* a voice without a loop that ran out */
    if (c->hold) {
        s = (float)pcm16(c->pcm + idx * 2);
    } else {
        const float f = (float)(frac >> 8) * (1.0f / 16777216.0f);
        s = hermite((float)pcm_at(c, (int)idx - 1), (float)pcm_at(c, (int)idx),
                    (float)pcm_at(c, (int)idx + 1), (float)pcm_at(c, (int)idx + 2), f);
    }
    const int l = spu_extract(acc_l[g], k), r = spu_extract(acc_r[g], k);
    acc_l[g] = spu_insert(clamp16((int)((float)l + s * c->gl)), acc_l[g], k);
    acc_r[g] = spu_insert(clamp16((int)((float)r + s * c->gr)), acc_r[g], k);
}

/* Frames from..frames of the stretch with the position counted as the module counts it, in double precision by
   repeated addition. Needed where the neighbouring sample is not nearly the same answer: a stepped voice (no
   interpolation), and the end of a voice without a loop. There 32.32 fixed point lands a hair to the other side
   of a whole number often enough (the game's steps are simple ratios) to be heard. */
static void exact_frames(const Voice *c, uint32_t k0, int from, int frames)
{
    const int loops = c->loop && c->total > c->loop_start;
    double pos = c->dpos;
    for (uint32_t k = 0; k < k0 + (uint32_t)from + (uint32_t)(frames - from); ++k) {
        uint32_t idx = (uint32_t)pos;
        if (idx >= c->total) {
            if (!loops) return;
            const double x = pos - c->loop_start;
            const uint32_t span = c->total - c->loop_start;
            pos = c->loop_start + (x - (double)(((uint32_t)x / span) * span));
            idx = (uint32_t)pos;
        }
        if (k >= k0 + (uint32_t)from) {
            const int j = (int)(k - k0);
            one_frame(c, idx, (uint32_t)((pos - (double)idx) * 4294967296.0), j / 4, j & 3);
        }
        pos += c->dstep;
    }
}

/* the 4 samples at p (any even address): they end up in the first 4 halfwords */
static inline vec_short8 load4(const int16_t *p)
{
    const uint32_t off = (uint32_t)(uintptr_t)p & 15;
    const vec_short8 *q = (const vec_short8 *)((uintptr_t)p - off);
    return spu_or(spu_slqwbyte(q[0], off), spu_rlmaskqwbyte(q[1], (int)off - 16));
}

static inline vec_int4 clamp4(vec_int4 v)
{
    const vec_int4 hi = spu_splats((int)32767), lo = spu_splats((int)-32768);
    v = spu_sel(v, hi, spu_cmpgt(v, hi));
    return spu_sel(v, lo, spu_cmpgt(lo, v));
}

/* frames k0..k1 of a stretch for one voice, added into the accumulators */
static void mix_voice(const Voice *c, uint32_t k0, int frames)
{
    const uint64_t step = (uint64_t)c->stepi << 32 | c->stepf;
    uint32_t i0[4] __attribute__((aligned(16))), f0[4] __attribute__((aligned(16)));
    const int loops = c->loop && c->total > c->loop_start;

    if (c->hold || c->total < 4) { exact_frames(c, k0, 0, frames); return; }

    /* where the four lanes stand: frames k0, k0+1, k0+2, k0+3 */
    for (int k = 0; k < 4; ++k) {
        const uint64_t p = c->pos + step * (uint64_t)(k0 + (uint32_t)k);
        uint32_t idx = (uint32_t)(p >> 32);
        if (idx >= c->total) idx = loops ? wrap(c, idx) : c->total;
        i0[k] = idx;
        f0[k] = (uint32_t)p;
    }
    vec_uint4 idx = *(vec_uint4 *)i0, frac = *(vec_uint4 *)f0;
    const uint64_t step4 = step * 4;
    const vec_uint4 si = spu_splats((uint32_t)(step4 >> 32)), sf = spu_splats((uint32_t)step4);
    const vec_float4 gl = spu_splats(c->gl), gr = spu_splats(c->gr);
    const vec_float4 half = spu_splats(0.5f), threehalf = spu_splats(1.5f), two = spu_splats(2.0f),
                     fivehalf = spu_splats(2.5f);

    /* lane j's halfword j is in bytes 2j, 2j+1 of each load4; pair them up, then gather a tap from the pairs */
    const vec_uchar16 pair = {0, 1, 16, 17, 2, 3, 18, 19, 4, 5, 20, 21, 6, 7, 22, 23};
    const vec_uchar16 tap0 = {0, 1, 128, 128, 2, 3, 128, 128, 16, 17, 128, 128, 18, 19, 128, 128};
    const vec_uchar16 tap1 = {4, 5, 128, 128, 6, 7, 128, 128, 20, 21, 128, 128, 22, 23, 128, 128};
    const vec_uchar16 tap2 = {8, 9, 128, 128, 10, 11, 128, 128, 24, 25, 128, 128, 26, 27, 128, 128};
    const vec_uchar16 tap3 = {12, 13, 128, 128, 14, 15, 128, 128, 28, 29, 128, 128, 30, 31, 128, 128};

    /* the window holds samples lo..hi; backwards, so sample i is at win[hi - i] */
    uint32_t lo = 1, hi = 0;
    const int16_t *win = 0;
    const uint32_t lead = c->total >= 3 ? c->total - 3 : 0;   /* the last idx whose four taps are all inside */

    const int groups = (frames + 3) / 4;
    for (int g = 0; g < groups; ++g) {
        uint32_t ix[4] __attribute__((aligned(16)));
        *(vec_uint4 *)ix = idx;
        uint32_t least = ix[0], most = ix[0];
        for (int k = 1; k < 4; ++k) {
            if (ix[k] < least) least = ix[k];
            if (ix[k] > most) most = ix[k];
        }
        if (!loops && most > lead) { exact_frames(c, k0, g * 4, frames); return; }   /* the end of the voice is near */
        int fast = least >= 1 && most <= lead && most - least + 4 <= WIN;
        if (fast && (least - 1 < lo || most + 2 > hi)) {   /* outside the window: fetch it from here */
            lo = least - 1;
            hi = lo + WIN - 1;
            if (hi > c->total - 1) hi = c->total - 1;
            const uint32_t len = (hi - lo + 1) * 2;
            const uint64_t ea = job.mem_end - (c->pcm + lo * 2) - len;
            uint8_t *const at = win_mem + (ea & 15);
            dma_get(at, ea, len);
            win = (const int16_t *)at;
        }
        if (fast) {
            /* each load: y2, y1, y0, ym1 of one frame */
            const vec_short8 r0 = load4(win + (hi - ix[0] - 2)), r1 = load4(win + (hi - ix[1] - 2)),
                             r2 = load4(win + (hi - ix[2] - 2)), r3 = load4(win + (hi - ix[3] - 2));
            const vec_short8 a = spu_shuffle(r0, r1, pair), b = spu_shuffle(r2, r3, pair);
            const vec_float4 y2 = spu_convtf(spu_rlmaska(as_int4(spu_shuffle(a, b, tap0)), -16), 0);
            const vec_float4 y1 = spu_convtf(spu_rlmaska(as_int4(spu_shuffle(a, b, tap1)), -16), 0);
            const vec_float4 y0 = spu_convtf(spu_rlmaska(as_int4(spu_shuffle(a, b, tap2)), -16), 0);
            const vec_float4 ym1 = spu_convtf(spu_rlmaska(as_int4(spu_shuffle(a, b, tap3)), -16), 0);
            vec_float4 s;
            {
                const vec_float4 f = spu_convtf(spu_rlmask(frac, -8), 24);
                const vec_float4 c1 = spu_mul(half, spu_sub(y1, ym1));
                const vec_float4 c2 = spu_sub(spu_add(spu_sub(ym1, spu_mul(fivehalf, y0)), spu_mul(two, y1)), spu_mul(half, y2));
                const vec_float4 c3 = spu_add(spu_mul(half, spu_sub(y2, ym1)), spu_mul(threehalf, spu_sub(y0, y1)));
                s = spu_add(spu_mul(spu_add(spu_mul(spu_add(spu_mul(c3, f), c2), f), c1), f), y0);
            }
            acc_l[g] = clamp4(spu_convts(spu_add(spu_convtf(acc_l[g], 0), spu_mul(s, gl)), 0));
            acc_r[g] = clamp4(spu_convts(spu_add(spu_convtf(acc_r[g], 0), spu_mul(s, gr)), 0));
        } else {
            uint32_t fr[4] __attribute__((aligned(16)));
            *(vec_uint4 *)fr = frac;
            for (int k = 0; k < 4; ++k) one_frame(c, ix[k], fr[k], g, k);
        }
        /* four frames on: the fraction's carry goes into the sample number */
        const vec_uint4 next = spu_add(frac, sf);
        idx = spu_sub(spu_add(idx, si), as_uint4(spu_cmpgt(frac, next)));   /* the mask is -1 where it carried */
        frac = next;
        *(vec_uint4 *)ix = idx;
        if (ix[0] >= c->total || ix[1] >= c->total || ix[2] >= c->total || ix[3] >= c->total) {
            for (int k = 0; k < 4; ++k)
                if (ix[k] >= c->total) ix[k] = loops ? wrap(c, ix[k]) : c->total;
            idx = *(vec_uint4 *)ix;
        }
    }
}

void mix_run(uint64_t job_ea, uint32_t job_size, uint32_t part, uint32_t parts)
{
    dma_get(&job, job_ea, job_size);
    memset(line_tag, 0xFF, sizeof line_tag);
    const uint32_t *w = job.w;
    for (uint32_t st = 0; st < job.stretches; ++st) {
        const uint32_t s_out = w[0], nv = w[2];
        const int n = (int)w[1], k0 = (int)((uint32_t)n * part / parts), k1 = (int)((uint32_t)n * (part + 1) / parts);
        w += 3;
        if (k0 >= k1) { w += nv * MIX_VOICE_WORDS; continue; }

        /* this part's stretch of the output, backwards as main memory holds it: frame k's left sample is the
           halfword at len - 2 - 4k, its right the one before */
        const int frames = k1 - k0;
        const uint32_t len = (uint32_t)frames * 4;
        const uint64_t ea = job.mem_end - (s_out + (uint32_t)k0 * 4) - len;
        uint8_t *const out = out_mem + (ea & 15);
        dma_get(out, ea, len);
        for (int k = 0; k < ((frames + 3) & ~3); ++k) {
            const int16_t *const lp = (const int16_t *)(out + len - 2 - (uint32_t)k * 4);
            acc_l[k / 4] = spu_insert(k < frames ? lp[0] : 0, acc_l[k / 4], k & 3);
            acc_r[k / 4] = spu_insert(k < frames ? lp[-1] : 0, acc_r[k / 4], k & 3);
        }

        for (uint32_t i = 0; i < nv; ++i, w += MIX_VOICE_WORDS) {
            Voice c;
            c.pcm = w[0]; c.total = w[1]; c.loop_start = w[2]; c.loop = w[3] & 1; c.hold = (w[3] >> 1) & 1;
            const uint64_t step = fixed(dbl(w + 4));
            c.stepi = (uint32_t)(step >> 32); c.stepf = (uint32_t)step;
            c.gl = (float)dbl(w + 6); c.gr = (float)dbl(w + 8);
            c.pos = fixed(dbl(w + 10));
            c.dstep = dbl(w + 4); c.dpos = dbl(w + 10);
            mix_voice(&c, (uint32_t)k0, frames);
        }

        for (int k = 0; k < frames; ++k) {
            int16_t *const lp = (int16_t *)(out + len - 2 - (uint32_t)k * 4);
            lp[0] = (int16_t)spu_extract(acc_l[k / 4], k & 3);
            lp[-1] = (int16_t)spu_extract(acc_r[k / 4], k & 3);
        }
        dma_put(out, ea, len);
    }
}
