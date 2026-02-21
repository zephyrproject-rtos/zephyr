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

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

void soc_early_init_hook(void)
{
	ifx_cycfg_init();
}
