/* port/wasm/host_ps3/spu/spu_main.c -- what each SPU of the pool runs: wait for a signal, fetch the
   job, do it, say so. arg0 is this SPU's SpuSlot in main memory. */
#include <spu_intrinsics.h>
#include <spu_mfcio.h>

#include "job.h"
#include "kernel.h"

#define TAG 1
#define TAG_LATER 2   /* the puts nobody waits for at once */

uint8_t arena[ARENA_SIZE] __attribute__((aligned(128)));
static SpuCtl ctl __attribute__((aligned(128)));
static SpuDone done __attribute__((aligned(128)));

static void dma_wait_for(uint32_t tag)
{
    mfc_write_tag_mask(1u << tag);
    mfc_read_tag_status_all();
}
static void dma_wait(void) { dma_wait_for(TAG); }

/* A transfer of 16 bytes or more has to start and end on 16-byte lines; a shorter one is 1, 2, 4 or 8 bytes on
   its own boundary. A real SPU stops at anything else without a word (the emulator lets it pass), so the ends of an
   unaligned block go in the short sizes. At most 16 KB at a time. */
static void dma(uint8_t *ls, uint64_t ea, uint32_t size, uint32_t cmd)
{
    while (size) {
        const uint32_t at = (uint32_t)ea;
        uint32_t n;
        if ((at & 1) || size < 2) n = 1;
        else if ((at & 2) || size < 4) n = 2;
        else if ((at & 4) || size < 8) n = 4;
        else if ((at & 8) || size < 16) n = 8;
        else n = size > 16384 ? 16384 : size & ~15u;
        spu_mfcdma64(ls, mfc_ea2h(ea), mfc_ea2l(ea), n, TAG, cmd);
        ls += n; ea += n; size -= n;
    }
    dma_wait();
}

void dma_get(void *ls, uint64_t ea, uint32_t size) { dma((uint8_t *)ls, ea, size, MFC_GET_CMD); }
void dma_put(const void *ls, uint64_t ea, uint32_t size) { dma((uint8_t *)(uintptr_t)ls, ea, size, MFC_PUT_CMD); }
void dma_put_start(const void *ls, uint64_t ea, uint32_t size)
{
    spu_mfcdma64((void *)(uintptr_t)ls, mfc_ea2h(ea), mfc_ea2l(ea), size, TAG_LATER, MFC_PUT_CMD);
}
void dma_put_end(void) { dma_wait_for(TAG_LATER); }

int main(uint64_t slot_ea, uint64_t a1, uint64_t a2, uint64_t a3)
{
    (void)a1; (void)a2; (void)a3;
    for (;;) {
        const uint32_t seq = spu_read_signal1();   /* sleeps until the next job */
        const uint32_t t0 = spu_readch(SPU_RdDec);   /* counts down at the timebase's rate */
        mfc_get(&ctl, slot_ea, sizeof ctl, TAG, 0, 0);
        dma_wait();
        done.result = 0;
        switch (ctl.kernel) {
        case SPU_JOB_PING: done.result = ctl.arg + ctl.part; break;
        case SPU_JOB_MIX: mix_run(ctl.job_ea, ctl.job_size, ctl.part, ctl.parts); break;
        case SPU_JOB_SUB: sub_run(ctl.job_ea, ctl.part, ctl.parts); break;
        case SPU_JOB_BLIT: blit_run(ctl.job_ea, ctl.part, ctl.parts); break;
        case SPU_JOB_GEO:   /* work for one; its program comes into the arena, where build.py linked it for */
            if (ctl.part) break;
            dma_get(arena, ctl.geo, (ctl.geo_size + 15) & ~15u);
            spu_sync();
            ((void (*)(uint64_t))(uintptr_t)arena)(ctl.job_ea);
            break;
        }
        done.ticks = (uint32_t)(t0 - spu_readch(SPU_RdDec));
        done.done = seq;
        /* the fence: after everything the kernel put with this tag */
        mfc_putf(&done, slot_ea + sizeof(SpuCtl), sizeof done, TAG, 0, 0);
        dma_wait();
    }
    return 0;
}
