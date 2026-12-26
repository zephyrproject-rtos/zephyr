/*
 * Copyright (c) 2023 Stephen Boylan <stephen.boylan@beechwoods.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SPI_SPI_RPI_PICO_PIO_H_
#define ZEPHYR_DRIVERS_SPI_SPI_RPI_PICO_PIO_H_

#include <zephyr/drivers/clock_control.h>
#include <hardware/pio.h>
#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
#include <zephyr/drivers/dma.h>
#endif

#define SPI_RPI_PICO_PIO_HALF_DUPLEX_ENABLED DT_ANY_INST_HAS_PROP_STATUS_OKAY(sio_gpios)

#define PIO_CYCLES     (4)
#define PIO_FIFO_DEPTH (4)
#define PIO_MAX_OFFSET (32)

struct spi_pico_pio_dma_config {
	const struct device *dev;
	uint32_t tx_channel;
	uint32_t rx_channel;
};

struct spi_pico_pio_config {
	const struct device *piodev;
	const struct pinctrl_dev_config *pin_cfg;
	struct gpio_dt_spec clk_gpio;
	struct gpio_dt_spec sdo_gpio;
	struct gpio_dt_spec sdi_gpio;
	struct gpio_dt_spec sio_gpio;
	const struct device *clk_dev;
	clock_control_subsys_t clk_id;
#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
	const struct spi_pico_pio_dma_config dma_config;
#endif
};

struct spi_pico_pio_data {
	struct spi_context spi_ctx;
	uint32_t tx_count;
	uint32_t rx_count;
	size_t pio_sm;
	const pio_program_t *pio_tx_program;
	const pio_program_t *pio_rx_program;
	uint32_t pio_tx_offset;
	uint32_t pio_rx_offset;
	uint32_t pio_rx_wrap_target;
	uint32_t pio_rx_wrap;
	uint32_t bits;
	uint32_t dfs;
#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
	struct k_spinlock lock;
	struct dma_config dma_cfg;
	struct dma_block_config dma_block;
	bool tx_callbacked;
	bool rx_callbacked;
#endif
};

static inline void spi_pico_pio_sm_put8(PIO pio, uint sm, uint8_t data)
{
	/* Do 8 bit accesses on FIFO, so that write data is byte-replicated. This */
	/* gets us the left-justification for free (for MSB-first shift-out) */
	io_rw_8 *txfifo = (io_rw_8 *)&pio->txf[sm];

	*txfifo = data;
}

static inline uint8_t spi_pico_pio_sm_get8(PIO pio, uint sm)
{
	/* Do 8 bit accesses on FIFO, so that write data is byte-replicated. This */
	/* gets us the left-justification for free (for MSB-first shift-out) */
	io_rw_8 *rxfifo = (io_rw_8 *)&pio->rxf[sm];

	return *rxfifo;
}

static inline void spi_pico_pio_sm_put16(PIO pio, uint sm, uint16_t data)
{
	/* Do 16 bit accesses on FIFO, so that write data is halfword-replicated. This */
	/* gets us the left-justification for free (for MSB-first shift-out) */
	io_rw_16 *txfifo = (io_rw_16 *)&pio->txf[sm];

	*txfifo = data;
}

static inline uint16_t spi_pico_pio_sm_get16(PIO pio, uint sm)
{
	io_rw_16 *rxfifo = (io_rw_16 *)&pio->rxf[sm];

	return *rxfifo;
}

static inline void spi_pico_pio_sm_put32(PIO pio, uint sm, uint32_t data)
{
	io_rw_32 *txfifo = (io_rw_32 *)&pio->txf[sm];

	*txfifo = data;
}

static inline uint32_t spi_pico_pio_sm_get32(PIO pio, uint sm)
{
	io_rw_32 *rxfifo = (io_rw_32 *)&pio->rxf[sm];

	return *rxfifo;
}

static inline bool spi_pico_pio_transfer_ongoing(struct spi_pico_pio_data *data)
{
	return spi_context_tx_on(&data->spi_ctx) || spi_context_rx_on(&data->spi_ctx);
}

float spi_pico_pio_clock_divisor(const uint32_t clock_freq, int cycles,
						uint32_t spi_frequency);
uint32_t spi_pico_pio_maximum_clock_frequency(const uint32_t clock_freq,
						int cycles);
uint32_t spi_pico_pio_minimum_clock_frequency(const uint32_t clock_freq,
						int cycles);
int spi_pico_pio_config_4_wire(const struct spi_pico_pio_config *dev_cfg,
					struct spi_pico_pio_data *data,
					const struct spi_config *spi_cfg,
					uint32_t clock_freq);
int spi_pico_pio_transceive_4_wire(const struct device *dev);
bool spi_pico_pio_transfer_finished_4_wire(const struct device *dev);
int spi_pico_pio_config_3_wire(const struct spi_pico_pio_config *dev_cfg,
					struct spi_pico_pio_data *data,
					const struct spi_config *spi_cfg,
					uint32_t clock_freq);
int spi_pico_pio_transceive_3_wire(const struct device *dev);
bool spi_pico_pio_transfer_finished_3_wire(const struct device *dev);

#if defined(CONFIG_SPI_RPI_PICO_PIO_DMA)
void spi_pico_pio_dma_callback(const struct device *dma_dev, void *arg,
						uint32_t channel, int status);
void spi_pico_pio_dma_complete(const struct device *dev, int status);
#endif

#endif /* ZEPHYR_DRIVERS_SPI_SPI_RPI_PICO_PIO_H_ */
