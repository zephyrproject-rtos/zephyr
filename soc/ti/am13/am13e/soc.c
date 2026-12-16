/*
 * Copyright (c) 2026 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include "soc.h"

#ifdef CONFIG_SOC_GSC_POLICY
void soc_early_init_hook(void)
{
	/* A partly applied policy must not boot as if it were protected */
	if (gsc_policy_apply() != 0) {
		k_panic();
	}
}
#endif
