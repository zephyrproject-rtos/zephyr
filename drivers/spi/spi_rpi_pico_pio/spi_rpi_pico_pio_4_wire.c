/*
 * Copyright (c) 2023 Stephen Boylan <stephen.boylan@beechwoods.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT raspberrypi_pico_spi_pio

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(spi_pico_pio, CONFIG_SPI_LOG_LEVEL);

#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/misc/pio_rpi_pico/pio_rpi_pico.h>

#include "../spi_context.h"
#include "spi_rpi_pico_pio.h"

#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)

#if defined(CONFIG_SOC_SERIES_RP2040)
#include <zephyr/dt-bindings/dma/rpi-pico-dma-rp2040.h>
#elif defined(CONFIG_SOC_SERIES_RP2350)
#include <zephyr/dt-bindings/dma/rpi-pico-dma-rp2350.h>
#endif

#endif

/* ------------ */
/* spi_mode_0_0 */
/* ------------ */

#define SPI_MODE_0_0_WRAP_TARGET 0
#define SPI_MODE_0_0_WRAP        1
#define SPI_MODE_0_0_CYCLES      4

RPI_PICO_PIO_DEFINE_PROGRAM(spi_mode_0_0, SPI_MODE_0_0_WRAP_TARGET, SPI_MODE_0_0_WRAP,
			    /*     .wrap_target */
			    0x6101, /*  0: out    pins, 1         side 0 [1] */
			    0x5101, /*  1: in     pins, 1         side 1 [1] */
			    /*     .wrap */
);

/* ------------ */
/* spi_mode_0_1 */
/* ------------ */

#define SPI_MODE_0_1_WRAP_TARGET 0
#define SPI_MODE_0_1_WRAP        2
#define SPI_MODE_0_1_CYCLES      4

RPI_PICO_PIO_DEFINE_PROGRAM(spi_mode_0_1, SPI_MODE_0_1_WRAP_TARGET, SPI_MODE_0_1_WRAP,
			    /*     .wrap_target */
			    0x6021,   /* 0: out    x, 1            side 0 */
			    0xb101,   /* 1: mov    pins, x         side 1 [1] */
			    0x4001,   /* 2: in     pins, 1         side 0 */
				      /*     .wrap */
);

/* ------------ */
/* spi_mode_1_1 */
/* ------------ */

#define SPI_MODE_1_1_WRAP_TARGET 0
#define SPI_MODE_1_1_WRAP        2
#define SPI_MODE_1_1_CYCLES      4

RPI_PICO_PIO_DEFINE_PROGRAM(spi_mode_1_1, SPI_MODE_1_1_WRAP_TARGET, SPI_MODE_1_1_WRAP,
			    /*     .wrap_target */
			    0x7021, /*  0: out    x, 1            side 1 */
			    0xa101, /*  1: mov    pins, x         side 0 [1] */
			    0x5001, /*  2: in     pins, 1         side 1 */
			    /*     .wrap */
);

#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
static uint32_t dummy_tx;
static uint32_t dummy_rx;

static int spi_pico_pio_dma_setup(const struct device *dev, bool dir);

static int spi_pico_pio_start_dma_transceive(const struct device *dev)
{
	const struct spi_pico_pio_config *dev_cfg = dev->config;
	int err;

	err = spi_pico_pio_dma_setup(dev, false);
	if (err) {
		goto on_error;
	}

	err = spi_pico_pio_dma_setup(dev, true);
	if (err) {
		goto on_error;
	}

on_error:
	if (err < 0) {
		dma_stop(dev_cfg->dma_config.dev, dev_cfg->dma_config.tx_channel);
		dma_stop(dev_cfg->dma_config.dev, dev_cfg->dma_config.rx_channel);
	}

	return err;
}

static void spi_pico_pio_dma_complete(const struct device *dev, int status)
{
	struct spi_pico_pio_data *data = dev->data;
	const struct spi_pico_pio_config *dev_cfg = dev->config;

	dma_stop(dev_cfg->dma_config.dev, dev_cfg->dma_config.tx_channel);
	dma_stop(dev_cfg->dma_config.dev, dev_cfg->dma_config.rx_channel);

	spi_context_complete(&data->spi_ctx, dev, status);
}

static void spi_pico_pio_dma_callback(const struct device *dma_dev, void *arg, uint32_t channel,
				      int status)
{
	const struct device *dev = (const struct device *)arg;
	struct spi_pico_pio_data *data = dev->data;
	const struct spi_pico_pio_config *dev_cfg = dev->config;
	bool complete = false;
	k_spinlock_key_t key;
	int err = 0;

	if (status < 0) {
		key = k_spin_lock(&data->lock);

		LOG_ERR("dma:%p ch:%d callback gets error: %d", dma_dev, channel, status);
		spi_pico_pio_dma_complete(dev, status);

		k_spin_unlock(&data->lock, key);
		return;
	}

	if (dma_dev != dev_cfg->dma_config.dev) {
		/* rpi pico has only one dma controller so far
		 * so this branch will never run in theory.
		 */
		return;
	}

	key = k_spin_lock(&data->lock);

	size_t chunk_len = spi_context_max_continuous_chunk(&data->spi_ctx);

	if (channel == dev_cfg->dma_config.tx_channel) {
		data->tx_count += chunk_len;
		data->tx_callbacked = true;
	} else if (channel == dev_cfg->dma_config.rx_channel) {
		data->rx_count += chunk_len;
		data->rx_callbacked = true;
	}

	/* Check transfer finished.
	 * chunk_len is zero here means the transfer is already complete.
	 */
	if (MIN(data->tx_count, data->rx_count) >= chunk_len) {
		spi_context_update_tx(&data->spi_ctx, 1, chunk_len);
		spi_context_update_rx(&data->spi_ctx, 1, chunk_len);

		if (spi_pico_pio_transfer_ongoing(data)) {
			/* Next chunk is available, reset the count and
			 * continue processing
			 */
			data->tx_count = 0;
			data->rx_count = 0;
		} else {
			/* All data is processed, complete the process */
			complete = true;
		}
	}

	if (!complete && data->tx_callbacked && data->rx_callbacked) {
		err = spi_pico_pio_start_dma_transceive(dev);
		if (err) {
			complete = true;
		}
	}

	if (complete) {
		spi_pico_pio_dma_complete(dev, err);
	}

	k_spin_unlock(&data->lock, key);
}

static int spi_pico_pio_dma_setup(const struct device *dev, bool dir)
{
	struct spi_pico_pio_data *data = dev->data;
	const struct spi_pico_pio_config *dev_cfg = dev->config;
	struct dma_config *dma_cfg = &data->dma_cfg;
	struct dma_block_config *block_cfg = &data->dma_block;
	uint32_t dma_channel =
		dir ? dev_cfg->dma_config.tx_channel : dev_cfg->dma_config.rx_channel;
	PIO pio = pio_rpi_pico_get_pio(dev_cfg->piodev);
	int ret;

	memset(dma_cfg, 0, sizeof(struct dma_config));
	memset(block_cfg, 0, sizeof(struct dma_block_config));

	dma_cfg->source_burst_length = 1;
	dma_cfg->dest_burst_length = 1;
	dma_cfg->user_data = (void *)dev;
	dma_cfg->block_count = 1U;
	dma_cfg->head_block = block_cfg;
	dma_cfg->dma_slot = RPI_PICO_DMA_DREQ_TO_SLOT(pio_get_dreq(pio, data->pio_sm, dir));
	dma_cfg->channel_direction = dir ? MEMORY_TO_PERIPHERAL : PERIPHERAL_TO_MEMORY;
	dma_cfg->source_data_size = data->dfs;
	dma_cfg->dest_data_size = data->dfs;

	block_cfg->block_size = spi_context_max_continuous_chunk(&data->spi_ctx);
	dma_cfg->dma_callback = spi_pico_pio_dma_callback;

	if (dir) {
		/* TX, in pio convention */
		block_cfg->dest_address = (uint32_t)&pio->txf[data->pio_sm];
		block_cfg->dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		if (spi_context_tx_buf_on(&data->spi_ctx)) {
			block_cfg->source_address = (uint32_t)data->spi_ctx.tx_buf;
			block_cfg->source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		} else {
			block_cfg->source_address = (uint32_t)&dummy_tx;
			block_cfg->source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		}

		data->tx_callbacked = false;
	} else {
		/* RX, in pio convention */
		block_cfg->source_address = (uint32_t)&pio->rxf[data->pio_sm];
		block_cfg->source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;

		if (spi_context_rx_buf_on(&data->spi_ctx)) {
			block_cfg->dest_address = (uint32_t)data->spi_ctx.rx_buf;
			block_cfg->dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		} else {
			block_cfg->dest_address = (uint32_t)&dummy_rx;
			block_cfg->dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		}

		data->rx_callbacked = false;
	}

	ret = dma_config(dev_cfg->dma_config.dev, dma_channel, dma_cfg);
	if (ret < 0) {
		LOG_ERR("dma ctrl %p: dma_config failed with %d", dev_cfg->dma_config.dev, ret);
		return ret;
	}

	ret = dma_start(dev_cfg->dma_config.dev, dma_channel);
	if (ret < 0) {
		LOG_ERR("dma ctrl %p: dma_start failed with %d", dev_cfg->dma_config.dev, ret);
		return ret;
	}

	return 0;
}
#endif

static void spi_pico_pio_txrx(const struct device *dev)
{
	struct spi_pico_pio_data *data = dev->data;
	const struct spi_pico_pio_config *dev_cfg = dev->config;
	const size_t chunk_len = spi_context_max_continuous_chunk(&data->spi_ctx);
	const uint8_t *txbuf = data->spi_ctx.tx_buf;
	uint8_t *rxbuf = data->spi_ctx.rx_buf;
	uint32_t txrx;
	size_t fifo_cnt = 0;
	PIO pio = pio_rpi_pico_get_pio(dev_cfg->piodev);

	while (data->rx_count < chunk_len || data->tx_count < chunk_len) {
		/* Fill up fifo with available TX data */
		while ((!pio_sm_is_tx_fifo_full(pio, data->pio_sm)) &&
		       data->tx_count < chunk_len && fifo_cnt < PIO_FIFO_DEPTH) {
			/* Send 0 in the case of read only operation */
			txrx = 0;

			switch (data->dfs) {
			case 4: {
				if (txbuf) {
					txrx = sys_get_be32(txbuf + (data->tx_count * 4));
				}
				spi_pico_pio_sm_put32(pio, data->pio_sm, txrx);
			} break;

			case 2: {
				if (txbuf) {
					txrx = sys_get_be16(txbuf + (data->tx_count * 2));
				}
				spi_pico_pio_sm_put16(pio, data->pio_sm, txrx);
			} break;

			case 1: {
				if (txbuf) {
					txrx = ((uint8_t *)txbuf)[data->tx_count];
				}
				spi_pico_pio_sm_put8(pio, data->pio_sm, txrx);
			} break;

			default:
				LOG_ERR("Support for %d bits not enabled", (data->dfs * 8));
				break;
			}
			data->tx_count++;
			fifo_cnt++;
		}

		while ((!pio_sm_is_rx_fifo_empty(pio, data->pio_sm)) &&
		       data->rx_count < chunk_len && fifo_cnt > 0) {
			switch (data->dfs) {
			case 4: {
				txrx = spi_pico_pio_sm_get32(pio, data->pio_sm);

				/* Discard received data if rx buffer not assigned */
				if (rxbuf) {
					sys_put_be32(txrx, rxbuf + (data->rx_count * 4));
				}
			} break;

			case 2: {
				txrx = spi_pico_pio_sm_get16(pio, data->pio_sm);

				/* Discard received data if rx buffer not assigned */
				if (rxbuf) {
					sys_put_be16(txrx, rxbuf + (data->rx_count * 2));
				}
			} break;

			case 1: {
				txrx = spi_pico_pio_sm_get8(pio, data->pio_sm);

				/* Discard received data if rx buffer not assigned */
				if (rxbuf) {
					((uint8_t *)rxbuf)[data->rx_count] = (uint8_t)txrx;
				}
			} break;

			default:
				LOG_ERR("Support for %d bits not enabled", (data->dfs * 8));
				break;
			}
			data->rx_count++;
			fifo_cnt--;
		}
	}
}

int spi_pico_pio_transceive_4_wire(const struct device *dev)
{
	struct spi_pico_pio_data *data = dev->data;
	struct spi_context *spi_ctx = &data->spi_ctx;
	int rc = 0;

#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
	const struct spi_pico_pio_config *dev_cfg = dev->config;

	if (dev_cfg->dma_config.dev != NULL) {
		struct dma_status tx_stat = {.busy = true};
		struct dma_status rx_stat = {.busy = true};

		dma_stop(dev_cfg->dma_config.dev, dev_cfg->dma_config.tx_channel);
		dma_stop(dev_cfg->dma_config.dev, dev_cfg->dma_config.rx_channel);

		while (tx_stat.busy || rx_stat.busy) {
			dma_get_status(dev_cfg->dma_config.dev,
				dev_cfg->dma_config.tx_channel, &tx_stat);
			dma_get_status(dev_cfg->dma_config.dev,
				dev_cfg->dma_config.rx_channel, &rx_stat);
		}

		rc = spi_pico_pio_start_dma_transceive(dev);
		if (rc < 0) {
			return rc;
		}
		rc = spi_context_wait_for_completion(spi_ctx);
	} else {
#else
	{
#endif
		spi_pico_pio_txrx(dev);
		spi_context_update_tx(spi_ctx, data->dfs, data->tx_count);
		spi_context_update_rx(spi_ctx, data->dfs, data->rx_count);
	}

	return rc;
}

int spi_pico_pio_config_4_wire(const struct spi_pico_pio_config *dev_cfg,
				struct spi_pico_pio_data *data,
				const struct spi_config *spi_cfg,
				uint32_t clock_freq)
{
	const struct gpio_dt_spec *sdi = sdi = &dev_cfg->sdi_gpio;
	const struct gpio_dt_spec *sdo = &dev_cfg->sdo_gpio;
	const struct gpio_dt_spec *clk = &dev_cfg->clk_gpio;
	PIO pio = pio_rpi_pico_get_pio(dev_cfg->piodev);
	pio_sm_config sm_config;
	float clock_div;
	uint32_t wrap_target;
	uint32_t wrap;
	int cycles;
	uint32_t cpol = 0;
	uint32_t cpha = 0;
	bool lsb = false;

	if (spi_cfg->operation & SPI_HALF_DUPLEX) {
		LOG_ERR("No sio-gpios defined, half-duplex not enabled");
		return -EINVAL;
	}

	if (SPI_MODE_GET(spi_cfg->operation) & SPI_MODE_CPOL) {
		cpol = 1;
	}
	if (SPI_MODE_GET(spi_cfg->operation) & SPI_MODE_CPHA) {
		cpha = 1;
	}

	/* Note that SPI_TRANSFER_LSB controls the direction of shift, not the */
	/* "endianness" of the data.  In MSB mode, the high-order bit of the   */
	/* most significant byte is sent first;  in LSB mode, the low-order    */
	/* bit of the least-significant byte is sent first.                    */
	if (spi_cfg->operation & SPI_TRANSFER_LSB) {
		lsb = true;
	}

	if ((cpol == 0) && (cpha == 0)) {
		data->pio_tx_program =
			(pio_program_t *)RPI_PICO_PIO_GET_PROGRAM(spi_mode_0_0);
		wrap_target = RPI_PICO_PIO_GET_WRAP_TARGET(spi_mode_0_0);
		wrap = RPI_PICO_PIO_GET_WRAP(spi_mode_0_0);
		cycles = SPI_MODE_0_0_CYCLES;
	} else if ((cpol == 1) && (cpha == 1)) {
		data->pio_tx_program =
			(pio_program_t *)RPI_PICO_PIO_GET_PROGRAM(spi_mode_1_1);
		wrap_target = RPI_PICO_PIO_GET_WRAP_TARGET(spi_mode_1_1);
		wrap = RPI_PICO_PIO_GET_WRAP(spi_mode_1_1);
		cycles = SPI_MODE_1_1_CYCLES;
	} else if ((cpol == 0) && (cpha == 1)) {
		data->pio_tx_program =
			(pio_program_t *)RPI_PICO_PIO_GET_PROGRAM(spi_mode_0_1);
		wrap_target = RPI_PICO_PIO_GET_WRAP_TARGET(spi_mode_0_1);
		wrap = RPI_PICO_PIO_GET_WRAP(spi_mode_0_1);
		cycles = SPI_MODE_0_1_CYCLES;
	} else {
		LOG_ERR("Not supported:  cpol=%d, cpha=%d", cpol, cpha);
		return -ENOTSUP;
	}

	if ((spi_cfg->frequency >
			spi_pico_pio_maximum_clock_frequency(clock_freq, cycles)) ||
		(spi_cfg->frequency <
			spi_pico_pio_minimum_clock_frequency(clock_freq, cycles))) {
		LOG_ERR("clock-frequency out of range");
		return -EINVAL;
	}

	clock_div = spi_pico_pio_clock_divisor(clock_freq, cycles, spi_cfg->frequency);

	if (!pio_can_add_program(pio, data->pio_tx_program)) {
		return -EBUSY;
	}

	data->pio_tx_offset = pio_add_program(pio, data->pio_tx_program);
	sm_config = pio_get_default_sm_config();

	sm_config_set_clkdiv(&sm_config, clock_div);
	sm_config_set_in_pins(&sm_config, sdi->pin);
	sm_config_set_in_shift(&sm_config, lsb, true, data->bits);
	sm_config_set_out_pins(&sm_config, sdo->pin, 1);
	sm_config_set_out_shift(&sm_config, lsb, true, data->bits);
	sm_config_set_sideset_pins(&sm_config, clk->pin);
	sm_config_set_sideset(&sm_config, 1, false, false);
	sm_config_set_wrap(&sm_config, data->pio_tx_offset + wrap_target,
			data->pio_tx_offset + wrap);

	pio_sm_set_consecutive_pindirs(pio, data->pio_sm, sdi->pin, 1, false);
	pio_sm_set_pindirs_with_mask(pio, data->pio_sm,
				(BIT(clk->pin) | BIT(sdo->pin)),
				(BIT(clk->pin) | BIT(sdo->pin)));
	pio_sm_set_pins_with_mask(pio, data->pio_sm, (cpol << clk->pin),
				BIT(clk->pin) | BIT(sdo->pin));
	pio_gpio_init(pio, sdo->pin);
	pio_gpio_init(pio, sdi->pin);
	pio_gpio_init(pio, clk->pin);

	pio_sm_init(pio, data->pio_sm, data->pio_tx_offset, &sm_config);
	pio_sm_set_enabled(pio, data->pio_sm, true);

	return 0;
}
