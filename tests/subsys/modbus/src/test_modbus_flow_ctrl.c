/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The emulated UART keeps the configuration it was given, so it stands in
 * for a UART whose devicetree enables the RS-485 driver enable.
 */

#include "test_modbus.h"

static const struct device *const uart = DEVICE_DT_GET(DT_PARENT(DT_INST(0, zephyr_modbus_serial)));

static enum uart_config_flow_control init_with_flow_ctrl(enum uart_config_flow_control flow_ctrl)
{
	struct uart_config uart_cfg;
	int err;

	zassert_ok(uart_config_get(uart, &uart_cfg));
	/* A baudrate the client setup does not use shows that the init configured the UART */
	uart_cfg.baudrate = MB_TEST_BAUDRATE_HIGH;
	uart_cfg.flow_ctrl = flow_ctrl;
	zassert_ok(uart_configure(uart, &uart_cfg));

	test_client_setup_low_none();
	err = uart_config_get(uart, &uart_cfg);
	test_client_disable();

	zassert_ok(err);
	zassert_equal(uart_cfg.baudrate, MB_TEST_BAUDRATE_LOW);

	return uart_cfg.flow_ctrl;
}

ZTEST(modbus, test_init_keeps_rs485_flow_ctrl)
{
	zassert_equal(init_with_flow_ctrl(UART_CFG_FLOW_CTRL_RS485), UART_CFG_FLOW_CTRL_RS485);
	zassert_equal(init_with_flow_ctrl(UART_CFG_FLOW_CTRL_NONE), UART_CFG_FLOW_CTRL_NONE);
	zassert_equal(init_with_flow_ctrl(UART_CFG_FLOW_CTRL_RTS_CTS), UART_CFG_FLOW_CTRL_NONE);
}
