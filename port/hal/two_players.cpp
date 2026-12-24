// port/hal/two_players.cpp -- TWO PLAYERS IN ONE ADVENTURE, on one console and one screen (2026-12-24).
//
// The cartridge has several players in one level: its versus mode, one console each. There every console keeps the whole world and
// one camera, its own player's (gLocalPlayerId). Here one console keeps the world, both players are its own, and it draws every step
// twice, once from each player's camera. Whoever dies ends the level for both, as the one player does.
//
//   the players     LoadEntranceObjects puts the second one beside the first (patch of LevelObjects.cpp). He is the other brother.
//   what he is told  while his behaviour runs, he is the local player (two_player_behavior): the game's own "is this me?" is then right
//                   for both, in what he picks up, in his controls and in what ends the level.
//   his camera      the camera object is one. Its fields 0x50..0x1a7 (the view, its mode, whom it follows) exist twice; two_ctx_in
//                   puts his into the object and two_ctx_out takes them back out.
//   his view        port/tests/walk_window.cpp two_second_view(), after the first one: the render list walked once more between
//                   port_two_view_in and port_two_view_out. Nothing may move in it: whoever advances something while drawing asks
//                   port_two_second().
//   his controls    port/tests/walk_window.cpp two_pad_in(): record 1 of the link's input records, as a second console's would be.
//
// SM64DS_TWO=1 turns it on. Off, nothing here runs and the game is the one it was.
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace OAM { void Reset(); }

extern "C" {
extern unsigned char gLocalPlayerId, gActivePlayerSlot;
extern void *gCamera, *gPlayers[];
extern unsigned char data_020a1040[], data_020a1154[];   /* what this console sends the others, and what it has from each of them */
extern int data_0209b3ec[];                              /* the view matrix: 12 words */
extern int data_0209f43c[];                              /* the clipper: 0x5c bytes */
extern unsigned char gRunningKuppaScript[];              /* the scene that plays, a pointer */
int _ZN9dCamera_c8BehaviorEv(void *cam);
int hal_player_behavior(void *player);

int port_two(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = std::getenv("SM64DS_TWO");
        on = e && *e && *e != '0';
        if (on) std::fprintf(stderr, "[two] two players share this game\n");
    }
    return on;
}
}

enum { CAM_LO = 0x50, CAM_HI = 0x1a8, CAM_WHOM = 0x110, CAM_ANGLE = 0x24 + 0x10 };
static unsigned char g_cam2[CAM_HI - CAM_LO];     /* player 2's camera while player 1's is in the object, and the other way round */
static int g_cam2_ok, g_fresh, g_in, g_second;
static short g_yaw2;                               /* the camera's angle his stick is read against */

static short *yaw_told(unsigned char *block) { return (short *)(void *)(block + 0x10); }

static void two_swap(void)
{
    unsigned char *const c = (unsigned char *)gCamera + CAM_LO, t[sizeof g_cam2];
    std::memcpy(t, c, sizeof t);
    std::memcpy(c, g_cam2, sizeof t);
    std::memcpy(g_cam2, t, sizeof t);
}

/* player 2 is the local player from here on */
static void two_ctx_in(void)
{
    if (!g_cam2_ok || g_in || !gCamera) return;
    two_swap();
    g_in = 1;
    gLocalPlayerId = gActivePlayerSlot = 1;
    *yaw_told(data_020a1154 + 0x24) = g_yaw2;
}

static void two_ctx_out(void)
{
    if (!g_in) return;
    two_swap();
    g_in = 0;
    gLocalPlayerId = gActivePlayerSlot = 0;
}

extern "C" {
/* a level put its players there: the second camera starts from the first one's place, on its own player */
void port_two_spawned(void) { g_fresh = 1; }

/* after player 1's camera has had its step (hal/camera_bridges.cpp): player 2's */
void two_cam_behavior(void *cam)
{
    if (!port_two() || !gPlayers[1] || cam != gCamera) return;
    short *const sent = yaw_told(data_020a1040);
    if (g_fresh || !g_cam2_ok) {
        std::memcpy(g_cam2, (char *)cam + CAM_LO, sizeof g_cam2);
        *(void **)(void *)(g_cam2 + CAM_WHOM - CAM_LO) = gPlayers[1];
        std::memset(g_cam2 + 0x15c - CAM_LO, 0, 8);
        g_yaw2 = *sent;
        g_cam2_ok = 1;
        g_fresh = 0;
    }
    const short first = *sent;
    two_ctx_in();
    _ZN9dCamera_c8BehaviorEv(cam);
    g_yaw2 = *sent;
    two_ctx_out();
    *sent = first;
}

/* slot 6 of a player (hal/level_boot.cpp) */
int two_player_behavior(void *player)
{
    const int second = port_two() && player == gPlayers[1];
    if (second) two_ctx_in();
    const int r = hal_player_behavior(player);
    if (second) two_ctx_out();
    return r;
}

/* 1 while a step is drawn for the second time, for player 2 */
int port_two_second(void) { return g_second; }

/* the screen is in two halves: both players are there, and no scene plays (that is one picture, for both to watch) */
int port_two_split(void)
{
    return port_two() && gPlayers[0] && gPlayers[1] && g_cam2_ok && gCamera && !*(void *const *)(const void *)gRunningKuppaScript;
}

/* Player 2's view of this step begins: 1, or 0 when there is none to draw. The sprites start empty: player 1's are on his picture. */
static int g_view1[12], g_clip1[0x5c / 4];
int port_two_view_in(void)
{
    if (!port_two_split() || g_in) return 0;
    std::memcpy(g_view1, data_0209b3ec, sizeof g_view1);
    std::memcpy(g_clip1, data_0209f43c, sizeof g_clip1);
    two_ctx_in();
    if (!g_in) return 0;
    OAM::Reset();
    g_second = 1;
    return 1;
}

/* and ends: the next step finds player 1's camera, view matrix and clipper, as if it had been drawn once */
void port_two_view_out(void)
{
    if (!g_second) return;
    g_second = 0;
    two_ctx_out();
    std::memcpy(data_0209b3ec, g_view1, sizeof g_view1);
    std::memcpy(data_0209f43c, g_clip1, sizeof g_clip1);
}
}

/* ---- FOR TESTS (inert unset, not in a public program) ---------------------------------------------------------------------------
   SM64DS_TWO_LOG=1                      a line whenever a player's health, coins or level change, and every 150 steps
   SM64DS_TWO_HP=WHO:HEALTH@STEP         that player (1 or 2) has this much health left from then on
   SM64DS_HUNT1=IDS[@FROM-TO], _HUNT2    that player plays by himself in these steps: he runs to the nearest of these kinds of object
                                         (actor numbers, a comma between) that the other one is not after, and hits it; one he
                                         cannot get at in 8 seconds he leaves alone */
extern "C" void port_two_step(void);
#ifdef PORT_ROM_CLEAN
void port_two_step(void) {}
#else
#include <cmath>
extern "C" {
void *_ZN8dActor_c4NextEPKS_(const void *after);
short _ZN4cstd5atan2Eii(int, int);
short GetAngleToCamera(int player);
extern int data_0209f498[];
extern unsigned char data_0209f49c[], data_0209f49e[], data_0209f4a0[], data_0209f4a2[], data_0209f4a4[], data_0209f4a6[], data_0209f4ac[];
extern short gNumCoins[], gPlayerHealth[];
extern signed char gCurrentSublevel;
}
static int g_step;
static const int *place(const void *actor) { return (const int *)(const void *)((const char *)actor + 0x5c); }

static void hunt(int who)
{
    static struct { int on, n, id[16], from, to, hold, wait, had, since, left; const void *at, *not_these[32]; } all[2];
    auto &a = all[who];
    if (!a.on) {
        const char *e = std::getenv(who ? "SM64DS_HUNT2" : "SM64DS_HUNT1");
        a.on = e && *e ? 1 : -1;
        a.to = 1 << 30;
        if (a.on > 0) {
            if (const char *at = std::strchr(e, '@')) std::sscanf(at, "@%d-%d", &a.from, &a.to);
            for (const char *p = e; *p && *p != '@' && a.n < 16; ) {
                a.id[a.n++] = std::atoi(p);
                while (*p && *p != ',' && *p != '@') ++p;
                if (*p == ',') ++p;
            }
        }
    }
    if (a.on < 0 || g_step < a.from || g_step > a.to || !gPlayers[who]) return;
    if (a.at && g_step - a.since > 240) { a.not_these[a.left++ % 32] = a.at; a.at = nullptr; }
    const int *me = place(gPlayers[who]);
    const void *best = nullptr;
    double near = 1e30;
    for (void *o = _ZN8dActor_c4NextEPKS_(nullptr); o; o = _ZN8dActor_c4NextEPKS_(o)) {
        const unsigned char *b = (const unsigned char *)o;
        const int id = *(const unsigned short *)(const void *)(b + 0x0c);
        int is = 0;
        for (int i = 0; i < a.n; ++i) is |= a.id[i] == id;
        if (!is || b[0x0e] == 2 || b[0x0f] || (o == all[1 - who].at && o != a.at)) continue;
        for (const void *no : a.not_these) is &= no != o;
        if (!is) continue;
        const double dx = (place(o)[0] - me[0]) / 4096.0, dy = (place(o)[1] - me[1]) / 4096.0, dz = (place(o)[2] - me[2]) / 4096.0;
        const double d = dx * dx + dz * dz + 4 * dy * dy;
        if (d < near) { near = d; best = o; }
    }
    if (best != a.at) { a.at = best; a.since = g_step; }
    if (!best) return;
    const int dx = (place(best)[0] - me[0]) >> 12, dy = (place(best)[1] - me[1]) >> 12, dz = (place(best)[2] - me[2]) >> 12;
    const double d = std::sqrt((double)dx * dx + (double)dz * dz);
    const int lo = who * 0x18, angle = (short)(_ZN4cstd5atan2Eii(dx, dz) - GetAngleToCamera(who));
    const int mag = d > 500 ? 0x1000 : d < 150 ? 0x700 : (int)(0x700 + (d - 150) * 0x900 / 350);   /* slower near it, or it is run past */
    const short x = (short)(std::sin(angle * 3.14159265358979 / 32768.0) * mag), y = (short)(std::cos(angle * 3.14159265358979 / 32768.0) * mag);
    int press = 0;
    if (a.wait > 0) --a.wait;
    if (a.hold > 0) { --a.hold; press = 2; }
    else if (!a.wait && d < 260 && d > 60 && dy < 200) { a.hold = 5; a.wait = 24; press = 2; }
    short *const c = (short *)(void *)((char *)data_0209f498 + lo);      /* the record, and the port's copies of its fields */
    c[2] = (short)press; c[3] = (short)(press & ~a.had); c[4] = (short)mag; c[5] = x; c[6] = y; c[7] = (short)angle; ((unsigned char *)c)[0x14] = 1;
    unsigned char *const f[6] = {data_0209f49c, data_0209f49e, data_0209f4a0, data_0209f4a2, data_0209f4a4, data_0209f4a6};
    for (int i = 0; i < 6; ++i) *(short *)(void *)(f[i] + lo) = c[2 + i];
    data_0209f4ac[lo] = 1;
    a.had = press;
}

void port_two_step(void)
{
    ++g_step;
    hunt(0);
    hunt(1);
    static int hp = -1, hp_who, hp_left, hp_at;
    if (hp < 0) { const char *e = std::getenv("SM64DS_TWO_HP"); hp = e && std::sscanf(e, "%d:%d@%d", &hp_who, &hp_left, &hp_at) == 3 && hp_who >= 1 && hp_who <= 2; }
    if (hp && g_step == hp_at) gPlayerHealth[hp_who - 1] = (short)(hp_left << 8);
    static int log = -1, was[5];
    if (log < 0) log = std::getenv("SM64DS_TWO_LOG") ? 1 : 0;
    if (!log || !gPlayers[0] || !gPlayers[1]) return;
    const int now[5] = {gPlayerHealth[0] >> 8, gPlayerHealth[1] >> 8, gNumCoins[0], gNumCoins[1], gCurrentSublevel};
    if (!std::memcmp(now, was, sizeof now) && g_step % 150) return;
    std::memcpy(was, now, sizeof now);
    const int *p = place(gPlayers[0]), *q = place(gPlayers[1]);
    std::fprintf(stderr, "[two] step %d level %d: player 1 health %d coins %d at %d %d %d | player 2 health %d coins %d at %d %d %d\n", g_step, now[4],
                 now[0], now[2], p[0] >> 12, p[1] >> 12, p[2] >> 12, now[1], now[3], q[0] >> 12, q[1] >> 12, q[2] >> 12);
}
#endif
