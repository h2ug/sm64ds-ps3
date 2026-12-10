/* port/wasm/host_ps3/ps3.h -- between the PS3 host's own files. */
#ifndef PORT_WASM_PS3_H
#define PORT_WASM_PS3_H

#include <ppu-types.h>

/* main.c */
extern char g_ps3_dir[];                 /* the folder the program was started from */

/* mem.c: the console's memory for programs, in bytes */
void ps3_memory(u32 *total, u32 *free_now);

/* port_ps3.c */
void ps3_video_open(void);
void ps3_dialog(const char *text);       /* shows text until the player closes it */
void ps3_shutdown(void);                 /* picture, sound and pads off, in that order */

#endif
