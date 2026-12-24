/* port/wasm/host_ps3/port_ps3.c -- the "port" imports of port_host.h on a PS3.
 *
 * Picture: the module hands over a finished one. It is copied into the graphics chip's
 * memory, the chip scales it onto the next screen buffer, waits for the swap before it and
 * asks for this one: with three buffers up to two pictures wait in a row for the display and
 * the game goes on. The module sees a window of 1280x720 (960x720 on a 4:3 display),
 * whatever the television runs at.
 * Pads: the DUALSHOCK 3 / SIXAXIS in XInput's shape. Sound: 48 kHz, as the module makes it.
 * The system's own wishes ("Quit Game") arrive as WM_CLOSE, like a window's close button. */
#include <altivec.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <audio/audio.h>
#include <io/pad.h>
#include <ppu-lv2.h>
#include <rsx/rsx.h>
#include <sys/event_queue.h>
#include <ppu-asm.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <sysutil/msg.h>
#include <sysutil/sysutil.h>
#include <sysutil/video.h>

#include "host.h"
#include "ps3.h"
#include "testaid.h"

typedef struct w2c_port P;

/* Win32 message numbers (winuser.h) */
enum { WM_CLOSE = 0x0010 };

/* --------------------------------------------------------------------- picture */
#define CB_SIZE 0x10000       /* commands for the graphics chip: what the system's start-up takes */
#define RING_SIZE 0x200000    /* and ours, see ps3_room */
#define HOST_SIZE 0x300000    /* main memory it can read; whole megabytes */
#define PIC_W 2048            /* the largest picture it scales in one go */
#define PIC_H 1024
#define LABEL_ROW 203         /* the number of the last picture the chip asked a swap for (200 to 202 are rsx_gx.c's) */
#define LABEL_SWAP 1          /* the system's: not 0 while a swap is asked for and has not happened (gcmSetWaitFlip waits for this) */

static gcmContextData *g_ctx;
static u32 g_sw, g_sh;                 /* the screen */
static u32 *g_screen[3], g_screen_at[3];
static int g_screens;                  /* how many: three, two where the chip has no memory for the third (SM64_HOST_SCREENS=2) */
static int g_back;                     /* the buffer the next picture goes to */
static int g_flipping;                 /* two buffers: a swap was asked for and not yet waited for */
static u32 *g_pic, g_pic_at;           /* the module's picture, in the chip's memory */
static int g_win_w, g_win_h, g_opened;
static s32 g_dst[3][4];                /* where each buffer's picture is; what is around it is black */
static struct {
    u32 n, waits;
    double waited, longest, t0;
} g_out;

static void go_on_at(u32 *next)
{
    u32 at;
    rsxAddressToOffset(next, &at);
    *g_ctx->current = 0x20000000u | at;   /* jump */
    __sync_synchronize();
    g_ctx->current = next;
    gcmGetControlRegister()->put = at;
}

static double now_ms(void) { return (double)host_clock_ns(0) / 1e6; }

/* Room for n words of commands in one piece. The library would wait in the middle of a picture
   for the chip to leave the next 32 KB, and did not always come back. This buffer holds several
   pictures and the program is hardly ever more than two ahead of the chip, but nothing else says
   so: where the chip still reads what was written a lap ago, this waits until it is past it. */
static u32 g_ring_at;                  /* the buffer's start as the chip counts */
static int ring_busy(u32 at, u32 need)
{
    const u32 get = gcmGetControlRegister()->get;
    return get > at && get - at <= need;
}

int ps3_room(u32 n)
{
    if (n > RING_SIZE / 4 / 3) return 0;
    if (g_ctx->current + n + 4 > g_ctx->end) go_on_at(g_ctx->begin);
    const u32 at = g_ring_at + (u32)(g_ctx->current - g_ctx->begin) * 4, need = (n + 64) * 4;
    if (ring_busy(at, need)) {
        meter_wait_begin();
        for (int i = 0; ring_busy(at, need) && !ps3_chip_gone(); ++i) {
            if (i == 100000) ps3_chip_dead();
            sysUsleep(30);
        }
        meter_wait_end();
    }
    return 1;
}

/* ------------------------------------------------------------------ the display's refreshes
 * The system calls these two from a thread of its own, at every refresh and after every swap.
 * They note the time and nothing else. */
#define TIMES 256
extern void gcmSetVBlankHandlerEx(void *opd32);   /* the library's two setters turn "none" into an address */
extern void gcmSetFlipHandlerEx(void *opd32);
static volatile struct { u64 at; u32 i; } g_vb[TIMES];   /* the timebase at a refresh, and which one it was */
static volatile u32 g_vb_n;                              /* noted so far */
static volatile u64 g_vb_usual;                          /* the time between two, once it is known */
static volatile u64 g_swap_at[TIMES];                    /* the same for the swaps */
static volatile u32 g_swap_n;
static u32 g_swap_fix;                                   /* what to add to that count (swaps_done) */
static u64 g_hz;

static void on_refresh(const u32 head)
{
    (void)head;
    const u64 t = __gettime();
    const u32 n = g_vb_n;
    u32 i = 0;
    if (n) {
        const u64 d = t - g_vb[(n - 1) % TIMES].at, usual = g_vb_usual;
        if (d < g_hz / 250) return;                                      /* told twice */
        i = g_vb[(n - 1) % TIMES].i + (usual && d > usual * 3 / 2 ? (u32)((d + usual / 2) / usual) : 1);   /* some were not told */
    }
    g_vb[n % TIMES].at = t;
    g_vb[n % TIMES].i = i;
    __sync_synchronize();
    g_vb_n = n + 1;
}

static void on_swap(const u32 head)
{
    (void)head;
    const u64 t = __gettime();
    const u32 n = g_swap_n;
    if (n && t - g_swap_at[(n - 1) % TIMES] < g_hz / 250) return;
    g_swap_at[n % TIMES] = t;
    __sync_synchronize();
    g_swap_n = n + 1;
}

/* one refresh in ticks, measured over the last four seconds, and when the last one was; 0: not known (yet, or any more) */
static double refresh_ticks(u64 *last)
{
    const u32 n = g_vb_n;
    if (n < 40) return 0;
    __sync_synchronize();
    const u32 span = n - 1 < TIMES - 8 ? n - 1 : TIMES - 8;
    const u64 b = g_vb[(n - 1) % TIMES].at, a = g_vb[(n - 1 - span) % TIMES].at;
    const u32 i = g_vb[(n - 1) % TIMES].i - g_vb[(n - 1 - span) % TIMES].i;
    *last = b;
    if (!i || __gettime() - b > g_hz / 10) return 0;
    const double p = (double)(b - a) / i;
    if (p < (double)g_hz / 130 || p > (double)g_hz / 20) return 0;
    if (!g_vb_usual) g_vb_usual = (u64)p;
    return p;
}

static s64 ns_of(u64 t) { return (s64)(t / g_hz * 1000000000ull + t % g_hz * 1000000000ull / g_hz); }

void ps3_video_open(void)
{
    videoState st;
    videoResolution res;
    videoConfiguration cfg;
    if (g_ctx) return;
    void *io = memalign(0x100000, HOST_SIZE);
    if (!io || rsxInit(&g_ctx, CB_SIZE, HOST_SIZE, io) || !g_ctx) {
        g_ctx = NULL;
        host_fatal("the graphics chip does not start");
    }
    u32 *ring = (u32 *)io + (HOST_SIZE - RING_SIZE) / 4;
    go_on_at(ring);
    g_ctx->begin = ring;
    g_ctx->end = ring + RING_SIZE / 4;
    rsxAddressToOffset(ring, &g_ring_at);
    memset(&st, 0, sizeof st);
    videoGetState(0, 0, &st);
    if (videoGetResolution(st.displayMode.resolution, &res)) {
        st.displayMode.resolution = VIDEO_RESOLUTION_720;
        res.width = 1280;
        res.height = 720;
    }
    g_sw = res.width;
    g_sh = res.height;
    memset(&cfg, 0, sizeof cfg);
    cfg.resolution = st.displayMode.resolution;
    cfg.format = VIDEO_BUFFER_FORMAT_XRGB;
    cfg.pitch = g_sw * 4;
    if (videoConfigure(0, &cfg, NULL, 0)) host_log("[ps3] screen: the mode %ux%u was refused\n", (unsigned)g_sw, (unsigned)g_sh);
    gcmSetFlipMode(GCM_FLIP_VSYNC);
    const char *want = getenv("SM64_HOST_SCREENS");
    for (int i = 0; i < (want && atoi(want) == 2 ? 2 : 3); ++i) {
        g_screen[i] = rsxMemalign(64, g_sw * g_sh * 4);
        if (!g_screen[i] && i == 2) break;
        if (!g_screen[i]) host_fatal("no graphics memory for the screen");
        memset(g_screen[i], 0, g_sw * g_sh * 4);
        rsxAddressToOffset(g_screen[i], &g_screen_at[i]);
        gcmSetDisplayBuffer((u8)i, g_screen_at[i], g_sw * 4, g_sw, g_sh);
        g_screens = i + 1;
    }
    g_pic = rsxMemalign(64, PIC_W * PIC_H * 4);
    if (!g_pic) host_fatal("no graphics memory for the picture");
    rsxAddressToOffset(g_pic, &g_pic_at);
    gcmResetFlipStatus();
    *(vu32 *)gcmGetLabelAddress(LABEL_ROW) = 0;
    g_hz = sysGetTimebaseFrequency();
    gcmSetVBlankHandler(on_refresh);
    gcmSetFlipHandler(on_swap);
    g_win_h = 720;
    g_win_w = st.displayMode.aspect == VIDEO_ASPECT_4_3 ? 960 : 1280;
    host_log("[ps3] screen %ux%u, aspect %s, %d buffers; the game's window is %dx%d\n", (unsigned)g_sw, (unsigned)g_sh,
             g_win_w == 960 ? "4:3" : "16:9", g_screens, g_win_w, g_win_h);
}

struct _gcmCtxData *ps3_rsx(void) { return g_ctx; }

/* the television's mode, width << 16 | height, for the fps counter's line (tests/walk_window.cpp); 0 before the screen is up */
u32 w2c_port_screen_size(struct w2c_port *p) { (void)p; return g_sw << 16 | g_sh; }
/* the module's own calls are the one instruction (w2c_ps3.h); these are for build.py --checked */
#undef w2c_port_touch
#undef w2c_port_touch_w
void w2c_port_touch(struct w2c_port *p, u32 a) { (void)p; (void)a; }
void w2c_port_touch_w(struct w2c_port *p, u32 a) { (void)p; (void)a; }
u64 w2c_port_tb(struct w2c_port *p) { (void)p; return __gettime(); }
u64 w2c_port_tb_hz(struct w2c_port *p) { (void)p; return sysGetTimebaseFrequency(); }

/* Until there is room for one more picture. Three buffers: the chip has asked for the last one's swap (LABEL_ROW), so it is
   through with that picture's pixels, and the swap before it has happened, so the oldest buffer is free. Two: the last picture
   is on the screen. Returns the milliseconds that took. */
static int g_chip_dead;   /* the chip stopped answering: nothing may wait for it any more */
static int g_flips, g_fake_hang = -2;   /* SM64_HOST_FAKE_HANG=n: the screen stops refreshing after n swaps (a test of the above) */

void ps3_chip_dead(void)
{
    if (!g_chip_dead) host_log("[ps3] the graphics chip does not answer: the program stops waiting for it and ends\n");
    g_chip_dead = 1;
}

int ps3_chip_gone(void) { return g_chip_dead; }

static int row_full(void)
{
    if (g_screens < 3) return gcmGetFlipStatus() != 0;
    return *(vu32 *)gcmGetLabelAddress(LABEL_ROW) != (u32)g_flips;
}

double ps3_flip_wait(void)
{
    if (!g_flipping || g_chip_dead) return 0;
    if (g_screens > 2 && g_fake_hang == -1 && !row_full()) {
        __sync_synchronize();
        return 0;
    }
    double t = now_ms();
    if (g_fake_hang == -2) g_fake_hang = getenv("SM64_HOST_FAKE_HANG") ? atoi(getenv("SM64_HOST_FAKE_HANG")) : -1;
    meter_wait_begin();
    for (int i = 0; row_full() || (g_fake_hang >= 0 && g_flips > g_fake_hang); ++i) {
        if (i == 5000) host_log("[ps3] screen: no refresh for a second\n");
        if (i == 50000) {   /* ten seconds: a refresh takes 17 ms, so it is not coming */
            ps3_chip_dead();
            meter_wait_end();
            return now_ms() - t;
        }
        sysUsleep(200);
    }
    meter_wait_end();
    __sync_synchronize();
    if (g_screens < 3) {
        gcmResetFlipStatus();
        g_flipping = 0;
    }
    return now_ms() - t;
}

/* How many of the pictures handed over have been on the screen. The system tells of every swap (on_swap); should it ever miss
   one or tell one twice, the two labels put the count right again. */
static u32 swaps_done(void)
{
    const u32 f = (u32)g_flips, row = *(vu32 *)gcmGetLabelAddress(LABEL_ROW);
    u32 d = g_swap_n + g_swap_fix;
    const u32 was = d;
    if (row == f && !*(vu32 *)gcmGetLabelAddress(LABEL_SWAP)) d = f;
    if (row && (s32)(d - (row - 1)) < 0) d = row - 1;   /* the chip was past that swap when it wrote the label */
    if ((s32)(d - f) > 0) d = f;
    g_swap_fix += d - was;
    return d;
}

/* port_host.h, refresh */
u32 w2c_port_refresh(P *p, u32 out)
{
    (void)p;
    u64 last;
    if (g_screens < 3 || g_chip_dead || host_turbo() || !mem_ok(out, 32)) return 0;
    const double r = refresh_ticks(&last);
    if (r <= 0) return 0;
    const u32 waiting = (u32)g_flips - swaps_done(), sn = g_swap_n;
    /* counted in refreshes from the last one: the last swap, then one picture a refresh. One that should be up for more than
       a millisecond and was not told of came too late for its refresh and goes up at the next. */
    const double now = (double)(s64)(__gettime() - last) / r;
    s32 at = sn ? (s32)floor((double)(s64)(g_swap_at[(sn - 1) % TIMES] - last) / r + 0.5) : 0;
    for (u32 k = 0; k < waiting; ++k) {
        ++at;
        if (!k && at < now - (double)g_hz / 1000 / r) at = (s32)ceil(now);
    }
    const s64 period = (s64)(r * 1e9 / (double)g_hz + 0.5), last_ns = ns_of(last);
    st64(out, (u64)last_ns);
    st64(out + 8, (u64)period);
    st64(out + 16, (u64)(last_ns + (at + 1) * period));
    st32(out + 24, waiting);
    st32(out + 28, 0);
    return 1;
}

#ifdef PS3_PROFILE
void ps3_prof_picture(u32 picture);   /* prof.c */
#endif

static void flip(void)
{
#ifdef PS3_PROFILE
    ps3_prof_picture(g_flips);
#endif
    ps3_room(256);
    if (g_screens > 2) {
        /* the chip waits for the swap before this one, and the game does not. It stands still meanwhile; what it is asked for
           next is the next step's 3D, which comes later than that swap */
        rsxSetWaitForIdle(g_ctx);
        meter_flush(g_ctx);
        if (g_flips) gcmSetWaitFlip(g_ctx);
        rsxSetWriteBackendLabel(g_ctx, LABEL_ROW, (u32)g_flips + 1);
        meter_restart(g_ctx);
    }
    /* gcmSetFlip takes for granted that everything before it was handed over, and that its
       own commands fit before the buffer's end */
    meter_flush(g_ctx);
    const s32 e = gcmSetFlip(g_ctx, (u8)g_back);
    static int said;
    if (e && !said++) host_log("[ps3] screen: the swap was refused (%08x)\n", (unsigned)e);
    meter_flush(g_ctx);
    /* two buffers: no gcmSetWaitFlip, the chip goes on with the next 3D picture (rsx_gx.c), which touches
       neither screen buffer; the next present waits for this swap (flip_wait) */
    g_flipping = 1;
    ++g_flips;
    g_back = (g_back + 1) % g_screens;
}

/* One picture row: n pixels from the module's address a (hostmem.h: they lie backwards). */
void ps3_row_copy(u32 *dst, u32 a, u32 n)
{
    const u32 *s = (const u32 *)(const void *)mem_at(a, 4);
    u32 x = 0;
    if (((uintptr_t)(s + 1) & 15) == 0 && ((uintptr_t)dst & 15) == 0) {
        static const vector unsigned char turn = {12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3};
        for (; x + 4 <= n; x += 4) {
            vector unsigned char v = vec_ld(0, (const unsigned char *)(s - x - 3));
            vec_st(vec_perm(v, v, turn), 0, (unsigned char *)(dst + x));
        }
    }
    for (; x < n; ++x) dst[x] = s[-(s32)x];
}

/* How many refreshes each picture stayed up, from the swaps' own times: at a steady 60 a second it is always one.
   SM64_HOST_SWAPS=1 lists the others at the end, by picture. */
static struct { u32 seen, up[5]; } g_hold;
static struct { u32 picture, refreshes; } g_odd[2048];
static u32 g_odds;

static void holds_look(void)
{
    u64 last;
    const double r = refresh_ticks(&last);
    const u32 n = g_swap_n;
    if (r <= 0) { g_hold.seen = n; return; }
    if (n - g_hold.seen > TIMES / 2) g_hold.seen = n - TIMES / 2;
    for (; g_hold.seen != n; ++g_hold.seen) {
        if (!g_hold.seen) continue;
        const u32 k = (u32)((double)(g_swap_at[g_hold.seen % TIMES] - g_swap_at[(g_hold.seen - 1) % TIMES]) / r + 0.5);
        ++g_hold.up[k > 4 ? 4 : k];
        if (k != 1 && g_odds < 2048) {
            g_odd[g_odds].picture = g_hold.seen;      /* swap `seen` (from 0) ended the time of picture `seen` (from 1) */
            g_odd[g_odds++].refreshes = k;
        }
    }
}

static void out_say(double t)
{
    host_log("[ps3] screen: %u pictures in %.1f s = %.2f a second; up for one refresh %u, two %u, three %u, more %u; %u waited for the "
             "display (%.2f ms on average, %.2f the longest)\n",
             (unsigned)g_out.n, (t - g_out.t0) / 1000.0, g_out.n * 1000.0 / (t - g_out.t0), (unsigned)g_hold.up[1], (unsigned)g_hold.up[2],
             (unsigned)g_hold.up[3], (unsigned)g_hold.up[4], (unsigned)g_out.waits, g_out.waits ? g_out.waited / g_out.waits : 0.0, g_out.longest);
    memset(&g_out, 0, sizeof g_out);
    memset(g_hold.up, 0, sizeof g_hold.up);
    g_out.t0 = t;
}

void ps3_out_note(double waited)
{
    speed_note(waited);
    double t = now_ms();
    holds_look();
    if (!g_out.t0) g_out.t0 = t;
    ++g_out.n;
    if (waited > 0.3) {
        ++g_out.waits;
        g_out.waited += waited;
        if (waited > g_out.longest) g_out.longest = waited;
    }
    if (t - g_out.t0 >= 60000.0) out_say(t);
}

u32 w2c_port_window_open(P *p, u32 w, u32 h, u32 title)
{
    (void)p;
    (void)w;
    (void)h;
    (void)title;
    ps3_video_open();
    g_opened = 1;
    return 1;
}

void w2c_port_window_size(P *p, u32 pw, u32 ph)
{
    (void)p;
    if (pw && mem_ok(pw, 4)) st32(pw, g_opened ? (u32)g_win_w : 0);
    if (ph && mem_ok(ph, 4)) st32(ph, g_opened ? (u32)g_win_h : 0);
}

static int g_shown;   /* a picture has been flipped to (ps3_show_surface): a repeat of it may leave the screen alone */

static s32 scale_to(s32 v, s32 from, s32 to) { return (s32)((s64)v * to / from); }

/* A finished picture in the chip's memory (src_at, pitch; sw x sh) goes to the screen in the window's rectangle dx, dy, dw, dh and is
   flipped to. how: SHOW_IDLE, the chip's 3D engine drew it, and has to be done before the transfer engine reads it; SHOW_MORE, it is
   the first of two side by side (two players), and the second one flips. */
void ps3_show_surface(u32 src_at, u32 pitch, u32 sw, u32 sh, s32 dx, s32 dy, s32 dw, s32 dh, int how)
{
    static int second;      /* the first of two is in this screen already */
    ps3_room(128);
    s32 d[4] = {scale_to((s32)dx, g_win_w, (s32)g_sw), scale_to((s32)dy, g_win_h, (s32)g_sh),
                scale_to((s32)dw, g_win_w, (s32)g_sw), scale_to((s32)dh, g_win_h, (s32)g_sh)};
    const s32 key[4] = {d[0], d[1], how & SHOW_MORE ? -d[2] : d[2], d[3]};     /* two: told by the first one's place */
    if (!second && memcmp(g_dst[g_back], key, sizeof key)) {
        memset(g_screen[g_back], 0, g_sw * g_sh * 4);
        memcpy(g_dst[g_back], key, sizeof key);
    }
    gcmTransferScale s;
    gcmTransferSurface to;
    memset(&s, 0, sizeof s);
    s.conversion = GCM_TRANSFER_CONVERSION_TRUNCATE;
    s.format = GCM_TRANSFER_SCALE_FORMAT_A8R8G8B8;
    s.operation = GCM_TRANSFER_OPERATION_SRCCOPY;
    s.origin = GCM_TRANSFER_ORIGIN_CORNER;
    s.interp = (u32)d[2] == sw && (u32)d[3] == sh ? GCM_TRANSFER_INTERPOLATOR_NEAREST : GCM_TRANSFER_INTERPOLATOR_LINEAR;
    s.clipX = (s16)(d[0] < 0 ? 0 : d[0]);
    s.clipY = (s16)(d[1] < 0 ? 0 : d[1]);
    s.clipW = (u16)(d[0] + d[2] > (s32)g_sw ? (s32)g_sw - s.clipX : d[0] + d[2] - s.clipX);
    s.clipH = (u16)(d[1] + d[3] > (s32)g_sh ? (s32)g_sh - s.clipY : d[1] + d[3] - s.clipY);
    s.outX = (s16)d[0];
    s.outY = (s16)d[1];
    s.outW = (u16)d[2];
    s.outH = (u16)d[3];
    s.ratioX = (s32)(((s64)sw << 20) / d[2]);
    s.ratioY = (s32)(((s64)sh << 20) / d[3]);
    s.inW = (u16)(sw & ~1u);
    s.inH = (u16)sh;
    s.offset = src_at;
    s.pitch = (u16)pitch;
    to.format = GCM_TRANSFER_SURFACE_FORMAT_A8R8G8B8;
    to.pitch = (u16)(g_sw * 4);
    to.offset = g_screen_at[g_back];
    if (how & SHOW_IDLE) rsxSetWaitForIdle(g_ctx);   /* the 3D engine is done with the picture before the transfer engine reads it */
    rsx_clock_begin(CLK_SCREEN);
    rsxSetTransferScaleMode(g_ctx, GCM_TRANSFER_LOCAL_TO_LOCAL, GCM_TRANSFER_SURFACE);
    rsxSetTransferScaleSurface(g_ctx, &s, &to);
    rsx_clock_end();
    second = how & SHOW_MORE;
    if (second) return;
    flip();
    g_shown = 1;
}

/* The module's present asks before it hands over a repeat of the picture already up (walk_window present_body). The screen
   keeps showing that picture by itself, so the wait for the last flip, the copy of the picture and the flip are all left out.
   The test aid still counts the picture, so a script's picture numbers do not move; when it wants the picture's pixels (shots,
   comparisons) the picture is handed over as before. */
u32 w2c_port_present_repeat_skip(P *p)
{
    (void)p;
    if (!g_ctx || !g_shown || aid_wants()) return 0;
    aid_present(NULL, 0, 0, 0);
    return 1;
}

u32 w2c_port_present(P *p, u32 src, u32 sw, u32 sh, u32 stride_u, u32 dx, u32 dy, u32 dw, u32 dh)
{
    (void)p;
    s32 stride = (s32)stride_u;
    if (!g_ctx || !sw || !sh || (s32)dw <= 0 || (s32)dh <= 0) return 0;
    if (sw > PIC_W - 2 || sh > PIC_H) {
        static int said;
        if (!said++) host_log("[ps3] screen: a picture of %ux%u is more than this host shows\n", (unsigned)sw, (unsigned)sh);
        return 0;
    }
    uint32_t aid = 0;
    if (aid_wants()) {
        u32 *copy = memalign(16, sw * sh * 4);
        for (u32 y = 0; copy && y < sh; ++y) {
            int64_t row = (int64_t)src + (int64_t)y * stride;
            if (row >= 0 && mem_ok((u32)row, 4ull * sw)) ps3_row_copy(copy + y * sw, (u32)row, sw);
            else memset(copy + y * sw, 0, sw * 4);
        }
        aid = aid_present(copy, (int)sw, (int)sh, (int)sw * 4);
        free(copy);
    } else {
        aid = aid_present(NULL, (int)sw, (int)sh, 0);
    }
    double waited = ps3_flip_wait();
    if (g_chip_dead) host_fatal("the screen stopped refreshing, so the program ends instead of hanging");
    ps3_room(512);
    u32 pitch = (sw * 4 + 63) & ~63u;
    for (u32 y = 0; y < sh; ++y) {
        int64_t row = (int64_t)src + (int64_t)y * stride;   /* stride < 0: bottom-up rows */
        u32 *dst = g_pic + y * (pitch / 4);
        if (row < 0 || !mem_ok((u32)row, 4ull * sw)) memset(dst, 0, 4u * sw);
        else ps3_row_copy(dst, (u32)row, sw);
    }
    ps3_show_surface(g_pic_at, pitch, sw, sh, (s32)dx, (s32)dy, (s32)dw, (s32)dh, 0);
    ps3_out_note(waited);
    return host_turbo() ? aid : aid + (u32)(waited * 1000.0);   /* on a made-up clock the real wait did not happen */
}

/* ------------------------------------------------------------------ the system's wishes */
static int g_close, g_menu, g_callback_on;

static void on_system(u64 status, u64 param, void *user)
{
    (void)param;
    (void)user;
    if (status == SYSUTIL_EXIT_GAME) g_close = 1;
    if (status == SYSUTIL_MENU_OPEN) g_menu = 1;
    if (status == SYSUTIL_MENU_CLOSE) g_menu = 0;
}

static void system_look(void)
{
    if (!g_callback_on) {
        g_callback_on = 1;
        sysUtilRegisterCallback(SYSUTIL_EVENT_SLOT0, on_system, NULL);
    }
    sysUtilCheckCallback();
}

u32 w2c_port_poll_event(P *p, u32 ev)
{
    (void)p;
    u32 msg = 0, wp = 0, lp = 0;
    if (!mem_ok(ev, 12)) return 0;
    system_look();
    if (g_close == 1) {
        g_close = 2;
        msg = WM_CLOSE;
    } else if (!aid_poll(&msg, &wp, &lp)) {
        return 0;
    }
    st32(ev, msg);
    st32(ev + 4, wp);
    st32(ev + 8, lp);
    return 1;
}

/* no keyboard: only the keys a test script presses */
u32 w2c_port_key_state(P *p, u32 vk)
{
    (void)p;
    return aid_key((int)vk) ? 0x8000 : 0;
}

int host_vk_by_name(const char *name)
{
    static const struct { const char *n; int vk; } t[] = {
        {"Return", 0x0D}, {"Escape", 0x1B}, {"Backspace", 0x08}, {"Tab", 0x09}, {"Space", 0x20}, {"Left", 0x25},
        {"Up", 0x26}, {"Right", 0x27}, {"Down", 0x28}, {"Left Shift", 0xA0}, {"Right Shift", 0xA1},
        {"Left Ctrl", 0xA2}, {"Right Ctrl", 0xA3}, {"Left Alt", 0xA4}, {"Right Alt", 0xA5}};
    int n = 0;
    for (size_t i = 0; i < sizeof t / sizeof t[0]; ++i)
        if (!strcasecmp(name, t[i].n)) return t[i].vk;
    if (strlen(name) == 1 && name[0] >= 'a' && name[0] <= 'z') return name[0] - 32;
    if (strlen(name) == 1 && ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= '0' && name[0] <= '9'))) return name[0];
    if ((name[0] == 'F' || name[0] == 'f') && sscanf(name + 1, "%d", &n) == 1 && n >= 1 && n <= 12) return 0x6F + n;
    return 0;
}

/* ------------------------------------------------------------------------ pads
 * Every controller that is connected plays: buttons from all of them, and each stick from the
 * one that is pushed farthest. */
static int g_pads_on;
static struct {
    int on;
    padData is;     /* ioPadGetData only tells what changed: this is how things stand */
} g_pad[MAX_PORT_NUM];

static void pad_rest(padData *d)
{
    memset(d, 0, sizeof *d);
    d->ANA_L_H = d->ANA_L_V = d->ANA_R_H = d->ANA_R_V = 128;
}

/* 0..255 with the rest at 128 -> -32768..32767 */
static int16_t axis(int v, int turned)
{
    int r = (v - 128) * 258;
    if (turned) r = -r;
    return (int16_t)(r < -32768 ? -32768 : r > 32767 ? 32767 : r);
}

static void stick(int16_t out[2], unsigned h, unsigned v)
{
    int x = axis((int)h, 0), y = axis((int)v, 1);   /* the pad's down is +, XInput's up */
    if ((int64_t)x * x + (int64_t)y * y <= (int64_t)out[0] * out[0] + (int64_t)out[1] * out[1]) return;
    out[0] = (int16_t)x;
    out[1] = (int16_t)y;
}

static uint32_t buttons(const padData *d)
{
    uint32_t b = 0;
    if (d->BTN_UP) b |= 0x0001;
    if (d->BTN_DOWN) b |= 0x0002;
    if (d->BTN_LEFT) b |= 0x0004;
    if (d->BTN_RIGHT) b |= 0x0008;
    if (d->BTN_START) b |= 0x0010;
    if (d->BTN_SELECT) b |= 0x0020;
    if (d->BTN_L3) b |= 0x0040;
    if (d->BTN_R3) b |= 0x0080;
    if (d->BTN_L1) b |= 0x0100;
    if (d->BTN_R1) b |= 0x0200;
    if (d->BTN_CROSS) b |= 0x1000;      /* A */
    if (d->BTN_CIRCLE) b |= 0x2000;     /* B */
    if (d->BTN_SQUARE) b |= 0x4000;     /* X */
    if (d->BTN_TRIANGLE) b |= 0x8000;   /* Y */
    return b;
}

/* all of them together (only < 0), or the only-th connected one, as things stand now; 0: there is none */
static int pads_look(int only, uint32_t *b, int *l2, int *r2, int16_t l[2], int16_t r[2])
{
    if (!g_pads_on) {
        g_pads_on = 1;
        ioPadInit(MAX_PORT_NUM);
    }
    padInfo2 info;
    memset(&info, 0, sizeof info);
    if (ioPadGetInfo2(&info)) return 0;
    int any = 0, nth = 0;
    for (u32 i = 0; i < MAX_PORT_NUM; ++i) {
        int on = info.port_status[i] & 1;
        if (on != g_pad[i].on) {
            pad_rest(&g_pad[i].is);
            g_pad[i].on = on;
            host_log("[ps3] controller %u: %s, type %u\n", (unsigned)i + 1, on ? "here" : "gone", (unsigned)info.device_type[i]);
        }
        if (!on) continue;
        padData d;
        memset(&d, 0, sizeof d);
        if (!ioPadGetData(i, &d) && d.len > 0) g_pad[i].is = d;
        if (g_menu || (info.info & 1)) pad_rest(&g_pad[i].is);   /* the system's own menu has the pads */
        if (only >= 0 && nth++ != only) continue;
        any = 1;
        const padData *s = &g_pad[i].is;
        *b |= buttons(s);
        *l2 |= s->BTN_L2;
        *r2 |= s->BTN_R2;
        stick(l, s->ANA_L_H, s->ANA_L_V);
        stick(r, s->ANA_R_H, s->ANA_R_V);
    }
    return any;
}

u32 w2c_port_pad_read(P *p, u32 index, u32 out)
{
    (void)p;
    if (!mem_ok(out, 20)) return 0;
    mem_zero(out, 20);
    const int only = index >= 16 ? (int)index - 16 : -1;       /* port_host.h, PORT_PAD_ALONE */
    if (index != 0 && only < 0) return 0;
    uint32_t b = 0;
    int l2 = 0, r2 = 0;
    int16_t l[2] = {0, 0}, r[2] = {0, 0};
    if (only < 2 && aid_pad(only > 0 ? only : 0, &b, &l[0], &l[1])) {
        st32(out + 0, 1);
        st32(out + 4, b);
        st16(out + 12, (uint16_t)l[0]);
        st16(out + 14, (uint16_t)l[1]);
        return 1;
    }
    if (!pads_look(only, &b, &l2, &r2, l, r)) return 0;
    st32(out + 0, 1);
    st32(out + 4, b);
    st8(out + 8, l2 ? 255 : 0);
    st8(out + 9, r2 ? 255 : 0);
    st16(out + 12, (uint16_t)l[0]);
    st16(out + 14, (uint16_t)l[1]);
    st16(out + 16, (uint16_t)r[0]);
    st16(out + 18, (uint16_t)r[1]);
    return 1;
}

/* A page outside the game (first.c), as large as it fits in the window. It lies still in the chip's memory until there is
   another one. A left stick pushed up or down counts as that button. */
u32 ps3_page_turn(const u32 *px, u32 w, u32 h)
{
    static const u32 *last;      /* for the test pictures */
    if (px) last = px;
    const double waited = ps3_flip_wait();
    if (g_chip_dead) host_fatal("the screen stopped refreshing, so the program ends instead of hanging");
    const u32 pitch = (w * 4 + 63) & ~63u;
    for (u32 y = 0; px && y < h; ++y) memcpy(g_pic + y * (pitch / 4), px + y * w, w * 4);
    s32 dw = g_win_w, dh = (s32)(g_win_w * h / w);
    if (dh > g_win_h) dh = g_win_h, dw = (s32)(g_win_h * w / h);
    aid_present(aid_wants() ? last : NULL, (int)w, (int)h, (int)w * 4);
    ps3_show_surface(g_pic_at, pitch, w, h, (g_win_w - dw) / 2, (g_win_h - dh) / 2, dw, dh, 0);
    ps3_out_note(waited);
    system_look();
    uint32_t b = 0;
    int l2 = 0, r2 = 0;
    int16_t l[2] = {0, 0}, r[2] = {0, 0};
    if (!aid_pad(0, &b, &l[0], &l[1])) pads_look(-1, &b, &l2, &r2, l, r);
    return b | (l[1] > 16000 ? 0x0001 : l[1] < -16000 ? 0x0002 : 0);
}

int ps3_closing(void) { return g_close != 0 || aid_over(); }

/* ------------------------------------------------------------------------ sound
 * The module writes 16-bit stereo into a ring. A thread of its own wakes for every block of
 * 256 samples the console plays (5.3 ms), keeps LEAD blocks ready ahead of it and makes them
 * from the ring. The console plays 48000 Hz, which is what the module mixes at (setting
 * AudioQuality "hq"); with "ds" it mixes at the DS's 32768 Hz, and every sample out is made
 * of TAPS samples in (a windowed sinc, cut off just below the DS's highest sound). */
#define RING 65536u           /* samples of both sides, about 2 s; a power of two */
#define TAPS 16
#define PHASES 375            /* 32768 / 48000 = 256 / 375 */
#define STEP 256
#define LEAD 3

static int g_snd;             /* 1 = the console's sound, 2 = silent, at the module's clock (turbo) */
static u32 g_snd_port;
static audioPortConfig g_snd_cfg;
static sys_event_queue_t g_snd_q;
static sys_ipc_key_t g_snd_key;
static sys_ppu_thread_t g_snd_th;
static volatile int g_snd_stop;
static s16 g_ring[RING][2];
static volatile u64 g_put, g_got;       /* samples in and out of the ring since it was opened */
static u32 g_rate = 32768;
static float g_fir[PHASES][TAPS];
static volatile u32 g_dry;              /* blocks that found the ring empty */
static struct { u32 picture, blocks; } g_gap[64];   /* and when: runs of them, by the picture on the screen (written by the sound thread) */
static volatile u32 g_ngap;
static u64 g_silent_at;

static void fir_make(void)
{
    for (int p = 0; p < PHASES; ++p) {
        double sum = 0, c[TAPS];
        for (int k = 0; k < TAPS; ++k) {
            double x = (double)k - (TAPS / 2 - 1) - (double)p / PHASES;
            double w = 0.5 + 0.5 * cos(M_PI * x / (TAPS / 2));
            double cut = 0.95;
            c[k] = fabs(x) < 1e-9 ? cut : fabs(x) >= TAPS / 2 ? 0 : sin(M_PI * x * cut) / (M_PI * x) * w;
            sum += c[k];
        }
        for (int k = 0; k < TAPS; ++k) g_fir[p][k] = (float)(c[k] / sum / 32768.0);
    }
}

static void block_fill(float *out)
{
    static u32 phase;
    u64 at = g_got;
    u64 have = g_put - at;
    int as_is = g_rate == 48000;
    if (have < (as_is ? AUDIO_BLOCK_SAMPLES : (u64)AUDIO_BLOCK_SAMPLES * STEP / PHASES + TAPS + 2)) {
        memset(out, 0, AUDIO_BLOCK_SAMPLES * 2 * sizeof *out);
        if (g_put) {
            static u64 last;
            const u64 now = __builtin_ppc_get_timebase();
            if (!g_dry || now - last > 79800000 / 20) {   /* 50 ms with sound: a new gap */
                if (g_ngap < 64) g_gap[g_ngap].picture = g_flips;
                ++g_ngap;
            }
            if (g_ngap <= 64) ++g_gap[g_ngap - 1].blocks;
            last = now;
            ++g_dry;
        }
        return;
    }
    __sync_synchronize();
    if (as_is) {
        for (int i = 0; i < AUDIO_BLOCK_SAMPLES; ++i, ++at) {
            const s16 *s = g_ring[at & (RING - 1)];
            *out++ = s[0] * (1.0f / 32768);
            *out++ = s[1] * (1.0f / 32768);
        }
        __sync_synchronize();
        g_got = at;
        return;
    }
    for (int i = 0; i < AUDIO_BLOCK_SAMPLES; ++i) {
        const float *f = g_fir[phase];
        float l = 0, r = 0;
        for (u32 k = 0; k < TAPS; ++k) {
            const s16 *s = g_ring[(at + k) & (RING - 1)];
            l += f[k] * s[0];
            r += f[k] * s[1];
        }
        *out++ = l;
        *out++ = r;
        phase += STEP;
        if (phase >= PHASES) {
            phase -= PHASES;
            ++at;
        }
    }
    __sync_synchronize();
    g_got = at;
}

static void sound_main(void *arg)
{
    (void)arg;
    u64 blocks = g_snd_cfg.numBlocks, next = 0;
    int first = 1;
    while (!g_snd_stop) {
        sys_event_t e;
        sysEventQueueReceive(g_snd_q, &e, 20000);
        u64 playing = *(volatile u64 *)(uintptr_t)g_snd_cfg.readIndex;
        if (first || (next + blocks - playing) % blocks > LEAD + 1) next = (playing + 1) % blocks;
        first = 0;
        const u64 t0 = __builtin_ppc_get_timebase();
        while ((next + blocks - playing) % blocks <= LEAD && (next + blocks - playing) % blocks != 0) {
            block_fill((float *)(uintptr_t)g_snd_cfg.audioDataStart + next * 2 * AUDIO_BLOCK_SAMPLES);
            next = (next + 1) % blocks;
        }
        meter_work(METER_SOUND, t0, __builtin_ppc_get_timebase());
    }
    sysThreadExit(0);
}

static int sound_up(void)
{
    audioPortParam prm;
    if (audioInit()) return 0;
    memset(&prm, 0, sizeof prm);
    prm.numChannels = AUDIO_PORT_2CH;
    prm.numBlocks = AUDIO_BLOCK_8;
    prm.level = 1.0f;
    if (audioPortOpen(&prm, &g_snd_port) || audioGetPortConfig(g_snd_port, &g_snd_cfg)) return 0;
    if (audioCreateNotifyEventQueue(&g_snd_q, &g_snd_key) || audioSetNotifyEventQueue(g_snd_key)) return 0;
    sysEventQueueDrain(g_snd_q);
    memset((void *)(uintptr_t)g_snd_cfg.audioDataStart, 0, g_snd_cfg.numBlocks * 2 * AUDIO_BLOCK_SAMPLES * sizeof(float));
    if (audioPortStart(g_snd_port)) return 0;
    g_snd_stop = 0;
    return sysThreadCreate(&g_snd_th, sound_main, NULL, 200, 0x8000, THREAD_JOINABLE, "sound") == 0;
}

u32 w2c_port_audio_open(P *p, u32 rate, u32 channels)
{
    (void)p;
    if (g_snd) return 1;
    if (channels != 2 || (rate != 48000 && rate != 32768)) {
        host_log("[ps3] sound: %u Hz with %u channels is not what this host plays\n", (unsigned)rate, (unsigned)channels);
        return 0;
    }
    g_rate = rate;
    g_put = g_got = 0;
    if (host_turbo()) {
        g_snd = 2;
        g_silent_at = host_now_ns();
        return 1;
    }
    fir_make();
    if (!sound_up()) {
        host_log("[ps3] sound: the console's sound does not start\n");
        return 0;
    }
    g_snd = 1;
    return 1;
}

/* a device nobody hears, which takes as much as a real one would by the module's clock */
static void silent_run(void)
{
    uint64_t now = host_now_ns();
    uint64_t due = (now - g_silent_at) / 1000 * g_rate / 1000000;
    if (!due) return;
    g_silent_at += due * 1000000 / g_rate * 1000;
    g_got += due > g_put - g_got ? g_put - g_got : due;
}

void w2c_port_audio_write(P *p, u32 pcm, u32 bytes)
{
    (void)p;
    u32 n = bytes / 4;
    if (!g_snd || !n || !mem_ok(pcm, n * 4ull)) return;
    if (g_snd == 2) {
        silent_run();
        g_put += n;
        return;
    }
    u64 at = g_put;
    if (at + n - g_got > RING - 64) return;   /* two seconds ahead of the sound: the module does not do that */
    for (u32 i = 0; i < n; ++i) {
        s16 *s = g_ring[(at + i) & (RING - 1)];
        s[0] = (s16)ld16(pcm + 4 * i);
        s[1] = (s16)ld16(pcm + 4 * i + 2);
    }
    __sync_synchronize();
    g_put = at + n;
}

u64 w2c_port_audio_played(P *p)
{
    (void)p;
    if (g_snd == 2) silent_run();
    return (g_snd ? g_got : g_put) * 4;
}

void w2c_port_audio_close(P *p)
{
    (void)p;
    if (g_snd == 1) {
        u64 ret;
        g_snd_stop = 1;
        sysThreadJoin(g_snd_th, &ret);
        audioPortStop(g_snd_port);
        audioRemoveNotifyEventQueue(g_snd_key);
        audioPortClose(g_snd_port);
        sysEventQueueDestroy(g_snd_q, 0);
        audioQuit();
        if (g_dry) host_log("[ps3] sound: %u blocks of 5 ms had nothing to play, in %u gaps\n", (unsigned)g_dry, (unsigned)g_ngap);
        for (u32 i = 0; i < g_ngap && i < 64; ++i)
            host_log("[ps3] sound gap at picture %u: %u ms\n", (unsigned)g_gap[i].picture, (unsigned)g_gap[i].blocks * 5);
    }
    g_snd = 0;
}

/* ----------------------------------------------------------------- odds and ends */
void w2c_port_log(P *p, u32 line)
{
    (void)p;
    char buf[2048];
    mem_cstr(line, buf, sizeof buf - 1);
    size_t n = strlen(buf);
    if (!n || buf[n - 1] != '\n') {
        buf[n] = '\n';
        buf[n + 1] = 0;
    }
    host_console(2, buf, strlen(buf));
}

void w2c_port_fatal(P *p, u32 why)
{
    (void)p;
    char buf[600];
    mem_cstr(why, buf, sizeof buf);
    host_fatal("The game stopped: %s", buf);
}

static volatile int g_answer;

static void on_answer(msgButton button, void *user)
{
    (void)button;
    (void)user;
    g_answer = 1;
}

static void dialog(const char *text, double seconds)
{
    /* without a screen there is nothing to show it on; the system's own wish to end comes first */
    if (!g_ctx || g_chip_dead || g_close) return;
    g_answer = 0;
    if (msgDialogOpen2(MSG_DIALOG_NORMAL | MSG_DIALOG_BTN_TYPE_OK | MSG_DIALOG_DISABLE_CANCEL_ON, text, on_answer, NULL, NULL)) {
        host_log("[ps3] the system's dialog did not open\n");
        return;
    }
    double end = seconds > 0 ? now_ms() + seconds * 1000.0 : 0;
    while (!g_answer && g_close != 1 && !g_chip_dead) {   /* it is drawn at the swaps */
        if (end && now_ms() > end) {
            msgDialogAbort();
            break;
        }
        system_look();
        ps3_flip_wait();
        if (g_chip_dead) break;
        flip();
    }
}

void ps3_dialog(const char *text)
{
    /* a test run has nobody to close it */
    if (host_turbo() || getenv("SM64_HOST_FRAMES")) return;
    dialog(text, 0);
}

/* the speed test's page: somebody is there to read it, though the run has a script */
void ps3_page(const char *text, double seconds)
{
    if (host_turbo()) return;
    dialog(text, seconds);
}

u32 ps3_sound_dry(void) { return g_dry; }

void ps3_shutdown(void)
{
    static int once;
    if (once++) return;
    w2c_port_audio_close(NULL);
    if (g_pads_on) ioPadEnd();
    if (g_ctx && !g_chip_dead) {   /* a chip that stopped answering is left alone: waiting for it is how this would never end */
        ps3_flip_wait();
        if (!g_chip_dead && g_screens > 2 && g_flips) {
            /* the last picture's own swap: waited for like one more picture, which knows when to give up */
            ps3_room(64);
            gcmSetWaitFlip(g_ctx);
            rsxSetWriteBackendLabel(g_ctx, LABEL_ROW, (u32)++g_flips);
            meter_flush(g_ctx);
            ps3_flip_wait();
        }
        if (!g_chip_dead) {
            gcmSetWaitFlip(g_ctx);
            rsxFinish(g_ctx, 1);
        }
    }
    if (g_ctx) {
        gcmSetVBlankHandlerEx(NULL);
        gcmSetFlipHandlerEx(NULL);
        if (g_out.n > 60) out_say(now_ms());
        if (getenv("SM64_HOST_SWAPS"))
            for (u32 i = 0; i < g_odds; ++i)
                host_log("[ps3] picture %u stayed up for %u refreshes\n", (unsigned)g_odd[i].picture, (unsigned)g_odd[i].refreshes);
    }
    if (g_callback_on) sysUtilUnregisterCallback(SYSUTIL_EVENT_SLOT0);
}

/* Two players (host_linux/coop.c) need a second copy of the game's memory, which does not fit here. */
u32 w2c_port_coop(struct w2c_port *p, u32 op, u32 at, u32 n)
{
    (void)p; (void)op; (void)at; (void)n;
    return 0;
}
