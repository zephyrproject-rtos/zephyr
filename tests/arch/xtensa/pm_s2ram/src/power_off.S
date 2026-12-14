/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <xtensa/coreasm.h>
#include <xtensa/corebits.h>
#include <xtensa/config/core-isa.h>
#include <xtensa/config/specreg.h>

#define JUNK 0x5a5a5a5a

/*
 * Stand-in for a power cycle that keeps RAM, used as system_off(): put the
 * core registers in their reset state or fill them with junk, then enter the
 * reset vector. A resume works only if arch_pm_s2ram_suspend() saved and the
 * reset vector restores everything a real power-off loses.
 */
	.text
	.align	4
	.global	test_power_off
	.type	test_power_off, @function
test_power_off:
	/* Reset-state PS: no interrupts and no window exceptions from here on */
	movi	a2, PS_INTLEVEL(15) | PS_EXCM
	wsr	a2, PS
	rsync
	movi	a2, JUNK
	movi	a3, 0

	/* Special registers the context save must cover: junk or reset value */
	wsr	a2, SAR
#if XCHAL_HAVE_LOOPS
	wsr	a2, LBEG
	wsr	a2, LEND
	wsr	a3, LCOUNT
#endif
#if XCHAL_HAVE_THREADPTR
	wur.threadptr	a2
#endif
#if XCHAL_HAVE_S32C1I
	wsr.scompare1	a2
#endif
#if XCHAL_HAVE_BOOLEANS
	wsr.br	a2
#endif
	wsr	a2, EPC_1
	wsr	a2, EXCSAVE_1
	.irp	lvl, 2, 3, 4, 5, 6, 7
	.if	\lvl <= XCHAL_NUM_INTLEVELS + XCHAL_HAVE_NMI
	wsr	a2, EPC_1 + \lvl - 1
	wsr	a2, EPS_2 + \lvl - 2
	wsr	a2, EXCSAVE_1 + \lvl - 1
	.endif
	.endr
	.irp	n, 0, 1, 2, 3
	.if	\n < XCHAL_NUM_MISC_REGS
	wsr	a2, MISC_REG_0 + \n
	.endif
	.endr
#if XCHAL_HAVE_CCOUNT
	.irp	n, 0, 1, 2
	.if	\n < XCHAL_NUM_TIMERS
	wsr	a2, CCOMPARE_0 + \n
	.endif
	.endr
#endif
	wsr	a3, INTENABLE
	movi	a4, -1
	wsr	a4, INTCLEAR
#if XCHAL_HAVE_CP
	wsr.cpenable	a3
#endif
#if XCHAL_HAVE_VECBASE
	movi	a4, XCHAL_VECBASE_RESET_VADDR
	wsr.vecbase	a4
#endif
#if XCHAL_HAVE_MPU
	wsr.mpuenb	a3
#endif
	rsync

	/* All physical address registers: 16 per rotation, back to the start */
	.rept	XCHAL_NUM_AREGS / 16
	.irp	r, a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15
	movi	\r, JUNK
	.endr
	rotw	4
	.endr

	/* Reset-state register window, then the reset vector's entry point */
	movi	a2, 0
	wsr	a2, WINDOWBASE
	rsync
	movi	a2, 1
	wsr	a2, WINDOWSTART
	rsync
	movi	a0, __start
	jx	a0
	.size	test_power_off, . - test_power_off
