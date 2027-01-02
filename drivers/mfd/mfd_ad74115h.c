/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT adi_ad74115h

#include <errno.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mfd/ad74115h.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/dt-bindings/mfd/ad74115h.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(mfd_ad74115h, CONFIG_MFD_LOG_LEVEL);

#define AD74115H_REG_NOP           0x00U
#define AD74115H_REG_CH_FUNC_SETUP 0x01U
#define AD74115H_REG_READ_SELECT   0x64U
#define AD74115H_REG_CMD_KEY       0x78U

#define AD74115H_CH_FUNC_MASK GENMASK(3, 0)

/* 0 V in the -12 V to 12 V output range */
#define AD74115H_DAC_CODE_BIPOLAR_ZERO 0x2000U

#define AD74115H_CMD_KEY_RESET1 0x15FAU
#define AD74115H_CMD_KEY_RESET2 0xAF51U

#define AD74115H_READ_ADDR_MASK GENMASK(6, 0)

#define AD74115H_FRAME_SIZE       4U
#define AD74115H_RESET_PULSE_MS   100U
#define AD74115H_RESET_DELAY_MS   1U
/* The isolated supply of the device can take about a second to come up */
#define AD74115H_READY_TIMEOUT_MS 2000U
#define AD74115H_READY_POLL_MS    10U
#define AD74115H_CH_FUNC_DELAY_MS 1U

struct mfd_ad74115h_config {
	struct spi_dt_spec bus;
	struct gpio_dt_spec reset_gpio;
	uint8_t ch_func;
	bool dac_bipolar;
};

struct mfd_ad74115h_data {
	struct k_mutex lock;
};

static uint8_t ad74115h_crc(const uint8_t *frame)
{
	return crc8_ccitt(0U, frame, AD74115H_FRAME_SIZE - 1U);
}

static int ad74115h_transfer(const struct device *dev, uint8_t *tx, uint8_t *rx)
{
	const struct mfd_ad74115h_config *config = dev->config;
	const struct spi_buf tx_buf = {.buf = tx, .len = AD74115H_FRAME_SIZE};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1U};
	struct spi_buf rx_buf = {.buf = rx, .len = AD74115H_FRAME_SIZE};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1U};

	return spi_transceive_dt(&config->bus, &tx_set, (rx != NULL) ? &rx_set : NULL);
}

static int ad74115h_write(const struct device *dev, uint8_t reg, uint16_t val)
{
	uint8_t tx[AD74115H_FRAME_SIZE];

	tx[0] = reg;
	sys_put_be16(val, &tx[1]);
	tx[3] = ad74115h_crc(tx);

	return ad74115h_transfer(dev, tx, NULL);
}

static int ad74115h_read(const struct device *dev, uint8_t reg, uint16_t *val)
{
	uint8_t tx[AD74115H_FRAME_SIZE] = {AD74115H_REG_NOP, 0U, 0U, 0U};
	uint8_t rx[AD74115H_FRAME_SIZE];
	int ret;

	ret = ad74115h_write(dev, AD74115H_REG_READ_SELECT, reg);
	if (ret != 0) {
		return ret;
	}

	tx[3] = ad74115h_crc(tx);
	ret = ad74115h_transfer(dev, tx, rx);
	if (ret != 0) {
		return ret;
	}

	if ((ad74115h_crc(rx) != rx[3]) || (FIELD_GET(AD74115H_READ_ADDR_MASK, rx[0]) != reg)) {
		LOG_DBG("invalid frame reading register 0x%02x (%02x %02x %02x %02x)", reg, rx[0],
			rx[1], rx[2], rx[3]);
		return -EIO;
	}

	*val = sys_get_be16(&rx[1]);

	return 0;
}

int mfd_ad74115h_reg_read(const struct device *dev, uint8_t reg, uint16_t *val)
{
	struct mfd_ad74115h_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = ad74115h_read(dev, reg, val);
	k_mutex_unlock(&data->lock);

	return ret;
}

int mfd_ad74115h_reg_write(const struct device *dev, uint8_t reg, uint16_t val)
{
	struct mfd_ad74115h_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = ad74115h_write(dev, reg, val);
	k_mutex_unlock(&data->lock);

	return ret;
}

int mfd_ad74115h_reg_update(const struct device *dev, uint8_t reg, uint16_t mask, uint16_t val)
{
	struct mfd_ad74115h_data *data = dev->data;
	uint16_t tmp;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);

	ret = ad74115h_read(dev, reg, &tmp);
	if (ret == 0) {
		tmp = (tmp & ~mask) | (val & mask);
		ret = ad74115h_write(dev, reg, tmp);
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

uint8_t mfd_ad74115h_ch_func(const struct device *dev)
{
	const struct mfd_ad74115h_config *config = dev->config;

	return config->ch_func;
}

static int ad74115h_reset(const struct device *dev)
{
	const struct mfd_ad74115h_config *config = dev->config;
	int ret;

	if (config->reset_gpio.port != NULL) {
		ret = gpio_pin_configure_dt(&config->reset_gpio, GPIO_OUTPUT_ACTIVE);
		if (ret != 0) {
			return ret;
		}

		k_msleep(AD74115H_RESET_PULSE_MS);

		ret = gpio_pin_set_dt(&config->reset_gpio, 0);
	} else {
		ret = ad74115h_write(dev, AD74115H_REG_CMD_KEY, AD74115H_CMD_KEY_RESET1);
		if (ret != 0) {
			return ret;
		}

		ret = ad74115h_write(dev, AD74115H_REG_CMD_KEY, AD74115H_CMD_KEY_RESET2);
	}

	if (ret != 0) {
		return ret;
	}

	k_msleep(AD74115H_RESET_DELAY_MS);

	return 0;
}

static int ad74115h_wait_ready(const struct device *dev)
{
	int64_t timeout = k_uptime_get() + AD74115H_READY_TIMEOUT_MS;
	uint16_t val;
	int ret;

	do {
		ret = ad74115h_read(dev, AD74115H_REG_CH_FUNC_SETUP, &val);
		if (ret != -EIO) {
			return ret;
		}

		k_msleep(AD74115H_READY_POLL_MS);
	} while (k_uptime_get() < timeout);

	LOG_ERR("no response from device");

	return -EIO;
}

static int ad74115h_set_ch_func(const struct device *dev)
{
	const struct mfd_ad74115h_config *config = dev->config;
	uint16_t val;
	int ret;

	/* The channel function is changed through high impedance */
	ret = ad74115h_write(dev, AD74115H_REG_CH_FUNC_SETUP, AD74115H_CH_FUNC_HIGH_IMPEDANCE);
	if (ret != 0) {
		return ret;
	}

	k_msleep(AD74115H_CH_FUNC_DELAY_MS);

	if (config->dac_bipolar) {
		/* The range is selected before the output is enabled, starting at 0 V */
		ret = ad74115h_write(dev, AD74115H_REG_DAC_CODE, AD74115H_DAC_CODE_BIPOLAR_ZERO);
		if (ret != 0) {
			return ret;
		}

		/* OUTPUT_CONFIG is at its reset value after the device reset */
		ret = ad74115h_write(dev, AD74115H_REG_OUTPUT_CONFIG,
				     AD74115H_OUTPUT_CONFIG_VOUT_BIPOLAR);
		if (ret != 0) {
			return ret;
		}
	}

	ret = ad74115h_write(dev, AD74115H_REG_CH_FUNC_SETUP, config->ch_func);
	if (ret != 0) {
		return ret;
	}

	k_msleep(AD74115H_CH_FUNC_DELAY_MS);

	/* Verify that writes reach the device */
	ret = ad74115h_read(dev, AD74115H_REG_CH_FUNC_SETUP, &val);
	if (ret != 0) {
		return ret;
	}

	if (FIELD_GET(AD74115H_CH_FUNC_MASK, val) != config->ch_func) {
		LOG_ERR("channel function not applied (CH_FUNC_SETUP 0x%04x)", val);
		return -EIO;
	}

	return 0;
}

static int mfd_ad74115h_init(const struct device *dev)
{
	const struct mfd_ad74115h_config *config = dev->config;
	struct mfd_ad74115h_data *data = dev->data;
	int ret;

	k_mutex_init(&data->lock);

	if (!spi_is_ready_dt(&config->bus)) {
		LOG_ERR_DEVICE_NOT_READY(config->bus.bus);
		return -ENODEV;
	}

	if ((config->reset_gpio.port != NULL) && !gpio_is_ready_dt(&config->reset_gpio)) {
		LOG_ERR_DEVICE_NOT_READY(config->reset_gpio.port);
		return -ENODEV;
	}

	ret = ad74115h_reset(dev);
	if (ret != 0) {
		LOG_ERR("reset failed (%d)", ret);
		return ret;
	}

	ret = ad74115h_wait_ready(dev);
	if (ret != 0) {
		return ret;
	}

	return ad74115h_set_ch_func(dev);
}

#define MFD_AD74115H_DEFINE(inst)                                                                  \
	BUILD_ASSERT(!DT_INST_PROP(inst, adi_dac_bipolar) ||                                       \
			     (DT_INST_PROP(inst, adi_ch_func) == AD74115H_CH_FUNC_VOLTAGE_OUTPUT), \
		     "adi,dac-bipolar requires the voltage output channel function");              \
                                                                                                   \
	static const struct mfd_ad74115h_config mfd_ad74115h_config_##inst = {                     \
		.bus = SPI_DT_SPEC_INST_GET(inst, SPI_WORD_SET(8) | SPI_TRANSFER_MSB),             \
		.reset_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, reset_gpios, {0}),                    \
		.ch_func = DT_INST_PROP(inst, adi_ch_func),                                        \
		.dac_bipolar = DT_INST_PROP(inst, adi_dac_bipolar),                                \
	};                                                                                         \
                                                                                                   \
	static struct mfd_ad74115h_data mfd_ad74115h_data_##inst;                                  \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, mfd_ad74115h_init, NULL, &mfd_ad74115h_data_##inst,            \
			      &mfd_ad74115h_config_##inst, POST_KERNEL, CONFIG_MFD_INIT_PRIORITY,  \
			      NULL);

DT_INST_FOREACH_STATUS_OKAY(MFD_AD74115H_DEFINE)
