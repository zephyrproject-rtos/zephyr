/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/cpu.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/toolchain.h>

#include <inc/hw_gpio.h>
#include <inc/hw_memmap.h>
#include <ti/drivers/Power.h>

void z_sys_poweroff(void)
{
	uint32_t status;

	/* Power_shutdown() aborts if a wakeup-enabled pin has a pending edge event */
	status = sys_read32(GPIO_BASE + GPIO_O_EVFLAGS31_0);
	sys_write32(status, GPIO_BASE + GPIO_O_EVFLAGS31_0);

	Power_shutdown(0, 0);

	CODE_UNREACHABLE;
}
