/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <kernel_internal.h>
#include <kernel_arch_func.h>

extern char _interrupt_stack[];

/**
 * z_prep_c - Architecture-specific C entry point.
 *
 * Called from the reset handler in hvm_event_vectors.S after BSS has
 * been cleared and the MMU page table configured.  Performs any
 * remaining arch-level setup and hands off to the kernel via z_cstart().
 */
FUNC_NORETURN void z_prep_c(void)
{
	if (IS_ENABLED(CONFIG_THREAD_LOCAL_STORAGE)) {
		z_hexagon_boot_tls_init(_interrupt_stack);
	}

	if (IS_ENABLED(CONFIG_SMP)) {
		z_hexagon_gp_blocks[0].cpu = &_kernel.cpus[0];
	}

	z_cstart();
	CODE_UNREACHABLE;
}
