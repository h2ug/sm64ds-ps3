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
void ps3_chip_dead(void);                 /* the chip does not answer: nothing waits for it any more */
void ps3_shutdown(void);                 /* picture, sound and pads off, in that order */

#endif
