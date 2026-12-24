/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc/soc.h>
#include <soc/system_reg.h>
#include <zephyr/init.h>

static int esp_debug_in_wfi_init(void)
{
	/*
	 * The RTC driver enables WFI clock gating during PRE_KERNEL_1.
	 * Keep the CPU clock running in WFI so JTAG can access memory.
	 */
	REG_SET_BIT(SYSTEM_CPU_PER_CONF_REG, SYSTEM_CPU_WAIT_MODE_FORCE_ON);

	return 0;
}

SYS_INIT(esp_debug_in_wfi_init, PRE_KERNEL_2, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
