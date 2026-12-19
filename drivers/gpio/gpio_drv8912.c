/*
 * Copyright (c) 2026 BayLibre, SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_drv8912_gpio

/**
 * @file Driver for the TI DRV8912-Q1 half-bridge driver
 *
 * Each of the twelve half-bridges is a GPIO pin. High ties the output to VM,
 * low ties it to ground and disconnected leaves it floating.
 */

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(gpio_drv8912, CONFIG_GPIO_LOG_LEVEL);

#if CONFIG_SPI_INIT_PRIORITY >= CONFIG_GPIO_DRV8912_INIT_PRIORITY
#error SPI_INIT_PRIORITY must be lower than GPIO_DRV8912_INIT_PRIORITY
#endif

#define DRV8912_REG_IC_STAT     0x00U
#define DRV8912_REG_CONFIG_CTRL 0x07U
#define DRV8912_REG_OP_CTRL_1   0x08U

/* NPOR only reads back as one after the faults have been cleared. */
#define DRV8912_IC_STAT_NPOR   BIT(0)
#define DRV8912_IC_STAT_OVP    BIT(1)
#define DRV8912_IC_STAT_FAULTS GENMASK(6, 1)

/* CLR_FLT clears itself, EXT_OVP stays until it is written again. */
#define DRV8912_CONFIG_CLR_FLT BIT(0)
#define DRV8912_CONFIG_EXT_OVP BIT(1)

/* Overvoltage threshold selected at reset, in millivolts. */
#define DRV8912_OVP_STANDARD_MV 21000

/* Sixteen bit frame with a read flag, a six bit address and a data byte. */
#define DRV8912_FRAME_READ BIT(14)
#define DRV8912_FRAME_ADDR GENMASK(13, 8)
#define DRV8912_FRAME_DATA GENMASK(7, 0)

/* The two top bits of every answer are always one. */
#define DRV8912_ANSWER_MARK GENMASK(15, 14)

#define DRV8912_NUM_HALF_BRIDGES 12U
#define DRV8912_BRIDGES_PER_REG  4U
#define DRV8912_NUM_OP_CTRL_REGS (DRV8912_NUM_HALF_BRIDGES / DRV8912_BRIDGES_PER_REG)

/* The device can ignore the bus for up to 1 ms after nSLEEP goes high. */
#define DRV8912_WAKE_TIME_US 1000U
/* Minimum gap between two writes. */
#define DRV8912_WRITE_GAP_US 3U

/* The OVP flag can stay latched for a moment after the threshold is raised. */
#define DRV8912_OVP_SETTLE_US  1000U
#define DRV8912_CLEAR_ATTEMPTS 5U

struct drv8912_config {
	/* gpio_driver_config needs to be first */
	struct gpio_driver_config common;
	struct spi_dt_spec bus;
	struct gpio_dt_spec nsleep;
	struct gpio_dt_spec nfault;
	/* Configuration register value, without the CLR_FLT command. */
	uint8_t config_ctrl;
};

struct drv8912_data {
	/* gpio_driver_data needs to be first */
	struct gpio_driver_data common;
	struct k_mutex lock;
	/*
	 * A half-bridge has three states, hence two masks. Bit N of driven
	 * tells whether pin N drives its output, bit N of high to which rail.
	 */
	gpio_port_pins_t driven;
	gpio_port_value_t high;
	/*
	 * Last value written to each OP_CTRL register. A pin shares its register
	 * with three others, and writes that change nothing are skipped.
	 */
	uint8_t op_ctrl[DRV8912_NUM_OP_CTRL_REGS];
};

static int drv8912_transfer(const struct device *dev, uint16_t frame, uint8_t *report)
{
	const struct drv8912_config *config = dev->config;
	uint8_t tx[2];
	uint8_t rx[2];
	const struct spi_buf tx_buf = {.buf = tx, .len = sizeof(tx)};
	const struct spi_buf rx_buf = {.buf = rx, .len = sizeof(rx)};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};
	uint16_t answer;
	int ret;

	__ASSERT(!k_is_in_isr(), "attempt to access SPI from ISR");

	sys_put_be16(frame, tx);

	ret = spi_transceive_dt(&config->bus, &tx_set, &rx_set);
	if (ret < 0) {
		LOG_ERR("SPI transfer failed (%d)", ret);
		return ret;
	}

	answer = sys_get_be16(rx);

	if ((answer & DRV8912_ANSWER_MARK) != DRV8912_ANSWER_MARK) {
		LOG_ERR("no answer from the device (0x%04x)", answer);
		return -EIO;
	}

	/* The fault summary is ignored, IC_STAT is read instead. */
	if (report != NULL) {
		*report = FIELD_GET(DRV8912_FRAME_DATA, answer);
	}

	return 0;
}

static int drv8912_write_reg(const struct device *dev, uint8_t addr, uint8_t value)
{
	uint16_t frame =
		FIELD_PREP(DRV8912_FRAME_ADDR, addr) | FIELD_PREP(DRV8912_FRAME_DATA, value);
	int ret;

	ret = drv8912_transfer(dev, frame, NULL);
	if (ret < 0) {
		return ret;
	}

	k_busy_wait(DRV8912_WRITE_GAP_US);

	return 0;
}

static int drv8912_read_reg(const struct device *dev, uint8_t addr, uint8_t *value)
{
	uint16_t frame = DRV8912_FRAME_READ | FIELD_PREP(DRV8912_FRAME_ADDR, addr);

	return drv8912_transfer(dev, frame, value);
}

/* Two bits per half-bridge, low-side enable first. Both clear floats the output. */
static uint8_t drv8912_op_ctrl_value(gpio_port_pins_t driven, gpio_port_value_t high, uint8_t index)
{
	uint8_t value = 0;

	for (uint8_t i = 0; i < DRV8912_BRIDGES_PER_REG; i++) {
		uint8_t bridge = index * DRV8912_BRIDGES_PER_REG + i;

		if ((driven & BIT(bridge)) == 0) {
			continue;
		}

		if ((high & BIT(bridge)) != 0) {
			value |= BIT(2 * i + 1);
		} else {
			value |= BIT(2 * i);
		}
	}

	return value;
}

/*
 * Write only the registers that change, with the lock held. After a failed
 * write, the next call rewrites whatever still differs.
 */
static int drv8912_apply(const struct device *dev, gpio_port_pins_t driven, gpio_port_value_t high)
{
	struct drv8912_data *data = dev->data;

	for (uint8_t i = 0; i < DRV8912_NUM_OP_CTRL_REGS; i++) {
		uint8_t value = drv8912_op_ctrl_value(driven, high, i);
		int ret;

		if (value == data->op_ctrl[i]) {
			continue;
		}

		ret = drv8912_write_reg(dev, DRV8912_REG_OP_CTRL_1 + i, value);
		if (ret < 0) {
			return ret;
		}

		data->op_ctrl[i] = value;
	}

	data->driven = driven;
	data->high = high;

	return 0;
}

static int drv8912_pin_configure(const struct device *dev, gpio_pin_t pin, gpio_flags_t flags)
{
	struct drv8912_data *data = dev->data;
	gpio_port_pins_t driven;
	gpio_port_value_t high;
	int ret;

	/* The outputs cannot be read back. */
	if ((flags & GPIO_INPUT) != 0) {
		return -ENOTSUP;
	}

	/* Push-pull only, with no bias. */
	if ((flags & (GPIO_SINGLE_ENDED | GPIO_PULL_UP | GPIO_PULL_DOWN)) != 0) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	driven = data->driven;
	high = data->high;

	if ((flags & GPIO_OUTPUT) == 0) {
		driven &= ~BIT(pin);
	} else {
		driven |= BIT(pin);

		if ((flags & GPIO_OUTPUT_INIT_HIGH) != 0) {
			high |= BIT(pin);
		} else if ((flags & GPIO_OUTPUT_INIT_LOW) != 0) {
			high &= ~BIT(pin);
		}
	}

	ret = drv8912_apply(dev, driven, high);

	k_mutex_unlock(&data->lock);

	return ret;
}

static int drv8912_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	struct drv8912_data *data = dev->data;

	/* The outputs cannot be read back, so return the last requested levels. */
	k_mutex_lock(&data->lock, K_FOREVER);
	*value = data->high;
	k_mutex_unlock(&data->lock);

	return 0;
}

static int drv8912_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
				       gpio_port_value_t value)
{
	struct drv8912_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = drv8912_apply(dev, data->driven, (data->high & ~mask) | (value & mask));
	k_mutex_unlock(&data->lock);

	return ret;
}

static int drv8912_port_set_bits_raw(const struct device *dev, gpio_port_pins_t mask)
{
	return drv8912_port_set_masked_raw(dev, mask, mask);
}

static int drv8912_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t mask)
{
	return drv8912_port_set_masked_raw(dev, mask, 0);
}

static int drv8912_port_toggle_bits(const struct device *dev, gpio_port_pins_t mask)
{
	struct drv8912_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = drv8912_apply(dev, data->driven, data->high ^ mask);
	k_mutex_unlock(&data->lock);

	return ret;
}

static DEVICE_API(gpio, drv8912_api) = {
	.pin_configure = drv8912_pin_configure,
	.port_get_raw = drv8912_port_get_raw,
	.port_set_masked_raw = drv8912_port_set_masked_raw,
	.port_set_bits_raw = drv8912_port_set_bits_raw,
	.port_clear_bits_raw = drv8912_port_clear_bits_raw,
	.port_toggle_bits = drv8912_port_toggle_bits,
};

static int drv8912_init(const struct device *dev)
{
	const struct drv8912_config *config = dev->config;
	struct drv8912_data *data = dev->data;
	uint8_t status;
	int ret;

	k_mutex_init(&data->lock);

	if (!spi_is_ready_dt(&config->bus)) {
		LOG_ERR("SPI bus %s not ready", config->bus.bus->name);
		return -ENODEV;
	}

	if (config->nsleep.port != NULL) {
		if (!gpio_is_ready_dt(&config->nsleep)) {
			LOG_ERR("GPIO port %s not ready", config->nsleep.port->name);
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&config->nsleep, GPIO_OUTPUT_ACTIVE);
		if (ret < 0) {
			LOG_ERR("unable to configure nSLEEP pin %u (%d)", config->nsleep.pin, ret);
			return ret;
		}

		k_busy_wait(DRV8912_WAKE_TIME_US);
	}

	if (config->nfault.port != NULL) {
		if (!gpio_is_ready_dt(&config->nfault)) {
			LOG_ERR("GPIO port %s not ready", config->nfault.port->name);
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&config->nfault, GPIO_INPUT);
		if (ret < 0) {
			LOG_ERR("unable to configure nFAULT pin %u (%d)", config->nfault.pin, ret);
			return ret;
		}
	}

	/* A SoC reset does not reset the device, so float every output first. */
	for (uint8_t i = 0; i < DRV8912_NUM_OP_CTRL_REGS; i++) {
		ret = drv8912_write_reg(dev, DRV8912_REG_OP_CTRL_1 + i, 0);
		if (ret < 0) {
			return ret;
		}

		data->op_ctrl[i] = 0;
	}

	/* Raise the threshold before clearing, or the overvoltage fault latches again. */
	ret = drv8912_write_reg(dev, DRV8912_REG_CONFIG_CTRL, config->config_ctrl);
	if (ret < 0) {
		return ret;
	}

	k_busy_wait(DRV8912_OVP_SETTLE_US);

	for (uint8_t attempt = 0; attempt < DRV8912_CLEAR_ATTEMPTS; attempt++) {
		ret = drv8912_write_reg(dev, DRV8912_REG_CONFIG_CTRL,
					config->config_ctrl | DRV8912_CONFIG_CLR_FLT);
		if (ret < 0) {
			return ret;
		}

		ret = drv8912_read_reg(dev, DRV8912_REG_IC_STAT, &status);
		if (ret < 0) {
			return ret;
		}

		if ((status & DRV8912_IC_STAT_OVP) == 0) {
			break;
		}

		k_busy_wait(DRV8912_OVP_SETTLE_US);
	}

	/* Faults left after init are logged, not fatal. */
	if ((status & DRV8912_IC_STAT_NPOR) == 0) {
		LOG_WRN("device still reports its power-on reset state (0x%02x)", status);
	}

	if ((status & DRV8912_IC_STAT_OVP) != 0) {
		LOG_WRN("overvoltage still latched after init (0x%02x), check the VM supply",
			status);
	}

	if ((status & DRV8912_IC_STAT_FAULTS) != 0) {
		LOG_WRN("faults latched right after init, IC_STAT is 0x%02x", status);
	}

	if (config->nfault.port != NULL && gpio_pin_get_dt(&config->nfault) == 1) {
		LOG_WRN("nFAULT is asserted");
	}

	return 0;
}

/* SPI mode 1: the clock idles low and data is sampled on the falling edge. */
#define DRV8912_SPI_OPERATION                                                                      \
	(SPI_OP_MODE_CONTROLLER | SPI_MODE_CPHA | SPI_TRANSFER_MSB | SPI_WORD_SET(8))

/* The binding only allows the two thresholds of the device. */
#define DRV8912_CONFIG_CTRL_INIT(inst)                                                             \
	(DT_INST_PROP(inst, overvoltage_protection_millivolt) > DRV8912_OVP_STANDARD_MV            \
		 ? DRV8912_CONFIG_EXT_OVP                                                          \
		 : 0)

#define DRV8912_INIT(inst)                                                                         \
	static struct drv8912_data drv8912_data_##inst;                                            \
                                                                                                   \
	static const struct drv8912_config drv8912_config_##inst = {                               \
		.common =                                                                          \
			{                                                                          \
				.port_pin_mask = GPIO_PORT_PIN_MASK_FROM_DT_INST(inst),            \
			},                                                                         \
		.bus = SPI_DT_SPEC_INST_GET(inst, DRV8912_SPI_OPERATION),                          \
		.nsleep = GPIO_DT_SPEC_INST_GET_OR(inst, nsleep_gpios, {0}),                       \
		.nfault = GPIO_DT_SPEC_INST_GET_OR(inst, nfault_gpios, {0}),                       \
		.config_ctrl = DRV8912_CONFIG_CTRL_INIT(inst),                                     \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, drv8912_init, NULL, &drv8912_data_##inst,                      \
			      &drv8912_config_##inst, POST_KERNEL,                                 \
			      CONFIG_GPIO_DRV8912_INIT_PRIORITY, &drv8912_api);

DT_INST_FOREACH_STATUS_OKAY(DRV8912_INIT)
