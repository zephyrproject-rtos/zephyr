/*
 * Copyright (c) 2020 Friedt Professional Engineering Services, Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>

#include <zephyr/ztest.h>

#include "test_gpio.h"

/*
 * With the emulated GPIO driver this callback is the wire between PIN_OUT and
 * PIN_IN: whenever PIN_OUT is driven high or low, PIN_IN is set accordingly.
 */
static void gpio_emul_callback_handler(const struct device *port,
				      struct gpio_callback *cb,
				      gpio_port_pins_t pins);

static struct gpio_callback gpio_emul_callback = {
	.handler = gpio_emul_callback_handler,
	.pin_mask = BIT(PIN_IN) | BIT(PIN_OUT),
};

static void gpio_emul_callback_handler(const struct device *port,
				      struct gpio_callback *cb,
				      gpio_port_pins_t pins)
{
	int r;
	int val;
	uint32_t output_flags;
	uint32_t input_flags;

	__ASSERT(pins & gpio_emul_callback.pin_mask, "invalid mask: %x", pins);

	r = gpio_emul_flags_get(port, PIN_OUT, &output_flags);
	__ASSERT(r == 0, "gpio_emul_flags_get() failed: %d", r);
	r = gpio_emul_flags_get(port, PIN_IN, &input_flags);
	__ASSERT(r == 0, "gpio_emul_flags_get() failed: %d", r);

	if ((output_flags & GPIO_OUTPUT) && (input_flags & GPIO_INPUT)) {
		r = gpio_emul_output_get(port, PIN_OUT);
		__ASSERT(r == 0 || r == 1, "gpio_emul_output_get() failed: %d", r);
		val = r;
		r = gpio_emul_input_set(port, PIN_IN, val);
		__ASSERT(r == 0, "gpio_emul_input_set() failed: %d", r);

		return;
	}

	if ((output_flags == GPIO_DISCONNECTED) && (input_flags & GPIO_INPUT)) {
		if (input_flags & GPIO_PULL_UP) {
			val = 1;
		} else {
			/* either GPIO_PULL_DOWN or no input */
			val = 0;
		}

		r = gpio_emul_input_set(port, PIN_IN, val);
		__ASSERT(r == 0, "gpio_emul_input_set() failed: %d", r);

		return;
	}
}

/* gpio_emul_output_get_masked() reports the pins it was asked for and no others. */
ZTEST(gpio_port, test_gpio_emul_output_get_masked_honours_mask)
{
	const struct device *port = DEVICE_DT_GET(DEV_OUT);
	gpio_port_value_t values;

	zassert_ok(gpio_pin_configure(port, PIN_OUT, GPIO_OUTPUT_HIGH));

	zassert_ok(gpio_emul_output_get_masked(port, BIT(PIN_IN), &values));
	zassert_equal(values & ~BIT(PIN_IN), 0, "reported pins outside the mask: 0x%x",
		      (unsigned int)values);
}

void gpio_basic_wiring_setup(void)
{
	const struct device *const dev = DEVICE_DT_GET(DEV_OUT);
	int rc;

	zassert_true(device_is_ready(dev), "GPIO dev is not ready");
	rc = gpio_add_callback(dev, &gpio_emul_callback);
	zassert_equal(rc, 0, "gpio_add_callback() failed: %d", rc);
}
