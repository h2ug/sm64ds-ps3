/* port/wasm/host/port_host.h -- what the wasm module imports from its native host.
 *
 * The module (the PC port compiled to wasm32) talks to the outside world through
 * WASI preview 1 (files, clocks, environment, args) and through these imports, all in
 * import module "port". Each native host implements them: port/wasm/host_linux (SDL2,
 * the test host) and port/wasm/host_ps3 (PSL1GHT). Keep this file free of game data
 * and of anything Windows: it is the whole contract.
 *
 * Pointers are wasm linear-memory addresses (32-bit); every struct here is little
 * endian in memory, as wasm memory always is, and the hosts read it accordingly. */
#ifndef PORT_WASM_PORT_HOST_H
#define PORT_WASM_PORT_HOST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__wasm__)
#define PORT_HOST_IMPORT(n) __attribute__((import_module("port"), import_name(#n)))
#else
#define PORT_HOST_IMPORT(n)
#endif

/* ---- window and picture ------------------------------------------------------- */
/* One window. Its client area is the host's output (a desktop window, the TV). */
PORT_HOST_IMPORT(window_open) int32_t port_host_window_open(int32_t w, int32_t h, const char *title);
PORT_HOST_IMPORT(window_size) void port_host_window_size(int32_t *w, int32_t *h);
/* Show one picture: src is 32-bit B,G,R,X rows (a top-down DIB), stride in bytes,
   stretched into dst (client coordinates). The host may scale again to its output.
   It goes up at the display's next refresh, behind any that still wait for theirs; with
   no room for one more the call waits. Returns the microseconds it waited, so that the
   module does not take them for work. */
PORT_HOST_IMPORT(present) int32_t port_host_present(const void *src, int32_t src_w, int32_t src_h,
                                                    int32_t stride, int32_t dst_x, int32_t dst_y,
                                                    int32_t dst_w, int32_t dst_h);

/* THE DISPLAY'S REFRESHES (2026-12-22), on the clock of clock_time_get(MONOTONIC), in nanoseconds. A host that answers 1 keeps
   finished pictures in a row and puts one up at every refresh by itself: a picture handed over early costs nothing, and the
   call waits only while the row is full. last: when the last refresh was; period: how long one is, measured; free: the refresh
   the next picture handed over would go up at if it were ready now (it can lie in the past: then the first one from now on);
   waiting: pictures in the row. 0: this host can't say, or not yet (the Linux test host), and nothing is written. */
typedef struct PortHostRefresh {
    int64_t last, period, free;
    int32_t waiting, reserved;
} PortHostRefresh;
PORT_HOST_IMPORT(refresh) int32_t port_host_refresh(PortHostRefresh *out);

/* Window events, already in Win32 message terms (msg = WM_*, wparam / lparam as
   Windows would send them; keys as VK_* codes). Returns 1 and fills ev, or 0. */
typedef struct PortHostEvent {
    uint32_t msg;
    uint32_t wparam;
    int32_t lparam;
} PortHostEvent;
PORT_HOST_IMPORT(poll_event) int32_t port_host_poll_event(PortHostEvent *ev);
/* Win32 GetAsyncKeyState semantics for one VK code: bit 15 = down now. */
PORT_HOST_IMPORT(key_state) int32_t port_host_key_state(int32_t vk);

/* ---- controller ---------------------------------------------------------------- */
/* XInput's shape: XINPUT_GAMEPAD_* button mask, triggers 0..255, sticks -32768..32767
   with +y up. The PS3 host maps the DUALSHOCK 3 onto it (analog sticks included). */
typedef struct PortHostPad {
    int32_t connected;
    uint32_t buttons;
    uint8_t lt, rt, reserved0, reserved1;
    int16_t lx, ly, rx, ry;
} PortHostPad;
/* index 0: all the controllers as if they were one; PORT_PAD_ALONE + n: the n-th connected one by itself (two players) */
#define PORT_PAD_ALONE 16
PORT_HOST_IMPORT(pad_read) int32_t port_host_pad_read(int32_t index, PortHostPad *out);
PORT_HOST_IMPORT(pad_name) int32_t port_host_pad_name(int32_t index, char *buf, int32_t cap);

/* ---- sound --------------------------------------------------------------------- */
/* Interleaved signed 16-bit PCM at the rate asked for (the DS mixes at 32768 Hz; the
   host resamples to its device). played() counts bytes the device has consumed, so the
   module can retire waveOut headers the way winmm would. */
PORT_HOST_IMPORT(audio_open) int32_t port_host_audio_open(int32_t rate, int32_t channels);
PORT_HOST_IMPORT(audio_write) void port_host_audio_write(const void *pcm, int32_t bytes);
PORT_HOST_IMPORT(audio_played) uint64_t port_host_audio_played(void);
PORT_HOST_IMPORT(audio_close) void port_host_audio_close(void);

/* ---- coroutines (the port's fibers) ------------------------------------------- */
/* Fiber 0 is the thread the module started on. create() makes a native coroutine that,
   on its first switch, sets the module's __stack_pointer to stack_top (a shadow stack
   the module allocated) and calls entry(arg) through the function table; switch()
   saves the running fiber's __stack_pointer and restores the target's. A fiber whose
   entry returns ends the program (as a Windows fiber's return ends its thread). */
PORT_HOST_IMPORT(fiber_create) int32_t port_host_fiber_create(void (*entry)(void *), void *arg,
                                                              uint32_t stack_top);
PORT_HOST_IMPORT(fiber_switch) void port_host_fiber_switch(int32_t id);
PORT_HOST_IMPORT(fiber_delete) void port_host_fiber_delete(int32_t id);

/* ---- more than one processor ---------------------------------------------------- */
/* The module has one thread. Work the Windows build splits over threads (the raster's
   row tiles, ntr/gx.cpp RasterPool) runs on the host's:
   worker_count() is how many may work at once (1: the host has none to lend);
   run_parallel() calls fn(ctx, id, n) once for each id 0..n-1, all at the same time, and
   returns when every call has. id 0 runs where the caller runs, id k on the shadow stack
   [stacks + (k-1) * stack_size, + stack_size). fn may read anything and write its own
   part of the result; no allocation, no files, no fiber switch, no host call but
   atomic_add(), which steps a counter the calls share (the module itself is compiled
   without atomics) and returns its old value. */
PORT_HOST_IMPORT(worker_count) int32_t port_host_worker_count(void);
PORT_HOST_IMPORT(run_parallel) void port_host_run_parallel(void (*fn)(void *, int, int), void *ctx, int32_t n,
                                                           void *stacks, int32_t stack_size);
PORT_HOST_IMPORT(atomic_add) int32_t port_host_atomic_add(int32_t *counter, int32_t step);

/* ---- the 3D picture on a graphics chip --------------------------------------------- */
/* gpu_ready(): 1 if the host has one it can draw with. gpu_draw() starts a whole picture (the
   rules: ntr/gx.h GxGpuFrame, ntr/gx.cpp gx_render) and returns 1, or 0 if it can't do this
   one; nothing is written then. gpu_read() waits for it and writes the pixels the 3D covers
   to fb and the whole coverage plane (1 = covered). */
#define PORT_GPU_VERTEX 56
#define PORT_GPU_TRI 204
typedef struct PortGpuFrame {
    const void *tris;            /* GxTriangle[count] */
    uint32_t count;
    uint32_t *fb;
    uint8_t *cover;
    int32_t stride, w, h;        /* of fb and cover, in pixels; the picture in it */
    int32_t clip[4];             /* x0, y0, x1, y1 */
    int32_t wdepth;
    uint32_t clear_argb;
    int32_t tex_filter;
    uint32_t tex_generation;     /* another one: forget every texture */
    int32_t toon_shade;          /* 0 none, 1 toon, 2 highlight */
    const float *toon_rgb, *toon_blend;
    int32_t fog_on;
    float fog_wscale;
    int32_t fog_shift;
    uint32_t fog_offset;
    float fog_rgb[3];
    const int *fog_tab;          /* 34 */
    const uint32_t *retired;     /* textures that won't be used again */
    int32_t nretired;
    int32_t keep;                /* 1: leave the picture on the chip (see PortGpuCard); nothing is written to fb or cover */
    int32_t geo;                 /* 1: the triangles are the last gpu_geo's, not the list's; 2: both are there, compare them */
} PortGpuFrame;
PORT_HOST_IMPORT(gpu_ready) int32_t port_host_gpu_ready(void);
PORT_HOST_IMPORT(gpu_draw) int32_t port_host_gpu_draw(const PortGpuFrame *f);
PORT_HOST_IMPORT(gpu_read) void port_host_gpu_read(uint32_t *fb, uint8_t *cover);

/* A PICTURE'S GEOMETRY MADE BY THE HOST (2026-12-23). gpu_geo() hands over a recorded frame (ntr/gx.cpp, IpRec) with the matrices of
   the picture wanted, and returns at once: 1, a processor of the host's makes the chip's vertices of it by gx.cpp's own rules
   (host_ps3/spu/geo.c) while the module goes on; 0, it has none. The record stays as it is until the gpu_draw with geo = 1, which
   waits for them; if that answers 0 (something the host does not do) the module makes the list as usual and draws that. */
typedef struct PortGpuGeo {
    float proj[16];              /* what holds from picture to picture: the projection, */
    float light[4][6];           /* the lights (direction, colour) and light_mask */
    float place[4];              /* the viewport: the picture's x is place[0] * x + place[1] * w, y the same with 2 and 3 */
    float widen;                 /* of x under a perspective projection */
    const void *ev;              /* IpEv[nev] */
    uint32_t nev;
    const uint32_t *par;         /* the commands' words */
    uint32_t npar;
    const void *binds;           /* IpBind[nbinds] */
    uint32_t nbinds;
    const float *mtx;            /* the words of every matrix command in turn, as this picture has them */
    uint32_t nmtx;
    uint32_t light_mask, wdepth;
} PortGpuGeo;
PORT_HOST_IMPORT(gpu_geo) int32_t port_host_gpu_geo(const PortGpuGeo *g);

/* THE PICTURE STAYS ON THE CHIP. gpu_card_ok(): 1 if the host can keep a drawn picture and present it from
   there; asked for every frame, and its answer changes only between two pictures (a frame drawn with keep = 1 is answered 2 and written nowhere; the module's 2D then goes into a
   framebuffer that is only the overlay: ntr/gx.h GX_OV_*, alpha 0 nothing here, FF in front of the 3D, FE
   behind it where the 3D drew nothing). gpu_present() puts the overlay over the kept 3D on the chip, fades
   it, and shows it in dst (window coordinates) like present(); the kept 3D is not changed by it, so the
   same frame can be presented again (with its overlay again) or settled afterwards. It returns the
   microseconds it waited, or -1 if it could not (the module then settles the frame, below, and presents
   it as usual). gpu_settle() makes the kept picture an ordinary one in place: fb gets the finished picture
   (3D under the overlay, then the fade), cover the 3D's coverage plane (the same rules as
   hal/gpu_raster.cpp cp_combine, cp_fade and the brightness mask). Returns 1 or 0. */
typedef struct PortGpuCard {
    const uint32_t *fb;          /* the overlay, stride pixels to a row (the first pixel's address; rows go on in memory) */
    int32_t stride, w, h;
    int32_t dst[4];              /* x, y, w, h in window coordinates */
    int32_t fade;                /* 0..4096 in 1/4096 steps (EVY * 256): 0 none */
    int32_t white;               /* the fade goes to white */
    const uint8_t *mask;         /* which pixels the fade takes (hal/message_compositor.cpp, g_bm_card), or null: all of them */
    int32_t mask_stride, shown3d, clear_opaque;
} PortGpuCard;
typedef struct PortGpuSettle {
    uint32_t *fb;
    uint8_t *cover;
    int32_t stride, w, h;
    int32_t rect[4];             /* the present rectangle: x, y, w, h */
    uint32_t outside_argb;       /* what lies outside it */
    int32_t fade, white;
    const uint8_t *mask;         /* the brightness mask, or null */
    int32_t mask_stride, shown3d, clear_opaque;
} PortGpuSettle;
PORT_HOST_IMPORT(gpu_card_ok) int32_t port_host_gpu_card_ok(void);
PORT_HOST_IMPORT(gpu_present) int32_t port_host_gpu_present(const PortGpuCard *c);
PORT_HOST_IMPORT(gpu_settle) int32_t port_host_gpu_settle(const PortGpuSettle *s);

/* SMOOTHMOTION ON THE CHIP (2026-12-20). gpu_compose() puts the overlay over the kept 3D as gpu_present() does, but into the held
   target `slot` (1 the tick's finished picture, 2 a picture between two ticks) instead of onto the screen; the kept 3D is not
   changed, and the target keeps the picture until the next compose into the same slot. Returns 1, or 0 if it could not (the module
   then does it on the processor). gpu_show() puts held target `slot` on the screen in dst like present(): the microseconds it
   waited, or -1 if that slot holds nothing of this size. A host without them says 0 to gpu_compose(). */
/* Two players (2026-12-24): gpu_compose() with slot | PORT_GPU_FINISHED takes fb as the whole picture, nothing kept is asked for;
   gpu_show() with slot | PORT_GPU_MORE puts its picture into the coming screen and waits for the next gpu_show(), which swaps. */
#define PORT_GPU_FINISHED 0x100
#define PORT_GPU_MORE 0x100
typedef struct PortGpuCompose {
    const uint32_t *fb;          /* the overlay, as PortGpuCard */
    int32_t stride, w, h;
    int32_t fade, white;         /* as PortGpuCard */
    int32_t slot;                /* 1 or 2 */
    const uint8_t *mask;         /* as PortGpuCard */
    int32_t mask_stride, shown3d, clear_opaque;
} PortGpuCompose;
typedef struct PortGpuShow {
    int32_t slot, w, h;
    int32_t dst[4];              /* x, y, w, h in window coordinates */
} PortGpuShow;
PORT_HOST_IMPORT(gpu_compose) int32_t port_host_gpu_compose(const PortGpuCompose *c);
PORT_HOST_IMPORT(gpu_show) int32_t port_host_gpu_show(const PortGpuShow *s);
/* the host's raw clock (the PS3's timebase), for timing small pieces of work: no conversion, as cheap as it gets; its ticks a second
   from tb_hz. Measuring only (SM64DS_GX_ZONES). */
PORT_HOST_IMPORT(tb) uint64_t port_host_tb(void);
/* "this will be read (touch) or written (touch_w) soon": the PS3's processor fetches nothing ahead by itself, and a line of 128 bytes
   that is not there costs it some five hundred cycles. One instruction there (host_ps3/w2c_ps3.h), nothing elsewhere. Any address. */
PORT_HOST_IMPORT(touch) void port_host_touch(const void *p);
PORT_HOST_IMPORT(touch_w) void port_host_touch_w(const void *p);
PORT_HOST_IMPORT(tb_hz) uint64_t port_host_tb_hz(void);

/* ---- two players ------------------------------------------------------------------- */
/* op 0, at the top of every frame; n = 1 in a level where player 2 could join now.
        0: one player. 1 or 2: there are two, and this game is that player's.
        3: the buttons for joining were pressed.
   op 1  player 2 joins. Comes back twice, 1 in this game and 2 in an exact copy of it; 0: no.
   op 2  share the progress, n bytes at p: changes of either player reach the other.
   op 3  this player went back to the title screen, which ends it.
   op 4  publish this game's side of the level, n bytes at p; op 5 get the other's. Both
         return the bytes, 0 for none. op 6 and 7: the same for the player's body.
   op 8  publish a texture: two hash words, width, height, texels (n = 8: only ask if it is
         known); op 9 get the one with these hash words. */
PORT_HOST_IMPORT(coop) int32_t port_host_coop(int32_t op, void *p, int32_t n);

/* ---- odds and ends --------------------------------------------------------------- */
PORT_HOST_IMPORT(log) void port_host_log(const char *line);
/* Stop: shows `why` where the host can (a dialog on PS3) and exits. */
PORT_HOST_IMPORT(fatal) void port_host_fatal(const char *why);

#ifdef __cplusplus
}
#endif

#endif
