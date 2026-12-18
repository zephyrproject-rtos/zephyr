/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Digital input driver for the Analog Devices AD74115H software configurable I/O.
 *
 * GPIO pin 0 is the debounced output of the digital input comparator, which
 * compares the I/OP voltage with a programmable threshold. The pin is input
 * only and is read over SPI.
 */

#define DT_DRV_COMPAT adi_ad74115h_din

#include <errno.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/drivers/mfd/ad74115h.h>
#include <zephyr/dt-bindings/mfd/ad74115h.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(gpio_ad74115h_din, CONFIG_GPIO_LOG_LEVEL);

#define AD74115H_COMP_THRESH_MAX 98U

struct gpio_ad74115h_din_config {
	/* gpio_driver_config needs to be first */
	struct gpio_driver_config common;
	const struct device *mfd_dev;
	bool threshold_fixed;
	uint8_t threshold;
};

struct gpio_ad74115h_din_data {
	/* gpio_driver_data needs to be first */
	struct gpio_driver_data common;
};

static int gpio_ad74115h_din_pin_configure(const struct device *dev, gpio_pin_t pin,
					   gpio_flags_t flags)
{
	if (pin != 0U) {
		return -EINVAL;
	}

	if ((flags & (GPIO_OUTPUT | GPIO_PULL_UP | GPIO_PULL_DOWN | GPIO_SINGLE_ENDED)) != 0U) {
		return -ENOTSUP;
	}

	return 0;
}

static int gpio_ad74115h_din_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	const struct gpio_ad74115h_din_config *config = dev->config;
	uint16_t val;
	int ret;

	ret = mfd_ad74115h_reg_read(config->mfd_dev, AD74115H_REG_DIN_COMP_OUT, &val);
	if (ret != 0) {
		return ret;
	}

	*value = ((val & AD74115H_DIN_COMP_OUT) != 0U) ? BIT(0) : 0U;

	return 0;
}

static int gpio_ad74115h_din_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
						 gpio_port_value_t value)
{
	return -ENOTSUP;
}

static int gpio_ad74115h_din_port_set_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	return -ENOTSUP;
}

static int gpio_ad74115h_din_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	return -ENOTSUP;
}

static int gpio_ad74115h_din_port_toggle_bits(const struct device *dev, gpio_port_pins_t pins)
{
	return -ENOTSUP;
}

static int gpio_ad74115h_din_init(const struct device *dev)
{
	const struct gpio_ad74115h_din_config *config = dev->config;
	uint16_t din_config2;
	uint8_t ch_func;
	int ret;

	if (!device_is_ready(config->mfd_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->mfd_dev);
		return -ENODEV;
	}

	ch_func = mfd_ad74115h_ch_func(config->mfd_dev);
	if ((ch_func != AD74115H_CH_FUNC_DIGITAL_INPUT_LOGIC) &&
	    (ch_func != AD74115H_CH_FUNC_DIGITAL_INPUT_LOOP_POWER)) {
		LOG_ERR("unsupported channel function %u", ch_func);
		return -ENOTSUP;
	}

	/* The channel function enables the comparator */
	din_config2 = FIELD_PREP(AD74115H_DIN_CONFIG2_COMP_THRESH_MASK, config->threshold);
	if (config->threshold_fixed) {
		din_config2 |= AD74115H_DIN_CONFIG2_THRESH_MODE_FIXED;
	}

	ret = mfd_ad74115h_reg_update(config->mfd_dev, AD74115H_REG_DIN_CONFIG2,
				      AD74115H_DIN_CONFIG2_THRESH_MODE_FIXED |
					      AD74115H_DIN_CONFIG2_COMP_THRESH_MASK,
				      din_config2);
	if (ret != 0) {
		LOG_ERR("threshold configuration failed (%d)", ret);
		return ret;
	}

	return 0;
}

static DEVICE_API(gpio, gpio_ad74115h_din_api) = {
	.pin_configure = gpio_ad74115h_din_pin_configure,
	.port_get_raw = gpio_ad74115h_din_port_get_raw,
	.port_set_masked_raw = gpio_ad74115h_din_port_set_masked_raw,
	.port_set_bits_raw = gpio_ad74115h_din_port_set_bits_raw,
	.port_clear_bits_raw = gpio_ad74115h_din_port_clear_bits_raw,
	.port_toggle_bits = gpio_ad74115h_din_port_toggle_bits,
};

#define GPIO_AD74115H_DIN_DEFINE(inst)                                                             \
	BUILD_ASSERT(DT_INST_PROP(inst, adi_digital_input_threshold) <= AD74115H_COMP_THRESH_MAX,  \
		     "adi,digital-input-threshold out of range");                                  \
                                                                                                   \
	static const struct gpio_ad74115h_din_config gpio_ad74115h_din_config_##inst = {           \
		.common = {.port_pin_mask = GPIO_PORT_PIN_MASK_FROM_DT_INST(inst)},                \
		.mfd_dev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                    \
		.threshold_fixed = DT_INST_PROP(inst, adi_digital_input_threshold_mode_fixed),     \
		.threshold = DT_INST_PROP(inst, adi_digital_input_threshold),                      \
	};                                                                                         \
                                                                                                   \
	static struct gpio_ad74115h_din_data gpio_ad74115h_din_data_##inst;                        \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, gpio_ad74115h_din_init, NULL, &gpio_ad74115h_din_data_##inst,  \
			      &gpio_ad74115h_din_config_##inst, POST_KERNEL,                       \
			      CONFIG_MFD_INIT_PRIORITY, &gpio_ad74115h_din_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_AD74115H_DIN_DEFINE)
