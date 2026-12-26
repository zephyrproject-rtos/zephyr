/*
 * Copyright (c) 2024 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/offsets.h>
#include <zephyr/arch/xtensa/cp_sharing.h>

#include <xtensa/config/core-isa.h>

#if defined(CONFIG_XTENSA_EAGER_CP_SHARING)
/*
 * Point A2 at the save area of coprocessor n in the BSA, rounded up to its
 * alignment, using A3 as scratch.
 */
.macro xtensa_cp_bsa_area offset, align
	addi a2, a1, (\offset + \align - 1)
	movi a3, ~(\align - 1)
	and a2, a2, a3
.endm

/*
 * Run the save or load macro op of a coprocessor on its save area in the BSA.
 * A3 is the only free temporary: the other registers hold live state, so
 * further temporaries are taken from A4 to A6 and preserved below the BSA.
 */
.macro xtensa_cp_eager op, ntmps, offset, align
	.if \ntmps > 4
	.error "Shared coprocessor needs more than four temporary registers"
	.endif
	xtensa_cp_bsa_area \offset, \align
	.if \ntmps > 1
	addi a1, a1, -16
	s32i a4, a1, 0
	s32i a5, a1, 4
	s32i a6, a1, 8
	\op a2 a3 a4 a5 a6
	l32i a4, a1, 0
	l32i a5, a1, 4
	l32i a6, a1, 8
	addi a1, a1, 16
	.else
	\op a2 a3 a3 a3 a3
	.endif
.endm

/*
 * Load the registers of the shared coprocessors from their buffers in the
 * BSA.
 *
 * Upon entry ...
 * A0 - return address (do not modify)
 * A1 - address of BSA (do not modify)
 * A2 - available for use
 * A3 - available for use
 */
.global _xtensa_cp_load
.align 4
_xtensa_cp_load:
#ifdef CONFIG_XTENSA_CP1_SHARING
	xtensa_cp_eager xchal_cp1_load, XCHAL_CP1_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp1_OFFSET, XCHAL_CP1_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP2_SHARING
	xtensa_cp_eager xchal_cp2_load, XCHAL_CP2_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp2_OFFSET, XCHAL_CP2_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP3_SHARING
	xtensa_cp_eager xchal_cp3_load, XCHAL_CP3_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp3_OFFSET, XCHAL_CP3_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP4_SHARING
	xtensa_cp_eager xchal_cp4_load, XCHAL_CP4_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp4_OFFSET, XCHAL_CP4_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP5_SHARING
	xtensa_cp_eager xchal_cp5_load, XCHAL_CP5_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp5_OFFSET, XCHAL_CP5_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP6_SHARING
	xtensa_cp_eager xchal_cp6_load, XCHAL_CP6_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp6_OFFSET, XCHAL_CP6_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP7_SHARING
	xtensa_cp_eager xchal_cp7_load, XCHAL_CP7_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp7_OFFSET, XCHAL_CP7_SA_ALIGN
#endif
	ret

/*
 * Save the registers of the shared coprocessors into their buffers in the
 * BSA.
 *
 * A0 - return address (do not modify)
 * A1 - address of BSA (do not modify)
 * A2 - available for use
 * A3 - available for use
 */
.global _xtensa_cp_save
.align 4
_xtensa_cp_save:
#ifdef CONFIG_XTENSA_CP1_SHARING
	xtensa_cp_eager xchal_cp1_store, XCHAL_CP1_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp1_OFFSET, XCHAL_CP1_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP2_SHARING
	xtensa_cp_eager xchal_cp2_store, XCHAL_CP2_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp2_OFFSET, XCHAL_CP2_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP3_SHARING
	xtensa_cp_eager xchal_cp3_store, XCHAL_CP3_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp3_OFFSET, XCHAL_CP3_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP4_SHARING
	xtensa_cp_eager xchal_cp4_store, XCHAL_CP4_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp4_OFFSET, XCHAL_CP4_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP5_SHARING
	xtensa_cp_eager xchal_cp5_store, XCHAL_CP5_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp5_OFFSET, XCHAL_CP5_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP6_SHARING
	xtensa_cp_eager xchal_cp6_store, XCHAL_CP6_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp6_OFFSET, XCHAL_CP6_SA_ALIGN
#endif
#ifdef CONFIG_XTENSA_CP7_SHARING
	xtensa_cp_eager xchal_cp7_store, XCHAL_CP7_NUM_ATMPS, \
		___xtensa_irq_bsa_t_cp7_OFFSET, XCHAL_CP7_SA_ALIGN
#endif
	ret
#elif defined(CONFIG_XTENSA_LAZY_CP_SHARING)
/*
 * Run the save or load macro op of coprocessor n on the buffer in A2, with A3
 * to A6 as its temporaries. With more than one shared coprocessor, do so and
 * return only if n is the coprocessor number in A3.
 */
.macro xtensa_cp_lazy op, n, ntmps
	.if \ntmps > 4
	.error "Shared coprocessor needs more than four temporary registers"
	.endif
	.if XTENSA_CP_MASK & (XTENSA_CP_MASK - 1)
	bnei a3, \n, 1f
	.endif
	\op a2 a3 a4 a5 a6
	.if XTENSA_CP_MASK & (XTENSA_CP_MASK - 1)
	retw
1:
	.endif
.endm

/*
 * Load the registers of a coprocessor from its buffer in the k_thread
 * structure.
 *
 * A2 - address of the buffer
 * A3 - coprocessor number
 */
.global xtensa_lazy_cp_load
.align 4
xtensa_lazy_cp_load:
	entry a1, 32
	/* Spill registers onto stack, masking interrupts during the spill */
	rsil a5, XCHAL_EXCM_LEVEL
	mov a4, a0
	call0 xtensa_spill_reg_windows
	mov a0, a4
	wsr.ps a5
	rsync

#ifdef CONFIG_XTENSA_CP1_SHARING
	xtensa_cp_lazy xchal_cp1_load, 1, XCHAL_CP1_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP2_SHARING
	xtensa_cp_lazy xchal_cp2_load, 2, XCHAL_CP2_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP3_SHARING
	xtensa_cp_lazy xchal_cp3_load, 3, XCHAL_CP3_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP4_SHARING
	xtensa_cp_lazy xchal_cp4_load, 4, XCHAL_CP4_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP5_SHARING
	xtensa_cp_lazy xchal_cp5_load, 5, XCHAL_CP5_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP6_SHARING
	xtensa_cp_lazy xchal_cp6_load, 6, XCHAL_CP6_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP7_SHARING
	xtensa_cp_lazy xchal_cp7_load, 7, XCHAL_CP7_NUM_ATMPS
#endif
	retw

/*
 * Save the registers of a coprocessor to its buffer in the k_thread
 * structure.
 *
 * A2 - address of the buffer
 * A3 - coprocessor number
 */
.global xtensa_lazy_cp_save
.align 4
xtensa_lazy_cp_save:
	entry a1, 32
	/* Spill registers onto stack, masking interrupts during the spill */
	rsil a5, XCHAL_EXCM_LEVEL
	mov a4, a0
	call0 xtensa_spill_reg_windows
	mov a0, a4
	wsr.ps a5
	rsync

#ifdef CONFIG_XTENSA_CP1_SHARING
	xtensa_cp_lazy xchal_cp1_store, 1, XCHAL_CP1_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP2_SHARING
	xtensa_cp_lazy xchal_cp2_store, 2, XCHAL_CP2_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP3_SHARING
	xtensa_cp_lazy xchal_cp3_store, 3, XCHAL_CP3_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP4_SHARING
	xtensa_cp_lazy xchal_cp4_store, 4, XCHAL_CP4_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP5_SHARING
	xtensa_cp_lazy xchal_cp5_store, 5, XCHAL_CP5_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP6_SHARING
	xtensa_cp_lazy xchal_cp6_store, 6, XCHAL_CP6_NUM_ATMPS
#endif
#ifdef CONFIG_XTENSA_CP7_SHARING
	xtensa_cp_lazy xchal_cp7_store, 7, XCHAL_CP7_NUM_ATMPS
#endif
	retw
#endif
