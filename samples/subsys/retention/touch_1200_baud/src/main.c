/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Vincent Jardin <vjardin@free.fr>, Free Mobile
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/retention/bootmode.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/reboot.h>

/* Baud rate that the host sets to request the bootloader */
#define TOUCH_BAUD_RATE 1200U

BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_CHOSEN(zephyr_console), zephyr_cdc_acm_uart),
	     "Console device is not a CDC ACM UART, use the cdc-acm-console snippet");

int main(void)
{
	const struct device *const dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
	uint32_t baud = 0;
	int ret;

	if (!device_is_ready(dev)) {
		printk("%s: device not ready\n", dev->name);
		return 0;
	}

	/*
	 * Poll the baud rate: the console owns the USB device context, so the application
	 * cannot register a callback for the changes.
	 */
	while (1) {
		k_sleep(K_MSEC(100));

		ret = uart_line_ctrl_get(dev, UART_LINE_CTRL_BAUD_RATE, &baud);
		if (ret != 0) {
			printk("Failed to get baud rate: %d\n", ret);
			return 0;
		}

		if (baud != TOUCH_BAUD_RATE) {
			continue;
		}

		ret = bootmode_set(BOOT_MODE_TYPE_BOOTLOADER);
		if (ret != 0) {
			/* Do not reboot, and try again while the host requests it */
			printk("Failed to set boot mode: %d\n", ret);
			k_sleep(K_SECONDS(1));
			continue;
		}

		/* Let the USB control transfer complete */
		k_sleep(K_MSEC(50));
		sys_reboot(SYS_REBOOT_WARM);
	}
}
