/* pad_menus.h -- every menu of the game with a controller alone.

   The cartridge's menus were made for the stylus. Some have a button cursor of their own (the title, the file select, the star select),
   most only know START on whatever was touched last (the pause, the level-clear and game-over prompts), and some know nothing but the
   pen (the Rec Room, the minigames, the drawing page). This is the one place that gives all of them the same controls:

       D-pad or left stick   move
       jump button           confirm  (A; Cross on a PS3 pad)
       attack button         back     (B; Circle)
       START                 leave the pause / confirm
       right stick           the free pointer (hal/pad_pointer.h) where a screen has things to touch

   It adds no game logic. Where the game has a cursor, the buttons are translated into the ones it reads; everywhere else the choice is
   shown with the game's own highlight and confirmed with a touch on the spot a finger would have hit (hal_padmenu_touch, which
   hal/sub_screen.cpp's poll_touch reads beside the real pen).

   Two pages of the DS are replaced by the port's settings page: the pause's Controls (D-pad, pen or left-handed play: none of it means
   anything here, and two of the three choices take the D-pad out of other menus) and its Options. */
#ifndef HAL_PAD_MENUS_H
#define HAL_PAD_MENUS_H
#ifdef __cplusplus
extern "C" {
#endif

enum {
    PMB_UP = 0x01, PMB_DOWN = 0x02, PMB_LEFT = 0x04, PMB_RIGHT = 0x08,
    PMB_OK = 0x10, PMB_BACK = 0x20, PMB_START = 0x40
};

/* What is held down this frame, controller and keyboard together; controller = 1 while a controller answers. Once a frame in both window
   loops, before the pad pointer takes buttons away and before the settings page's frame. */
void hal_padmenu_held(unsigned held, int controller);

/* From the pad seam (hal/sub_screen.cpp): the game's pad words are written and nobody has read them yet. */
void hal_padmenu_step(int slot);

/* poll_touch's question: 1 while this module presses the touch screen, at DS bottom-screen pixel x, y. One call is one frame of pen. */
int hal_padmenu_touch(int *x, int *y);

/* 1 while the title's main page / the pause's first page takes input (the settings page's hooks ask) */
int hal_padmenu_title_main(void);
int hal_padmenu_pause_main(void);

#ifdef __cplusplus
}
#endif
#endif
