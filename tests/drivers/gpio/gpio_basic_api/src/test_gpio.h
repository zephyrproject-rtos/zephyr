/*
 * Copyright (c) 2015-2016 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __TEST_GPIO_H__
#define __TEST_GPIO_H__

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

/* The wiring the test runs on is the one test-gpio-basic-api node the
 * board describes in its boards/<board>.overlay or a scenario stacks on it;
 * see the binding in dts/bindings/ and README.rst.
 */
#define TEST_NODE DT_INST(0, test_gpio_basic_api)

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(test_gpio_basic_api) == 1,
	     "The test needs exactly one test-gpio-basic-api node");

#define DEV_OUT       DT_GPIO_CTLR(TEST_NODE, out_gpios)
#define DEV_IN        DT_GPIO_CTLR(TEST_NODE, in_gpios)
#define PIN_OUT       DT_GPIO_PIN(TEST_NODE, out_gpios)
#define PIN_OUT_FLAGS DT_GPIO_FLAGS(TEST_NODE, out_gpios)
#define PIN_IN        DT_GPIO_PIN(TEST_NODE, in_gpios)
#define PIN_IN_FLAGS  DT_GPIO_FLAGS(TEST_NODE, in_gpios)

/* Limits of the wiring, see the binding. */
#define SETTLE_TIME_MS    DT_PROP(TEST_NODE, settle_time_ms)
#define PULL_TEST_SKIPPED DT_PROP(TEST_NODE, skip_pull_test)

#define MAX_INT_CNT 3
struct drv_data {
	struct gpio_callback gpio_cb;
	gpio_flags_t mode;
	int index;
	int aux;
};

/* Simulated platforms connect the two pins in software before the suites
 * run, and udoo_neo_full muxes its pads in code; elsewhere the connection
 * is a wire and nothing is done.
 */
#if defined(CONFIG_GPIO_EMUL) || defined(CONFIG_SOC_SERIES_BSIM_NRFXX) ||                          \
	defined(CONFIG_BOARD_UDOO_NEO_FULL_MCIMX6X_M4)
void gpio_basic_wiring_setup(void);
#else
static inline void gpio_basic_wiring_setup(void)
{
}
#endif

#endif /* __TEST_GPIO_H__ */
