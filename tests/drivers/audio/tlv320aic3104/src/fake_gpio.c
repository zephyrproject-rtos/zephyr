/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "fake_gpio.h"

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>

#define NODE DT_NODELABEL(fake_gpio)

static gpio_port_value_t s_level;
static int s_configure_ret;
static int s_write_ret;

void fake_gpio_set_configure_ret(int ret)
{
	s_configure_ret = ret;
}

void fake_gpio_set_write_ret(int ret)
{
	s_write_ret = ret;
}

void fake_gpio_reset(void)
{
	s_level = 0U;
	s_configure_ret = 0;
	s_write_ret = 0;
}

static int fake_gpio_pin_configure(const struct device *port, gpio_pin_t pin, gpio_flags_t flags)
{
	ARG_UNUSED(port);

	if (s_configure_ret < 0) {
		return s_configure_ret;
	}
	if ((flags & GPIO_OUTPUT_INIT_HIGH) != 0U) {
		s_level |= BIT(pin);
	} else if ((flags & GPIO_OUTPUT_INIT_LOW) != 0U) {
		s_level &= ~BIT(pin);
	}

	return 0;
}

static int fake_gpio_port_get_raw(const struct device *port, gpio_port_value_t *value)
{
	ARG_UNUSED(port);

	*value = s_level;
	return 0;
}

static int fake_gpio_port_set_masked_raw(const struct device *port, gpio_port_pins_t mask,
					 gpio_port_value_t value)
{
	ARG_UNUSED(port);

	if (s_write_ret < 0) {
		return s_write_ret;
	}
	s_level = (s_level & ~mask) | (value & mask);

	return 0;
}

static int fake_gpio_port_set_bits_raw(const struct device *port, gpio_port_pins_t pins)
{
	return fake_gpio_port_set_masked_raw(port, pins, pins);
}

static int fake_gpio_port_clear_bits_raw(const struct device *port, gpio_port_pins_t pins)
{
	return fake_gpio_port_set_masked_raw(port, pins, 0U);
}

static int fake_gpio_port_toggle_bits(const struct device *port, gpio_port_pins_t pins)
{
	return fake_gpio_port_set_masked_raw(port, pins, ~s_level);
}

static DEVICE_API(gpio, fake_gpio_api) = {
	.pin_configure = fake_gpio_pin_configure,
	.port_get_raw = fake_gpio_port_get_raw,
	.port_set_masked_raw = fake_gpio_port_set_masked_raw,
	.port_set_bits_raw = fake_gpio_port_set_bits_raw,
	.port_clear_bits_raw = fake_gpio_port_clear_bits_raw,
	.port_toggle_bits = fake_gpio_port_toggle_bits,
};

static const struct gpio_driver_config fake_gpio_config = {
	.port_pin_mask = GPIO_PORT_PIN_MASK_FROM_DT_NODE(NODE),
};
static struct gpio_driver_data fake_gpio_data;

DEVICE_DT_DEFINE(NODE, NULL, NULL, &fake_gpio_data, &fake_gpio_config, POST_KERNEL,
		 CONFIG_GPIO_INIT_PRIORITY, &fake_gpio_api);
