/*
 * Copyright (c) 2020 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "xtensa/corebits.h"
#include "xtensa_backtrace.h"
#include <zephyr/arch/xtensa/xtensa_ptr.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/arch/exception.h>

#include <xtensa_asm2_context.h>
#include <xtensa_internal.h>
#include <xtensa_stack.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

__weak bool xtensa_soc_stack_ptr_is_sane(uint32_t sp)
{
	return true;
}

__weak bool xtensa_soc_ptr_executable(const void *p)
{
	return true;
}

/* Default code region selector for the top two bits of a return address,
 * used when the faulting PC cannot be trusted to supply one.
 */
#define XTENSA_BACKTRACE_DEFAULT_PC_MASK 0x40000000

/**
 * @brief Convert a saved return address to the address of the call.
 *
 * Replaces the window increment in the top two bits of a return address
 * with the code region bits, then steps back to the calling instruction.
 *
 * @param pc Return address read from the stack.
 * @param mask Code region bits to use for the top two bits.
 * @param cause Exception cause of the fault.
 *
 * @return Address of the instruction before the return address.
 */
static inline uint32_t xtensa_cpu_process_stack_pc(uint32_t pc, uint32_t mask, int cause)
{
	if (pc & 0x80000000) {
		/* Top two bits of a0 (return address) specify window increment.
		 * Overwrite to map to address space.
		 */
		if (cause != EXCCAUSE_INSTR_PROHIBITED) {
			pc = (pc & 0x3fffffff) | mask;
		} else {
			pc = (pc & 0x3fffffff) | XTENSA_BACKTRACE_DEFAULT_PC_MASK;
		}
	}
	/* Minus 3 to get PC of previous instruction
	 * (i.e. instruction executed before return address)
	 */
	return pc - 3;
}

/**
 * @brief Check whether a stack pointer is valid.
 *
 * @param sp Stack pointer.
 *
 * @retval true Stack pointer is valid.
 * @retval false Stack pointer is invalid.
 */
static inline bool xtensa_stack_ptr_is_sane(uint32_t sp)
{
	bool valid;

	valid = xtensa_soc_stack_ptr_is_sane(sp);
	if (valid) {
		valid = !xtensa_is_outside_stack_bounds(sp, 0, UINT32_MAX);
	}

	return valid;
}

/**
 * @brief Check whether an address is executable.
 *
 * @param p Address to check.
 *
 * @retval true Address is executable.
 * @retval false Address is not executable.
 */
static inline bool xtensa_ptr_executable(const void *p)
{
	return xtensa_soc_ptr_executable(p);
}

bool xtensa_backtrace_get_next_frame(struct xtensa_backtrace_frame_t *frame)
{
	/* Do not continue backtrace when the base save area (4 words
	 * under the stack frame pointer) is not within the stack.
	 */
	if (xtensa_is_outside_stack_bounds((uintptr_t)frame->sp - 16U, 16U, UINT32_MAX)) {
		return false;
	}

	/* Use frame(i-1)'s BS area located below frame(i)'s
	 * sp to get frame(i-1)'s sp and frame(i-2)'s pc
	 */

	/* Base save area consists of 4 words under SP */
	char *base_save = (char *)frame->sp;

	frame->pc = frame->next_pc;
	/* If next_pc = 0, indicates frame(i-1) is the last
	 * frame on the stack
	 */
	frame->next_pc = *((uint32_t *)(base_save - 16));
	frame->sp =  *((uint32_t *)(base_save - 12));

	/* Return true if both sp and pc of frame(i-1) are sane,
	 * false otherwise
	 */
	return (xtensa_stack_ptr_is_sane(frame->sp) &&
		xtensa_ptr_executable(
			(void *)xtensa_cpu_process_stack_pc(frame->pc, frame->mask, frame->cause)));
}

int xtensa_backtrace_print(int depth, int *interrupted_stack)
{
	/* Check arguments */
	if (depth <= 0) {
		return -1;
	}

	_xtensa_irq_stack_frame_raw_t *frame = (void *)interrupted_stack;
	_xtensa_irq_bsa_t *bsa;

	/* Don't dump stack if the stack pointer is invalid as
	 * any frame elements obtained via de-referencing the
	 * frame pointer are probably also invalid. Or worse,
	 * cause another access violation.
	 */
	if (!xtensa_is_frame_pointer_valid(frame)) {
		return -1;
	}

	bsa = frame->ptr_to_bsa;

	/* An entry from user mode keeps the callers of the user code in the
	 * register file, not on the stack this walks.
	 */
	if (xtensa_user_windows_get(bsa) != NULL) {
		return -1;
	}

	/* Initialize stk_frame with first frame of stack */
	struct xtensa_backtrace_frame_t stk_frame;

	stk_frame.cause = bsa->exccause;
	stk_frame.mask = XTENSA_BACKTRACE_DEFAULT_PC_MASK;

	xtensa_backtrace_get_start(&(stk_frame.pc), &(stk_frame.sp), &(stk_frame.next_pc),
				   interrupted_stack);

	if (stk_frame.cause != EXCCAUSE_INSTR_PROHIBITED) {
		stk_frame.mask = stk_frame.pc & 0xc0000000;
	}
	EXCEPTION_DUMP("Backtrace:");
	EXCEPTION_DUMP("0x%08x:0x%08x",
		       xtensa_cpu_process_stack_pc(stk_frame.pc, stk_frame.mask, stk_frame.cause),
		       stk_frame.sp);

	/* Check if first frame is valid */
	bool corrupted = !(xtensa_stack_ptr_is_sane(stk_frame.sp) &&
			   (xtensa_ptr_executable((void *)xtensa_cpu_process_stack_pc(
				    stk_frame.pc, stk_frame.mask, stk_frame.cause)) ||
			    /* Ignore the first corrupted PC in case of InstrFetchProhibited */
			    stk_frame.cause == EXCCAUSE_INSTR_PROHIBITED));

	while (depth-- > 0 && stk_frame.next_pc != 0 && !corrupted) {
		/* Get previous stack frame */
		if (!xtensa_backtrace_get_next_frame(&stk_frame)) {
			corrupted = true;
		}
		EXCEPTION_DUMP(
			"0x%08x:0x%08x",
			xtensa_cpu_process_stack_pc(stk_frame.pc, stk_frame.mask, stk_frame.cause),
			stk_frame.sp);
	}

	/* Print backtrace termination marker */
	int ret = 0;

	if (corrupted) {
		EXCEPTION_DUMP("CORRUPTED");
		ret = -1;
	} else if (stk_frame.next_pc != 0) {    /* Backtrace continues */
		EXCEPTION_DUMP("CONTINUES");
	}

	return ret;
}
