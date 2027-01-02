/*
 * Copyright (c) 2026 RISE Lab, IIT Madras
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT shakti_gpio

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* Register offsets from the GPIO base */
#define GPIO_DIR	0x00
#define GPIO_DATA	0x08
#define GPIO_SET	0x10
#define GPIO_CLEAR	0x18
#define GPIO_TOGGLE	0x20

struct gpio_shakti_config {
	struct gpio_driver_config common;
	DEVICE_MMIO_NAMED_ROM(reg_base);
};

struct gpio_shakti_data {
	struct gpio_driver_data common;
	DEVICE_MMIO_NAMED_RAM(reg_base);
};

#define DEV_CFG(dev) ((const struct gpio_shakti_config *)(dev)->config)
#define DEV_DATA(dev) ((struct gpio_shakti_data *)(dev)->data)

static int gpio_shakti_pin_configure(const struct device *dev, gpio_pin_t pin,
				     gpio_flags_t flags)
{
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, reg_base);

	if ((flags & (GPIO_PULL_UP | GPIO_PULL_DOWN | GPIO_SINGLE_ENDED)) != 0) {
		return -ENOTSUP;
	}

	uint32_t dir = sys_read32(base + GPIO_DIR);

	if (flags & GPIO_OUTPUT) {
		dir |= BIT(pin);
		sys_write32(dir, base + GPIO_DIR);
		if (flags & GPIO_OUTPUT_INIT_HIGH) {
			sys_write32(BIT(pin), base + GPIO_SET);
		} else if (flags & GPIO_OUTPUT_INIT_LOW) {
			sys_write32(BIT(pin), base + GPIO_CLEAR);
		}
	} else if (flags & GPIO_INPUT) {
		dir &= ~BIT(pin);
		sys_write32(dir, base + GPIO_DIR);
	} else {
		return -ENOTSUP;
	}

	return 0;
}

static int gpio_shakti_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, reg_base);

	*value = sys_read32(base + GPIO_DATA);
	return 0;
}

static int gpio_shakti_port_set_masked_raw(const struct device *dev,
					   gpio_port_pins_t mask,
					   gpio_port_value_t value)
{
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, reg_base);

	sys_write32(mask & value, base + GPIO_SET);
	sys_write32(mask & ~value, base + GPIO_CLEAR);

	return 0;
}

static int gpio_shakti_port_set_bits_raw(const struct device *dev, gpio_port_pins_t mask)
{
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, reg_base);

	sys_write32(mask, base + GPIO_SET);
	return 0;
}

static int gpio_shakti_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t mask)
{
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, reg_base);

	sys_write32(mask, base + GPIO_CLEAR);
	return 0;
}

static int gpio_shakti_port_toggle_bits(const struct device *dev, gpio_port_pins_t mask)
{
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, reg_base);

	sys_write32(mask, base + GPIO_TOGGLE);
	return 0;
}

static DEVICE_API(gpio, gpio_shakti_driver_api) = {
	.pin_configure = gpio_shakti_pin_configure,
	.port_get_raw = gpio_shakti_port_get_raw,
	.port_set_masked_raw = gpio_shakti_port_set_masked_raw,
	.port_set_bits_raw = gpio_shakti_port_set_bits_raw,
	.port_clear_bits_raw = gpio_shakti_port_clear_bits_raw,
	.port_toggle_bits = gpio_shakti_port_toggle_bits,
};

static int gpio_shakti_init(const struct device *dev)
{
	DEVICE_MMIO_NAMED_MAP(dev, reg_base, K_MEM_CACHE_NONE);

	return 0;
}

#define GPIO_SHAKTI_INIT(n) \
	static const struct gpio_shakti_config gpio_shakti_cfg_##n = { \
		.common = GPIO_COMMON_CONFIG_FROM_DT_INST(n), \
		DEVICE_MMIO_NAMED_ROM_INIT(reg_base, DT_DRV_INST(n)), \
	}; \
	static struct gpio_shakti_data gpio_shakti_data_##n; \
	DEVICE_DT_INST_DEFINE(n, gpio_shakti_init, NULL, \
			      &gpio_shakti_data_##n, &gpio_shakti_cfg_##n, \
			      PRE_KERNEL_1, CONFIG_GPIO_INIT_PRIORITY, \
			      &gpio_shakti_driver_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_SHAKTI_INIT)
