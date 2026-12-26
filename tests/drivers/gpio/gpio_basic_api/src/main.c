/*
 * Copyright (c) 2016 Intel Corporation
 * Copyright 2024 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/pm/device_runtime.h>
#include "test_gpio.h"

static void *gpio_basic_setup(void)
{
	gpio_basic_wiring_setup();

	(void)pm_device_runtime_get(DEVICE_DT_GET(DEV_IN));
	(void)pm_device_runtime_get(DEVICE_DT_GET(DEV_OUT));
#ifdef CONFIG_UART_CONSOLE
	(void)pm_device_runtime_get(DEVICE_DT_GET(DT_CHOSEN(zephyr_console)));
#endif
	k_object_access_grant(DEVICE_DT_GET(DEV_IN), k_current_get());
	k_object_access_grant(DEVICE_DT_GET(DEV_OUT), k_current_get());
	return NULL;
}

void gpio_basic_teardown(void *args)
{
	(void)args;
	(void)pm_device_runtime_put(DEVICE_DT_GET(DEV_IN));
	(void)pm_device_runtime_put(DEVICE_DT_GET(DEV_OUT));
#ifdef CONFIG_UART_CONSOLE
	(void)pm_device_runtime_put(DEVICE_DT_GET(DT_CHOSEN(zephyr_console)));
#endif
}

/* Test GPIO port configuration */
ZTEST_SUITE(gpio_port, NULL, gpio_basic_setup, NULL, NULL, gpio_basic_teardown);

/* Test GPIO callback management */
ZTEST_SUITE(gpio_port_cb_mgmt, NULL, gpio_basic_setup, NULL, NULL, gpio_basic_teardown);

/* Test GPIO callbacks */
ZTEST_SUITE(gpio_port_cb_vari, NULL, gpio_basic_setup, NULL, NULL, gpio_basic_teardown);

/* Test GPIO port configuration influence on callbacks. Want to run just
 * after flash, hence the name starting in 'a'
 */
ZTEST_SUITE(after_flash_gpio_config_trigger, NULL, gpio_basic_setup, NULL, NULL,
	    gpio_basic_teardown);
