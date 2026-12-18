/*
 * Copyright (c) 2023 Stephen Boylan <stephen.boylan@beechwoods.com>
 * Copyright (c) 2026 Igalia S.L.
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

/* ------------------- */
/* spi_sio_mode_0_0_tx */
/* ------------------- */

#define SPI_SIO_MODE_0_0_TX_WRAP_TARGET 0
#define SPI_SIO_MODE_0_0_TX_WRAP        2
#define SPI_SIO_MODE_0_0_TX_CYCLES      2

RPI_PICO_PIO_DEFINE_PROGRAM(spi_sio_mode_0_0_tx, SPI_SIO_MODE_0_0_TX_WRAP_TARGET,
			    SPI_SIO_MODE_0_0_TX_WRAP,
			    /*     .wrap_target */
			    0x80a0, /*  0: pull   block           side 0  */
			    0x6001, /*  1: out    pins, 1         side 0  */
			    0x10e1, /*  2: jmp    !osre, 1        side 1  */
			    /*     .wrap */
);

/* ------------------------- */
/* spi_sio_mode_0_0_rx */
/* ------------------------- */

#define SPI_SIO_MODE_0_0_RX_WRAP_TARGET 0
#define SPI_SIO_MODE_0_0_RX_WRAP        3
#define SPI_SIO_MODE_0_0_RX_CYCLES      2

RPI_PICO_PIO_DEFINE_PROGRAM(spi_sio_mode_0_0_rx, SPI_SIO_MODE_0_0_RX_WRAP_TARGET,
			    SPI_SIO_MODE_0_0_RX_WRAP,
			    /*     .wrap_target */
			    0x80a0, /*  0: pull   block           side 0 */
			    0x6020, /*  1: out    x, 32           side 0 */
			    0x5001, /*  2: in     pins, 1         side 1 */
			    0x0042, /*  3: jmp    x--, 2          side 0 */
			    /*     .wrap */
);

static inline int spi_pico_pio_sm_complete(PIO pio,
					   struct spi_pico_pio_data *data)
{
	return ((pio->sm[data->pio_sm].addr == data->pio_tx_offset) &&
		pio_sm_is_tx_fifo_empty(pio, data->pio_sm));
}

#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA) && SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED
/*
 * DMA transfer for half-duplex mode: one direction individual transfer,
 * either TX (dir == true) or RX (dir == false).
 */
static int spi_pico_pio_dma_setup(const struct device *dev, PIO pio, bool dir, void *buf,
				   uint32_t words)
{
	struct spi_pico_pio_data *data = dev->data;
	const struct spi_pico_pio_config *dev_cfg = dev->config;
	struct dma_config *dma_cfg = &data->dma_cfg;
	struct dma_block_config *block_cfg = &data->dma_block;
	uint32_t channel = dir ? dev_cfg->dma_config.tx_channel : dev_cfg->dma_config.rx_channel;
	struct spi_context *spi_ctx = &data->spi_ctx;
	int ret;

	memset(dma_cfg, 0, sizeof(*dma_cfg));
	memset(block_cfg, 0, sizeof(*block_cfg));
	dma_cfg->user_data = (void *)dev;
	dma_cfg->block_count = 1U;
	dma_cfg->head_block = block_cfg;
	dma_cfg->dma_slot = RPI_PICO_DMA_DREQ_TO_SLOT(pio_get_dreq(pio, data->pio_sm, dir));
	dma_cfg->channel_direction = dir ? MEMORY_TO_PERIPHERAL : PERIPHERAL_TO_MEMORY;
	dma_cfg->source_data_size = data->dfs;
	dma_cfg->dest_data_size = data->dfs;
	dma_cfg->dma_callback = spi_pico_pio_dma_callback;
	block_cfg->block_size = words * data->dfs;
	if (dir) {
		block_cfg->source_address = (uint32_t)buf;
		block_cfg->source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		block_cfg->dest_address = (uint32_t)&pio->txf[data->pio_sm];
		block_cfg->dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		data->tx_callbacked = false;
	} else {
		block_cfg->source_address = (uint32_t)&pio->rxf[data->pio_sm];
		block_cfg->source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		block_cfg->dest_address = (uint32_t)buf;
		block_cfg->dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		data->rx_callbacked = false;
	}

	ret = dma_config(dev_cfg->dma_config.dev, channel, dma_cfg);
	if (ret < 0) {
		LOG_ERR("dma_config failed: %d", ret);
		return ret;
	}
	ret = dma_start(dev_cfg->dma_config.dev, channel);
	if (ret < 0) {
		LOG_ERR("dma_start failed: %d", ret);
		return ret;
	}

	pio_sm_set_enabled(pio, data->pio_sm, true);

	return spi_context_wait_for_completion(spi_ctx);
}

bool spi_pico_pio_transfer_finished_3_wire(const struct device *dev)
{
	struct spi_pico_pio_data *data = dev->data;
	size_t chunk_len = spi_context_max_continuous_chunk(&data->spi_ctx);
	bool complete = false;

	/* 3-wire mode: either TX or RX transfer but not both */
	if (data->tx_callbacked) {
		spi_context_update_tx(&data->spi_ctx, data->dfs, chunk_len);
		if (data->tx_count >= chunk_len) {
			if (spi_context_tx_on(&data->spi_ctx)) {
				/* Next chunk is available */
				data->tx_count = 0;
			} else {
				/* All data processed */
				complete = true;
				data->tx_callbacked = false;
				data->spi_ctx.tx_len = 0;
			}
		}
	} else if (data->rx_callbacked) {
		spi_context_update_rx(&data->spi_ctx, data->dfs, chunk_len);
		if (data->rx_count >= chunk_len) {
			if (spi_context_rx_on(&data->spi_ctx)) {
				/* Next chunk is available */
				data->rx_count = 0;
			} else {
				/* All data processed */
				complete = true;
				data->rx_callbacked = false;
				data->spi_ctx.rx_len = 0;
			}
		}
	}

	return complete;
}
#endif /* CONFIG_SPI_RPI_PICO_PIO_DMA && SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED */

/*
 * This is different from the 4-wire version in that it will set up and
 * use individual TX and RX DMA transfers if DMA is enabled, or fall
 * back to CPU-handled transfers if DMA isn't enabled or if the data
 * fits completely in the PIO FIFO and can be transferred in a single SM
 * run.
 */
static int spi_pico_pio_txrx(const struct device *dev)
{
#if SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED
	struct spi_pico_pio_data *data = dev->data;
	const struct spi_pico_pio_config *dev_cfg = dev->config;
	const uint8_t *txbuf = data->spi_ctx.tx_buf;
	uint8_t *rxbuf = data->spi_ctx.rx_buf;
	uint32_t txrx;
	int sio_pin = dev_cfg->sio_gpio.pin;
	uint32_t tx_size = data->spi_ctx.tx_len; /* Number of WORDS to send */
	uint32_t rx_size = data->spi_ctx.rx_len; /* Number of WORDS to receive */
	bool pio_sm_enabled = false;
	PIO pio = pio_rpi_pico_get_pio(dev_cfg->piodev);

	if (txbuf) {
		pio_sm_set_enabled(pio, data->pio_sm, false);
		pio_sm_set_wrap(pio, data->pio_sm,
			data->pio_tx_offset + RPI_PICO_PIO_GET_WRAP_TARGET(spi_sio_mode_0_0_tx),
			data->pio_tx_offset + RPI_PICO_PIO_GET_WRAP(spi_sio_mode_0_0_tx));
		pio_sm_clear_fifos(pio, data->pio_sm);
		pio_sm_set_pindirs_with_mask(pio, data->pio_sm, BIT(sio_pin),
					     BIT(sio_pin));
		pio_sm_restart(pio, data->pio_sm);
		pio_sm_clkdiv_restart(pio, data->pio_sm);
		pio_sm_exec(pio, data->pio_sm, pio_encode_jmp(data->pio_tx_offset));
		pio_sm_set_enabled(pio, data->pio_sm, true);

#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
		if (dev_cfg->dma_config.dev != NULL && tx_size > PIO_FIFO_DEPTH) {
			int rc = spi_pico_pio_dma_setup(dev, pio, true, (uint8_t *)txbuf, tx_size);

			if (rc == 0) {
				data->tx_count = tx_size;
			} else {
				return rc;
			}
		} else {
#else
		{
#endif
			while (data->tx_count < tx_size) {
				/* Fill up fifo with available TX data */
				while ((!pio_sm_is_tx_fifo_full(pio, data->pio_sm)) &&
				       data->tx_count < tx_size) {

					switch (data->dfs) {
					case 4: {
						txrx = sys_get_be32(txbuf + (data->tx_count * 4));
						spi_pico_pio_sm_put32(pio, data->pio_sm, txrx);
					} break;

					case 2: {
						txrx = sys_get_be16(txbuf + (data->tx_count * 2));
						spi_pico_pio_sm_put16(pio, data->pio_sm, txrx);
					} break;

					case 1: {
						txrx = ((uint8_t *)txbuf)[data->tx_count];
						spi_pico_pio_sm_put8(pio, data->pio_sm, txrx);
					} break;

					default:
						LOG_ERR("Support for %d bits not enabled",
							(data->dfs * 8));
						break;
					}
					data->tx_count++;
				}
				if (!pio_sm_enabled) {
					pio_sm_set_enabled(pio, data->pio_sm, true);
					pio_sm_enabled = true;
				}
			}
			/* Wait for the state machine to complete the cycle */
			/* before resetting the PIO for reading.            */
			while ((!pio_sm_is_tx_fifo_empty(pio, data->pio_sm)) ||
			       (!spi_pico_pio_sm_complete(pio, data))) {
				;
			}
#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
			/*
			 * Clear the TX SPI context in case the RX path
			 * is handled by DMA to indicate that the
			 * transfer will be done in the RX channel only.
			 */
			data->spi_ctx.tx_len = 0;
			data->tx_callbacked = false;
#endif
		}
	}

	if (rxbuf) {
		pio_sm_set_enabled(pio, data->pio_sm, false);
		pio_sm_set_wrap(pio, data->pio_sm, data->pio_rx_wrap_target,
				data->pio_rx_wrap);
		pio_sm_clear_fifos(pio, data->pio_sm);
		pio_sm_set_pindirs_with_mask(pio, data->pio_sm, 0, BIT(sio_pin));
		pio_sm_restart(pio, data->pio_sm);
		pio_sm_clkdiv_restart(pio, data->pio_sm);
		pio_sm_put(pio, data->pio_sm, (rx_size * data->bits) - 1);
		pio_sm_exec(pio, data->pio_sm, pio_encode_jmp(data->pio_rx_offset));
#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
		if (dev_cfg->dma_config.dev != NULL && rx_size > PIO_FIFO_DEPTH) {
			int rc = spi_pico_pio_dma_setup(dev, pio, false, rxbuf, rx_size);

			if (rc == 0) {
				data->rx_count = rx_size;
			}
			return rc;
		}
#endif
		pio_sm_set_enabled(pio, data->pio_sm, true);
		while (data->rx_count < rx_size) {
			while ((!pio_sm_is_rx_fifo_empty(pio, data->pio_sm)) &&
			       data->rx_count < rx_size) {

				switch (data->dfs) {
				case 4: {
					txrx = spi_pico_pio_sm_get32(pio, data->pio_sm);
					sys_put_be32(txrx, rxbuf + (data->rx_count * 4));
				} break;

				case 2: {
					txrx = spi_pico_pio_sm_get16(pio, data->pio_sm);
					sys_put_be16(txrx, rxbuf + (data->rx_count * 2));
				} break;

				case 1: {
					txrx = spi_pico_pio_sm_get8(pio, data->pio_sm);
					rxbuf[data->rx_count] = (uint8_t)txrx;
				} break;

				default:
					LOG_ERR("Support for %d bits not enabled", (data->dfs * 8));
					break;
				}
				data->rx_count++;
			}
		}
	}
	return 0;
#else
	LOG_ERR("SIO pin requires half-duplex support");
	return -ENOTSUP;
#endif /* SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED */
}

int spi_pico_pio_transceive_3_wire(const struct device *dev)
{
	struct spi_pico_pio_data *data = dev->data;
	struct spi_context *spi_ctx = &data->spi_ctx;
	int rc = 0;

	rc = spi_pico_pio_txrx(dev);
	if (rc < 0) {
		return rc;
	}
	spi_context_update_tx(spi_ctx, data->dfs, data->tx_count);
	spi_context_update_rx(spi_ctx, data->dfs, data->rx_count);

	return 0;
}

int spi_pico_pio_config_3_wire(const struct spi_pico_pio_config *dev_cfg,
				struct spi_pico_pio_data *data,
				const struct spi_config *spi_cfg,
				uint32_t clock_freq)
{
	const struct gpio_dt_spec *sio = &dev_cfg->sio_gpio;
	const struct gpio_dt_spec *clk = &dev_cfg->clk_gpio;
	PIO pio = pio_rpi_pico_get_pio(dev_cfg->piodev);
	float clock_div = spi_pico_pio_clock_divisor(clock_freq, SPI_SIO_MODE_0_0_TX_CYCLES,
						spi_cfg->frequency);
	pio_sm_config sm_config;
	uint32_t cpol = 0;
	uint32_t cpha = 0;
	bool lsb = false;

	if (SPI_MODE_GET(spi_cfg->operation) & SPI_MODE_CPOL) {
		cpol = 1;
	}
	if (SPI_MODE_GET(spi_cfg->operation) & SPI_MODE_CPHA) {
		cpha = 1;
	}
	if ((cpol != 0) || (cpha != 0)) {
		LOG_ERR("Only mode (0, 0) supported in 3-wire SIO");
		return -ENOTSUP;
	}

	if ((spi_cfg->frequency > spi_pico_pio_maximum_clock_frequency(
				clock_freq, SPI_SIO_MODE_0_0_TX_CYCLES)) ||
		(spi_cfg->frequency < spi_pico_pio_minimum_clock_frequency(
			clock_freq, SPI_SIO_MODE_0_0_TX_CYCLES))) {
		LOG_ERR("clock-frequency out of range");
		return -EINVAL;
	}

	/* Note that SPI_TRANSFER_LSB controls the direction of shift, not the */
	/* "endianness" of the data.  In MSB mode, the high-order bit of the   */
	/* most significant byte is sent first;  in LSB mode, the low-order    */
	/* bit of the least-significant byte is sent first.                    */
	if (spi_cfg->operation & SPI_TRANSFER_LSB) {
		lsb = true;
	}

	data->pio_tx_program =
		(pio_program_t *)RPI_PICO_PIO_GET_PROGRAM(spi_sio_mode_0_0_tx);
	data->pio_tx_offset = pio_add_program(pio, data->pio_tx_program);

	data->pio_rx_program = RPI_PICO_PIO_GET_PROGRAM(spi_sio_mode_0_0_rx);
	data->pio_rx_offset = pio_add_program(pio, data->pio_rx_program);
	data->pio_rx_wrap_target =
		data->pio_rx_offset + RPI_PICO_PIO_GET_WRAP_TARGET(spi_sio_mode_0_0_rx);
	data->pio_rx_wrap =
		data->pio_rx_offset + RPI_PICO_PIO_GET_WRAP(spi_sio_mode_0_0_rx);

	sm_config = pio_get_default_sm_config();

	sm_config_set_clkdiv(&sm_config, clock_div);
	sm_config_set_in_pins(&sm_config, sio->pin);
	sm_config_set_in_shift(&sm_config, lsb, true, data->bits);
	sm_config_set_out_pins(&sm_config, sio->pin, 1);
	sm_config_set_out_shift(&sm_config, lsb, false, data->bits);
	hw_set_bits(&pio->input_sync_bypass, 1u << sio->pin);

	sm_config_set_sideset_pins(&sm_config, clk->pin);
	sm_config_set_sideset(&sm_config, 1, false, false);
	sm_config_set_wrap(
		&sm_config,
		data->pio_tx_offset + RPI_PICO_PIO_GET_WRAP_TARGET(spi_sio_mode_0_0_tx),
		data->pio_tx_offset + RPI_PICO_PIO_GET_WRAP(spi_sio_mode_0_0_tx));

	pio_sm_set_pindirs_with_mask(pio, data->pio_sm,
				(BIT(clk->pin) | BIT(sio->pin)),
				(BIT(clk->pin) | BIT(sio->pin)));
	pio_sm_set_pins_with_mask(pio, data->pio_sm, 0,
				BIT(clk->pin) | BIT(sio->pin));
	pio_gpio_init(pio, sio->pin);
	pio_gpio_init(pio, clk->pin);

	pio_sm_init(pio, data->pio_sm, data->pio_tx_offset, &sm_config);
	pio_sm_set_enabled(pio, data->pio_sm, true);

	return 0;
}
