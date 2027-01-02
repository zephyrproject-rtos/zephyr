/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/settings/settings.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(universal_flash_loader);

#define MCUMGR_UART()										\
	COND_CASE_1(DT_HAS_CHOSEN(zephyr_uart_mcumgr),						\
		    (DEVICE_DT_GET(DT_CHOSEN(zephyr_uart_mcumgr))),				\
		    DT_HAS_CHOSEN(zephyr_shell_uart),						\
		    (DEVICE_DT_GET(DT_CHOSEN(zephyr_shell_uart))),				\
		    (DEVICE_DT_GET(DT_CHOSEN(zephyr_console))))

#define MCUMGR_SPEED_SWITCH_DELAY_MS	40

/* Handle live UART speed changes */
static const struct device *const smp_uart = MCUMGR_UART();
static uint32_t pending_speed;

static void speed_apply(struct k_work *work)
{
	struct uart_config cfg;

	if (uart_config_get(smp_uart, &cfg) == 0) {
		cfg.baudrate = pending_speed;
		(void)uart_configure(smp_uart, &cfg);
	}
}
static K_WORK_DELAYABLE_DEFINE(speed_work, speed_apply);

static int uart_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	const char *next;
	uint32_t speed;

	if (!settings_name_steq(name, "current-speed", &next) || next != NULL) {
		return -ENOENT;
	}
	if (len != sizeof(speed)) {
		return -EINVAL;
	}
	if (read_cb(cb_arg, &speed, sizeof(speed)) != sizeof(speed)) {
		return -EIO;
	}

	pending_speed = speed;
	/* Let the SMP response leave at the old speed first */
	k_work_reschedule(&speed_work, K_MSEC(MCUMGR_SPEED_SWITCH_DELAY_MS));

	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(uart_speed, "uart", NULL, uart_set, NULL, NULL);
