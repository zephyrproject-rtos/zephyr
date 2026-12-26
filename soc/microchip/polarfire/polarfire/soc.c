/*
 * Copyright (c) 2026 Microchip Technology Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "mss_nwc_init.h"
#include "mss_l2_cache.h"

void soc_early_init_hook(void)
{
	config_l2_cache();
	mss_nwc_init();
}
