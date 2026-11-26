/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <zephyr/kernel.h>
#include <zephyr/debug/coredump.h>
#include <zephyr/arch/hexagon/exception.h>
#include <zephyr/arch/hexagon/thread.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/sys/util.h>

#define ARCH_HDR_VER 1

/* The arch block is the ESF as is: r0-r31, pc, event_type, g0-g3. */
BUILD_ASSERT(sizeof(struct arch_esf) == 38 * sizeof(uint32_t));
BUILD_ASSERT(offsetof(struct arch_esf, pc) == 32 * sizeof(uint32_t));
BUILD_ASSERT(offsetof(struct arch_esf, event_info) == 34 * sizeof(uint32_t));

#ifdef CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP
static uintptr_t hexagon_fault_sp;
#endif

void arch_coredump_info_dump(const struct arch_esf *esf)
{
	struct coredump_arch_hdr_t hdr = {
		.id = COREDUMP_ARCH_HDR_ID,
		.hdr_version = ARCH_HDR_VER,
		.num_bytes = sizeof(*esf),
	};

	if (esf == NULL) {
		return;
	}

#ifdef CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP
	hexagon_fault_sp = esf->r29_sp;
#endif

	coredump_buffer_output((uint8_t *)&hdr, sizeof(hdr));
	coredump_buffer_output((uint8_t *)esf, sizeof(*esf));
}

uint16_t arch_coredump_tgt_code_get(void)
{
	return COREDUMP_TGT_HEXAGON;
}

#ifdef CONFIG_DEBUG_COREDUMP_THREAD_STACK_TOP
uintptr_t arch_coredump_stack_ptr_get(const struct k_thread *thread)
{
	uintptr_t start;
	uintptr_t sp;
	size_t size;

	if (thread == NULL) {
		return 0U;
	}

	start = thread->stack_info.start;
	size = thread->stack_info.size;
	if (start > UINTPTR_MAX - size) {
		return start;
	}

	if (thread == _current) {
		sp = hexagon_fault_sp;
	} else {
		sp = (uintptr_t)thread->switch_handle;
	}

	/* sp == start + size is an empty stack, not an overflow. */
	if (sp < start || sp - start > size) {
		return start;
	}

	return sp;
}
#endif

#ifdef CONFIG_DEBUG_COREDUMP_DUMP_THREAD_PRIV_STACK
void arch_coredump_priv_stack_dump(struct k_thread *thread)
{
	uintptr_t start_addr;
	uintptr_t end_addr;

	if (thread == NULL) {
		return;
	}

	start_addr = (uintptr_t)thread->arch.priv_stack;
	if (start_addr > UINTPTR_MAX - sizeof(thread->arch.priv_stack)) {
		return;
	}

	end_addr = start_addr + sizeof(thread->arch.priv_stack);
	if (end_addr == start_addr) {
		return;
	}

	coredump_memory_dump(start_addr, end_addr);
}
#endif
