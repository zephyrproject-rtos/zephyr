/*
 * Copyright (c) 2025 Linumiz GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cmsis_core.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/toolchain.h>

#include <soc_sysctl.h>

static const struct device *const sysctl_dev = DEVICE_DT_GET(DT_NODELABEL(sysctl));

void z_sys_poweroff(void)
{
	syscon_write_reg(sysctl_dev, SYSCTL_PMODECFG_OFFSET, SYSCTL_PMODECFG_DSLEEP_VAL_SHUTDOWN);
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
		return syscon_write_reg(sysctl_dev, SYSCTL_SHDNIOREL_OFFSET,
					FIELD_PREP(SYSCTL_SHDNIOREL_KEY, SYSCTL_SHDNIOREL_KEY_VAL) |
						SYSCTL_SHDNIOREL_RELEASE);
	}

	return 0;
}

SYS_INIT(ti_mspm0_poweroff_init, POST_KERNEL, 0);
