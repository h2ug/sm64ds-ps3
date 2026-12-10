/* pad_menus.cpp -- every menu of the game with a controller alone. Read pad_menus.h first.

   Coordinates are DS bottom-screen pixels, taken from the touch tests of the screens themselves:
     pause, level clear   decomp/src/game/stages/d_s_stage_methods.cpp (PS_Update, LC_Update)
     game over            decomp/src/game/stages/d_s_game_over.cpp (Behavior)
     title, file select   decomp/src/ui/menus/unit020b2cdc.cpp (the menu's own cursor)
     Rec Room             decomp/src/minigames/d_s_mini_gm.cpp (UpdateGroupTabs, UpdatePageArrows, UpdateGameSelect, UpdateExitButton)
     minigame menu        decomp/src/minigames/d_s_mg_base.cpp (UpdateMenu), d_mg_ps_opt.cpp (its options panel)
   The VS screens need a second console and cannot be reached, so they are not here.

   SM64DS_PADMENU_TRACE=1 prints one line whenever the screen, the choice or a press changes. */
#include "hal/pad_menus.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "Ov007MenuState.h"
#include "Ov007Work.h"
#include "SaveBlock.h"
#include "dScGameOver_c.h"
#include "dScMgBase_c.h"
#include "dScStage_c.h"
#include "dScStarSel_c.h"
#include "hal/pad_pointer.h"
#include "hal/settings_page.h"

extern "C" {
extern int data_020a0e58[];              /* PadData[i]: {u16 held, u16 pressed} */
extern int data_020a0e5a[];              /* the split spelling of .pressed */
extern int data_0208ee44;                /* sixtieths of a second per game tick */
extern unsigned char gGamePaused;        /* 0 playing, 1 paused, 2 closing */
extern unsigned char data_0209f20c;      /* the level-clear screen owns the game */
extern unsigned char gLevelClearStep;
extern unsigned char sPauseState, sNextPauseState;
extern unsigned char sPauseInputLockout[];   /* a u16 */
extern unsigned char sMenuWaitTimer;
extern unsigned char sSelectedMenuButton, sNumMenuButtons;
extern unsigned char sCourseArrowsHidden;
extern unsigned short sMenuButtonTileOffsets[];
extern unsigned char gMgMenuPage;        /* the Rec Room's page, 0 or 1 */
extern char *data_ov007_02103360;        /* the title's cursor; its first word is its Ov007MenuState */
int port_scene_live_id(void);
void *port_scene_live_object(void);      /* hal/scene_boot.cpp */
void port_host_keys_set(unsigned short raw);
unsigned int func_02012790(unsigned int snd);
}
int MiniGm_HasSecondPage(void *self);
void SetControllerMode(unsigned char mode);

namespace {

enum { SCENE_TITLE = 1, SCENE_STARSEL = 4, SCENE_RECROOM = 5, SCENE_GAMEOVER = 8, SCENE_MG_FIRST = 0x169, SCENE_MG_LAST = 0x186 };
enum { DS_A = 1, DS_B = 2, DS_SELECT = 4, DS_START = 8, DS_RIGHT = 0x10, DS_LEFT = 0x20, DS_UP = 0x40, DS_DOWN = 0x80, DS_DIRS = 0xf0 };
enum { DIRS = PMB_UP | PMB_DOWN | PMB_LEFT | PMB_RIGHT };
enum { SND_MOVE = 0x12e };               /* the star select's own cursor sound */

unsigned s_in;          /* what the caller said is held */
int s_ctrl;             /* a controller answers */
unsigned s_wait;        /* held since before this screen: not a press until let go */
unsigned s_prev;
int s_rep;              /* sixtieths a direction has been held */
int s_screen = -1;      /* which screen the last step saw, to notice a new one */
int s_tx, s_ty, s_tn;   /* the press on the touch screen: where, and frames left */
int s_quiet;            /* ticks to leave the game alone after a press */

int trace_on()
{
    static int v = -1;
    if (v < 0) v = getenv("SM64DS_PADMENU_TRACE") ? 1 : 0;
    return v;
}
#define TRACE(...) do { if (trace_on()) { fprintf(stderr, "[padmenu] " __VA_ARGS__); fputc('\n', stderr); } } while (0)

unsigned short *pad_held(int slot)    { return (unsigned short *)((char *)data_020a0e58 + slot * 4); }
unsigned short *pad_pressed(int slot) { return (unsigned short *)((char *)data_020a0e58 + slot * 4 + 2); }
unsigned short *pad_split(int slot)   { return (unsigned short *)((char *)data_020a0e5a + slot * 4); }

void set_pressed(int slot, unsigned short w) { *pad_pressed(slot) = w; *pad_split(slot) = w; }

/* with the arrow up, the confirm button is its pen */
unsigned held() { return s_in & ~s_wait & (hal_padptr_on() ? ~(unsigned)PMB_OK : ~0u); }

/* 1 on a new screen: nothing that is still down from the last one counts */
int enter(int screen)
{
    if (screen == s_screen) return 0;
    TRACE("screen %#x -> %#x", s_screen, screen);
    s_screen = screen;
    s_wait = s_in;
    s_prev = 0;
    s_rep = 0;
    return 1;
}

/* new presses, with key repeat for the directions (after 24 sixtieths, then every 8) */
unsigned presses()
{
    const unsigned h = held();
    unsigned p = h & ~s_prev;
    if ((h & DIRS) && (h & DIRS) == (s_prev & DIRS)) {
        s_rep += data_0208ee44 > 0 ? data_0208ee44 : 1;
        if (s_rep >= 24) {
            s_rep -= 8;
            p |= h & DIRS;
        }
    } else {
        s_rep = 0;
    }
    s_prev = h;
    return p;
}

/* Put the pen down there for three frames: the touch tests want the held byte and its edge byte in the same tick. */
void tap(int x, int y)
{
    TRACE("tap %d,%d", x, y);
    s_tx = x;
    s_ty = y;
    s_tn = 3;
    s_quiet = 6;
}

void open_settings(int source, int tab)
{
    TRACE("settings, tab %d", tab);
    settings_page_set_source(source);
    settings_page_open_on(tab);
    settings_page_request();
}

/* ---- a level: the pause and the level-clear pages ---- */

enum { PG_NONE = 0, PG_BUSY, PG_ROWS, PG_ASK, PG_HOLD, PG_OTHER };

int stage_page()
{
    if (data_0209f20c) return gLevelClearStep == 3 && !sMenuWaitTimer ? PG_ROWS : PG_BUSY;
    if (!gGamePaused) return PG_NONE;
    if (gGamePaused != 1 || *(unsigned short *)sPauseInputLockout || sMenuWaitTimer || sNextPauseState != sPauseState)
        return PG_BUSY;
    switch (sPauseState) {
    case 0x01:              /* the castle's pause */
    case 0x03:              /* a course's */
    case 0x0d: return PG_ROWS;      /* quit: go on / save and quit / quit */
    case 0x0b: return PG_HOLD;      /* paused where no menu may open: START goes on */
    case 0x11: return PG_ASK;       /* quit without saving? */
    case 0x08:
    case 0x0a: return PG_OTHER;     /* the DS's controls and sound pages (not reachable: see pad_menus.h) */
    }
    return PG_BUSY;
}

void rows_show(int k)
{
    sSelectedMenuButton = (unsigned char)k;
    dScStage_c::UpdateMenuButtons(false);
}

void rows_tap(int k) { tap(0x80, (sMenuButtonTileOffsets[k] >> 5) * 8 + 0x10); }

void rows_step(unsigned p)
{
    const int n = sNumMenuButtons;
    int k = sSelectedMenuButton;
    if (n < 1) return;
    if (k >= n) k = 0;
    if (!data_0209f20c && (p & (PMB_BACK | PMB_START))) {       /* row 0 goes on playing on every pause page */
        rows_show(0);
        rows_tap(0);
        return;
    }
    if (p & (PMB_OK | PMB_START)) {
        rows_tap(k);
        return;
    }
    if (!data_0209f20c && sPauseState == 1 && !sCourseArrowsHidden && (p & (PMB_LEFT | PMB_RIGHT))) {
        tap(p & PMB_LEFT ? 0x1c : 0xe4, 0x10);      /* the castle's course list */
        s_quiet = 3;
        return;
    }
    int to = k;
    if (p & PMB_UP) to = (k + n - 1) % n;
    if (p & PMB_DOWN) to = (k + 1) % n;
    if (to != k) {
        func_02012790(SND_MOVE);
        TRACE("row %d of %d", to, n);
    }
    if (to != k || s_ctrl) rows_show(to);
}

void ask_step(unsigned p)
{
    const int k = sSelectedMenuButton ? 1 : 0;      /* 0 yes, 1 no */
    if (p & PMB_OK) { tap(k ? 0xb0 : 0x50, 0xa8); return; }
    if (p & (PMB_BACK | PMB_START)) { tap(0xb0, 0xa8); return; }
    const int to = p & PMB_LEFT ? 0 : p & PMB_RIGHT ? 1 : k;
    if (to != k) func_02012790(SND_MOVE);
    if (to != k || s_ctrl) {
        sSelectedMenuButton = (unsigned char)to;
        dScStage_c::PS_UpdateSaveMenu(false);
    }
}

void stage_step(int slot)
{
    const int pg = stage_page();
    if (pg == PG_NONE) {
        enter(-1);
        if (*pad_pressed(slot) & DS_SELECT) {       /* the DS's way to its controls page */
            set_pressed(slot, (unsigned short)(*pad_pressed(slot) & ~DS_SELECT));
            open_settings(1, SP_TAB_CONTROLS);
        }
        return;
    }
    if (pg != PG_BUSY) enter(0x10000 | pg << 8 | (data_0209f20c ? 0xff : sPauseState));
    const unsigned p = presses();
    unsigned short out = 0;                         /* the buttons are the menu's: the game sees none of them */
    if (s_quiet > 0) {
        --s_quiet;
    } else {
        switch (pg) {
        case PG_ROWS: rows_step(p); break;
        case PG_ASK: ask_step(p); break;
        case PG_HOLD: if (p & (PMB_OK | PMB_BACK | PMB_START)) out = DS_START; break;
        case PG_OTHER: if (p & (PMB_OK | PMB_BACK | PMB_START)) tap(0x78, 0xa8); break;
        }
    }
    set_pressed(slot, out);
}

/* ---- the title and the file select: the menu's own cursor ---- */

int title_state(int i) { return data_ov007_0210342c ? data_ov007_0210342c->states[i]->currentState : -1; }

void title_step(int slot, unsigned p)
{
    enum { TOP_MAIN = 0, TOP_FACE = 3, TOP_FILES = 5 };
    enum { SUB_FIRST_TOUCH = 11 };                  /* only without a save: the star waits to be touched before the logo */
    enum { AT_ADVENTURE = 0, AT_RECROOM = 2, AT_WRENCH = 7, AT_NOWHERE = 0xff };
    static unsigned short prev;
    static int wake, main_was;
    const int top = title_state(0), sub = title_state(1);
    const Ov007MenuState *cur = data_ov007_02103360 ? *(Ov007MenuState **)data_ov007_02103360 : 0;
    const int at = cur ? cur->currentState : -1;
    static int seen_top = -2, seen_sub = -2, seen_at = -2;
    if (top != seen_top || sub != seen_sub || at != seen_at) {
        TRACE("title page %d/%d cursor %d", top, sub, at);
        seen_top = top; seen_sub = sub; seen_at = at;
    }
    const int main = top == TOP_MAIN && sub == 0;
    const int files = top == TOP_FILES && sub != 0xb && sub != 0xc;
    unsigned short k = 0;

    if (main && !main_was) s_wait |= s_in & (PMB_OK | PMB_START | PMB_BACK);
    main_was = main;

    hal_padptr_screen(top == TOP_FACE ? PADPTR_FREE : PADPTR_AUTO);
    if (top == TOP_FACE) {                          /* faces to pull and a slate to draw on: the pen is all it knows */
        if ((p & (PMB_BACK | PMB_START)) && !s_quiet) tap(24, 167);     /* the head in the corner goes back to the title */
    } else if (top == TOP_MAIN && sub == SUB_FIRST_TOUCH) {
        if ((p & (PMB_OK | PMB_START)) && !s_quiet) tap(128, 96);       /* on the star (decomp func_ov007_020b0da0.cpp) */
    } else if (main && at == AT_WRENCH && (p & (PMB_OK | PMB_START))) {
        open_settings(2, SP_TAB_GENERAL);
    } else {
        if (held() & (PMB_OK | PMB_START)) k |= DS_A;
        if (held() & PMB_BACK) k |= DS_B;           /* back; from the main page the game itself goes to the faces with it */
        /* Directions go in as single frames, so the translation below holds for exactly the step it was made for. On the main page the
           cursor runs in a ring of three; the middle of it, VS, is stepped over. */
        unsigned d = p & DIRS;
        if (main && at == AT_ADVENTURE && (d & PMB_LEFT)) d = PMB_RIGHT;
        else if (main && at == AT_RECROOM && (d & PMB_RIGHT)) d = PMB_LEFT;
        if (d & PMB_UP) k |= DS_UP;
        if (d & PMB_DOWN) k |= DS_DOWN;
        if (d & PMB_LEFT) k |= DS_LEFT;
        if (d & PMB_RIGHT) k |= DS_RIGHT;
        /* The cursor sleeps until the first button. With a controller it is the only way around, so wake it as the page comes up. */
        if (s_ctrl && at == AT_NOWHERE && (main || files) && !k) {
            if (++wake >= 20) { k |= DS_SELECT; wake = 0; }
        } else {
            wake = 0;
        }
    }
    port_host_keys_set(k);                          /* the title reads this word too */
    *pad_held(slot) = k;
    set_pressed(slot, (unsigned short)(k & ~prev));
    prev = k;
}

/* ---- the star select: its own cursor, with the stick as a D-pad and no way to fall into the course with "back" ---- */

void starsel_step(int slot)
{
    static unsigned short prev;
    static int wake;
    const dScStarSel_c *g = (const dScStarSel_c *)port_scene_live_object();
    const unsigned h = held();
    unsigned short k = 0;
    if (h & PMB_UP) k |= DS_UP;
    if (h & PMB_DOWN) k |= DS_DOWN;
    if (h & PMB_LEFT) k |= DS_LEFT;
    if (h & PMB_RIGHT) k |= DS_RIGHT;
    if (h & (PMB_OK | PMB_START)) k |= DS_A;
    /* The first button only wakes the cursor. As on the title, a controller finds it awake: UP does nothing else while it sleeps. */
    if (!s_ctrl || !g || g->mCursorShown || k) wake = 0;
    else if (++wake >= 20) { k = DS_UP; wake = 0; }
    *pad_held(slot) = k;
    set_pressed(slot, (unsigned short)(k & ~prev));
    prev = k;
}

/* ---- game over: continue / quit ---- */

void gameover_step(int slot, unsigned p)
{
    dScGameOver_c *g = (dScGameOver_c *)port_scene_live_object();
    set_pressed(slot, 0);
    if (!g || g->mIntroPhase < 2 || g->mCursorState != 0 || s_quiet > 0) return;
    if (p & (PMB_OK | PMB_START)) {
        tap(0x80, g->mSelection ? 0x78 : 0x48);
        return;
    }
    const int to = p & PMB_UP ? 0 : p & PMB_DOWN ? 1 : g->mSelection;
    if (to != g->mSelection) func_02012790(SND_MOVE);
    if (to != g->mSelection || s_ctrl) {
        g->mSelection = (u8)to;
        g->UpdateButtonPalettes(0);
    }
}

/* ---- screens made of spots to touch: the arrow jumps from one to the next, and the confirm button is its pen ---- */

struct Spot { short x, y; };

void spots_step(const Spot *s, int n, unsigned p, int fresh)
{
    static Spot last;
    int x, y;
    const int on = hal_padptr_screen(PADPTR_SPOTS);
    if (fresh) last = s[0];
    if (fresh || !on || !hal_padptr_place_get(&x, &y)) {        /* also when it comes back after the mouse or the settings page */
        hal_padptr_place(last.x, last.y);
        return;
    }
    if (!(p & DIRS)) return;
    int best = -1, bs = 0;
    for (int i = 0; i < n; ++i) {
        const int dx = s[i].x - x, dy = s[i].y - y;
        const int along = p & PMB_RIGHT ? dx : p & PMB_LEFT ? -dx : p & PMB_DOWN ? dy : -dy;
        int across = p & (PMB_LEFT | PMB_RIGHT) ? dy : dx;
        if (across < 0) across = -across;
        if (along < 8) continue;
        const int score = along + 2 * across;
        if (best < 0 || score < bs) { best = i; bs = score; }
    }
    if (best < 0) return;
    last = s[best];
    hal_padptr_place(last.x, last.y);
    func_02012790(SND_MOVE);
    TRACE("spot %d at %d,%d", best, last.x, last.y);
}

void recroom_step(int slot, unsigned p, int fresh)
{
    Spot s[12];
    int n = 0;
    void *self = port_scene_live_object();
    set_pressed(slot, 0);                             /* any button is a refusal beep here */
    if (gMgMenuPage == 0) {
        for (int r = 0; r < 2; ++r)
            for (int c = 0; c < 3; ++c) s[n++] = {(short)(0x58 + c * 0x30), (short)(0x3c + r * 0x48)};
        if (self && MiniGm_HasSecondPage(self)) s[n++] = {0xe8, 0x60};
    } else {
        for (int c = 0; c < 3; ++c) s[n++] = {(short)(0x78 + c * 0x30), 0x5c};
        s[n++] = {0x48, 0x60};
    }
    for (int i = 0; i < 4; ++i) s[n++] = {0x18, (short)(0x18 + i * 0x30)};      /* the four groups */
    s[n++] = {0xe8, 0xa0};                            /* exit */
    if ((p & PMB_BACK) && !s_quiet) tap(0xe8, 0xa0);
    else spots_step(s, n, p, fresh);
}

/* Playing, the pointer is the pen, and "back" or START opens the minigame's own menu. In that menu only the pen counts. */
void minigame_step(int slot)
{
    static const Spot menu[3] = {{0x80, 0x30}, {0x80, 0x60}, {0x80, 0x90}};     /* go on, quit, options */
    static const Spot panel[5] = {{0xf4, 0x38}, {0x64, 0x38}, {0x8c, 0x68}, {0xcc, 0x68}, {0x80, 0xa8}};     /* sound, light, back */
    const dScMgBase_c *g = gMgScene;
    if (!g || !g->mMenuOpen) {
        enter(SCENE_MG_FIRST);
        hal_padptr_screen(PADPTR_AUTO);
        return;
    }
    const int options = g->mTouchOptions.mActive != 0;
    const int fresh = enter(SCENE_MG_FIRST | (options ? 0x2000 : 0x1000));
    const unsigned p = presses();
    if (options && (p & (PMB_BACK | PMB_START)) && !s_quiet) {
        tap(0x80, 0xa8);                              /* back to the menu; the game would close both */
        set_pressed(slot, 0);
        return;
    }
    set_pressed(slot, options ? 0 : (unsigned short)(*pad_pressed(slot) & ~DS_DIRS));      /* a direction is a refusal beep here */
    if (options) spots_step(panel, 5, p, fresh);
    else spots_step(menu, 3, p, fresh);
}

}  // namespace

extern "C" void *port_scene_live_minigame(void) { return gMgScene; }        /* for port_scene_live_id (hal/scene_boot.cpp) */

extern "C" int hal_padmenu_title_main(void)
{
    return port_scene_live_id() == SCENE_TITLE && title_state(0) == 0 && title_state(1) == 0 &&
           data_ov007_0210342c->states[1]->requestedState == -1;
}

extern "C" int hal_padmenu_pause_main(void)
{
    return port_scene_live_id() < 0 && !data_0209f20c && (sPauseState == 1 || sPauseState == 3) && stage_page() == PG_ROWS;
}

extern "C" void hal_padmenu_held(unsigned held_now, int controller)
{
    s_in = held_now;
    s_ctrl = controller;
    /* what the settings page was driven with is not a press for the menu under it */
    s_wait = settings_page_open() || settings_page_pending() ? held_now : s_wait & held_now;
}

extern "C" int hal_padmenu_touch(int *x, int *y)
{
    if (s_tn <= 0) return 0;
    --s_tn;
    *x = s_tx;
    *y = s_ty;
    return 1;
}

extern "C" void hal_padmenu_step(int slot)
{
    const int scene = port_scene_live_id();
    /* The DS's two other ways to play (the pen, or A B X Y as a left-handed D-pad) would take the D-pad out of the star select and out of
       questions in messages. A save from a cartridge can still ask for them. */
    if (data_0209caa0.file.controllerMode != 0) {
        TRACE("controller mode %d -> 0", data_0209caa0.file.controllerMode);
        SetControllerMode(0);
    }
    if (settings_page_open() || settings_page_pending()) {      /* the page reads the devices itself */
        hal_padptr_screen(PADPTR_NONE);
        if (scene >= 0) {
            *pad_held(slot) = 0;
            port_host_keys_set(0);
        }
        set_pressed(slot, 0);
        s_prev = 0;
        return;
    }
    if (scene < 0) {
        hal_padptr_screen(PADPTR_NONE);
        stage_step(slot);
        return;
    }
    if (scene >= SCENE_MG_FIRST && scene <= SCENE_MG_LAST) {
        minigame_step(slot);
    } else {
        const int fresh = enter(scene);
        const unsigned p = presses();
        if (scene != SCENE_TITLE && scene != SCENE_RECROOM) hal_padptr_screen(PADPTR_AUTO);
        switch (scene) {
        case SCENE_TITLE: title_step(slot, p); break;
        case SCENE_STARSEL: starsel_step(slot); break;
        case SCENE_RECROOM: recroom_step(slot, p, fresh); break;
        case SCENE_GAMEOVER: gameover_step(slot, p); break;
        }
    }
    if (s_quiet > 0) --s_quiet;
}
