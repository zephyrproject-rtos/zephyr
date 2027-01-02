/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/platform/hooks.h>
#include <soc.h>

#ifdef CONFIG_SMP
void soc_per_core_init_hook(void)
{
	/* The primary hart is initialized by the AIA device init. */
	if (arch_curr_cpu()->id != 0U) {
		spacemit_k3_aia_secondary_init();
	}
}
#endif
