/*
 * Copyright (c) 2026 Lubor Witkowski
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_gpio_delay

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(gpio_delay, CONFIG_GPIO_LOG_LEVEL);

struct gpio_delay_config {
	/* gpio_driver_config needs to be first */
	struct gpio_driver_config common;
	const struct gpio_dt_spec *gpios;
	const uint32_t *rise_delays_us;
	const uint32_t *fall_delays_us;
	uint8_t ngpios;
};

struct gpio_delay_data {
	/* gpio_driver_data needs to be first */
	struct gpio_driver_data common;
	/* Last value set on each line, for toggle */
	atomic_t value;
};

static bool gpio_delay_is_high(const struct gpio_dt_spec *spec, bool value)
{
	/* Check whether setting value makes the physical output high. */
	return value != ((spec->dt_flags & GPIO_ACTIVE_LOW) != 0);
}

static void gpio_delay_wait(uint32_t delay_us)
{
	if (delay_us == 0U) {
		return;
	}

	if (k_can_yield()) {
		k_sleep(K_USEC(delay_us));
	} else {
		k_busy_wait(delay_us);
	}
}

static int gpio_delay_set(const struct device *dev, gpio_port_pins_t mask, gpio_port_value_t value)
{
	const struct gpio_delay_config *cfg = dev->config;
	struct gpio_delay_data *data = dev->data;
	uint32_t delay_us = 0U;
	int ret = 0;

	/* Set the lines in mask to target value. */
	for (uint8_t i = 0; i < cfg->ngpios; i++) {
		const struct gpio_dt_spec *spec = &cfg->gpios[i];
		const bool val = (value & BIT(i)) != 0U;

		if ((mask & BIT(i)) == 0U) {
			continue;
		}

		ret = gpio_pin_set_dt(spec, val);
		if (ret < 0) {
			break;
		}

		atomic_set_bit_to(&data->value, i, val);
		/* Keep the longest delay of the lines set. */
		delay_us = MAX(delay_us, gpio_delay_is_high(spec, val) ? cfg->rise_delays_us[i]
								       : cfg->fall_delays_us[i]);
	}

	/* The lines already set need their delay also on an error. */
	gpio_delay_wait(delay_us);

	return ret;
}

static int gpio_delay_pin_configure(const struct device *dev, gpio_pin_t pin, gpio_flags_t flags)
{
	const struct gpio_delay_config *cfg = dev->config;
	struct gpio_delay_data *data = dev->data;
	const struct gpio_dt_spec *spec;
	int ret;

	if (pin >= cfg->ngpios) {
		return -EINVAL;
	}

	spec = &cfg->gpios[pin];

	/*
	 * The consumer's active level is already applied, so the initial level
	 * is a logical value of the forwarded line.
	 */
	flags &= ~GPIO_ACTIVE_LOW;
	if ((flags & (GPIO_OUTPUT_INIT_LOW | GPIO_OUTPUT_INIT_HIGH)) != 0U) {
		flags |= GPIO_OUTPUT_INIT_LOGICAL;
	}

	ret = gpio_pin_configure_dt(spec, flags);
	if (ret < 0) {
		return ret;
	}

	if ((flags & (GPIO_OUTPUT_INIT_LOW | GPIO_OUTPUT_INIT_HIGH)) != 0U) {
		const bool val = (flags & GPIO_OUTPUT_INIT_HIGH) != 0U;

		atomic_set_bit_to(&data->value, pin, val);
		gpio_delay_wait(gpio_delay_is_high(spec, val) ? cfg->rise_delays_us[pin]
							      : cfg->fall_delays_us[pin]);
	} else if ((flags & GPIO_OUTPUT) != 0U) {
		/* Consumer didn't set starting level, read and remember the initial value. */
		ret = gpio_pin_get_dt(spec);
		if (ret >= 0) {
			atomic_set_bit_to(&data->value, pin, ret != 0);
		}
	}

	return 0;
}

static int gpio_delay_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	const struct gpio_delay_config *cfg = dev->config;
	gpio_port_value_t val = 0U;

	for (uint8_t i = 0; i < cfg->ngpios; i++) {
		int ret = gpio_pin_get_dt(&cfg->gpios[i]);

		if (ret < 0) {
			return ret;
		}

		WRITE_BIT(val, i, ret != 0);
	}

	*value = val;

	return 0;
}

static int gpio_delay_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
					  gpio_port_value_t value)
{
	return gpio_delay_set(dev, mask, value);
}

static int gpio_delay_port_set_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	return gpio_delay_set(dev, pins, pins);
}

static int gpio_delay_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	return gpio_delay_set(dev, pins, 0U);
}

static int gpio_delay_port_toggle_bits(const struct device *dev, gpio_port_pins_t pins)
{
	struct gpio_delay_data *data = dev->data;

	return gpio_delay_set(dev, pins, ~(gpio_port_value_t)atomic_get(&data->value));
}

static DEVICE_API(gpio, gpio_delay_api) = {
	.pin_configure = gpio_delay_pin_configure,
	.port_get_raw = gpio_delay_port_get_raw,
	.port_set_masked_raw = gpio_delay_port_set_masked_raw,
	.port_set_bits_raw = gpio_delay_port_set_bits_raw,
	.port_clear_bits_raw = gpio_delay_port_clear_bits_raw,
	.port_toggle_bits = gpio_delay_port_toggle_bits,
};

static int gpio_delay_init(const struct device *dev)
{
	const struct gpio_delay_config *cfg = dev->config;

	for (uint8_t i = 0; i < cfg->ngpios; i++) {
		if (!gpio_is_ready_dt(&cfg->gpios[i])) {
			LOG_ERR("GPIO %u not ready", i);
			return -ENODEV;
		}
	}

	return 0;
}

#define GPIO_DELAY_DEFINE(inst)                                                                    \
	BUILD_ASSERT(DT_INST_PROP_LEN(inst, gpios) <= 32,                                          \
		     "gpio-delay: at most 32 lines per controller");                               \
	BUILD_ASSERT(DT_INST_PROP_LEN(inst, rise_delays_us) == DT_INST_PROP_LEN(inst, gpios),      \
		     "gpio-delay: one rise delay per line");                                       \
	BUILD_ASSERT(DT_INST_PROP_LEN(inst, fall_delays_us) == DT_INST_PROP_LEN(inst, gpios),      \
		     "gpio-delay: one fall delay per line");                                       \
                                                                                                   \
	static const struct gpio_dt_spec gpio_delay_gpios_##inst[] = {                             \
		DT_INST_FOREACH_PROP_ELEM_SEP(inst, gpios, GPIO_DT_SPEC_GET_BY_IDX, (,))};         \
	static const uint32_t gpio_delay_rise_##inst[] = DT_INST_PROP(inst, rise_delays_us);       \
	static const uint32_t gpio_delay_fall_##inst[] = DT_INST_PROP(inst, fall_delays_us);       \
                                                                                                   \
	static const struct gpio_delay_config gpio_delay_config_##inst = {                         \
		.common = {.port_pin_mask =                                                        \
				   GPIO_PORT_PIN_MASK_FROM_NGPIOS(DT_INST_PROP_LEN(inst, gpios))}, \
		.gpios = gpio_delay_gpios_##inst,                                                  \
		.rise_delays_us = gpio_delay_rise_##inst,                                          \
		.fall_delays_us = gpio_delay_fall_##inst,                                          \
		.ngpios = DT_INST_PROP_LEN(inst, gpios),                                           \
	};                                                                                         \
                                                                                                   \
	static struct gpio_delay_data gpio_delay_data_##inst;                                      \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, gpio_delay_init, NULL, &gpio_delay_data_##inst,                \
			      &gpio_delay_config_##inst, POST_KERNEL,                              \
			      CONFIG_GPIO_DELAY_INIT_PRIORITY, &gpio_delay_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_DELAY_DEFINE)
