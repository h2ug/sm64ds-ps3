/* port/wasm/host_ps3/ps3.h -- between the PS3 host's own files. */
#ifndef PORT_WASM_PS3_H
#define PORT_WASM_PS3_H

#include <ppu-types.h>

/* main.c */
extern char g_ps3_dir[];                 /* the folder the program was started from */
double host_slept_ms(void);              /* how long host_sleep_ns has slept in all (the game's pacing) */
void host_log_sync(void);                /* the log is on the disk */

/* mem.c: the console's memory for programs, in bytes */
void ps3_memory(u32 *total, u32 *free_now);
u32 ps3_heap_mb(void);                   /* behind the program's data and heap, in MB */

/* rsx_gx.c */
void rsx_gx_report(void);
enum { CLK_3D, CLK_COMPOSE, CLK_SCREEN, CLK_KINDS };
void rsx_clock_begin(int kind);          /* the chip notes its own time around a part of a picture (SM64_HOST_GPU_CLOCK=1) */
void rsx_clock_end(void);

/* port_ps3.c */
struct _gcmCtxData *ps3_rsx(void);       /* the chip's command buffer, NULL without a screen */
int ps3_room(u32 words);                 /* makes room in it; 0: more than it holds */
void ps3_video_open(void);
void ps3_dialog(const char *text);       /* shows text until the player closes it */
void ps3_page(const char *text, double seconds);   /* the same also in a test run; seconds > 0: closes by itself then */
u32 ps3_page_turn(const u32 *px, u32 w, u32 h);   /* a page outside the game (first.c): shows px (NULL: the last one again), returns the buttons held */
int ps3_closing(void);                   /* the system wants the program to end */
u32 ps3_sound_dry(void);                 /* blocks of sound that had nothing to play, so far */
double ps3_flip_wait(void);               /* waits until there is room for one more picture; the milliseconds it took */
enum { SHOW_IDLE = 1, SHOW_MORE = 2 };   /* the 3D engine drew it: wait for that first; another picture follows into the same screen */
void ps3_show_surface(u32 src_at, u32 pitch, u32 sw, u32 sh, s32 dx, s32 dy, s32 dw, s32 dh, int how);   /* a picture in chip memory to the screen, and flips */
void ps3_row_copy(u32 *dst, u32 a, u32 n);   /* n pixels from the module's address a (they lie backwards) into dst */
void ps3_out_note(double waited);          /* the screen statistics: one more picture, this long waited */
int ps3_chip_gone(void);                   /* ps3_chip_dead was called */
void ps3_chip_dead(void);                 /* the chip does not answer: nothing waits for it any more */
void ps3_shutdown(void);                 /* picture, sound and pads off, in that order */

/* speedtest.c */
int speed_on(void);                      /* this run is the speed test (SM64_HOST_SPEEDTEST) */
int speed_old(void);                     /* the picture being made is in a part that compares with the old way */
void speed_note(double waited);          /* a picture went out, after waiting so long for the display */
int speed_end(const char *why);          /* the page of numbers: log, USB stick, screen. 0: no speed test */

/* spu_pool.c: the SPUs. A job goes to all of them, each takes its part (spu/job.h). */
void ps3_spu_start(void);
int ps3_spu_count(void);   /* 0: there are none to use, do the work here */
void ps3_spu_run(u32 kernel, u32 arg, const void *job, u32 job_size);
int ps3_spu_wait(void);    /* 0: one did not answer */
/* a job left on its way, and the wait for it (0: it failed, or there is none). The parameters stay as they are until then. */
void ps3_spu_start_job(u32 kernel, const void *job, u32 job_size);
int ps3_spu_finish_job(u32 kernel);
void ps3_spu_stop(void);   /* before the program ends */

/* meter.c: how busy each processor is, for the on-screen meter (port_core_meter) */
enum { METER_MAIN, METER_RASTER, METER_SOUND, METER_THREADS };
#define METER_SPUS 5
#define METER_VALUES (METER_THREADS + METER_SPUS + 1)   /* the threads, the SPUs, the RSX */
void meter_wait_begin(void);             /* the main thread waits (sleeps, spins on an answer) from here */
void meter_wait_end(void);
void meter_work(int thread, u64 from, u64 to);   /* METER_RASTER or METER_SOUND worked from..to (timebase) */
void meter_spu(int spu, u64 ticks);      /* that SPU worked so long on the last job */
struct _gcmCtxData;
void meter_flush(struct _gcmCtxData *c); /* rsxFlushBuffer, with the chip's time stamps around the batch */
void meter_restart(struct _gcmCtxData *c);   /* what stands in the batch so far was no work (a wait for a swap): it counts from here */

#endif
