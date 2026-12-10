/* port/wasm/host_linux/testaid.c -- pictures out and input in, for unattended runs.
 *
 * All off unless the environment asks:
 *
 *   SM64_HOST_SHOTS=DIR[:EVERY]   every EVERY-th picture shown (default 60) goes to
 *                                 DIR/shot_NNNNNN.png. They hold game graphics: keep
 *                                 DIR out of the repository.
 *   SM64_HOST_BURST=A-B           with SHOTS: every picture from A to B (at most 240) as
 *                                 well, with its time. They are kept in memory until B, so
 *                                 saving them does not disturb the run's timing.
 *   SM64_HOST_DISPLAY=HZ,PHASE,Q  pretend to be a display for the run's timing (needs real
 *                                 time, no TURBO): HZ refreshes a second, the first PHASE ms
 *                                 in. Q = 0: each refresh shows the newest picture (no
 *                                 vsync). Q > 0: pictures wait their turn, at most Q of
 *                                 them, and a picture handed over while Q wait blocks until
 *                                 the next refresh (vsync). Reports what a player would see.
 *   SM64_HOST_HIDDEN=1            with a real video driver: the window is made but never shown.
 *   SM64_HOST_FRAMES=N            close the window after N pictures (the module's own
 *                                 way out, so its end-of-run report still prints).
 *   SM64_HOST_TURBO=1             never sleep: a wait moves the clock on instead (wasi.c).
 *   SM64_HOST_SCRIPT="..."        input, by picture number; entries separated by spaces:
 *         300:Return              tap a key (SDL scancode name; _ for a space) for 6 pictures
 *         300-420:Up              hold it from picture 300 to 420
 *         300:@240,600            touch (left button) at that client position for 6 pictures
 *         300-420:@240,600        hold the touch
 *         300-420:stick=0.5,1     left analog stick (+y is up); this plugs in a virtual pad
 *         300:pad=A               pad button: A B X Y START BACK LB RB UP DOWN LEFT RIGHT
 *
 * Headless: SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy. */
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "host.h"
#include "testaid.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#define STBI_WRITE_NO_STDIO_WARNINGS
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_image_write.h"
#pragma GCC diagnostic pop

#define TAP 6

enum Kind { K_KEY, K_TOUCH, K_STICK, K_PAD };
typedef struct {
    uint32_t from, to;
    enum Kind kind;
    int vk, x, y;
    uint32_t button;
    int on;
} Entry;

static Entry *g_e;
static int g_n;
static uint32_t g_shown;
static char g_dir[512];
static uint32_t g_every;
static uint32_t g_burst_a, g_burst_b;   /* SM64_HOST_BURST */
/* SM64_HOST_DISPLAY */
static struct {
    double period, next;      /* ms; next = the coming refresh, 0 = no pretend display */
    double phase;
    int q, depth;
    uint32_t refreshes, fresh, repeats, lost, run, longest;
    double waited;
} g_disp;
static uint32_t g_limit;
static int g_has_pad;

typedef struct { uint32_t msg, wp, lp; } Ev;
static Ev g_q[256];
static unsigned g_qr, g_qw;

static void push(uint32_t msg, uint32_t wp, uint32_t lp)
{
    if (g_qw - g_qr < 256) g_q[g_qw++ % 256] = (Ev){msg, wp, lp};
}

static uint32_t pad_bit(const char *s)
{
    static const struct { const char *n; uint32_t b; } t[] = {
        {"UP", 1}, {"DOWN", 2}, {"LEFT", 4}, {"RIGHT", 8}, {"START", 0x10}, {"BACK", 0x20},
        {"LB", 0x100}, {"RB", 0x200}, {"A", 0x1000}, {"B", 0x2000}, {"X", 0x4000}, {"Y", 0x8000}};
    for (size_t i = 0; i < sizeof t / sizeof t[0]; ++i)
        if (!strcasecmp(s, t[i].n)) return t[i].b;
    return 0;
}

static void parse(const char *script)
{
    char *s = strdup(script), *save = NULL;
    for (char *t = strtok_r(s, " \t\n;", &save); t; t = strtok_r(NULL, " \t\n;", &save)) {
        Entry e;
        memset(&e, 0, sizeof e);
        char *what = strchr(t, ':');
        unsigned a, b;
        if (!what) host_fatal("SM64_HOST_SCRIPT: no ':' in \"%s\"", t);
        *what++ = 0;
        if (sscanf(t, "%u-%u", &a, &b) != 2) {
            if (sscanf(t, "%u", &a) != 1) host_fatal("SM64_HOST_SCRIPT: bad picture number \"%s\"", t);
            b = a + TAP;
        }
        e.from = a;
        e.to = b;
        double fx, fy;
        if (what[0] == '@') {
            e.kind = K_TOUCH;
            if (sscanf(what + 1, "%d,%d", &e.x, &e.y) != 2) host_fatal("SM64_HOST_SCRIPT: bad position \"%s\"", what);
        } else if (sscanf(what, "stick=%lf,%lf", &fx, &fy) == 2) {
            e.kind = K_STICK;
            e.x = (int)(fx * 32767);
            e.y = (int)(fy * 32767);
            g_has_pad = 1;
        } else if (!strncmp(what, "pad=", 4)) {
            e.kind = K_PAD;
            e.button = pad_bit(what + 4);
            if (!e.button) host_fatal("SM64_HOST_SCRIPT: unknown pad button \"%s\"", what + 4);
            g_has_pad = 1;
        } else {
            e.kind = K_KEY;
            for (char *c = what; *c; ++c)
                if (*c == '_') *c = ' ';
            e.vk = port_sdl_vk(SDL_GetScancodeFromName(what));
            if (!e.vk) host_fatal("SM64_HOST_SCRIPT: unknown key \"%s\"", what);
        }
        g_e = realloc(g_e, (size_t)(g_n + 1) * sizeof *g_e);
        g_e[g_n++] = e;
    }
    free(s);
}

void aid_init(void)
{
    const char *v = getenv("SM64_HOST_SCRIPT");
    if (v && *v) parse(v);
    v = getenv("SM64_HOST_FRAMES");
    if (v) g_limit = (uint32_t)strtoul(v, NULL, 10);
    v = getenv("SM64_HOST_SHOTS");
    if (v && *v) {
        snprintf(g_dir, sizeof g_dir, "%s", v);
        char *c = strrchr(g_dir, ':');
        g_every = 60;
        if (c) {
            *c = 0;
            g_every = (uint32_t)strtoul(c + 1, NULL, 10);
        }
        if (!g_every) g_every = 1;
    }
    v = getenv("SM64_HOST_DISPLAY");
    if (v) {
        double hz = 0;
        if (sscanf(v, "%lf,%lf,%d", &hz, &g_disp.phase, &g_disp.depth) == 3 && hz > 0) g_disp.period = 1000.0 / hz;
    }
    v = getenv("SM64_HOST_BURST");
    if (v && sscanf(v, "%u-%u", &g_burst_a, &g_burst_b) != 2) g_burst_a = g_burst_b = 0;
}

uint32_t aid_shown(void) { return g_shown; }

/* SM64_HOST_BURST */
#define BURST_MAX 240
static struct {
    uint8_t *px;
    int w, h;
    uint32_t n;
    double ms;
} g_burst[BURST_MAX];
static uint32_t g_burst_n;

static void shot_as(uint32_t n, const uint8_t *bgrx, int w, int h, int pitch)
{
    uint8_t *rgb = malloc((size_t)w * (size_t)h * 3);
    if (!rgb) return;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const uint8_t *s = bgrx + (size_t)y * (size_t)pitch + (size_t)x * 4;
            uint8_t *d = rgb + ((size_t)y * (size_t)w + (size_t)x) * 3;
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
        }
    char path[600];
    snprintf(path, sizeof path, "%s/shot_%06u.png", g_dir, n);
    if (!stbi_write_png(path, w, h, 3, rgb, w * 3)) fprintf(stderr, "[host] cannot write %s\n", path);
    free(rgb);
}

static void burst(const uint8_t *bgrx, int w, int h, int pitch)
{
    if (g_burst_n < BURST_MAX) {
        uint8_t *px = malloc((size_t)w * (size_t)h * 4);
        if (px) {
            for (int y = 0; y < h; ++y) memcpy(px + (size_t)y * (size_t)w * 4, bgrx + (size_t)y * (size_t)pitch, (size_t)w * 4);
            g_burst[g_burst_n].px = px;
            g_burst[g_burst_n].w = w;
            g_burst[g_burst_n].h = h;
            g_burst[g_burst_n].n = g_shown;
            g_burst[g_burst_n].ms = (double)SDL_GetPerformanceCounter() * 1000.0 / (double)SDL_GetPerformanceFrequency();
            ++g_burst_n;
        }
    }
    if (g_shown != g_burst_b) return;
    for (uint32_t i = 0; i < g_burst_n; ++i) {
        fprintf(stderr, "[host] burst: picture %u at %.2f ms\n", g_burst[i].n, g_burst[i].ms - g_burst[0].ms);
        shot_as(g_burst[i].n, g_burst[i].px, g_burst[i].w, g_burst[i].h, g_burst[i].w * 4);
        free(g_burst[i].px);
    }
    g_burst_n = 0;
}

static double now_ms(void)
{
    return (double)SDL_GetPerformanceCounter() * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

static void disp_report(void)
{
    if (!g_disp.refreshes) return;
    fprintf(stderr, "[host] display: %u refreshes, %u showed a new picture, %u repeated one (longest repeat %u), %u pictures never shown, %.1f ms waited\n",
            g_disp.refreshes, g_disp.fresh, g_disp.repeats, g_disp.longest, g_disp.lost, g_disp.waited);
}

static void disp_run_to(double t)
{
    while (g_disp.next <= t) {
        g_disp.next += g_disp.period;
        ++g_disp.refreshes;
        if (g_disp.q > 0) {
            if (g_disp.depth) --g_disp.q;
            else g_disp.q = 0;
            ++g_disp.fresh;
            g_disp.run = 0;
        } else {
            ++g_disp.repeats;
            if (++g_disp.run > g_disp.longest) g_disp.longest = g_disp.run;
        }
        if (g_disp.refreshes % 600 == 0) {
            disp_report();
            g_disp.refreshes = g_disp.fresh = g_disp.repeats = g_disp.lost = g_disp.longest = 0;
            g_disp.waited = 0;
        }
    }
}

static double disp_present(void)   /* milliseconds waited */
{
    if (g_disp.period <= 0) return 0;
    double t0 = now_ms(), t = t0;
    if (!g_disp.next) g_disp.next = t + g_disp.phase;
    disp_run_to(t);
    while (g_disp.depth && g_disp.q >= g_disp.depth) {
        if (g_disp.next - t > 1.5) SDL_Delay((Uint32)(g_disp.next - t - 1.0));
        t = now_ms();
        disp_run_to(t);
    }
    if (!g_disp.depth && g_disp.q) ++g_disp.lost;
    else ++g_disp.q;
    g_disp.waited += t - t0;
    return t - t0;
}

/* One picture went out (rows top-down, B,G,R,X). */
uint32_t aid_present(const uint8_t *bgrx, int w, int h, int pitch)
{
    if (g_dir[0] && g_burst_b && g_shown >= g_burst_a && g_shown <= g_burst_b) burst(bgrx, w, h, pitch);
    else if (g_dir[0] && g_shown % g_every == 0) shot_as(g_shown, bgrx, w, h, pitch);
    double waited = disp_present();
    ++g_shown;
    for (int i = 0; i < g_n; ++i) {
        Entry *e = &g_e[i];
        int on = g_shown >= e->from && g_shown < e->to;
        if (on == e->on) continue;
        e->on = on;
        uint32_t at = (uint32_t)(uint16_t)e->x | ((uint32_t)(uint16_t)e->y << 16);
        if (e->kind == K_KEY) push(on ? 0x0100 : 0x0101, (uint32_t)port_sdl_vk_msg(e->vk), on ? 1u : 0xC0000001u);
        if (e->kind == K_TOUCH) {
            if (on) push(0x0200, 0, at);                     /* WM_MOUSEMOVE first */
            push(on ? 0x0201 : 0x0202, on ? 1 : 0, at);      /* WM_LBUTTONDOWN / UP */
        }
        fprintf(stderr, "[host] script: picture %u, entry %d %s\n", g_shown, i, on ? "down" : "up");
    }
    if (g_limit && g_shown == g_limit) push(0x0010, 0, 0);   /* WM_CLOSE */
    return (uint32_t)(waited * 1000.0);
}

int aid_poll(uint32_t *msg, uint32_t *wp, uint32_t *lp)
{
    if (g_qr == g_qw) return 0;
    Ev e = g_q[g_qr++ % 256];
    *msg = e.msg;
    *wp = e.wp;
    *lp = e.lp;
    return 1;
}

int aid_key(int vk)
{
    for (int i = 0; i < g_n; ++i) {
        if (!g_e[i].on) continue;
        if (g_e[i].kind == K_KEY && (g_e[i].vk == vk || port_sdl_vk_msg(g_e[i].vk) == vk)) return 1;
        if (g_e[i].kind == K_TOUCH && vk == 1) return 1;
    }
    return 0;
}

int aid_pad(uint32_t *buttons, int16_t *lx, int16_t *ly)
{
    if (!g_has_pad) return 0;
    *buttons = 0;
    *lx = *ly = 0;
    for (int i = 0; i < g_n; ++i) {
        if (!g_e[i].on) continue;
        if (g_e[i].kind == K_PAD) *buttons |= g_e[i].button;
        if (g_e[i].kind == K_STICK) {
            *lx = (int16_t)g_e[i].x;
            *ly = (int16_t)g_e[i].y;
        }
    }
    return 1;
}
