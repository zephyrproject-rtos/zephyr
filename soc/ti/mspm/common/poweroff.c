/*
 * Copyright (c) 2025 Linumiz GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cmsis_core.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include <soc_sysctl.h>

#define MSPM_SYSCTL_ADDR DT_REG_ADDR(DT_NODELABEL(sysctl))

void z_sys_poweroff(void)
{
	sys_write32(SYSCTL_PMODECFG_DSLEEP_VAL_SHUTDOWN, MSPM_SYSCTL_ADDR + SYSCTL_PMODECFG_OFFSET);
	SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;

	/* A pending tick interrupt would make WFI return, so stop the system timer first */
	if (IS_ENABLED(CONFIG_SYSTEM_TIMER_HAS_DISABLE_SUPPORT)) {
		sys_clock_disable();
	}

	for (;;) {
		__WFI();
	}
}

static int ti_mspm0_poweroff_init(void)
{
	int ret;
	uint32_t rst_cause;

	ret = hwinfo_get_reset_cause(&rst_cause);
	if (ret != 0) {
		return ret;
	}

	if (rst_cause == RESET_LOW_POWER_WAKE) {
		/* Release the IO state that was latched on SHUTDOWN entry */
		sys_write32(FIELD_PREP(SYSCTL_SHDNIOREL_KEY, SYSCTL_SHDNIOREL_KEY_VAL) |
				    SYSCTL_SHDNIOREL_RELEASE,
			    MSPM_SYSCTL_ADDR + SYSCTL_SHDNIOREL_OFFSET);
	}

	return 0;
}

SYS_INIT(ti_mspm0_poweroff_init, POST_KERNEL, 0);
