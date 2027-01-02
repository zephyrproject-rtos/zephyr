/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Frédéric Mahiant
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Daisy chain of ST L6470. The chain is one shift register, 8 bits per chip:
 * each chip takes the byte it holds when CS rises. Every CS cycle is therefore
 * chain-length bytes long, and the chips that are not addressed get a NOP.
 */

#define DT_DRV_COMPAT st_l6470_daisy_chain

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "l6470.h"
#include "l6470_reg.h"

LOG_MODULE_DECLARE(l6470, CONFIG_STEPPER_LOG_LEVEL);

#define L6470_CHAIN_MAX_LEN 8

/* Longest argument of a command, in bytes */
#define L6470_MAX_ARG_LEN 3

struct l6470_chain_config {
	struct spi_dt_spec spi;
	struct gpio_dt_spec stby_rst_gpio;
	uint8_t length;
};

struct l6470_chain_data {
	/* Held for a whole command, so that commands of two chips do not mix */
	struct k_mutex lock;
};

/* One CS cycle: tx[i] goes to the chip at position i, rx[i] comes from it */
static int l6470_chain_frame(const struct device *dev, const uint8_t *tx, uint8_t *rx)
{
	const struct l6470_chain_config *config = dev->config;
	uint8_t tx_frame[L6470_CHAIN_MAX_LEN];
	uint8_t rx_frame[L6470_CHAIN_MAX_LEN] = {0};
	const struct spi_buf tx_buf = {.buf = tx_frame, .len = config->length};
	const struct spi_buf rx_buf = {.buf = rx_frame, .len = config->length};
	const struct spi_buf_set tx_set = {.buffers = &tx_buf, .count = 1};
	const struct spi_buf_set rx_set = {.buffers = &rx_buf, .count = 1};
	int ret;

	/* The first byte on the wire travels to the far end of the chain */
	for (uint8_t i = 0; i < config->length; i++) {
		tx_frame[config->length - 1 - i] = tx[i];
	}

	ret = spi_transceive_dt(&config->spi, &tx_set, &rx_set);
	k_busy_wait(L6470_T_DISCS_US);

	if (rx != NULL) {
		for (uint8_t i = 0; i < config->length; i++) {
			rx[i] = rx_frame[config->length - 1 - i];
		}
	}

	return ret;
}

struct k_mutex *l6470_chain_lock(const struct device *dev)
{
	struct l6470_chain_data *data = dev->data;

	return &data->lock;
}

int l6470_chain_xfer_byte(const struct device *dev, uint8_t position, uint8_t tx, uint8_t *rx)
{
	uint8_t tx_bytes[L6470_CHAIN_MAX_LEN] = {L6470_CMD_NOP};
	uint8_t rx_bytes[L6470_CHAIN_MAX_LEN] = {0};
	int ret;

	tx_bytes[position] = tx;
	ret = l6470_chain_frame(dev, tx_bytes, rx_bytes);
	if (rx != NULL) {
		*rx = rx_bytes[position];
	}

	return ret;
}

/* Send the same byte to every chip */
static int l6470_chain_broadcast(const struct device *dev, uint8_t byte)
{
	uint8_t tx[L6470_CHAIN_MAX_LEN];

	memset(tx, byte, sizeof(tx));

	return l6470_chain_frame(dev, tx, NULL);
}

static int l6470_chain_reset(const struct device *dev)
{
	const struct l6470_chain_config *config = dev->config;
	int ret = 0;

	if (config->stby_rst_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&config->stby_rst_gpio)) {
			return -ENODEV;
		}
		ret = gpio_pin_configure_dt(&config->stby_rst_gpio, GPIO_OUTPUT_ACTIVE);
		if (ret != 0) {
			return ret;
		}
		/* t_STBY,min = 10 us */
		k_busy_wait(10);
		ret = gpio_pin_set_dt(&config->stby_rst_gpio, 0);
	} else {
		/*
		 * The controller may have restarted in the middle of a command:
		 * NOPs complete any argument a chip is still waiting for, so that
		 * ResetDevice is taken as a command.
		 */
		for (int i = 0; ret == 0 && i < L6470_MAX_ARG_LEN; i++) {
			ret = l6470_chain_broadcast(dev, L6470_CMD_NOP);
		}
		if (ret == 0) {
			ret = l6470_chain_broadcast(dev, L6470_CMD_RESET_DEVICE);
		}
	}
	if (ret != 0) {
		return ret;
	}

	/* Logic (t_logicwu = 45 us) and charge pump (t_cpwu = 650 us) wake-up */
	k_sleep(K_MSEC(1));

	return 0;
}

static int l6470_chain_init(const struct device *dev)
{
	const struct l6470_chain_config *config = dev->config;
	struct l6470_chain_data *data = dev->data;
	int ret;

	k_mutex_init(&data->lock);

	if (!spi_is_ready_dt(&config->spi)) {
		LOG_ERR("%s: SPI bus not ready", dev->name);
		return -ENODEV;
	}

	/* All chips at once, before any of them is configured */
	ret = l6470_chain_reset(dev);
	if (ret != 0) {
		LOG_ERR("%s: reset failed (%d)", dev->name, ret);
	}

	return ret;
}

#define L6470_CHAIN_DEFINE(inst)                                                                   \
	BUILD_ASSERT(DT_INST_PROP(inst, chain_length) >= 1 &&                                      \
			     DT_INST_PROP(inst, chain_length) <= L6470_CHAIN_MAX_LEN,              \
		     "L6470 chain-length out of range");                                           \
	static const struct l6470_chain_config l6470_chain_config_##inst = {                       \
		.spi = SPI_DT_SPEC_INST_GET(inst, L6470_SPI_OPERATION),                            \
		.stby_rst_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, stby_rst_gpios, {0}),              \
		.length = DT_INST_PROP(inst, chain_length),                                        \
	};                                                                                         \
	static struct l6470_chain_data l6470_chain_data_##inst;                                    \
	DEVICE_DT_INST_DEFINE(inst, l6470_chain_init, NULL, &l6470_chain_data_##inst,              \
			      &l6470_chain_config_##inst, POST_KERNEL,                             \
			      CONFIG_STEPPER_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(L6470_CHAIN_DEFINE)
