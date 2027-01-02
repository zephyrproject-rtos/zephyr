/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/w1.h>
#include <zephyr/ztest.h>

#define W1_BUS DT_NODELABEL(w1_bus)

static uint32_t baudrate;
static bool reject_config;
static int configure_calls;

static int test_uart_configure(const struct device *dev, const struct uart_config *cfg)
{
	ARG_UNUSED(dev);

	configure_calls++;
	if (reject_config) {
		return -ENOTSUP;
	}

	baudrate = cfg->baudrate;
	return 0;
}

static DEVICE_API(uart, test_uart_api) = {
	.configure = test_uart_configure,
};

DEVICE_DT_DEFINE(DT_NODELABEL(test_uart), NULL, NULL, NULL, NULL, POST_KERNEL,
		 CONFIG_SERIAL_INIT_PRIORITY, &test_uart_api);

static void check_speed_change(const struct device *bus, bool overdrive, uint32_t expected)
{
	uint32_t previous = baudrate;

	configure_calls = 0;
	reject_config = true;
	zassert_equal(w1_configure(bus, W1_SETTING_SPEED, overdrive), -EIO);
	zassert_equal(configure_calls, 1);

	/* The previous speed must still be active while the UART rejects changes. */
	zassert_ok(w1_configure(bus, W1_SETTING_SPEED, !overdrive));
	zassert_equal(configure_calls, 1);
	zassert_equal(baudrate, previous);

	/* Reject the change again, then retry it without an intervening request. */
	zassert_equal(w1_configure(bus, W1_SETTING_SPEED, overdrive), -EIO);
	zassert_equal(configure_calls, 2);
	reject_config = false;
	zassert_ok(w1_configure(bus, W1_SETTING_SPEED, overdrive));
	zassert_equal(baudrate, expected);
	zassert_equal(configure_calls, 3);

	zassert_ok(w1_configure(bus, W1_SETTING_SPEED, overdrive));
	zassert_equal(configure_calls, 3);
}

ZTEST(w1_serial, test_retry_speed_change)
{
	const struct device *bus = DEVICE_DT_GET(W1_BUS);

	zassert_true(device_is_ready(bus));
	zassert_equal(baudrate, 115200);
	check_speed_change(bus, true, DT_PROP(W1_BUS, overdrive_data_baud));
	check_speed_change(bus, false, 115200);
}

ZTEST_SUITE(w1_serial, NULL, NULL, NULL, NULL, NULL);
