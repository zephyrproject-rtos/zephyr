/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <xtensa/coreasm.h>
#include <xtensa/hal-core-state.h>
#include <xtensa_s2ram.h>

/*
 * Entered by jump from xthal_core_save() once the context is saved, without
 * a frame of its own, in the register window of xthal_core_save().
 */
	.text
	.align	4
	.global	xtensa_s2ram_entry
	.type	xtensa_s2ram_entry, @function
xtensa_s2ram_entry:
	/*
	 * Mark the saved context valid only now that it is complete, and write
	 * the mark back: the reset vector reads it with the cache disabled.
	 */
	movi	a4, xtensa_s2ram_area
	movi	a5, XTENSA_S2RAM_MAGIC
	s32i	a5, a4, XTENSA_S2RAM_MAGIC_OFFSET
#if XCHAL_DCACHE_SIZE > 0 && XCHAL_DCACHE_IS_WRITEBACK
	dhwb	a4, XTENSA_S2RAM_MAGIC_OFFSET
	memw
#endif

	/* Power off; system_off() returns only if the power-off did not happen */
	l32i	a5, a4, XTENSA_S2RAM_SYSTEM_OFF_OFFSET
	callx8	a5

	/* The power-off was refused: a3 = saved core state */
	movi	a3, xtensa_s2ram_area + XTENSA_S2RAM_CORE_STATE_OFFSET

#if XCHAL_HAVE_WINDOWED && XCHAL_HAVE_XEA2
	/*
	 * A window overflow in system_off() can overwrite the caller's base save
	 * area, the 16 bytes below the saved a1. Copy the saved caller registers
	 * back there, as xthal_core_restore() does on resume.
	 */
	l32i	a4, a3, CS_SA_caller_regs_saved
	beqz	a4, 1f
	l32i	a1, a3, CS_SA_areg + 4
	addi	a4, a1, -16
	l32i	a5, a3, CS_SA_caller_regs
	l32i	a6, a3, CS_SA_caller_regs + 4
	s32i	a5, a4, 0
	s32i	a6, a4, 4
	l32i	a5, a3, CS_SA_caller_regs + 8
	l32i	a6, a3, CS_SA_caller_regs + 12
	s32i	a5, a4, 8
	s32i	a6, a4, 12
1:
#endif

	/*
	 * Return 1 from xthal_core_save(): its restore label reloads a0, a1 and
	 * PS from the save area and returns to its caller.
	 */
	l32i	a0, a3, CS_SA_restore_label
	movi	a2, 1
	ret
	.size	xtensa_s2ram_entry, . - xtensa_s2ram_entry
