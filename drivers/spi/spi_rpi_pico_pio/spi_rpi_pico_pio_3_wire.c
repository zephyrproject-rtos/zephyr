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

static void spi_pico_pio_txrx(const struct device *dev)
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
					LOG_ERR("Support for %d bits not enabled", (data->dfs * 8));
					break;
				}
				data->tx_count++;
			}
		}
		/* Wait for the state machine to complete the cycle */
		/* before resetting the PIO for reading.            */
		while ((!pio_sm_is_tx_fifo_empty(pio, data->pio_sm)) ||
		       (!spi_pico_pio_sm_complete(pio, data))) {
			;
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
#else
	LOG_ERR("SIO pin requires half-duplex support");
#endif /* SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED */
}

int spi_pico_pio_transceive_3_wire(const struct device *dev)
{
	struct spi_pico_pio_data *data = dev->data;
	struct spi_context *spi_ctx = &data->spi_ctx;

	spi_pico_pio_txrx(dev);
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

#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
	if (dev_cfg->dma_config.dev) {
		LOG_ERR("DMA not supported in 3-wire operation");
		return -ENOTSUP;
	}
#endif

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
