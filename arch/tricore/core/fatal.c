/*
 * SPDX-FileCopyrightText: Copyright (c) 2025 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdint.h>
#include <zephyr/fatal.h>
#include <zephyr/fatal_types.h>
#include <zephyr/sys/util.h>
#include <zephyr/arch/arch_interface.h>
#include <zephyr/arch/exception.h>
#include <zephyr/arch/tricore/exception.h>
#ifdef CONFIG_SYMTAB
#include <zephyr/debug/symtab.h>
#endif
#include <zephyr/logging/log.h>
#include "kernel_arch_data.h"
#include <kernel_arch_func.h>

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

static const char *const z_tricore_trap_cause_str(uint8_t trap_class, uint8_t tin)
{
	/* Trap description tables indexed by trap class and TIN.
	 * For classes where TIN numbering starts at 1, index 0 is reserved.
	 */
	static const char *const trap_class0_cause_str[] = {
		/* TIN 0 */ "Virtual Address Fill",
		/* TIN 1 */ "Virtual Address Protection",
	};

	static const char *const trap_class1_cause_str[] = {
		/* TIN 0 */ "Reserved",
		/* TIN 1 */ "Privileged Instruction",
		/* TIN 2 */ "Memory Protection Read",
		/* TIN 3 */ "Memory Protection Write",
		/* TIN 4 */ "Memory Protection Execute",
		/* TIN 5 */ "Memory Protection Peripheral Access",
		/* TIN 6 */ "Memory Protection Null Address",
		/* TIN 7 */ "Global Register Write Protection",
	};

	static const char *const trap_class2_cause_str[] = {
		/* TIN 0 */ "Reserved",
		/* TIN 1 */ "Illegal Opcode",
		/* TIN 2 */ "Unimplemented Opcode",
		/* TIN 3 */ "Invalid Operand specification",
		/* TIN 4 */ "Data Address Alignment",
		/* TIN 5 */ "Invalid Local Memory Address",
	};

	static const char *const trap_class3_cause_str[] = {
		/* TIN 0 */ "Reserved",
		/* TIN 1 */ "Free Context List Depletion (FCX = LCX)",
		/* TIN 2 */ "Call Depth Overflow (CALL with PSW.CDC.COUNT at maximum level)",
		/* TIN 3 */ "Call Depth Underflow (RET with PSW.CDC.COUNT == zero)",
		/* TIN 4 */ "Free Context List Underflow (FCX = 0)",
		/* TIN 5 */ "Call Stack Underflow (PCX = 0)",
		/* TIN 6 */ "Context Type (PCXI.UL wrong)",
		/* TIN 7 */ "Nesting Error: RFE with non-zero call depth",
	};

	static const char *const trap_class4_cause_str[] = {
		/* TIN 0 */ "Reserved",
		/* TIN 1 */ "Program Fetch Synchronous Error",
		/* TIN 2 */ "Data Access Synchronous Error",
		/* TIN 3 */ "Data Access Asynchronous Error",
		/* TIN 4 */ "Coprocessor Trap Asynchronous Error",
		/* TIN 5 */ "Program Memory Integrity Error",
		/* TIN 6 */ "Data Memory Integrity Error",
		/* TIN 7 */ "Temporal Asynchronous Error",
	};

	static const char *const trap_class5_cause_str[] = {
		/* TIN 0 */ "Reserved",
		/* TIN 1 */ "Arithmetic Overflow",
		/* TIN 2 */ "Sticky Arithmetic Overflow",
	};

	static const char *const trap_class6_cause_str[] = {
		/* TIN 0 */ "System Call",
	};

	static const char *const trap_class7_cause_str[] = {
		/* TIN 0 */ "Non-Maskable Interrupt",
	};

	static const char *const *const trap_class_cause_str[] = {
		trap_class0_cause_str, trap_class1_cause_str, trap_class2_cause_str,
		trap_class3_cause_str, trap_class4_cause_str, trap_class5_cause_str,
		trap_class6_cause_str, trap_class7_cause_str,
	};
	static const size_t trap_class_tin_count[] = {
		ARRAY_SIZE(trap_class0_cause_str), ARRAY_SIZE(trap_class1_cause_str),
		ARRAY_SIZE(trap_class2_cause_str), ARRAY_SIZE(trap_class3_cause_str),
		ARRAY_SIZE(trap_class4_cause_str), ARRAY_SIZE(trap_class5_cause_str),
		ARRAY_SIZE(trap_class6_cause_str), ARRAY_SIZE(trap_class7_cause_str),
	};

	if (trap_class >= 8) {
		return "Unknown Trap Class";
	}
	if (tin >= trap_class_tin_count[trap_class]) {
		return "Unknown TIN";
	}

	return trap_class_cause_str[trap_class][tin];
}

#ifdef CONFIG_EXCEPTION_STACK_TRACE
static bool print_trace_address(void *cookie, unsigned long addr)
{
	int *idx = cookie;

#ifdef CONFIG_SYMTAB
	uint32_t offset = 0;
	const char *name = symtab_find_symbol_name(addr, &offset);

	EXCEPTION_DUMP("     %2d: 0x%08lx [%s+0x%x]", *idx, addr, name, offset);
#else
	EXCEPTION_DUMP("     %2d: 0x%08lx", *idx, addr);
#endif

	(*idx)++;
	return true;
}

static void print_stacktrace(const struct arch_esf *esf)
{
	int idx = 0;

	EXCEPTION_DUMP("call trace:");
	arch_stack_walk(print_trace_address, &idx, _current, esf);
	EXCEPTION_DUMP("");
}
#endif /* CONFIG_EXCEPTION_STACK_TRACE */

void z_tricore_fatal_error(uint32_t reason, const struct arch_esf *lower)
{
	__asm volatile("dsync" ::: "memory");

#if CONFIG_EXCEPTION_DEBUG
	struct z_tricore_upper_context *upper = NULL;

	if ((lower != NULL) && ((lower->pcxi & 0xFFFFFU) != 0U)) {
		upper = UINT_TO_POINTER(z_tricore_pcx_to_addr(lower->pcxi));
	}

	if (lower != NULL) {
		LOG_ERR("A0:  %08x A1:  %08x A2:  %08x A3:  %08x", 0, 0, lower->a2, lower->a3);
		LOG_ERR("A4:  %08x A5:  %08x A6:  %08x A7:  %08x", lower->a4, lower->a5, lower->a6,
			lower->a7);
		LOG_ERR("D0:  %08x D1:  %08x D2:  %08x D3:  %08x", lower->d0, lower->d1, lower->d2,
			lower->d3);
		LOG_ERR("D4:  %08x D5:  %08x D6:  %08x D7:  %08x", lower->d4, lower->d5, lower->d6,
			lower->d7);
	}

	if (upper != NULL) {
		LOG_ERR("A8:  %08x A9:  %08x A10: %08x A11: %08x", 0, 0, upper->a10, upper->a11);
		LOG_ERR("A12: %08x A13: %08x A14: %08x A15: %08x", upper->a12, upper->a13,
			upper->a14, upper->a15);
		LOG_ERR("D8:  %08x D9:  %08x D10: %08x D11: %08x", upper->d8, upper->d9, upper->d10,
			upper->d11);
		LOG_ERR("D12: %08x D13: %08x D14: %08x D15: %08x", upper->d12, upper->d13,
			upper->d14, upper->d15);
		LOG_ERR("PC:  %08x SP:  %08x PSW: %08x PCXI: %08x", lower->a11, upper->a10,
			upper->psw, upper->pcxi);
	}
#endif

#ifdef CONFIG_EXCEPTION_STACK_TRACE
	if (lower != NULL || k_is_in_isr()) {
		print_stacktrace(lower);
	}
#endif

	z_fatal_error(reason, lower);
}

void z_tricore_fault(uint8_t trap_class, uint8_t tin)
{
	uint32_t pcxi = cr_read(TRICORE_PCXI);
	struct arch_esf *lower = UINT_TO_POINTER(z_tricore_pcx_to_addr(pcxi));

	LOG_ERR("TriCore Trap: Class %u TIN %u (%s)", trap_class, tin,
		z_tricore_trap_cause_str(trap_class, tin));

	z_tricore_fatal_error((uint32_t)K_ERR_CPU_EXCEPTION, lower);
}

FUNC_NORETURN void __weak z_tricore_fault_fcu(void)
{
#if CONFIG_TEST
	__asm("debug");
#endif
	while (1) {
		/* FCU faults are not expected to be recoverable, so just loop here. */
	}
}
