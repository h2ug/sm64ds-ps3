/* port/wasm/host_ps3/spu/kernel.h -- what spu_main.c offers its kernels, and what they offer it. */
#ifndef SPU_KERNEL_H
#define SPU_KERNEL_H
#include <stdint.h>

/* any address and size; ls and ea have to agree in their low 4 bits; returns when done */
void dma_get(void *ls, uint64_t ea, uint32_t size);
void dma_put(const void *ls, uint64_t ea, uint32_t size);
/* a put that is not waited for: whole lines of 16 bytes on both sides, at most 16 KB, one at a time; dma_put_end waits for it */
void dma_put_start(const void *ls, uint64_t ea, uint32_t size);
void dma_put_end(void);

/* One buffer for the kernels' big tables: only one kernel runs at a time, and together they would not leave the
   256 KB of an SPU any stack (build.py checks what is left). */
#define ARENA_SIZE 0x20010u
extern uint8_t arena[ARENA_SIZE];

void mix_run(uint64_t job_ea, uint32_t job_size, uint32_t part, uint32_t parts);
void sub_run(uint64_t job_ea, uint32_t part, uint32_t parts);
void blit_run(uint64_t job_ea, uint32_t part, uint32_t parts);
#endif
