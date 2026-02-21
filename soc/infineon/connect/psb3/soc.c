/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <infineon_kconfig.h>
#include <cy_device_headers.h>
#include <cy_sysint.h>
#include <system_psb3xxx.h>
#include <system_cat1e.h>
#include "cy_pdl.h"

#include <ifx_cycfg_init.h>
#include <cy_syspm_pdcm.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

void soc_early_init_hook(void)
{
	ifx_cycfg_init();

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(dpll_lp0))
	/*
	 * Register SYSCPUSS and RRAM power-domain dependencies on DPLL_0 via
	 * the PDCM resource map so DPLL_0 stays active while either domain
	 * is powered. This must happen before the clock driver enables DPLL_0.
	 */
	if ((Cy_SysPm_PDResourceMapEnable(CY_PD_PDCM_SYSCPUSS, CY_SYSPM_PD_RESOURCE_DPLL_0, true) !=
	     CY_SYSPM_SUCCESS) ||
	    (Cy_SysPm_PDResourceMapEnable(CY_PD_PDCM_RRAM, CY_SYSPM_PD_RESOURCE_DPLL_0, true) !=
	     CY_SYSPM_SUCCESS)) {
		while (true) {
		}
	}
#endif
}
