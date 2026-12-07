/*
 * Copyright (c) 2022, Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <xtensa_asm2.inc.S>
#include <zephyr/offsets.h>
#include <offsets_short.h>
#include <zephyr/syscall.h>
#include <zephyr/zsr.h>

#include <xtensa/config/core-isa.h>

#if (___xtensa_irq_bsa_t_SIZEOF + ___xtensa_user_windows_t_a1_OFFSET) > 1020
#error "User stack pointer slot out of reach of l32i/s32i from the BSA"
#endif

/* Store or load A4-A15 of the current window to or from consecutive
 * words of the user window save area, starting at word INDEX of its
 * register array.
 */
.macro USER_QUADS_STORE BASE, INDEX
	s32i a4, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * \INDEX)
	s32i a5, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 1))
	s32i a6, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 2))
	s32i a7, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 3))
.endm

.macro USER_QUADS_LOAD BASE, INDEX
	l32i a4, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * \INDEX)
	l32i a5, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 1))
	l32i a6, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 2))
	l32i a7, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 3))
.endm

.macro USER_QUADS3_STORE BASE, INDEX
	USER_QUADS_STORE \BASE, \INDEX
	s32i a8, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 4))
	s32i a9, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 5))
	s32i a10, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 6))
	s32i a11, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 7))
	s32i a12, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 8))
	s32i a13, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 9))
	s32i a14, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 10))
	s32i a15, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 11))
.endm

.macro USER_QUADS3_LOAD BASE, INDEX
	USER_QUADS_LOAD \BASE, \INDEX
	l32i a8, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 4))
	l32i a9, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 5))
	l32i a10, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 6))
	l32i a11, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 7))
	l32i a12, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 8))
	l32i a13, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 9))
	l32i a14, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 10))
	l32i a15, \BASE, (___xtensa_user_windows_t_ar_OFFSET + 4 * (\INDEX + 11))
.endm

/**
 *  syscall number     arg1, arg2, arg3, arg4, arg5, arg6
 *  --------------     ----------------------------------
 *  a2                 a6,   a3,   a4,   a5,   a8,   a9
 *
 **/
.pushsection .text.xtensa_do_syscall, "ax"
.global	xtensa_do_syscall
.align	4
xtensa_do_syscall:
#if XCHAL_HAVE_THREADPTR == 0
	wsr a2, ZSR_SYSCALL_SCRATCH
	rsync

	movi a0, xtensa_is_user_context_epc
	rsr.epc1 a2
	bne a0, a2, _not_checking_user_context

	addi a2, a2, 3
	wsr.epc1 a2

	movi a0, PS_RING_MASK
	rsr.ps a2
	and a2, a2, a0

	/* Need to set return to 1 if RING != 0,
	 * so we won't be leaking which ring we are in
	 * right now.
	 */
	beqz a2, _is_user_context_return

	movi a2, 1

_is_user_context_return:
	rsr a0, ZSR_A0SAVE

	rfe

_not_checking_user_context:
	rsr a2, ZSR_SYSCALL_SCRATCH
#endif

	/* Need to disable any interrupts while we are saving
	 * register content to avoid any interferences.
	 */
	rsil a0, 0xf

	/* Build the frame at the top of the privileged stack, below the
	 * save area of the user register windows. Nothing is read from
	 * or written to the user stack.
	 */
	rsr a0, ZSR_CPU
	l32i a0, a0, ___cpu_t_current_OFFSET
	l32i a0, a0, _thread_offset_to_psp

	addi a0, a0, -(___xtensa_user_windows_t_SIZEOF + ___xtensa_irq_bsa_t_SIZEOF)

	s32i a1, a0, (___xtensa_irq_bsa_t_SIZEOF + ___xtensa_user_windows_t_a1_OFFSET)
	s32i a2, a0, ___xtensa_irq_bsa_t_a2_OFFSET
	s32i a3, a0, ___xtensa_irq_bsa_t_a3_OFFSET
	rsr a2, ZSR_A0SAVE
	s32i a2, a0, ___xtensa_irq_bsa_t_a0_OFFSET
	rsr.ps a2
	movi a3, ~(PS_OWB_MASK | PS_EXCM_MASK | PS_INTLEVEL_MASK)
	and a2, a2, a3
	s32i a2, a0, ___xtensa_irq_bsa_t_ps_OFFSET

	/* Manipulate PC where we will return to after syscall.
	 * This is needed as syscall will stash the PC where
	 * the syscall instruction locates, instead of
	 * the instruction after it. We need to increment it to
	 * execute the next instruction when we return.
	 * The instruction size is 3 bytes, so lets just add it.
	 */
	rsr.epc1 a3
	addi a3, a3, 3
	s32i a3, a0, ___xtensa_irq_bsa_t_pc_OFFSET

	mov a1, a0

	/* Save the shift and loop registers while PS.EXCM is still set:
	 * ODD_REG_SAVE clears LCOUNT, which user code can set, before
	 * the loop-back can be taken in the kernel code below.  It also
	 * has to run before the register windows are saved, which
	 * clobbers SAR.
	 */
	ODD_REG_SAVE a0, a1

	/* Detach the register windows of the user code from the register
	 * file: save WINDOWBASE, WINDOWSTART and every quad but the
	 * current one (A0-A3) to the struct xtensa_user_windows above the
	 * BSA, then leave only the current frame in WINDOWSTART.  The
	 * frames of the user code are then neither spilled to nor
	 * reloaded from the user stack by the kernel, and are restored as
	 * they were by xtensa_user_return.
	 *
	 * The other quads are reached with ROTW 3, the pointer to the save
	 * area being passed in A12 of each window, which becomes A0 of the
	 * next one once A12-A15 have been saved.  A4-A6, A8 and A9 keep
	 * their syscall arguments.
	 */
	movi a0, ___xtensa_irq_bsa_t_SIZEOF
	add a0, a0, a1
	USER_QUADS3_STORE a0, 0

	rsr a10, WINDOWSTART
	s32i a10, a0, ___xtensa_user_windows_t_windowstart_OFFSET
	rsr a10, WINDOWBASE
	s32i a10, a0, ___xtensa_user_windows_t_windowbase_OFFSET
	ssl a10

	mov a12, a0
	rotw 3
	USER_QUADS3_STORE a0, 12
	mov a12, a0
	rotw 3
#if XCHAL_NUM_AREGS == 32
	USER_QUADS_STORE a0, 24
	rotw 2
#elif XCHAL_NUM_AREGS == 64
	USER_QUADS3_STORE a0, 24
	mov a12, a0
	rotw 3
	USER_QUADS3_STORE a0, 36
	mov a12, a0
	rotw 3
	USER_QUADS3_STORE a0, 48
	rotw 4
#else
#error Unrecognized XCHAL_NUM_AREGS
#endif

	/* WINDOWSTART = 1 << WINDOWBASE, SAR set from WINDOWBASE above */
	movi a10, 1
	sll a10, a10
	wsr a10, WINDOWSTART

	/* A4-A15 are in the user window save area already, so the frame
	 * holds no high registers, only the pointer to the BSA, which is
	 * also the ssf argument of the handler.  PS.EXCM stays set until
	 * the handler is called: WINDOWSTART holds the current frame only,
	 * so nothing below needs window exceptions.  A3, A7 and A10-A15
	 * are free.
	 */
	addi a13, a1, -4
	s32i a1, a13, 0

	l32i a2, a1, ___xtensa_irq_bsa_t_a2_OFFSET
#if XCHAL_HAVE_MINMAX && (K_SYSCALL_BAD == (K_SYSCALL_LIMIT - 1))
	/* Turn invalid ids into K_SYSCALL_BAD without a branch */
	movi a0, K_SYSCALL_BAD
	minu a2, a2, a0
#else
	movi a0, K_SYSCALL_LIMIT
	bltu a2, a0, _id_ok
	movi a2, K_SYSCALL_BAD
_id_ok:
#endif

	/* Find the function handler for the given syscall id. */
	movi a14, _k_syscall_table
	addx4 a2, a2, a14
	l32i a2, a2, 0

#if XCHAL_HAVE_THREADPTR
	/* Clear up the threadptr because it is used
	 * to check if a thread is running on user mode. Since
	 * we are in a interruption we don't want the system
	 * thinking it is possibly running in user mode.
	 */
#ifdef CONFIG_THREAD_LOCAL_STORAGE
	/* THREADPTR can be written by user code. Run the kernel with
	 * the TLS pointer of the thread instead, ODD_REG_RESTORE puts
	 * back the user value on exit.
	 */
	rsr a14, ZSR_CPU
	l32i a14, a14, ___cpu_t_current_OFFSET
	l32i a14, a14, ___thread_t_tls_OFFSET
	wur.THREADPTR a14

	movi a15, is_user_mode@tpoff
	add a14, a14, a15

	movi a15, 0
	s32i a15, a14, 0
#else
	movi a0, 0
	wur.THREADPTR a0
#endif
#endif /* XCHAL_HAVE_THREADPTR */

	/* Set syscall parameters by moving them into place before we do
	 * a call4 for the syscall function itself.
	 * arg1 = a6
	 * arg2 = a3 (clobbered above, so we need to reload it)
	 * arg3 = a4
	 * arg4 = a5
	 * arg5 = a8
	 * arg6 = a9
	 */
	mov a10, a8
	mov a11, a9
	mov a8, a4
	mov a9, a5
	l32i a7, a1, ___xtensa_irq_bsa_t_a3_OFFSET

	/* Stack frame pointer is the 7th argument to z_mrsh_*()
	 * as ssf, and must be put on stack to be consumed.
	 *
	 * The BSA size is 12 modulo 16, so the stack stays 16-byte
	 * aligned with the BSA pointer and this 16-byte frame below it.
	 */
	addi a1, a1, -20
	s32i a13, a1, 0

	/* Since we are unmasking EXCM, we need to set RING bits to kernel
	 * mode, otherwise we won't be able to run the exception handler in C.
	 */
	movi a0, PS_WOE|PS_CALLINC(0)|PS_UM|PS_INTLEVEL(0)
	wsr.ps a0
	rsync

	callx4 a2

_syscall_returned:
	/* Disable interrupts as we are restoring context, and set
	 * PS.EXCM before restoring the zero-overhead loop registers of
	 * the user code: it disables the loop-back, which would
	 * otherwise be taken at a LEND chosen by the user code in the
	 * kernel code up to the RFI.  Both are set by one write, the
	 * other fields are those of the kernel code running here.
	 */
	movi a0, PS_WOE|PS_UM|PS_EXCM|PS_INTLEVEL(0xf)
	wsr.ps a0
	rsync

	/* Pop the ssf frame and the pointer to the BSA, and copy the
	 * return value to the BSA, as registers will be clobbered when
	 * restoring the user register windows.  A1 is not 16-byte aligned
	 * any more, so this is done with interrupts masked.
	 */
	addi a1, a1, 20
	s32i a6, a1, ___xtensa_irq_bsa_t_a2_OFFSET

#if XCHAL_HAVE_THREADPTR
#ifdef CONFIG_THREAD_LOCAL_STORAGE
	/* THREADPTR still holds the TLS pointer of the thread loaded on
	 * entry, which every thread local access of the kernel relies on
	 * as well: context switches and interrupts save and restore it.
	 * The value of the user code is only restored below.
	 */
	rur.THREADPTR a3
	movi a0, is_user_mode@tpoff
	add a0, a3, a0
	movi a3, 1
	s32i a3, a0, 0
#endif
#endif /* XCHAL_HAVE_THREADPTR */

	/* EXCCAUSE is privileged, so it is not part of the state of the
	 * user code and is left as it is.
	 */
	ODD_REG_RESTORE a3, a1, RESTORE_EXCCAUSE=0

	l32i a3, a1, ___xtensa_irq_bsa_t_ps_OFFSET
	wsr.ZSR_EPS a3

	l32i a3, a1, ___xtensa_irq_bsa_t_pc_OFFSET
	wsr.ZSR_EPC a3

	/* Fall through to xtensa_user_return */

/*
 * xtensa_user_return
 *
 * Entered from the syscall exit above, to return to user mode from a
 * frame built at the top of the privileged stack by an entry from user
 * mode.
 * A1 points to the BSA, with the struct xtensa_user_windows right
 * above it.  Everything but A0-A3 and the register windows has been
 * restored, and ZSR_EPS/ZSR_EPC hold the PS/PC to return to.
 * Interrupts must be disabled and PS.EXCM set: window exceptions are
 * then off while WINDOWSTART describes the frames of the user code,
 * and ZSR_A0SAVE can keep the BSA pointer across the WINDOWBASE
 * change.
 *
 * WINDOWBASE, WINDOWSTART and the whole register file are restored
 * as they were on entry, so no value left by the kernel remains in
 * any address register.
 */
.global xtensa_user_return
.type xtensa_user_return, @function
xtensa_user_return:
	wsr a1, ZSR_A0SAVE
	l32i a0, a1, (___xtensa_irq_bsa_t_SIZEOF + ___xtensa_user_windows_t_windowstart_OFFSET)
	wsr a0, WINDOWSTART
	l32i a0, a1, (___xtensa_irq_bsa_t_SIZEOF + ___xtensa_user_windows_t_windowbase_OFFSET)
	wsr a0, WINDOWBASE
	rsync

	rsr a1, ZSR_A0SAVE
	movi a2, ___xtensa_irq_bsa_t_SIZEOF
	add a2, a2, a1
	mov a12, a2
	rotw 3
	mov a12, a0
	rotw 3
#if XCHAL_NUM_AREGS == 32
	USER_QUADS_LOAD a0, 24
#elif XCHAL_NUM_AREGS == 64
	mov a12, a0
	rotw 3
	mov a12, a0
	rotw 3
	USER_QUADS3_LOAD a0, 48
	rotw -3
	USER_QUADS3_LOAD a0, 36
	rotw -3
	USER_QUADS3_LOAD a0, 24
#else
#error Unrecognized XCHAL_NUM_AREGS
#endif
	rotw -3
	USER_QUADS3_LOAD a0, 12
	rotw -3
	USER_QUADS3_LOAD a2, 0

	l32i a0, a1, ___xtensa_irq_bsa_t_a0_OFFSET
	l32i a2, a1, ___xtensa_irq_bsa_t_a2_OFFSET
	l32i a3, a1, ___xtensa_irq_bsa_t_a3_OFFSET
	l32i a1, a1, (___xtensa_irq_bsa_t_SIZEOF + ___xtensa_user_windows_t_a1_OFFSET)

	rfi ZSR_RFI_LEVEL

.popsection

/* Clear A4-A7 or A4-A15 of the current window */
.macro CLEAR_A4_A7
	movi a4, 0
	movi a5, 0
	movi a6, 0
	movi a7, 0
.endm

.macro CLEAR_A4_A15
	CLEAR_A4_A7
	movi a8, 0
	movi a9, 0
	movi a10, 0
	movi a11, 0
	movi a12, 0
	movi a13, 0
	movi a14, 0
	movi a15, 0
.endm

/* FUNC_NORETURN void xtensa_userspace_enter(k_thread_entry_t user_entry,
 *					   void *p1, void *p2, void *p3,
 *					   uint32_t stack_end,
 *					   uint32_t stack_start)
 *
 * A one-way trip to userspace.
 */
.global xtensa_userspace_enter
.type xtensa_userspace_enter, @function
.align 4
xtensa_userspace_enter:
	/* Call entry to set a bit in the windowstart and
	 * do the rotation, but we are going to set our own
	 * stack.
	 */
	entry a1, 16

	/* Mask interrupts while the register file is cleared below.
	 * Clearing it rotates WINDOWBASE, so an interrupt taken in the
	 * middle of it would save its frame relative to the A1 of
	 * whichever register window is visible at that moment.
	 *
	 * Interrupts stay masked until the rfi below.
	 */
	rsil a0, 0xf

	/* The frames of the callers are never returned to: drop them from
	 * WINDOWSTART instead of spilling them to the stack, which is
	 * about to be erased and handed to user code.  The calls below
	 * then take no window overflow exception, and the registers of
	 * those frames are cleared before entering user mode.
	 */
	rsr a8, WINDOWBASE
	ssl a8
	movi a8, 1
	sll a8, a8
	wsr a8, WINDOWSTART
	rsync

	/* We have to switch to kernel stack before we erase user stack
	 * to avoid leak from previous context.
	 */
	mov a1, a7 /* stack start (low address) */

	rsr a0, ZSR_CPU
	l32i a0, a0, ___cpu_t_current_OFFSET

	addi a1, a1, -28
	s32i a0, a1, 24
	s32i a2, a1, 20
	s32i a3, a1, 16
	s32i a4, a1, 12
	s32i a5, a1, 8
	s32i a6, a1, 4
	s32i a7, a1, 0

	l32i a6, a1, 24
	call4 xtensa_user_stack_perms

	l32i a6, a1, 24
#ifdef CONFIG_XTENSA_MMU
#ifdef CONFIG_XTENSA_MMU_FLUSH_AUTOREFILL_DTLBS_ON_SWAP
	call4 xtensa_swap_update_page_tables
#else
	SWAP_PAGE_TABLE a6, a3, a7
#endif
#endif
#ifdef CONFIG_XTENSA_MPU
	call4 xtensa_mpu_thread_map_write
#endif

#if XCHAL_HAVE_THREADPTR
#ifdef CONFIG_THREAD_LOCAL_STORAGE
	rur.threadptr a3
	movi a0, is_user_mode@tpoff
	add a0, a3, a0
	movi a3, 1
	s32i a3, a0, 0
#else
	rsr a3, ZSR_CPU
	l32i a3, a3, ___cpu_t_current_OFFSET
	wur.THREADPTR a3
#endif
#endif /* XCHAL_HAVE_THREADPTR */

	/* Set now z_thread_entry parameters, we are simulating a call4
	 * call, so parameters start at a6, a7, ...
	 */
	l32i a6, a1, 20
	l32i a7, a1, 16
	l32i a8, a1, 12
	l32i a9, a1, 8

	/* Go back to user stack */
	l32i a1, a1, 4

	/* Disabling interrupts as we need to use ZSR_EPC and ZSR_EPS */
	rsil a0, 0xf

	movi a0, z_thread_entry
	wsr.ZSR_EPC a0

	/* Configuring PS register.
	 * We have to set callinc as well, since the called
	 * function will do "entry"
	 */
#ifdef CONFIG_XTENSA_MMU
	movi a0, PS_WOE|PS_CALLINC(1)|PS_UM|PS_RING(2)
#endif
#ifdef CONFIG_XTENSA_MPU
	/* MPU only has RING 0 and 1. */
	movi a0, PS_WOE|PS_CALLINC(1)|PS_UM|PS_RING(1)
#endif

	wsr.ZSR_EPS a0

	/* Clear every quad of the register file but the current one,
	 * reached with ROTW 3 as in SPILL_ALL_WINDOWS: the windows used
	 * never touch the current quad, whose WINDOWSTART bit would
	 * trigger a window overflow exception.
	 */
	rotw 3
	CLEAR_A4_A15
	rotw 3
#if XCHAL_NUM_AREGS == 32
	CLEAR_A4_A7
	rotw 2
#elif XCHAL_NUM_AREGS == 64
	CLEAR_A4_A15
	rotw 3
	CLEAR_A4_A15
	rotw 3
	CLEAR_A4_A15
	rotw 4
#else
#error Unrecognized XCHAL_NUM_AREGS
#endif

	/* Then every register of this window but the stack pointer and
	 * the arguments in A6-A9, so no value of the kernel is left in
	 * the register file.  A0 is cleared as there is no return from
	 * this function, and A4 becomes A0 of z_thread_entry, ending its
	 * call chain.
	 */
	movi a0, 0
	movi a2, 0
	movi a3, 0
	movi a4, 0
	movi a5, 0
	movi a10, 0
	movi a11, 0
	movi a12, 0
	movi a13, 0
	movi a14, 0
	movi a15, 0

	rfi ZSR_RFI_LEVEL

/*
 * size_t xtensa_user_string_nlen(const char *s, size_t maxsize, int *err_arg)
 */
.global xtensa_user_string_nlen
.type xtensa_user_string_nlen, @function
.align 4
xtensa_user_string_nlen:
	entry a1, 32

	/* error value, set to -1. */
	movi a5, -1
	s32i a5, a4, 0

	/* length count */
	xor a5, a5, a5

	/* This code might page fault */
strlen_loop:
.global xtensa_user_string_nlen_fault_start
xtensa_user_string_nlen_fault_start:
	l8ui a6, a2, 0 /* Current char */

.global xtensa_user_string_nlen_fault_end
xtensa_user_string_nlen_fault_end:
	beqz a6, strlen_done
	addi a5, a5, 1
	addi a2, a2, 1
	beq a5, a3, strlen_done
	j strlen_loop

strlen_done:
	/* Set return value */
	mov a2, a5

	/* Set error value to 0 since we succeeded */
	movi a5, 0x0
	s32i a5, a4, 0

	retw

.global xtensa_user_string_nlen_fixup
xtensa_user_string_nlen_fixup:
	/* Return number of valid characters after a fault */
	mov a2, a5

	retw
