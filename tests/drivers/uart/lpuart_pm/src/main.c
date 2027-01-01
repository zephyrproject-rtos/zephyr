/*
 * SPDX-FileCopyrightText: Copyright 2027 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/pm.h>
#include <zephyr/ztest.h>

static const struct device *const uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
static const struct pm_state_info *reentry_state;
static unsigned int powered_off;
static unsigned int reentry_attempts;

const struct pm_state_info *pm_policy_next_state(uint8_t cpu, int32_t ticks)
{
	ARG_UNUSED(cpu);
	ARG_UNUSED(ticks);

	if (reentry_state != NULL) {
		reentry_attempts++;
	}
	return reentry_state;
}

static void on_entry(enum pm_state state)
{
	enum pm_device_state uart_state;

	if (state != PM_STATE_STANDBY) {
		return;
	}

	reentry_state = NULL;
	if (pm_device_state_get(uart, &uart_state) == 0 && uart_state == PM_DEVICE_STATE_OFF) {
		powered_off++;
	}
}

static struct pm_notifier notifier = {.state_entry = on_entry};

static void check_standby_reentry(const struct pm_state_info *standby,
				  const struct uart_config *console_config, uint32_t baudrate)
{
	const bool change_baudrate = console_config->baudrate != baudrate;
	enum pm_device_state uart_state;
	bool forced;
	int ret;

	if (change_baudrate) {
		struct uart_config config = *console_config;

		config.baudrate = baudrate;
		zassert_ok(uart_configure(uart, &config));
	}
	powered_off = 0;
	pm_notifier_register(&notifier);
	forced = pm_state_force(0, standby);
	k_msleep(40);

	/* A veto must be retried by idle, without another forced state or UART write. */
	reentry_attempts = 0;
	reentry_state = standby;
	k_msleep(40);
	reentry_state = NULL;
	ret = pm_notifier_unregister(&notifier);

	/* Restore the console speed before ztest reports the result. */
	if (change_baudrate) {
		zassert_ok(uart_configure(uart, console_config));
	}
	zassert_ok(ret);
	zassert_true(forced);
	zassert_equal(powered_off, 2U, "UART powered off %u times at %u baud",
		      powered_off, baudrate);
	if (baudrate == 9600U) {
		zassert_true(reentry_attempts >= 2U, "First attempt must veto the TX preamble");
	}
	zassert_ok(pm_device_state_get(uart, &uart_state));
	zassert_equal(uart_state, PM_DEVICE_STATE_ACTIVE);
}

ZTEST(lpuart_pm, test_idle_uart_allows_reentry_to_standby)
{
	const struct pm_state_info *standby = pm_state_get(0, PM_STATE_STANDBY, 0);
	struct uart_config config;

	zassert_true(device_is_ready(uart));
	zassert_not_null(standby);
	zassert_ok(uart_config_get(uart, &config));

	/* Drain the test banner and keep the console silent between cycles. */
	k_msleep(20);
	check_standby_reentry(standby, &config, config.baudrate);
	check_standby_reentry(standby, &config, 9600U);
}

ZTEST_SUITE(lpuart_pm, NULL, NULL, NULL, NULL, NULL);
