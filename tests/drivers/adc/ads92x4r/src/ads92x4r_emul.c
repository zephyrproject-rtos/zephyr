/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Simulated ADS9224R and ADS9234R on the emulated SPI bus of native_sim. */

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "ads92x4r_emul.h"

#define OP_NOP0  0x0U
#define OP_WRITE 0x1U

static int ads92x4r_emul_io(const struct emul *target, const struct spi_config *config,
			    const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	const struct ads92x4r_emul_config *cfg = target->cfg;
	struct ads92x4r_emul_data *data = target->data;
	uint16_t cmd;

	if (tx_bufs == NULL || tx_bufs->count != 1U || tx_bufs->buffers[0].len != 2U ||
	    rx_bufs == NULL || rx_bufs->count != 1U || rx_bufs->buffers[0].len != 2U) {
		data->bad_frames++;
		return -EIO;
	}

	if (SPI_MODE_GET(config->operation) != 0U || SPI_WORD_SIZE_GET(config->operation) != 8U ||
	    gpio_emul_output_get_dt(&cfg->convst_gpio) != 1) {
		data->bad_frames++;
	}

	cmd = sys_get_be16(tx_bufs->buffers[0].buf);
	sys_put_be16(data->word, rx_bufs->buffers[0].buf);

	switch (cmd >> 12) {
	case OP_NOP0:
		data->reads++;
		break;
	case OP_WRITE:
		data->reg[(cmd >> 8) & 0x7U] = cmd & 0xFFU;
		if (data->writes < ADS92X4R_EMUL_LOG_SIZE) {
			data->written[data->writes] = cmd & 0x7FFU;
		}
		data->writes++;
		break;
	default:
		data->bad_frames++;
		break;
	}

	return 0;
}

static int ads92x4r_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(target);
	ARG_UNUSED(parent);

	return 0;
}

static const struct spi_emul_api ads92x4r_emul_api = {
	.io = ads92x4r_emul_io,
};

#define ADS92X4R_EMUL(n)                                                                           \
	static struct ads92x4r_emul_data ads92x4r_emul_data_##n;                                   \
	static const struct ads92x4r_emul_config ads92x4r_emul_config_##n = {                      \
		.convst_gpio = GPIO_DT_SPEC_GET(n, convst_gpios),                                  \
	};                                                                                         \
	EMUL_DT_DEFINE(n, ads92x4r_emul_init, &ads92x4r_emul_data_##n, &ads92x4r_emul_config_##n,  \
		       &ads92x4r_emul_api, NULL);

DT_FOREACH_STATUS_OKAY(ti_ads9224r, ADS92X4R_EMUL)
DT_FOREACH_STATUS_OKAY(ti_ads9234r, ADS92X4R_EMUL)
