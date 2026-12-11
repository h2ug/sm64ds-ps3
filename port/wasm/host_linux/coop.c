/* port/wasm/host_linux/coop.c -- two players on one screen.
 *
 * The game holds one level and one player's progress through it, so a second player needs a
 * second game. When player 2 joins, the process is forked: the copy has the same save file,
 * the same character and everything loaded, shares the memory until one of them changes it,
 * and the module then sends its player to the castle grounds (port/tests/walk_window.cpp,
 * coop_frame). Player 1's process keeps the window, the sound and the controllers. Player 2's
 * never touches SDL: pictures, sound, input and the shared progress go through one piece of
 * shared memory. If player 2's game stops for any reason, player 1's goes on.
 *
 * Joining and leaving: Start on two controllers, or Enter and Start on one, within
 * HOLD_MS of each other. While that is possible a Start is held back that long, so that the
 * pair does not open the pause menu. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "coop.h"
#include "host.h"

#define PIC_W 1368
#define PIC_H 1536
#define RING (1u << 17)
#define EVENTS 64
#define SAVE_MAX 1024
#define HOLD_MS 120
#define TAP_MS 70
#define BTN_START 0x0010u

enum { LEVEL_MAX = 16 << 10, BODY_MAX = 3 << 20, TEXES = 512, TEXELS = 48 << 20 };   /* only what is used takes memory */

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t turn;          /* a picture came or was taken */
    volatile int quit;            /* player 1 wants player 2 gone */
    /* picture */
    int full, w, h, dst[4];
    uint32_t px[PIC_W * PIC_H];
    /* window and input */
    int half_w, half_h;
    CoopPad pad;
    uint8_t keys[256];
    struct { uint32_t msg, wp, lp; } ev[EVENTS];
    uint32_t ev_r, ev_w;
    /* sound: bytes, 16-bit samples */
    uint32_t au_r, au_w;
    uint8_t au[RING];
    /* progress */
    uint32_t save_n;
    uint8_t save[SAVE_MAX];
    /* one level for both (coop_level.inl): what each game has last put there */
    struct { uint32_t n; uint8_t b[LEVEL_MAX]; } level[2];
    struct { uint32_t n; uint8_t b[BODY_MAX]; } body[2];
    /* the pictures on the players' bodies, by their content */
    uint32_t ntex, tex_end;
    struct { uint32_t hash[2], at, n; } tex[TEXES];
    uint8_t texels[TEXELS];
} Shared;

int g_coop;
static Shared *g_s;
static pid_t g_child;
static uint64_t g_au_base;        /* player 2: what had been handed over before the fork */
static uint8_t g_shadow[SAVE_MAX];
static char g_ended[64];

static double ms(void) { return (double)host_now_ns() / 1e6; }

/* ------------------------------------------------------------------ devices */
enum { KB, PAD0, PAD1, NDEV };
static const char *const DEV[NDEV] = {"the keyboard", "controller 1", "controller 2"};
enum { UP, HELD, PASSED, TAP, EATEN };
static struct {
    int down, state;
    double at;
    double used;                  /* when its player last did anything with it but Start */
} g_dev[NDEV];
static CoopPad g_pad[2];
static uint8_t g_keys[256];
static int g_playing;             /* the module is in a level, where a second player can join */
static int g_combo, g_combo_a, g_combo_b;
static int g_owner[NDEV] = {1, 1, 1};

#define VK_RETURN 0x0D

static int start_reported(int d) { return g_dev[d].state == PASSED || g_dev[d].state == TAP; }

static void starts(void)
{
    const double t = ms();
    for (int d = 0; d < NDEV; ++d) {
        const int down = d == KB ? g_keys[VK_RETURN] : (g_pad[d - PAD0].connected && (g_pad[d - PAD0].buttons & BTN_START));
        const int edge = down && !g_dev[d].down;
        g_dev[d].down = down;
        switch (g_dev[d].state) {
        case TAP:
            if (t - g_dev[d].at >= TAP_MS) g_dev[d].state = UP;
            /* fall through */
        case UP:
            if (edge) {
                g_dev[d].state = g_playing || g_coop ? HELD : PASSED;
                g_dev[d].at = t;
            }
            break;
        case HELD:
            if (!down) {
                g_dev[d].state = TAP;     /* shorter than we held it back: it still counts */
                g_dev[d].at = t;
            } else if (t - g_dev[d].at >= HOLD_MS) g_dev[d].state = PASSED;
            break;
        case PASSED:
        case EATEN:
            if (!down) g_dev[d].state = UP;
            break;
        }
    }
    for (int a = 0; a < NDEV; ++a)
        for (int b = a + 1; b < NDEV; ++b)
            if (g_dev[a].state == HELD && g_dev[b].state == HELD) {
                g_dev[a].state = g_dev[b].state = EATEN;
                g_combo = 1;
                g_combo_a = a;
                g_combo_b = b;
            }
}

static void pad_filtered(int d, CoopPad *out)
{
    *out = g_pad[d - PAD0];
    out->buttons &= ~BTN_START;
    if (start_reported(d)) {
        out->connected = 1;
        out->buttons |= BTN_START;
    }
}

static void share_input(void)
{
    if (g_coop != 1) return;
    pthread_mutex_lock(&g_s->lock);
    memset(&g_s->pad, 0, sizeof g_s->pad);
    for (int d = PAD0; d < NDEV; ++d)
        if (g_owner[d] == 2) pad_filtered(d, &g_s->pad);
    if (g_owner[KB] == 2) {
        memcpy(g_s->keys, g_keys, sizeof g_keys);
        g_s->keys[VK_RETURN] = (uint8_t)start_reported(KB);
    } else memset(g_s->keys, 0, sizeof g_s->keys);
    pthread_mutex_unlock(&g_s->lock);
}

void coop_devices(const CoopPad pad[2], const uint8_t keys[256])
{
    const double t = ms();
    for (int i = 0; i < 2; ++i) {
        g_pad[i] = pad[i];
        if (!pad[i].connected) continue;
        if ((pad[i].buttons & ~BTN_START) || abs(pad[i].lx) > 12000 || abs(pad[i].ly) > 12000 || abs(pad[i].rx) > 12000 ||
            abs(pad[i].ry) > 12000 || pad[i].lt > 60 || pad[i].rt > 60)
            g_dev[PAD0 + i].used = t;
    }
    memcpy(g_keys, keys, sizeof g_keys);
    for (int k = 8; k < 256; ++k)
        if (k != VK_RETURN && keys[k]) g_dev[KB].used = t;
    starts();
    share_input();
}

void coop_pad(CoopPad *out)
{
    memset(out, 0, sizeof *out);
    if (g_coop == 2) {
        pthread_mutex_lock(&g_s->lock);
        *out = g_s->pad;
        pthread_mutex_unlock(&g_s->lock);
        return;
    }
    if (g_coop == 1) {
        for (int d = PAD0; d < NDEV; ++d)
            if (g_owner[d] == 1) pad_filtered(d, out);
        return;
    }
    /* one player: the controller that was used last */
    int d = PAD0;
    if (g_pad[1].connected && (!g_pad[0].connected || g_dev[PAD1].used > g_dev[PAD0].used || start_reported(PAD1))) d = PAD1;
    pad_filtered(d, out);
}

int coop_key(int vk)
{
    if (vk < 0 || vk > 255) return 0;
    if (g_coop == 2) return g_s->keys[vk];
    if (g_coop == 1 && g_owner[KB] != 1) return 0;
    if (vk == VK_RETURN) return start_reported(KB);
    return g_keys[vk];
}

/* ------------------------------------------------------------------ join and leave */
static int join(void)
{
    if (g_s) munmap(g_s, sizeof *g_s);
    g_s = mmap(NULL, sizeof *g_s, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (g_s == MAP_FAILED) {
        g_s = NULL;
        return 0;
    }
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(&g_s->lock, &ma);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&g_s->turn, &ca);
    g_s->half_w = 640;
    g_s->half_h = 720;

    /* Whoever was playing stays player 1, with the device they were using. With two
       controllers the keyboard stays with player 1 too. */
    const int a = g_combo_a, b = g_combo_b;
    const int two = g_dev[b].used > g_dev[a].used ? a : b;
    const int one = two == a ? b : a;
    for (int d = 0; d < NDEV; ++d) g_owner[d] = d == KB ? 1 : 0;
    g_owner[one] = 1;
    g_owner[two] = 2;

    wasi_second_player();         /* copies the settings file for player 2 */
    fflush(stdout);
    fflush(stderr);
    const pid_t parent = getpid();
    const pid_t pid = fork();
    if (pid < 0) {
        host_log("[coop] no second process: %s\n", strerror(errno));
        return 0;
    }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(0);
        g_coop = 2;
        g_au_base = port_sdl_audio_written();
        workers_forget();
        if (!wasi_reopen()) {
            host_log("[coop] player 2: cannot open the game's files again\n");
            _exit(71);
        }
        return 2;
    }
    g_child = pid;
    g_coop = 1;
    host_log("[coop] player 2 joins (process %d): player 1 has %s, player 2 %s\n", (int)pid, DEV[one], DEV[two]);
    port_sdl_split(1);
    share_input();
    return 1;
}

static void leave(const char *why)
{
    if (g_coop != 1) return;
    if (g_child > 0) {
        g_s->quit = 1;
        pthread_cond_broadcast(&g_s->turn);
        int gone = 0;
        for (int i = 0; i < 100 && !gone; ++i) {   /* it goes between two of its pictures, never while it writes a file */
            gone = waitpid(g_child, NULL, WNOHANG) != 0;
            struct timespec t = {0, 5000000};
            if (!gone) nanosleep(&t, NULL);
        }
        if (!gone) {
            kill(g_child, SIGKILL);
            waitpid(g_child, NULL, 0);
        }
    }
    g_child = 0;
    g_coop = 0;
    for (int d = 0; d < NDEV; ++d) g_owner[d] = 1;
    host_log("[coop] player 2 is gone: %s\n", why);
    port_sdl_split(0);
}

static void look_after_p2(void)
{
    int st;
    if (g_coop == 1 && g_child > 0 && waitpid(g_child, &st, WNOHANG) == g_child) {
        g_child = 0;
        if (WIFEXITED(st)) snprintf(g_ended, sizeof g_ended, "their game ended (code %d)", WEXITSTATUS(st));
        else snprintf(g_ended, sizeof g_ended, "their game crashed (signal %d)", WTERMSIG(st));
        leave(g_ended);
    }
}

static void p2_check_quit(void)
{
    if (g_s->quit) _exit(0);
}

/* Progress both have: what this player's game changed since the last look goes into the
   shared copy, bit by bit, and then everybody has the shared copy. Not shared: who one is
   playing as and the control scheme (bytes 0x41 and 0x42 of the file). */
static void save_sync(u32 at, u32 n)
{
    if (!g_coop || n > SAVE_MAX || !mem_ok(at, n)) return;
    uint8_t mine[SAVE_MAX];
    mem_in(mine, at, n);
    pthread_mutex_lock(&g_s->lock);
    if (!g_s->save_n) {
        memcpy(g_s->save, mine, n);
        g_s->save_n = n;
    } else {
        int out = 0, in = 0;
        for (u32 i = 0; i < n; ++i) {
            if (i == 0x41 || i == 0x42) continue;
            const uint8_t ch = mine[i] ^ g_shadow[i];
            if (ch) {
                g_s->save[i] = (uint8_t)((g_s->save[i] & ~ch) | (mine[i] & ch));
                ++out;
            }
            if (mine[i] != g_s->save[i]) {
                mine[i] = g_s->save[i];
                ++in;
            }
        }
        if (in) mem_out(at, mine, n);
        if (out || in) host_log("[coop] progress: player %d changed %d bytes and got %d\n", g_coop, out, in);
    }
    pthread_mutex_unlock(&g_s->lock);
    memcpy(g_shadow, mine, n);
}

/* port_host.h: port_host_coop */
static u32 put(uint32_t *n_at, uint8_t *b, uint32_t max, u32 at, u32 n)
{
    if (n > max || !mem_ok(at, n)) return 0;
    pthread_mutex_lock(&g_s->lock);
    mem_in(b, at, n);
    *n_at = n;
    pthread_mutex_unlock(&g_s->lock);
    return n;
}

static u32 get(const uint32_t *n_at, const uint8_t *b, u32 at, u32 n)
{
    pthread_mutex_lock(&g_s->lock);
    const uint32_t have = *n_at;
    if (have && have <= n && mem_ok(at, have)) mem_out(at, b, have);
    else n = 0;
    pthread_mutex_unlock(&g_s->lock);
    return n ? have : 0;
}

/* at: the picture's two hash words, then its size and texels. Put with n = 8 only asks if it is there. */
static u32 picture(int putting, u32 at, u32 n)
{
    uint32_t hash[2];
    u32 r = 0;
    if (!mem_ok(at, n) || n < 8) return 0;
    mem_in(hash, at, 8);
    pthread_mutex_lock(&g_s->lock);
    uint32_t i = 0;
    while (i < g_s->ntex && (g_s->tex[i].hash[0] != hash[0] || g_s->tex[i].hash[1] != hash[1])) ++i;
    if (i < g_s->ntex) {
        r = g_s->tex[i].n;
        if (!putting && r <= n) mem_out(at, g_s->texels + g_s->tex[i].at, r);
        else if (!putting) r = 0;
    } else if (putting && n > 8 && i < TEXES && n <= TEXELS - g_s->tex_end) {
        mem_in(g_s->texels + g_s->tex_end, at, n);
        g_s->tex[i].hash[0] = hash[0];
        g_s->tex[i].hash[1] = hash[1];
        g_s->tex[i].at = g_s->tex_end;
        g_s->tex[i].n = r = n;
        g_s->tex_end += n;
        g_s->ntex = i + 1;
    }
    pthread_mutex_unlock(&g_s->lock);
    return r;
}

u32 w2c_port_coop(struct w2c_port *p, u32 op, u32 at, u32 n)
{
    (void)p;
    switch (op) {
    case 0:   /* a frame begins; n = 1 in a level that player 2 could join */
        if (g_coop == 2) {
            p2_check_quit();
            return 2;
        }
        {
            static int on = -1;       /* still an experiment: SM64_COOP=1 (play-coop.sh) turns it on */
            if (on < 0) { const char *e = getenv("SM64_COOP"); on = e && *e == '1'; }
            if (!on) return 0;
        }
        g_playing = n != 0;
        look_after_p2();
        if (g_combo) {
            g_combo = 0;
            if (g_coop == 1) leave("the buttons were pressed again");
            else if (n) return 3;
        }
        return (u32)g_coop;
    case 1:   /* join; at, n: the progress, the same for both from here on */
        if (g_coop || n > SAVE_MAX || !mem_ok(at, n)) return (u32)g_coop;
        mem_in(g_shadow, at, n);
        {
            const int r = join();
            if (r == 1) save_sync(at, n);
            if (r == 2) {                 /* player 1 may not have put it there yet */
                pthread_mutex_lock(&g_s->lock);
                if (!g_s->save_n) {
                    memcpy(g_s->save, g_shadow, n);
                    g_s->save_n = n;
                }
                pthread_mutex_unlock(&g_s->lock);
            }
            return (u32)r;
        }
    case 2:
        save_sync(at, n);
        return 0;
    case 3:   /* this player went back to the title */
        if (g_coop == 2) _exit(0);
        leave("player 1 went to the title screen");
        return 0;
    }
    if (!g_coop) return 0;
    const int me = g_coop - 1;
    switch (op) {
    case 4: return put(&g_s->level[me].n, g_s->level[me].b, LEVEL_MAX, at, n);
    case 5: return get(&g_s->level[!me].n, g_s->level[!me].b, at, n);
    case 6: return put(&g_s->body[me].n, g_s->body[me].b, BODY_MAX, at, n);
    case 7: return get(&g_s->body[!me].n, g_s->body[!me].b, at, n);
    case 8: return picture(1, at, n);
    case 9: return picture(0, at, n);
    }
    return 0;
}

/* ------------------------------------------------------------------ picture */
static void wait_until(struct timespec *t, int msec)
{
    clock_gettime(CLOCK_MONOTONIC, t);
    t->tv_nsec += (long)(msec % 1000) * 1000000;
    t->tv_sec += msec / 1000 + t->tv_nsec / 1000000000;
    t->tv_nsec %= 1000000000;
}

/* Player 2's side. One picture waits for player 1's next one, which takes it along to the
   screen; like a display's queue, that also gives this game its pace. */
uint32_t coop_present(const uint8_t *row0, int64_t stride, int w, int h, const int dst[4])
{
    p2_check_quit();
    if (w > PIC_W || h > PIC_H) return 0;
    const uint64_t t0 = host_clock_ns(0);
    struct timespec until;
    wait_until(&until, host_turbo() ? 5000 : 40);      /* player 1 may be loading a level */
    pthread_mutex_lock(&g_s->lock);
    while (g_s->full && !g_s->quit)
        if (pthread_cond_timedwait(&g_s->turn, &g_s->lock, &until) == ETIMEDOUT) break;
    const uint64_t waited = host_clock_ns(0) - t0;
    for (int y = 0; y < h; ++y) memcpy(g_s->px + (size_t)y * (size_t)w, row0 + y * stride, (size_t)w * 4);
    g_s->w = w;
    g_s->h = h;
    memcpy(g_s->dst, dst, sizeof g_s->dst);
    g_s->full = 1;
    pthread_cond_broadcast(&g_s->turn);
    pthread_mutex_unlock(&g_s->lock);
    p2_check_quit();
    return host_turbo() ? 0 : (uint32_t)(waited / 1000);
}

const uint32_t *coop_picture(int *w, int *h, int dst[4])
{
    pthread_mutex_lock(&g_s->lock);
    if (host_turbo()) {                                /* a test: the two go in step */
        struct timespec until;
        wait_until(&until, 5000);
        while (!g_s->full)
            if (waitpid(g_child, NULL, WNOHANG | WNOWAIT) == g_child ||
                pthread_cond_timedwait(&g_s->turn, &g_s->lock, &until) == ETIMEDOUT) break;
    }
    if (!g_s->full) {
        pthread_mutex_unlock(&g_s->lock);
        return NULL;
    }
    *w = g_s->w;
    *h = g_s->h;
    memcpy(dst, g_s->dst, sizeof g_s->dst);
    return g_s->px;
}

void coop_picture_done(void)
{
    g_s->full = 0;
    pthread_cond_broadcast(&g_s->turn);
    pthread_mutex_unlock(&g_s->lock);
}

/* ------------------------------------------------------------------ window and events */
void coop_half(int win_w, int win_h)
{
    pthread_mutex_lock(&g_s->lock);
    g_s->half_w = win_w / 2;
    g_s->half_h = win_h;
    pthread_mutex_unlock(&g_s->lock);
}

void coop_window(int *w, int *h)
{
    *w = g_s->half_w;
    *h = g_s->half_h;
}

void coop_event_for_p2(uint32_t msg, uint32_t wp, uint32_t lp)
{
    pthread_mutex_lock(&g_s->lock);
    if (g_s->ev_w - g_s->ev_r < EVENTS) {
        g_s->ev[g_s->ev_w % EVENTS].msg = msg;
        g_s->ev[g_s->ev_w % EVENTS].wp = wp;
        g_s->ev[g_s->ev_w % EVENTS].lp = lp;
        ++g_s->ev_w;
    }
    pthread_mutex_unlock(&g_s->lock);
}

int coop_event(uint32_t *msg, uint32_t *wp, uint32_t *lp)
{
    p2_check_quit();
    int got = 0;
    pthread_mutex_lock(&g_s->lock);
    if (g_s->ev_r != g_s->ev_w) {
        *msg = g_s->ev[g_s->ev_r % EVENTS].msg;
        *wp = g_s->ev[g_s->ev_r % EVENTS].wp;
        *lp = g_s->ev[g_s->ev_r % EVENTS].lp;
        ++g_s->ev_r;
        got = 1;
    }
    pthread_mutex_unlock(&g_s->lock);
    return got;
}

/* ------------------------------------------------------------------ sound */
void coop_audio_write(const void *pcm, uint32_t bytes)
{
    pthread_mutex_lock(&g_s->lock);
    const uint32_t room = RING - (g_s->au_w - g_s->au_r);
    if (bytes > room) g_s->au_r += bytes - room;       /* nobody listens (player 1 loads): the oldest goes */
    for (uint32_t i = 0; i < bytes; ++i) g_s->au[(g_s->au_w + i) % RING] = ((const uint8_t *)pcm)[i];
    g_s->au_w += bytes;
    pthread_mutex_unlock(&g_s->lock);
}

uint64_t coop_audio_played(void) { return g_au_base + __atomic_load_n(&g_s->au_r, __ATOMIC_RELAXED); }

void coop_mix(int16_t *pcm, uint32_t bytes)
{
    pthread_mutex_lock(&g_s->lock);
    uint32_t n = g_s->au_w - g_s->au_r;
    if (n > bytes) n = bytes;
    n &= ~3u;
    for (uint32_t i = 0; i < n / 2; ++i) {
        int16_t v;
        memcpy(&v, &g_s->au[(g_s->au_r + i * 2) % RING], 2);
        const int s = pcm[i] + v;
        pcm[i] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
    }
    g_s->au_r += n;
    pthread_mutex_unlock(&g_s->lock);
}

/* ------------------------------------------------------------------ files */
const char *coop_path(const char *path, char *buf, size_t cap)
{
    if (g_coop != 2) return NULL;
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    const size_t n = strlen(path);
    if (!strncmp(name, "settings.json", 13)) {
        if ((size_t)snprintf(buf, cap, "%.*ssettings-p2.json%s", (int)(name - path), path, name + 13) < cap) return buf;
    } else if (n > 4 && !strcmp(path + n - 4, ".tmp")) {     /* both may be writing the save file */
        if ((size_t)snprintf(buf, cap, "%s-p2", path) < cap) return buf;
    }
    return NULL;
}
