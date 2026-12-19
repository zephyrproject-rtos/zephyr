/*
 * Copyright (c) 2026 Jabil Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief GPIO driver for the ADS7953 AFE (child of TI ADS79xx ADC driver).
 */

#define DT_DRV_COMPAT ti_ads7953_gpio

#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>

#define LOG_LEVEL CONFIG_GPIO_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(gpio_ads7953);

#include <zephyr/drivers/adc/ads79xx.h>
#include <zephyr/drivers/gpio/gpio_utils.h>

struct gpio_ads7953_config {
	/* gpio_driver_config needs to be first */
	struct gpio_driver_config common;
	const struct device *parent;
};

struct gpio_ads7953_data {
	/* gpio_driver_data needs to be first */
	struct gpio_driver_data common;
};

static int gpio_ads7953_pin_configure(const struct device *dev, gpio_pin_t pin, gpio_flags_t flags)
{
	const struct gpio_ads7953_config *config = dev->config;

	if ((flags & (GPIO_INPUT | GPIO_OUTPUT)) == GPIO_DISCONNECTED) {
		return ads79xx_gpio_deconfigure(config->parent, pin);
	}

	if ((flags & GPIO_SINGLE_ENDED) != 0) {
		return -ENOTSUP;
	}

	if ((flags & (GPIO_PULL_UP | GPIO_PULL_DOWN)) != 0) {
		return -ENOTSUP;
	}

	if (flags & GPIO_INT_ENABLE) {
		return -ENOTSUP;
	}

	switch (flags & GPIO_DIR_MASK) {
	case GPIO_INPUT:
		return ads79xx_gpio_set_input(config->parent, pin);
	case GPIO_OUTPUT:
		return ads79xx_gpio_set_output(config->parent, pin,
					       (flags & GPIO_OUTPUT_INIT_HIGH) != 0);
	default:
		return -ENOTSUP;
	}
}

static int gpio_ads7953_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	const struct gpio_ads7953_config *config = dev->config;

	return ads79xx_gpio_port_get_raw(config->parent, value);
}

static int gpio_ads7953_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
					    gpio_port_value_t value)
{
	const struct gpio_ads7953_config *config = dev->config;

	return ads79xx_gpio_port_set_masked_raw(config->parent, mask, value);
}

static int gpio_ads7953_port_set_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	const struct gpio_ads7953_config *config = dev->config;

	return ads79xx_gpio_port_set_masked_raw(config->parent, pins, pins);
}

static int gpio_ads7953_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	const struct gpio_ads7953_config *config = dev->config;

	return ads79xx_gpio_port_set_masked_raw(config->parent, pins, 0);
}

static int gpio_ads7953_port_toggle_bits(const struct device *dev, gpio_port_pins_t pins)
{
	const struct gpio_ads7953_config *config = dev->config;

	return ads79xx_gpio_port_toggle_bits(config->parent, pins);
}

static int gpio_ads7953_init(const struct device *dev)
{
	const struct gpio_ads7953_config *config = dev->config;

	if (!device_is_ready(config->parent)) {
		LOG_ERR("parent ads7953 device '%s' not ready", config->parent->name);
		return -EINVAL;
	}

	return 0;
}

static DEVICE_API(gpio, gpio_ads7953_api) = {
	.pin_configure = gpio_ads7953_pin_configure,
	.port_set_masked_raw = gpio_ads7953_port_set_masked_raw,
	.port_set_bits_raw = gpio_ads7953_port_set_bits_raw,
	.port_clear_bits_raw = gpio_ads7953_port_clear_bits_raw,
	.port_toggle_bits = gpio_ads7953_port_toggle_bits,
	.port_get_raw = gpio_ads7953_port_get_raw,
};

BUILD_ASSERT(CONFIG_GPIO_ADS7953_INIT_PRIORITY > CONFIG_ADC_ADS79XX_INIT_PRIORITY,
	     "ADS7953 GPIO driver must be initialized after ADS79xx ADC driver");

#define GPIO_ADS7953_DEVICE(id)                                                                    \
	static const struct gpio_ads7953_config gpio_ads7953_##id##_cfg = {                        \
		.common = GPIO_COMMON_CONFIG_FROM_DT_INST(id),                                     \
		.parent = DEVICE_DT_GET(DT_INST_BUS(id)),                                          \
	};                                                                                         \
                                                                                                   \
	static struct gpio_ads7953_data gpio_ads7953_##id##_data;                                  \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(id, gpio_ads7953_init, NULL, &gpio_ads7953_##id##_data,              \
			      &gpio_ads7953_##id##_cfg, POST_KERNEL,                               \
			      CONFIG_GPIO_ADS7953_INIT_PRIORITY, &gpio_ads7953_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_ADS7953_DEVICE)
