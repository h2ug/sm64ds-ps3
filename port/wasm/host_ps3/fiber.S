/* port/wasm/host_ps3/fiber.S -- one processor thread, several stacks (main.c, fibers).
 *
 * void fiber_swap(uint64_t *from, uint64_t to);
 *   Puts everything a function must preserve on the running stack, notes its stack pointer
 *   in *from, takes the one in `to` and gets everything back from there: the call returns
 *   on the other stack, to whoever called fiber_swap there.
 *
 * void fiber_first(void);
 *   Where a new stack starts: calls the function whose descriptor is in r16 (main.c lays the
 *   first frame out so that fiber_swap loads it). It must not return.
 *
 * r14 and r15 hold the end of the module's memory and its stack pointer (w2c_ps3.h). They are
 * kept with the others, so every stack has its own.
 *
 * 64-bit PowerPC ELF v1: a function is a descriptor in .opd (code, TOC, environment); the
 * caller's frame holds the link and condition registers; r13 is the thread's own and stays. */

#define FRAME   608     /* keep in step with main.c, FiberFrame */
#define AT_R2   112
#define AT_R14  120
#define AT_F14  264
#define AT_VRS  408
#define AT_V20  416

	.section ".opd","aw"
	.align	3
	.globl	fiber_swap
fiber_swap:
	.quad	.fiber_swap, .TOC.@tocbase, 0
	.globl	fiber_first
fiber_first:
	.quad	.fiber_first, .TOC.@tocbase, 0

	.section ".text"
	.align	4
	.globl	.fiber_swap
	.type	.fiber_swap, @function
.fiber_swap:
	mflr	0
	mfcr	12
	std	0, 16(1)
	stw	12, 8(1)
	stdu	1, -FRAME(1)
	std	2, AT_R2(1)
	.irp	r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	std	\r, AT_R14+(\r-14)*8(1)
	stfd	\r, AT_F14+(\r-14)*8(1)
	.endr
	mfspr	0, 256
	stw	0, AT_VRS(1)
	li	5, AT_V20
	.irp	v, 20,21,22,23,24,25,26,27,28,29,30,31
	stvx	\v, 5, 1
	addi	5, 5, 16
	.endr

	std	1, 0(3)
	mr	1, 4

	ld	2, AT_R2(1)
	.irp	r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	ld	\r, AT_R14+(\r-14)*8(1)
	lfd	\r, AT_F14+(\r-14)*8(1)
	.endr
	lwz	0, AT_VRS(1)
	mtspr	256, 0
	li	5, AT_V20
	.irp	v, 20,21,22,23,24,25,26,27,28,29,30,31
	lvx	\v, 5, 1
	addi	5, 5, 16
	.endr
	addi	1, 1, FRAME
	ld	0, 16(1)
	lwz	12, 8(1)
	mtlr	0
	mtcrf	0xff, 12
	blr
	.size	.fiber_swap, . - .fiber_swap

	.align	4
	.globl	.fiber_first
	.type	.fiber_first, @function
.fiber_first:
	ld	0, 0(16)
	ld	2, 8(16)
	ld	11, 16(16)
	mtctr	0
	bctrl
	trap
	.size	.fiber_first, . - .fiber_first
