/*
 * Copyright (c) 2017, Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_ARCH_XTENSA_INCLUDE_XTENSA_ASM2_CONTEXT_H_
#define ZEPHYR_ARCH_XTENSA_INCLUDE_XTENSA_ASM2_CONTEXT_H_

#if defined(__XT_CLANG__)
#include <xtensa/xtensa-types.h>
#endif

#include <xtensa/corebits.h>
#include <xtensa/config/core-isa.h>
#include <xtensa/config/tie.h>
#include <zephyr/arch/xtensa/cp_sharing.h>

/*
 * Stack frame layout for a saved processor context, in memory order,
 * high to low address:
 *
 * SP-0 <-- Interrupted stack pointer points here
 *
 * SP-4   Caller A3 spill slot \
 * SP-8   Caller A2 spill slot |
 * SP-12  Caller A1 spill slot + (Part of ABI standard)
 * SP-16  Caller A0 spill slot /
 *
 * SP-20  Saved A3
 * SP-24  Saved A2
 * SP-28  Unused (not "Saved A1" because the SP is saved externally as a handle)
 * SP-32  Saved A0
 *
 * SP-36  Saved PC (address to jump to following restore)
 * SP-40  Saved/interrupted PS special register
 *
 * SP-44  Saved SAR special register
 *
 * - Saved LBEG special register (if loops enabled)
 * - Saved LEND special register (if loops enabled)
 * - Saved LCOUNT special register (if loops enabled)
 *
 * - Saved EXCVADDR special register
 * - Saved EXCCAUSE special register
 *
 * - Saved BR special register (if booleans enabled)
 *
 * - Saved SCOMPARE special register (if S32C1I enabled)
 *
 * - Saved THREADPTR special register (if processor has thread pointer)
 *
 * - Coprocessor save area (if CONFIG_XTENSA_EAGER_CP_SHARING enabled)
 *
 * - 18 FPU registers (if FPU is present and CONFIG_FPU_SHARING enabled)
 *
 * - Padding to keep the frame size a multiple of 16 bytes
 *
 *       (The above fixed-size region is known as the "base save area" in the
 *        code below.  The variable-size parts are at its low end, so the
 *        fields from SP-4 to SP-44 are at fixed offsets from the
 *        interrupted stack pointer in every configuration.)
 *
 * - Saved A7 \
 * - Saved A6 |
 * - Saved A5 +- If not in-use by another frame
 * - Saved A4 /
 *
 * - Saved A11 \
 * - Saved A10 |
 * - Saved A9  +- If not in-use by another frame
 * - Saved A8  /
 *
 * - Saved A15 \
 * - Saved A14 |
 * - Saved A13 +- If not in-use by another frame
 * - Saved A12 /
 *
 * - Saved intermediate stack pointer (points to the low end of the base
 *   save area).  The pointer to this value
 *   (i.e. the final stack pointer) is stored externally as the
 *   "restore handle" in the thread context.
 *
 * Essentially, you can recover a pointer to the BSA by loading *SP.
 * Adding the fixed BSA size to that gets you back to the
 * original/interrupted stack pointer.
 */

#ifndef __ASSEMBLER__

#include <stddef.h>
#include <stdint.h>
#include <zephyr/toolchain.h>

/* Stack needs to aligned on 16-bytes as mentioned on Xtensa ISA.
 * So we pad _xtensa_irq_bsa_t to achieve that. The following
 * are see how much space is taken depending on features enabled.
 */

#if XCHAL_HAVE_FP && defined(CONFIG_CPU_HAS_FPU) && defined(CONFIG_FPU_SHARING)
# define _BSA_PADDING_FPU		(sizeof(uintptr_t) * 18U)
#else
# define _BSA_PADDING_FPU		(0)
#endif

#if defined(CONFIG_XTENSA_EAGER_CP_SHARING)
# define _BSA_PADDING_CP		(XTENSA_CP_SA_SIZE + XTENSA_CP_SA_ALIGN)
#else
# define _BSA_PADDING_CP		(0)
#endif

#if XCHAL_HAVE_THREADPTR
# define _BSA_PADDING_THREADPTR		(sizeof(uintptr_t))
#else
# define _BSA_PADDING_THREADPTR		(0)
#endif

#if XCHAL_HAVE_S32C1I
# define _BSA_PADDING_S32C1I		(sizeof(uintptr_t))
#else
# define _BSA_PADDING_S32C1I		(0)
#endif

#if XCHAL_HAVE_BOOLEANS
# define _BSA_PADDING_BOOLEANS		(sizeof(uintptr_t))
#else
# define _BSA_PADDING_BOOLEANS		(0)
#endif

#if XCHAL_HAVE_LOOPS
# define _BSA_PADDING_LOOPS		(sizeof(uintptr_t) * 3U)
#else
# define _BSA_PADDING_LOOPS		(0)
#endif

/* Must have fields regardless of features. */
#define _BSA_PADDING_COMMON		(sizeof(uintptr_t) * 13U)

/* Raw size by adding up all the above. */
#define _BSA_PADDING_BASE_SIZE		\
	(_BSA_PADDING_FPU + \
	 _BSA_PADDING_CP + \
	 _BSA_PADDING_THREADPTR + \
	 _BSA_PADDING_S32C1I + \
	 _BSA_PADDING_BOOLEANS + \
	 _BSA_PADDING_LOOPS + \
	 _BSA_PADDING_COMMON)

/* Each stack frame always has a pointer to BSA so we add
 * that (+4) to the BSA size before padding the BSA to have
 * size aligned on 16 bytes. Each group of high registers to
 * be saved (totally 3 groups) consists of 4 registers which
 * are 16 bytes already. So each type of stack frame
 * (A[3, 7, 11, 15]) do not need any further padding as long
 * as the BSA struct is of correct size.
 */
#define _BSA_PADDING_PADDED_SIZE	\
	((((_BSA_PADDING_BASE_SIZE + 4) + 15) / 16 * 16) - 4)

/* How many extra bytes needed. */
#define _BSA_PADDING_NEEDED		\
	(_BSA_PADDING_PADDED_SIZE - _BSA_PADDING_BASE_SIZE)

/**
 * Base Save Area (BSA) during interrupt.
 *
 * This saves the registers during interrupt entrance
 * so they can be restored later.
 *
 * Note that only A0-A3 are saved here. High registers
 * are saved after the BSA.
 */
struct xtensa_irq_base_save_area {
	uintptr_t padding[_BSA_PADDING_NEEDED / sizeof(uintptr_t)];

#if XCHAL_HAVE_FP && defined(CONFIG_CPU_HAS_FPU) && defined(CONFIG_FPU_SHARING)
	uintptr_t fcr;
	uintptr_t fsr;
	uintptr_t fpu0;
	uintptr_t fpu1;
	uintptr_t fpu2;
	uintptr_t fpu3;
	uintptr_t fpu4;
	uintptr_t fpu5;
	uintptr_t fpu6;
	uintptr_t fpu7;
	uintptr_t fpu8;
	uintptr_t fpu9;
	uintptr_t fpu10;
	uintptr_t fpu11;
	uintptr_t fpu12;
	uintptr_t fpu13;
	uintptr_t fpu14;
	uintptr_t fpu15;
#endif

#if defined(CONFIG_XTENSA_EAGER_CP_SHARING)

	/*
	 * Carve space for the registers of the shared coprocessor. Carve
	 * additional space to manage alignment at run-time as we can not
	 * yet guarantee the alignment of the BSA.
	 */

	uint8_t  cp[XTENSA_CP_SA_SIZE + XTENSA_CP_SA_ALIGN];
#endif

#if XCHAL_HAVE_THREADPTR
	uintptr_t threadptr;
#endif

#if XCHAL_HAVE_S32C1I
	uintptr_t scompare1;
#endif

#if XCHAL_HAVE_BOOLEANS
	uintptr_t br;
#endif

	uintptr_t exccause;
	uintptr_t excvaddr;

#if XCHAL_HAVE_LOOPS
	uintptr_t lcount;
	uintptr_t lend;
	uintptr_t lbeg;
#endif

	uintptr_t sar;
	uintptr_t ps;
	uintptr_t pc;
	uintptr_t a0;
	uintptr_t scratch;
	uintptr_t a2;
	uintptr_t a3;

	uintptr_t caller_a0;
	uintptr_t caller_a1;
	uintptr_t caller_a2;
	uintptr_t caller_a3;
};

typedef struct xtensa_irq_base_save_area _xtensa_irq_bsa_t;

BUILD_ASSERT(sizeof(_xtensa_irq_bsa_t) - offsetof(_xtensa_irq_bsa_t, sar) == 44U,
	     "BSA fields from SAR upwards must be at fixed offsets from the top");

BUILD_ASSERT(sizeof(_xtensa_irq_bsa_t) <= 1024U,
	     "BSA fields must be in reach of l32i/s32i from the BSA base");

#undef _BSA_PADDING_NEEDED
#undef _BSA_PADDING_PADDED_SIZE
#undef _BSA_PADDING_BASE_SIZE
#undef _BSA_PADDING_COMMON
#undef _BSA_PADDING_LOOPS
#undef _BSA_PADDING_S32C1I
#undef _BSA_PADDING_THREADPTR
#undef _BSA_PADDING_CP
#undef _BSA_PADDING_FPU

/**
 * Register windows of a user thread, saved on entry from user mode.
 *
 * Placed at the top of the privileged stack of the thread, with the
 * BSA of the entry right below it. The quad of the interrupted
 * frame (A0-A3) is saved in the BSA. The other quads of the physical
 * register file are saved here, in order from WINDOWBASE + 1 upwards,
 * so they can be restored unchanged on return to user mode. Quads that
 * hold no live frame are not saved: their entries keep older values of
 * the user code, or zero, never values of the kernel.
 */
struct xtensa_user_windows {
	/** WINDOWBASE at entry. */
	uintptr_t windowbase;

	/** WINDOWSTART at entry. */
	uintptr_t windowstart;

	/** Interrupted user stack pointer (A1). */
	uintptr_t a1;

	/** Keeps the register array 16-byte aligned. */
	uintptr_t padding;

	/** Physical address registers, starting at quad WINDOWBASE + 1. */
	uintptr_t ar[XCHAL_NUM_AREGS - 4];
};

typedef struct xtensa_user_windows _xtensa_user_windows_t;

BUILD_ASSERT((sizeof(_xtensa_user_windows_t) % 16U) == 0U,
	     "User window save area must keep the stack 16-byte aligned");

/**
 * Raw interrupt stack frame.
 *
 * This provides a raw interrupt stack frame to make it
 * easier to construct general purpose code in loops.
 * Avoid using this if possible.
 */
struct xtensa_irq_stack_frame_raw {
	_xtensa_irq_bsa_t *ptr_to_bsa;

	struct {
		uintptr_t r0;
		uintptr_t r1;
		uintptr_t r2;
		uintptr_t r3;
	} blks[3];
};

typedef struct xtensa_irq_stack_frame_raw _xtensa_irq_stack_frame_raw_t;

/**
 * Interrupt stack frame containing A0 - A15.
 */
struct xtensa_irq_stack_frame_a15 {
	_xtensa_irq_bsa_t *ptr_to_bsa;

	uintptr_t a12;
	uintptr_t a13;
	uintptr_t a14;
	uintptr_t a15;

	uintptr_t a8;
	uintptr_t a9;
	uintptr_t a10;
	uintptr_t a11;

	uintptr_t a4;
	uintptr_t a5;
	uintptr_t a6;
	uintptr_t a7;

	_xtensa_irq_bsa_t bsa;
};

typedef struct xtensa_irq_stack_frame_a15 _xtensa_irq_stack_frame_a15_t;

/**
 * Interrupt stack frame containing A0 - A11.
 */
struct xtensa_irq_stack_frame_a11 {
	_xtensa_irq_bsa_t *ptr_to_bsa;

	uintptr_t a8;
	uintptr_t a9;
	uintptr_t a10;
	uintptr_t a11;

	uintptr_t a4;
	uintptr_t a5;
	uintptr_t a6;
	uintptr_t a7;

	_xtensa_irq_bsa_t bsa;
};

typedef struct xtensa_irq_stack_frame_a11 _xtensa_irq_stack_frame_a11_t;

/**
 * Interrupt stack frame containing A0 - A7.
 */
struct xtensa_irq_stack_frame_a7 {
	_xtensa_irq_bsa_t *ptr_to_bsa;

	uintptr_t a4;
	uintptr_t a5;
	uintptr_t a6;
	uintptr_t a7;

	_xtensa_irq_bsa_t bsa;
};

typedef struct xtensa_irq_stack_frame_a7 _xtensa_irq_stack_frame_a7_t;

/**
 * Interrupt stack frame containing A0 - A3.
 */
struct xtensa_irq_stack_frame_a3 {
	_xtensa_irq_bsa_t *ptr_to_bsa;

	_xtensa_irq_bsa_t bsa;
};

typedef struct xtensa_irq_stack_frame_a3 _xtensa_irq_stack_frame_a3_t;

#endif /* __ASSEMBLER__ */

#endif /* ZEPHYR_ARCH_XTENSA_INCLUDE_XTENSA_ASM2_CONTEXT_H_ */
