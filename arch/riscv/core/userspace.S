/*
 * Userspace and service handler hooks
 *
 * Copyright (c) 2020 BayLibre, SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <offsets_short.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/syscall.h>
#include <zephyr/kernel_structs.h>
#include <zephyr/arch/riscv/csr.h>
#include "asm_macros.inc"

/* exports */
GTEXT(z_riscv_user_string_nlen)
#ifndef CONFIG_RISCV_USER_STRING_NLEN_VALIDATE
GTEXT(arch_user_string_nlen)
.set arch_user_string_nlen, z_riscv_user_string_nlen
#endif
GTEXT(z_riscv_user_string_nlen_fault_start)
GTEXT(z_riscv_user_string_nlen_fault_end)
GTEXT(z_riscv_user_string_nlen_fixup)

/*
 * size_t z_riscv_user_string_nlen(const char *s, size_t maxsize, int *err_arg)
 *
 * Aliased to arch_user_string_nlen() unless the C walker in userspace.c is
 * enabled. It dereferences the user string with a fault fixup bracketing the
 * load, so a bad pointer lands in z_riscv_user_string_nlen_fixup instead of a
 * fatal error.
 */
SECTION_FUNC(TEXT, z_riscv_user_string_nlen)
	li	a5, 0		# Counter
	sw	a5, 0(a2)	# Init error value to 0

loop:
	beq	a5, a1, exit		# Check if max length is reached
	add	a4, a0, a5	# Determine character address
z_riscv_user_string_nlen_fault_start:
	lbu	a4, 0(a4)	# Load string's character
z_riscv_user_string_nlen_fault_end:
	bnez	a4, continue	# Test string's end of line

exit:
	mv	a0, a5		# Return counter value (length)
	ret

continue:
	addi	a5, a5, 1	# Increment counter
	j	loop

z_riscv_user_string_nlen_fixup:
	li	a4, -1		# Put error to -1
	sw	a4, 0(a2)
	j	exit

#ifdef CONFIG_SIGNAL
/*
 * A thread that faulted or was killed in user mode resumes here, in user mode. Nothing touches
 * the stack: the fault may have been on it.
 */
GTEXT(z_sig_fault_entry)
SECTION_FUNC(TEXT, z_sig_fault_entry)
	li	t0, K_SYSCALL_K_SIG_FAULT
	ecall
	j	z_sig_fault_entry
#endif /* CONFIG_SIGNAL */
