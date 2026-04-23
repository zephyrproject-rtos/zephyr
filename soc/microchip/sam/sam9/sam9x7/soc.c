/*
 * Copyright (C) 2025-2026 Microchip Technology Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */

#include <soc.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

#define CONFIGURE_GCLK(idx, div, src)								\
	PMC_REGS->PMC_PCR = PMC_PCR_CMD(1) | PMC_PCR_GCLKEN(1) | PMC_PCR_EN(1) |		\
				PMC_PCR_GCLKDIV((div) - 1) | (src) |				\
				PMC_PCR_PID(idx);

void soc_early_init_hook(void)
{
	/* Enable Generic clock for PIT64B0 for system tick */
	CONFIGURE_GCLK(ID_PIT64B0, 40, PMC_PCR_GCLKCSS_PLLADIV2CLK);
}
