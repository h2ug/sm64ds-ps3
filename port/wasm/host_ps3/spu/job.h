/* port/wasm/host_ps3/spu/job.h -- what the main processor and the SPUs hand each other (spu_pool.c, spu_main.c).
   Compiled for both, so only fixed widths, and addresses as 64 bits. */
#ifndef SPU_JOB_H
#define SPU_JOB_H
#include <stdint.h>

#define SPU_JOB_PING 1   /* echo: result = arg + part (the start-up test) */
#define SPU_JOB_SUB 2    /* the bottom screen's rows (sub.c), parameters: SubJob */

/* the top screen's blit (blit.c), the held-frame arm: each drawn cell of engine A's plane written into the picture as a
   block of pixels marked in front of or behind the 3D, and into the brightness mask, and the plane copied for the
   minigames' pictures between ticks. Parameters: BlitJob. Each part leaves {drawn cells, any behind the 3D} at its line
   of BJ_COUNTS. */
#define SPU_JOB_BLIT 4
enum {
    BJ_CELLS, BJ_TICK /* 0: no copy */, BJ_FB, BJ_STRIDE /* pixels a row, of FB and BM */, BJ_BM /* 0: no mask */,
    BJ_ROWY /* 193 words */, BJ_COUNTS /* 16 bytes a part */, BJ_SX, BJ_HONOUR3D, BJ_P3D, BJ_FIRST, BJ_OWNER_OBJ, BJ_FRONT,
    BJ_BEHIND, BJ_ROWS /* 6: the DS rows with something to do, one bit each */, BJ_WORDS = BJ_ROWS + 6
};
typedef struct {
    uint64_t mem_end;
    uint32_t pad[2];
    uint32_t w[BJ_WORDS];
} __attribute__((aligned(16))) BlitJob;

#define SPU_JOB_MIX 3    /* stretches of the sound mix (mix.c), parameters: MixJobWords */
#define MIX_MAX_VOICES 32
#define MIX_MAX_FRAMES 1024   /* of one stretch */
#define MIX_VOICE_WORDS 12    /* pcm, total, loopStart, loop|hold<<1, then step, gl, gr, pos as doubles (high word first) */
#define MIX_MAX_WORDS 6256    /* 32 stretches of 16 voices */

/* w: stretches one after another, each {out, frames, voices, then the voices}. The first frame of out is the
   module's address of its left sample. Only the words in use are transferred. */
typedef struct {
    uint64_t mem_end;
    uint32_t stretches, words;
    uint32_t w[MIX_MAX_WORDS];
} __attribute__((aligned(16))) MixJobWords;

/* The words the module hands over for SPU_JOB_SUB (port/ntr/ppu_sub.cpp fills them in this order). Addresses are the
   module's own; host memory holds the module's backwards, its address a, n bytes long, at mem_end - a - n. */
enum {
    SJ_FB, SJ_PAL, SJ_OBJ, SJ_OBJWIN, SJ_WIN_RX1, SJ_WIN_RX2, SJ_WIN_RS,
    SJ_BACKDROP, SJ_SIMPLE, SJ_NFLAT, SJ_FLAT /* 4 */, SJ_FPRIO = SJ_FLAT + 4,
    SJ_BR_MODE = SJ_FPRIO + 4, SJ_BR_FACTOR,
    SJ_BL_OFF, SJ_BL_MODE, SJ_BL_FIRST, SJ_BL_SECOND, SJ_BL_EVA, SJ_BL_EVB, SJ_BL_EVY, SJ_BL_FINE, SJ_BL_E256,
    SJ_WIN_ANY, SJ_WIN_X1 /* 2 */, SJ_WIN_X2 = SJ_WIN_X1 + 2, SJ_WIN_Y1 = SJ_WIN_X2 + 2, SJ_WIN_Y2 = SJ_WIN_Y1 + 2,
    SJ_WIN_ON = SJ_WIN_Y2 + 2, SJ_WIN_OBJ_ON = SJ_WIN_ON + 2, SJ_WIN_IN /* 2 */, SJ_WIN_OBJ_IN = SJ_WIN_IN + 2,
    SJ_WIN_OUT, SJ_WIN_ROWS_ON,
    /* the sprites, drawn by the SPU itself (raster_obj's arithmetic): DISPCNT, where OAM is read from, OBJ memory, the
       standard OBJ palette, the extended one (0: not armed), and the 128 entries obj_decide set aside, one bit each */
    SJ_OBJ_DISPCNT, SJ_OBJ_OAM, SJ_OBJ_VRAM, SJ_OBJ_PLTT, SJ_OBJ_EXT, SJ_OBJ_SKIP /* 4 */,
    SJ_BG = SJ_OBJ_SKIP + 4 /* 4 layers of SJ_BG_WORDS */,
};
enum {
    BGW_KIND, BGW_PRIO, BGW_SCREEN, BGW_CHARS, BGW_BPP8, BGW_MAP_W, BGW_MAP_H, BGW_WRAP, BGW_HOFS, BGW_VOFS,
    BGW_PA, BGW_PB, BGW_PC, BGW_PD, BGW_REFX, BGW_REFY, BGW_EXT, SJ_BG_WORDS
};
#define SJ_WORDS (SJ_BG + 4 * SJ_BG_WORDS)

typedef struct {
    uint64_t mem_end;                  /* host address the module's memory counts back from */
    uint32_t pad[2];
    uint32_t w[SJ_WORDS];
} __attribute__((aligned(16))) SubJob;

#define SPU_JOB_GEO 5    /* a recorded frame's geometry -> the chip's vertices (geo.c), parameters: GeoJob */
#define GEO_RUNS 2048
#define GEO_WDEPTH (1.0f / 256.0f)
enum { GEO_EVENT = 1, GEO_VIEWPORT, GEO_INSIDE, GEO_MANY, GEO_ROOM };   /* why it could not */
/* It leaves four words for each run of triangles that are drawn alike, {first vertex, POLYGON_ATTR, texture's index or ~0,
   triangles so far that were not wholly behind the camera}, from runs[1] on, one more where the last ends, and in runs[0]
   {runs, vertices, why not}. */
typedef struct {
    float proj[4][4], light[4][6], place[4], widen;                                       /* the module's words (port_host.h, */
    uint32_t ev, nev, par, npar, binds, nbinds, mtx, nmtx, light_mask, wdepth;            /* PortGpuGeo), in its order */
    uint32_t room;                     /* bytes for the vertices */
    uint64_t mem_end, vtx, runs;
} __attribute__((aligned(16))) GeoJob;
#define GEO_WORDS 55                   /* of them the module's */
#define GEO_PAST (8192 + 128)          /* what may be fetched past a list's end */

/* one per SPU, on a line of its own (the SPU reads and writes whole lines) */
typedef struct {
    uint32_t kernel, part, parts, arg;
    uint64_t job_ea;              /* the kernel's own parameters, if it has some */
    uint32_t job_size;
    uint32_t geo, geo_size;       /* geo.c's program, which its SPU fetches */
    uint32_t pad[23];
} SpuCtl;

/* written by the SPU alone, on a second line */
typedef struct {
    volatile uint32_t done;       /* the signal value of the job just finished */
    volatile uint32_t result;
    volatile uint64_t ticks;      /* how long it took, by this SPU's own decrementer (timebase ticks; 0 if it does not count) */
    volatile uint32_t pad[28];
} SpuDone;

typedef struct {
    SpuCtl ctl;
    SpuDone done;
} SpuSlot;
#endif
