/* port/wasm/coop_level.inl -- two players in one level (part of port/tests/walk_window.cpp).

   Each player has a whole game of their own (host_linux/coop.c). When both are in one level,
   the two copies of it are kept alike here, through a block each game publishes every step:
     the layout   who enters second takes over the star, the coins and what is gone already
     coins        what one collects counts for both
     what is gone the ROM marks every placed object that was collected or killed in
                  sActorDeathTable; a new mark of the other game removes the object here too
     enemies      are where the game of the player nearest to them says
     the players  bump into each other, and each sees the other: the triangles their body was
                  drawn with, taken back to world space */

extern "C" {
extern int sActorDeathTable[];              /* 3 level parts x 16 words */
extern int sEventFlags;
extern unsigned char gNumRedCoins[];
extern unsigned char gCurrentStarId;
extern unsigned char gNextStarId;
int SublevelToLevel(int);
int _Z12GetLevelParti(int sublevel);
void *_ZN8dActor_c4NextEPKS_(const void *after);
void _ZN7fBase_c18MarkForDestructionEv(void *self);
void _ZN8daCoin_c14CollectRedCoinEP7daPly_c(void *coin, void *player);
extern void (*port_level_latch_hook)(void); /* hal/level_change.cpp */
}

enum { COOP_CASTLE = 0x1D, COOP_ACTORS = 192, COOP_TRIS = 24000, COOP_TEX = 64, COOP_MARKS = 48 };

struct CoopState {
    int live;                   /* in a level */
    int sub, course, star;
    unsigned entry;             /* counts this player's level entries */
    int pos[3];
    unsigned earned;            /* coins collected by this player, only ever up */
    int coins, red, events;
    unsigned marks[COOP_MARKS];
    int nact;
    struct { short slot; unsigned short id; int pos[3]; short ang[3]; int dist; } act[COOP_ACTORS];
};

struct CoopBody {
    unsigned ntri, ntex;
    struct { unsigned hash[2]; int w, h; } tex[COOP_TEX];
    ntr::GxWorldTri tri[COOP_TRIS];
};

static CoopState g_co_me, g_co_other;
static int g_co_have;                        /* g_co_other is there */
static unsigned g_co_seen_entry, g_co_seen_earned, g_co_seen_marks[COOP_MARKS];
static int g_co_paired;                      /* the seen values are about this level */
static int g_co_last_coins;
static CoopBody *g_co_body[3];               /* scratch, the other's last one, the newest */

static int coop_where(int sub) { return SublevelToLevel(sub); }

/* both in one course; in the castle, whose rooms share the same marks, in one room */
static int coop_together(const CoopState &a, const CoopState &b)
{
    return a.live && b.live && a.course == b.course && (a.course != COOP_CASTLE || a.sub == b.sub);
}

static void coop_fetch(void) { g_co_have = port_host_coop(5, &g_co_other, sizeof g_co_other) == (int)sizeof g_co_other; }

static void coop_seen(void)
{
    g_co_seen_entry = g_co_other.entry;
    g_co_seen_earned = g_co_other.earned;
    memcpy(g_co_seen_marks, g_co_other.marks, sizeof g_co_seen_marks);
    g_co_paired = 1;
}

/* a level is about to be built: its number, star and cleared marks are set (hal/level_change.cpp) */
static void coop_latch(void)
{
    if (!g_coop_player) return;
    g_co_me.live = 1;
    g_co_me.sub = gCurrentSublevel;
    g_co_me.course = coop_where(gCurrentSublevel);
    ++g_co_me.entry;
    g_co_paired = 0;
    coop_fetch();
    if (g_co_have && coop_together(g_co_me, g_co_other)) {
        if (gCurrentStarId != g_co_other.star)
            fprintf(stderr, "[coop] player %d: star %d, as the other player is in it (asked for %d)\n", g_coop_player,
                    g_co_other.star, gCurrentStarId);
        gCurrentStarId = gNextStarId = (unsigned char)g_co_other.star;      /* the boot copies it once more */
        memcpy(sActorDeathTable, g_co_other.marks, sizeof g_co_other.marks);
        sEventFlags = g_co_other.events;
        gNumCoins[0] = (short)g_co_other.coins;
        gNumRedCoins[0] = (unsigned char)g_co_other.red;
        coop_seen();
        fprintf(stderr, "[coop] player %d joins the level: %d coins, %d red\n", g_coop_player, g_co_other.coins, g_co_other.red);
    }
    g_co_last_coins = gNumCoins[0];
    g_co_me.star = gCurrentStarId;
    g_co_me.coins = gNumCoins[0];
    g_co_me.red = gNumRedCoins[0];
    g_co_me.events = sEventFlags;
    g_co_me.nact = 0;
    memcpy(g_co_me.marks, sActorDeathTable, sizeof g_co_me.marks);
    port_host_coop(4, &g_co_me, sizeof g_co_me);
}

#define CO_ID(a)    (*(unsigned short *)((char *)(a) + 0x0c))
#define CO_DYING(a) (*(unsigned char *)((char *)(a) + 0x0e) == 2 || *(unsigned char *)((char *)(a) + 0x0f))
#define CO_POS(a)   ((int *)((char *)(a) + 0x5c))
#define CO_PREV(a)  ((int *)((char *)(a) + 0x68))
#define CO_ANG(a)   ((short *)((char *)(a) + 0x8c))
#define CO_FLAGS(a) (*(unsigned *)((char *)(a) + 0xb0))
#define CO_CARRY(a) (*(unsigned *)((char *)(a) + 0xc8))
#define CO_SLOT(a)  (*(short *)((char *)(a) + 0xce))

/* walking enemies: their own game moves them by position alone, so another game's position fits */
static int coop_walker(int id)
{
    switch (id) {
    case 200: case 201: case 202:            /* Goombas */
    case 206:                                /* Bob-ombs */
        return 1;
    }
    return 0;
}

static int coop_dist(const int *a, const int *b)     /* in units of the level */
{
    double d = 0;
    for (int i = 0; i < 3; ++i) d += ((double)a[i] - b[i]) * ((double)a[i] - b[i]);
    return (int)(sqrt(d) / 4096.0);
}

/* what the other player collected or killed is gone here too */
static void coop_take_away(void *player)
{
    const int part = (signed char)_Z12GetLevelParti(gCurrentSublevel);
    unsigned fresh[16];
    int any = 0;
    for (int i = 0; i < COOP_MARKS; ++i) {
        const unsigned n = g_co_other.marks[i] & ~g_co_seen_marks[i] & ~(unsigned)sActorDeathTable[i];
        g_co_seen_marks[i] = g_co_other.marks[i];
        if (i / 16 == part && n) any = 1;
        if (i / 16 == part) fresh[i % 16] = n;
        sActorDeathTable[i] |= (int)n;
    }
    if (!any) return;
    for (void *a = _ZN8dActor_c4NextEPKS_(0), *next; a; a = next) {
        next = _ZN8dActor_c4NextEPKS_(a);
        const int s = CO_SLOT(a), id = CO_ID(a);
        if (s < 0 || s >= 512 || !(fresh[s >> 5] >> (s & 31) & 1) || CO_DYING(a)) continue;
        if (id == 178 || id == 179 || id == 180 || id == 191) continue;     /* stars stay for this player */
        if ((CO_FLAGS(a) & 0x60000) || CO_CARRY(a)) continue;               /* in somebody's hands or mouth */
        if (id == 289 && player) {
            /* the eighth one brings the star out, so this game has to see every one collected */
            const short hp = gPlayerHealth[(int)gLocalPlayerId], coins = gNumCoins[0];
            _ZN8daCoin_c14CollectRedCoinEP7daPly_c(a, player);
            gPlayerHealth[(int)gLocalPlayerId] = hp;
            gNumCoins[0] = coins;
        } else {
            _ZN7fBase_c18MarkForDestructionEv(a);
        }
        if (getenv("SM64DS_COOP_LOG"))
            fprintf(stderr, "[coop] player %d: object %d (slot %d) is gone, the other player did it\n", g_coop_player, id, s);
    }
}

/* every step of the level, before its objects move */
static void coop_level_step(void *player)
{
    if (!g_coop_player) return;
    const int now = gNumCoins[0];
    if (now > g_co_last_coins) g_co_me.earned += (unsigned)(now - g_co_last_coins);
    g_co_last_coins = now;

    g_co_me.live = !port_level_change_pending();
    g_co_me.sub = gCurrentSublevel;
    g_co_me.course = coop_where(gCurrentSublevel);
    g_co_me.star = gCurrentStarId;
    if (player) memcpy(g_co_me.pos, CO_POS(player), sizeof g_co_me.pos);

    coop_fetch();
    const int together = g_co_have && coop_together(g_co_me, g_co_other);
    if (!together) g_co_paired = 0;
    else if (!g_co_paired || g_co_seen_entry != g_co_other.entry) coop_seen();
    const int here = together && g_co_me.sub == g_co_other.sub;

    if (together) {
        const int got = (int)(g_co_other.earned - g_co_seen_earned);
        g_co_seen_earned = g_co_other.earned;
        if (got > 0 && got < 256) {
            GiveCoins(0, got);
            g_co_last_coins = gNumCoins[0];
        }
        coop_take_away(player);
        g_co_last_coins = gNumCoins[0];
    }

    /* the players are solid for each other: each gives way by half */
    if (here && player && g_co_other.pos[0] | g_co_other.pos[2]) {
        int *p = CO_POS(player);
        double dx = (double)p[0] - g_co_other.pos[0], dz = (double)p[2] - g_co_other.pos[2];
        if (dx * dx + dz * dz < 4096.0 * 4096.0) {       /* both just arrived: one to each side */
            dx = g_coop_player == 1 ? -4096.0 : 4096.0;
            dz = 0;
        }
        const double d = sqrt(dx * dx + dz * dz), wide = 80.0 * 4096;
        const int dy = p[1] - g_co_other.pos[1];
        if (d < wide && dy < 120 * 4096 && dy > -120 * 4096) {
            double push = (wide - d) * 0.5;
            if (push > 12.0 * 4096) push = 12.0 * 4096;
            p[0] += (int)(dx / d * push);
            p[2] += (int)(dz / d * push);
        }
    }

    /* enemies: the nearer player's game leads */
    g_co_me.nact = 0;
    for (void *a = _ZN8dActor_c4NextEPKS_(0); a && player; a = _ZN8dActor_c4NextEPKS_(a)) {
        const int s = CO_SLOT(a), id = CO_ID(a);
        if (s < 0 || !coop_walker(id) || CO_DYING(a) || (CO_FLAGS(a) & 0x60000) || CO_CARRY(a)) continue;
        const int mine = coop_dist(CO_POS(a), CO_POS(player));
        if (here)
            for (int i = 0; i < g_co_other.nact && i < COOP_ACTORS; ++i) {
                if (g_co_other.act[i].slot != s || g_co_other.act[i].id != id) continue;
                const int theirs = g_co_other.act[i].dist;
                if (theirs < mine || (theirs == mine && g_coop_player == 2)) {
                    memcpy(CO_POS(a), g_co_other.act[i].pos, 12);
                    memcpy(CO_ANG(a), g_co_other.act[i].ang, 6);
                }
                break;
            }
        if (g_co_me.nact < COOP_ACTORS) {
            auto &o = g_co_me.act[g_co_me.nact++];
            o.slot = (short)s;
            o.id = (unsigned short)id;
            memcpy(o.pos, CO_POS(a), 12);
            memcpy(o.ang, CO_ANG(a), 6);
            o.dist = mine;
        }
    }

    g_co_me.coins = gNumCoins[0];
    g_co_me.red = gNumRedCoins[0];
    g_co_me.events = sEventFlags;
    memcpy(g_co_me.marks, sActorDeathTable, sizeof g_co_me.marks);
    port_host_coop(4, &g_co_me, sizeof g_co_me);
}

/* ---- seeing each other */
static const unsigned *coop_texture(const unsigned hash[2], int w, int h)
{
    struct Tex { unsigned hash[2]; unsigned *px; };
    static Tex t[256];
    static int n;
    for (int i = 0; i < n; ++i)
        if (t[i].hash[0] == hash[0] && t[i].hash[1] == hash[1]) return t[i].px + 4;
    if (n == 256 || w <= 0 || h <= 0 || w > 1024 || h > 1024) return 0;
    const int bytes = 16 + w * h * 4;
    unsigned *px = (unsigned *)malloc((size_t)bytes);
    if (!px) return 0;
    px[0] = hash[0];
    px[1] = hash[1];
    if (port_host_coop(9, px, bytes) != bytes) {
        free(px);
        return 0;
    }
    t[n].hash[0] = hash[0];
    t[n].hash[1] = hash[1];
    t[n].px = px;
    return t[n++].px + 4;
}

static void coop_send_body(size_t first)
{
    CoopBody &b = *g_co_body[0];
    const unsigned *tex[COOP_TEX];
    int tw[COOP_TEX], th[COOP_TEX], nt = 0;
    b.ntri = (unsigned)ntr::gx_world_capture(first, data_0209b3ec, b.tri, COOP_TRIS, tex, tw, th, &nt, COOP_TEX);
    b.ntex = (unsigned)nt;
    for (int i = 0; i < nt; ++i) {
        const int words = tw[i] * th[i];
        unsigned h0 = 2166136261u, h1 = (unsigned)words ^ ((unsigned)tw[i] << 20);
        for (int k = 0; k < words; ++k) {
            h0 = (h0 ^ tex[i][k]) * 16777619u;
            h1 = (h1 + tex[i][k]) * 0x9E3779B1u;
            h1 ^= h1 >> 15;
        }
        b.tex[i].hash[0] = h0;
        b.tex[i].hash[1] = h1;
        b.tex[i].w = tw[i];
        b.tex[i].h = th[i];
        if (port_host_coop(8, b.tex[i].hash, 8)) continue;    /* it has this one */
        if (unsigned *px = (unsigned *)malloc(16 + (size_t)words * 4)) {
            px[0] = h0;
            px[1] = h1;
            px[2] = (unsigned)tw[i];
            px[3] = (unsigned)th[i];
            memcpy(px + 4, tex[i], (size_t)words * 4);
            port_host_coop(8, px, 16 + words * 4);
            free(px);
        }
    }
    port_host_coop(6, &b, (int)(offsetof(CoopBody, tri) + b.ntri * sizeof b.tri[0]));
}

/* after this player was drawn; first: how many triangles there were before that */
static void coop_draw(size_t first)
{
    static const unsigned *tex[COOP_TEX];
    ntr::gx_world_set(0, 0, 0, 0, 0);
    if (!g_coop_player) {
        for (CoopBody *&b : g_co_body) {
            free(b);
            b = 0;
        }
        return;
    }
    for (CoopBody *&b : g_co_body)
        if (!b && !(b = (CoopBody *)calloc(1, sizeof *b))) return;
    if (!g_co_have || !coop_together(g_co_me, g_co_other) || g_co_me.sub != g_co_other.sub) {
        g_co_body[2]->ntri = 0;
        return;
    }
    coop_send_body(first);
    CoopBody *const old = g_co_body[2];
    g_co_body[2] = g_co_body[1];
    g_co_body[1] = old;
    const int n = port_host_coop(7, g_co_body[2], sizeof(CoopBody));
    CoopBody &b = *g_co_body[2];
    if (n < (int)offsetof(CoopBody, tri) || b.ntri > COOP_TRIS || b.ntex > COOP_TEX) {
        b.ntri = 0;
        return;
    }
    for (unsigned i = 0; i < b.ntex; ++i) tex[i] = coop_texture(b.tex[i].hash, b.tex[i].w, b.tex[i].h);
    ntr::gx_world_set(old->tri, old->ntri, b.tri, b.ntri, tex);
    ntr::gx_world_draw(data_0209b3ec);
}
