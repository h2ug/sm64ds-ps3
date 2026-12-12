/* port/wasm/host_ps3/ps3.h -- between the PS3 host's own files. */
#ifndef PORT_WASM_PS3_H
#define PORT_WASM_PS3_H

#include <ppu-types.h>

/* main.c */
extern char g_ps3_dir[];                 /* the folder the program was started from */

/* mem.c: the console's memory for programs, in bytes */
void ps3_memory(u32 *total, u32 *free_now);
u32 ps3_heap_mb(void);                   /* behind the program's data and heap, in MB */

/* rsx_gx.c */
void rsx_gx_report(void);

/* port_ps3.c */
struct _gcmCtxData *ps3_rsx(void);       /* the chip's command buffer, NULL without a screen */
int ps3_room(u32 words);                 /* makes room in it; 0: more than it holds */
void ps3_video_open(void);
void ps3_dialog(const char *text);       /* shows text until the player closes it */
double ps3_flip_wait(void);               /* waits for the last picture to be on the screen; the milliseconds it took */
void ps3_show_surface(u32 src_at, u32 pitch, u32 sw, u32 sh, s32 dx, s32 dy, s32 dw, s32 dh, int idle);   /* a picture in chip memory to the screen, and flips */
void ps3_row_copy(u32 *dst, u32 a, u32 n);   /* n pixels from the module's address a (they lie backwards) into dst */
void ps3_out_note(double waited);          /* the screen statistics: one more picture, this long waited */
int ps3_chip_gone(void);                   /* ps3_chip_dead was called */
void ps3_chip_dead(void);                 /* the chip does not answer: nothing waits for it any more */
void ps3_shutdown(void);                 /* picture, sound and pads off, in that order */

#endif
