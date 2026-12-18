/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief GPIO driver for the GPIO_A to GPIO_D pins of the Analog Devices AD74115H.
 *
 * GPIO pins 0 to 3 are GPIO_A to GPIO_D. Outputs are configured with the input
 * buffer enabled, so their level can be read back.
 */

#define DT_DRV_COMPAT adi_ad74115h_gpio

#include <errno.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/drivers/mfd/ad74115h.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(gpio_ad74115h, CONFIG_GPIO_LOG_LEVEL);

#define AD74115H_GPIO_NUM 4U

#define AD74115H_GPIO_SELECT_HIGH_Z 0U
#define AD74115H_GPIO_SELECT_OUTPUT 2U
#define AD74115H_GPIO_SELECT_INPUT  3U

struct gpio_ad74115h_config {
	/* gpio_driver_config needs to be first */
	struct gpio_driver_config common;
	const struct device *mfd_dev;
};

struct gpio_ad74115h_data {
	/* gpio_driver_data needs to be first */
	struct gpio_driver_data common;
	struct k_mutex lock;
	/* Output levels, all low after the device reset */
	gpio_port_value_t output;
};

static int gpio_ad74115h_pin_configure(const struct device *dev, gpio_pin_t pin, gpio_flags_t flags)
{
	const struct gpio_ad74115h_config *config = dev->config;
	struct gpio_ad74115h_data *data = dev->data;
	uint16_t mask = AD74115H_GPIO_CONFIG_SELECT_MASK | AD74115H_GPIO_CONFIG_PULL_DOWN;
	uint16_t val = 0U;
	int ret;

	if (pin >= AD74115H_GPIO_NUM) {
		return -EINVAL;
	}

	if ((flags & (GPIO_PULL_UP | GPIO_SINGLE_ENDED)) != 0U) {
		return -ENOTSUP;
	}

	if ((flags & GPIO_PULL_DOWN) != 0U) {
		val |= AD74115H_GPIO_CONFIG_PULL_DOWN;
	}

	if ((flags & GPIO_OUTPUT) != 0U) {
		val |= FIELD_PREP(AD74115H_GPIO_CONFIG_SELECT_MASK, AD74115H_GPIO_SELECT_OUTPUT);
	} else if ((flags & GPIO_INPUT) != 0U) {
		val |= FIELD_PREP(AD74115H_GPIO_CONFIG_SELECT_MASK, AD74115H_GPIO_SELECT_INPUT);
	} else {
		val |= FIELD_PREP(AD74115H_GPIO_CONFIG_SELECT_MASK, AD74115H_GPIO_SELECT_HIGH_Z);
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	if ((flags & GPIO_OUTPUT_INIT_HIGH) != 0U) {
		data->output |= BIT(pin);
	} else if ((flags & GPIO_OUTPUT_INIT_LOW) != 0U) {
		data->output &= ~BIT(pin);
	}

	mask |= AD74115H_GPIO_CONFIG_GPO_DATA;
	if ((data->output & BIT(pin)) != 0U) {
		val |= AD74115H_GPIO_CONFIG_GPO_DATA;
	}

	ret = mfd_ad74115h_reg_update(config->mfd_dev, AD74115H_REG_GPIO_CONFIG(pin), mask, val);

	k_mutex_unlock(&data->lock);

	return ret;
}

static int gpio_ad74115h_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	const struct gpio_ad74115h_config *config = dev->config;
	gpio_port_value_t port = 0U;
	uint16_t val;
	int ret;

	for (uint8_t pin = 0U; pin < AD74115H_GPIO_NUM; pin++) {
		ret = mfd_ad74115h_reg_read(config->mfd_dev, AD74115H_REG_GPIO_CONFIG(pin), &val);
		if (ret != 0) {
			return ret;
		}

		if ((val & AD74115H_GPIO_CONFIG_GPI_DATA) != 0U) {
			port |= BIT(pin);
		}
	}

	*value = port;

	return 0;
}

static int gpio_ad74115h_port_write(const struct device *dev, gpio_port_pins_t mask,
				    gpio_port_value_t value, gpio_port_value_t toggle)
{
	const struct gpio_ad74115h_config *config = dev->config;
	struct gpio_ad74115h_data *data = dev->data;
	gpio_port_value_t output;
	int ret = 0;

	k_mutex_lock(&data->lock, K_FOREVER);

	output = ((data->output & ~mask) | (value & mask)) ^ toggle;

	for (uint8_t pin = 0U; pin < AD74115H_GPIO_NUM; pin++) {
		if (((data->output ^ output) & BIT(pin)) == 0U) {
			continue;
		}

		ret = mfd_ad74115h_reg_update(
			config->mfd_dev, AD74115H_REG_GPIO_CONFIG(pin),
			AD74115H_GPIO_CONFIG_GPO_DATA,
			((output & BIT(pin)) != 0U) ? AD74115H_GPIO_CONFIG_GPO_DATA : 0U);
		if (ret != 0) {
			break;
		}

		data->output ^= BIT(pin);
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

static int gpio_ad74115h_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
					     gpio_port_value_t value)
{
	return gpio_ad74115h_port_write(dev, mask, value, 0U);
}

static int gpio_ad74115h_port_set_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	return gpio_ad74115h_port_write(dev, pins, pins, 0U);
}

static int gpio_ad74115h_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	return gpio_ad74115h_port_write(dev, pins, 0U, 0U);
}

static int gpio_ad74115h_port_toggle_bits(const struct device *dev, gpio_port_pins_t pins)
{
	return gpio_ad74115h_port_write(dev, 0U, 0U, pins);
}

static int gpio_ad74115h_init(const struct device *dev)
{
	const struct gpio_ad74115h_config *config = dev->config;
	struct gpio_ad74115h_data *data = dev->data;

	k_mutex_init(&data->lock);

	if (!device_is_ready(config->mfd_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->mfd_dev);
		return -ENODEV;
	}

	return 0;
}

static DEVICE_API(gpio, gpio_ad74115h_api) = {
	.pin_configure = gpio_ad74115h_pin_configure,
	.port_get_raw = gpio_ad74115h_port_get_raw,
	.port_set_masked_raw = gpio_ad74115h_port_set_masked_raw,
	.port_set_bits_raw = gpio_ad74115h_port_set_bits_raw,
	.port_clear_bits_raw = gpio_ad74115h_port_clear_bits_raw,
	.port_toggle_bits = gpio_ad74115h_port_toggle_bits,
};

#define GPIO_AD74115H_DEFINE(inst)                                                                 \
	static const struct gpio_ad74115h_config gpio_ad74115h_config_##inst = {                   \
		.common = {.port_pin_mask = GPIO_PORT_PIN_MASK_FROM_DT_INST(inst)},                \
		.mfd_dev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                    \
	};                                                                                         \
                                                                                                   \
	static struct gpio_ad74115h_data gpio_ad74115h_data_##inst;                                \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, gpio_ad74115h_init, NULL, &gpio_ad74115h_data_##inst,          \
			      &gpio_ad74115h_config_##inst, POST_KERNEL, CONFIG_MFD_INIT_PRIORITY, \
			      &gpio_ad74115h_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_AD74115H_DEFINE)
