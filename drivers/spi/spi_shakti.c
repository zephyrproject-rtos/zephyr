/*
 * Copyright (c) 2026 RISE Lab, IIT Madras
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT shakti_sspi

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(spi_shakti, CONFIG_SPI_LOG_LEVEL);

#include "spi_context.h"

struct spi_shakti_regs {
	uint32_t comm_control; /* 0x00 */
	uint32_t clk_control;  /* 0x04 */
	uint8_t data_tx;       /* 0x08 */
	uint8_t _res_tx0;
	uint16_t _res_tx1;
	uint8_t data_rx; /* 0x0C */
	uint8_t _res_rx0;
	uint16_t _res_rx1;
	uint16_t intr_en; /* 0x10 */
	uint16_t _res0;
	uint8_t fifo_status; /* 0x14 */
	uint8_t _res1;
	uint16_t _res2;
	uint8_t comm_status; /* 0x18 */
};

/* comm_control register bits */
#define SPI_MASTER           BIT(0)
#define SPI_ENABLE           BIT(1)
#define SPI_LSB_FIRST        BIT(2)
#define SPI_COMM_MODE(x)     ((x) << 4)
#define SPI_TOTAL_BITS_TX(x) ((x) << 6)
#define SPI_TOTAL_BITS_RX(x) ((x) << 14)
#define SPI_OUT_EN_SCLK      BIT(22)
#define SPI_OUT_EN_NCS       BIT(23)
#define SPI_OUT_EN_MISO      BIT(24)
#define SPI_OUT_EN_MOSI      BIT(25)

/* clk_control register bits */
#define SPI_CLK_POLARITY BIT(0)
#define SPI_CLK_PHASE    BIT(1)
#define SPI_PRESCALE(x)  ((x) << 2)

/* comm_status register bits */
#define SPI_BUSY BIT(0)

#define SPI_COMM_FULL_DUPLEX 3

/* give up on a stuck transfer after this long */
#define SPI_XFER_TIMEOUT_US 100000

struct spi_shakti_config {
	uintptr_t base;
	uint32_t clock_freq;
};

struct spi_shakti_data {
	struct spi_context ctx;
};

static int spi_shakti_transceive(const struct device *dev, const struct spi_config *config,
				 const struct spi_buf_set *tx_bufs,
				 const struct spi_buf_set *rx_bufs)
{
	const struct spi_shakti_config *cfg = dev->config;
	struct spi_shakti_data *data = dev->data;
	volatile struct spi_shakti_regs *regs = (volatile struct spi_shakti_regs *)cfg->base;

	if (SPI_WORD_SIZE_GET(config->operation) != 8 ||
	    SPI_OP_MODE_GET(config->operation) != SPI_OP_MODE_CONTROLLER ||
	    (config->operation & (SPI_HALF_DUPLEX | SPI_MODE_LOOP)) != 0U) {
		return -ENOTSUP;
	}

	if (config->frequency == 0U || config->frequency > cfg->clock_freq) {
		return -EINVAL;
	}

	uint32_t prescaler = DIV_ROUND_UP((uint64_t)cfg->clock_freq, config->frequency) - 1U;

	if (prescaler > UINT8_MAX) {
		return -ENOTSUP;
	}

	spi_context_lock(&data->ctx, false, NULL, NULL, config);
	data->ctx.config = config;

	uint32_t clk = SPI_PRESCALE(prescaler);

	if (config->operation & SPI_MODE_CPOL) {
		clk |= SPI_CLK_POLARITY;
	}
	if (config->operation & SPI_MODE_CPHA) {
		clk |= SPI_CLK_PHASE;
	}
	regs->clk_control = clk;

	/* keep hardware NCS enabled CS is the GPIO */
	uint32_t comm_base = SPI_MASTER | SPI_COMM_MODE(SPI_COMM_FULL_DUPLEX) | SPI_OUT_EN_SCLK |
			     SPI_OUT_EN_NCS | SPI_OUT_EN_MOSI;

	if (config->operation & SPI_TRANSFER_LSB) {
		comm_base |= SPI_LSB_FIRST;
	}

	/* one 8-bit frame per hardware transaction */
	uint32_t comm = comm_base | SPI_TOTAL_BITS_TX(8) | SPI_TOTAL_BITS_RX(8);

	spi_context_buffers_setup(&data->ctx, tx_bufs, rx_bufs, 1);

	int ret = 0;

	spi_context_cs_control(&data->ctx, true);

	while (spi_context_tx_on(&data->ctx) || spi_context_rx_on(&data->ctx)) {
		/* clock out the dummy byte when we are only receiving */
		uint8_t out = spi_context_tx_buf_on(&data->ctx) ? *data->ctx.tx_buf : 0x00;
		uint32_t start = k_cycle_get_32();

		/* disable to enable edge starts the shift */
		regs->comm_control = comm;
		regs->data_tx = out;
		regs->comm_control = comm | SPI_ENABLE;

		while (regs->comm_status & SPI_BUSY) {
			if (k_cycle_get_32() - start > k_us_to_cyc_ceil32(SPI_XFER_TIMEOUT_US)) {
				LOG_ERR("timed out waiting for transfer");
				ret = -ETIMEDOUT;
				goto done;
			}
		}

		uint8_t in = regs->data_rx;

		if (spi_context_rx_buf_on(&data->ctx)) {
			*data->ctx.rx_buf = in;
		}

		spi_context_update_tx(&data->ctx, 1, 1);
		spi_context_update_rx(&data->ctx, 1, 1);
	}

done:
	spi_context_cs_control(&data->ctx, false);
	spi_context_release(&data->ctx, ret);

	return ret;
}

static int spi_shakti_release(const struct device *dev, const struct spi_config *config)
{
	struct spi_shakti_data *data = dev->data;

	spi_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static int spi_shakti_init(const struct device *dev)
{
	struct spi_shakti_data *data = dev->data;
	int err;

	err = spi_context_cs_configure_all(&data->ctx);
	if (err < 0) {
		return err;
	}

	spi_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static DEVICE_API(spi, spi_shakti_driver_api) = {
	.transceive = spi_shakti_transceive,
	.release = spi_shakti_release,
};

#define SPI_SHAKTI_INIT(n)                                                              \
	static struct spi_shakti_data spi_shakti_data_##n = {                           \
		SPI_CONTEXT_INIT_LOCK(spi_shakti_data_##n, ctx),                        \
		SPI_CONTEXT_INIT_SYNC(spi_shakti_data_##n, ctx),                        \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(n), ctx)                    \
	};                                                                              \
	static const struct spi_shakti_config spi_shakti_cfg_##n = {                    \
		.base = DT_INST_REG_ADDR(n),                                            \
		.clock_freq = DT_INST_PROP(n, clock_frequency),                         \
	};                                                                              \
	DEVICE_DT_INST_DEFINE(n, spi_shakti_init, NULL,                                 \
			      &spi_shakti_data_##n, &spi_shakti_cfg_##n,                \
			      POST_KERNEL, CONFIG_SPI_INIT_PRIORITY,                    \
			      &spi_shakti_driver_api);

DT_INST_FOREACH_STATUS_OKAY(SPI_SHAKTI_INIT)
