/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <fsl_device_registers.h>

void soc_reset_hook(void)
{
	SystemInit();
}
