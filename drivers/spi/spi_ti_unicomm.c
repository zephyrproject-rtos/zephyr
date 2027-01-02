/*
 * Copyright (c) 2026 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_unicomm_spi

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(spi_ti_unicomm, CONFIG_SPI_LOG_LEVEL);

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mspm0_clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/device.h>
#include <zephyr/irq.h>
#include <zephyr/sys/util.h>

#include "spi_context.h"

/* UNICOMM Register Offsets */
#define UNICOMM_SPI_CLKDIV 0x0
#define UNICOMM_SPI_CLKSEL 0x8

/* CPU_INT interrupt sub-block register offsets */
#define UNICOMM_SPI_IIDX  0x020
#define UNICOMM_SPI_IMASK 0x028
#define UNICOMM_SPI_RIS   0x030
#define UNICOMM_SPI_MIS   0x038
#define UNICOMM_SPI_ISET  0x040
#define UNICOMM_SPI_ICLR  0x048

/* DMA trigger sub-block IMASK registers */
#define UNICOMM_SPI_DMA_RX_IMASK 0x058
#define UNICOMM_SPI_DMA_TX_IMASK 0x088

#define UNICOMM_SPI_CTL0   0x100
#define UNICOMM_SPI_STAT   0x108
#define UNICOMM_SPI_IFLS   0x10C
#define UNICOMM_SPI_CTL1   0x14C
#define UNICOMM_SPI_CLKCTL 0x110

#define UNICOMM_SPI_TXDATA 0x120
#define UNICOMM_SPI_RXDATA 0x124

/* CTL0 bits */
#define UNICOMMSPI_CTL0_DSS_MASK   GENMASK(4, 0)
#define UNICOMMSPI_CTL0_FRF_MASK   GENMASK(6, 5)
#define UNICOMMSPI_CTL0_SPO_MASK   BIT(8)
#define UNICOMMSPI_CTL0_SPH_MASK   BIT(9)
#define UNICOMMSPI_CTL0_CSCLR_MASK BIT(14)

/* CTL1 bits */
#define UNICOMMSPI_CTL1_ENABLE_MASK  BIT(0)
#define UNICOMMSPI_CTL1_LBM_MASK     BIT(1)
#define UNICOMMSPI_CTL1_CP_MASK      BIT(2)
#define UNICOMMSPI_CTL1_MSB_MASK     BIT(4)
#define UNICOMMSPI_CTL1_PREN_MASK    BIT(5)
#define UNICOMMSPI_CTL1_PES_MASK     BIT(6)
#define UNICOMMSPI_CTL1_PTEN_MASK    BIT(8)
#define UNICOMMSPI_CTL1_SUSPEND_MASK BIT(9)

/* CLKCTL bits */
#define UNICOMMSPI_CLKCTL_SCR_MASK GENMASK(9, 0)

/* STAT bits */
#define UNICOMMSPI_STAT_RXFE_MASK  BIT(2)
#define UNICOMMSPI_STAT_RXFF_MASK  BIT(3)
#define UNICOMMSPI_STAT_RXCLR_MASK BIT(4)
#define UNICOMMSPI_STAT_TXFE_MASK  BIT(5)
#define UNICOMMSPI_STAT_TXFF_MASK  BIT(6)
#define UNICOMMSPI_STAT_TXCLR_MASK BIT(7)
#define UNICOMMSPI_STAT_BUSY_MASK  BIT(8)

/* CPU_INT interrupt mask bits (same for IMASK, RIS, MIS, ISET, ICLR) */
#define UNICOMMSPI_INT_PER_MASK        BIT(0) /* Parity error */
#define UNICOMMSPI_INT_RXFIFO_OVF_MASK BIT(1) /* RX FIFO overflow */
#define UNICOMMSPI_INT_RX_MASK         BIT(2) /* RX FIFO threshold reached */
#define UNICOMMSPI_INT_RXFULL_MASK     BIT(3) /* RX FIFO full */
#define UNICOMMSPI_INT_TXFIFO_UNF_MASK BIT(4) /* TX FIFO underflow */
#define UNICOMMSPI_INT_TX_MASK         BIT(5) /* TX FIFO threshold reached */
#define UNICOMMSPI_INT_TXEMPTY_MASK    BIT(6) /* TX FIFO empty */
#define UNICOMMSPI_INT_IDLE_MASK       BIT(8) /* SPI IDLE (BUSY went low) */
#define UNICOMMSPI_INT_RTOUT_MASK      BIT(9) /* RX timeout */

#ifdef CONFIG_SPI_TI_UNICOMM_DMA

/* Sink/source for the direction that has no user buffer */
static uint8_t spi_ti_unicomm_dma_sink;
static const uint8_t spi_ti_unicomm_dma_zero;

/* The DMA size register is 16 bits wide */
#define UNICOMM_DMA_MAX_CHUNK 0xFFFFU

/* dma_pending bits, one per channel still running in the current chunk */
#define UNICOMM_DMA_TX_PENDING BIT(0)
#define UNICOMM_DMA_RX_PENDING BIT(1)

#endif /* CONFIG_SPI_TI_UNICOMM_DMA */

/* Controller mode. IDLE catches the tail bytes the FIFO thresholds may not signal. */
#define UNICOMMSPI_TRANSFER_IMASK                                                                  \
	(UNICOMMSPI_INT_RX_MASK | UNICOMMSPI_INT_RXFULL_MASK | UNICOMMSPI_INT_TX_MASK |            \
	 UNICOMMSPI_INT_TXEMPTY_MASK | UNICOMMSPI_INT_RXFIFO_OVF_MASK | UNICOMMSPI_INT_IDLE_MASK)

/* Peripheral mode. IDLE fires when the controller deasserts CS and ends the transfer. */
#define UNICOMMSPI_PERIPHERAL_IMASK                                                                \
	(UNICOMMSPI_INT_RX_MASK | UNICOMMSPI_INT_RXFULL_MASK | UNICOMMSPI_INT_TX_MASK |            \
	 UNICOMMSPI_INT_IDLE_MASK)

/* INTEVAL re-evaluates CPU_INT; needed after an IMASK update or the IRQ does not assert */
#define UNICOMM_SPI_INTCTL        0x0E4
#define UNICOMMSPI_INTCTL_INTEVAL BIT(0)

/* IFLS bits */
#define UNICOMMSPI_IFLS_TXIFLSEL_MASK      GENMASK(2, 0)
#define UNICOMMSPI_IFLS_TXCLR_MASK         BIT(3)
#define UNICOMMSPI_IFLS_RXIFLSEL_MASK      GENMASK(6, 4)
#define UNICOMMSPI_IFLS_RXCLR_MASK         BIT(7)
#define UNICOMMSPI_IFLS_RXIFLSEL_NOT_EMPTY (4U << 4)
#define UNICOMMSPI_IFLS_TXIFLSEL_EMPTY     5U

#define SPI_CLKDIV_DIVIDE_BY_1   0
#define SPI_CLKSEL_BUSCLK_ENABLE BIT(3)

#define SPI_CTL1_ENABLE  FIELD_PREP(UNICOMMSPI_CTL1_ENABLE_MASK, 1)
#define SPI_CTL1_DISABLE FIELD_PREP(UNICOMMSPI_CTL1_ENABLE_MASK, 0)

#define SPI_CTL0_FRF_MOTOROLA_3WIRE FIELD_PREP(UNICOMMSPI_CTL0_FRF_MASK, 0)
#define SPI_CTL0_FRF_MOTOROLA_4WIRE FIELD_PREP(UNICOMMSPI_CTL0_FRF_MASK, 1)
#define SPI_CTL0_FRF_TI             FIELD_PREP(UNICOMMSPI_CTL0_FRF_MASK, 2)
#define SPI_CTL0_SPO_CPOL           FIELD_PREP(UNICOMMSPI_CTL0_SPO_MASK, 1)
#define SPI_CTL0_SPH_CPHA           FIELD_PREP(UNICOMMSPI_CTL0_SPH_MASK, 1)
#define SPI_CTL0_DSS_8BIT           FIELD_PREP(UNICOMMSPI_CTL0_DSS_MASK, 7)

/* On MSPM33C the SPI registers sit 0x1000 above the UNICOMMSPI base */
#define MSPM33C_UCSPI_OFFSET 0x1000U

#define UPDATE_REG(reg_offset, value, mask)                                                        \
	{                                                                                          \
		uint32_t tmp = sys_read32(reg_offset);                                             \
		tmp = tmp & ~(mask);                                                               \
		sys_write32(tmp | ((value) & (mask)), reg_offset);                                 \
	}

#define UNICOMMSPI_SCR_MIN 0
#define UNICOMMSPI_SCR_MAX 1023

struct spi_ti_unicomm_config {
	const struct pinctrl_dev_config *pcfg;

	uint32_t unicomm_spi_base;

	const struct device *clk_dev;
	struct mspm0_sys_clock clk_subsys;

	void (*irq_config_func)(const struct device *dev);

	uint8_t tx_fifo_threshold;
	uint8_t rx_fifo_threshold;
	uint8_t fifo_depth;

#ifdef CONFIG_SPI_TI_UNICOMM_DMA
	const struct device *dma_dev;
	uint32_t dma_tx_channel;
	uint32_t dma_rx_channel;
	uint32_t dma_tx_slot;
	uint32_t dma_rx_slot;
#endif
};

struct spi_ti_unicomm_data {
	struct spi_context ctx;
	int isr_error;
	struct spi_config last_config;
	/* Keeps a stale TXEMPTY on IMASK re-arm from completing the transfer */
	bool transfer_active;
#ifdef CONFIG_SPI_TI_UNICOMM_DMA
	/* Both DMA channels acquired at init */
	bool dma_ready;
	/* Bytes in the current DMA chunk */
	size_t dma_len;
	/* Cleared by whichever ISR finishes the transfer */
	atomic_t dma_active;
	/* DMA channels still running for the current chunk */
	atomic_t dma_pending;
#endif
};

/* Fill the TX FIFO, with dummy bytes to clock in the remaining RX */
static uint32_t spi_ti_unicomm_tx_fill(uint32_t base, struct spi_context *ctx, uint8_t fifo_depth)
{
	uint32_t count = 0;

	while (count < fifo_depth && (spi_context_tx_on(ctx) || spi_context_rx_on(ctx))) {
		if (sys_read32(base + UNICOMM_SPI_STAT) & UNICOMMSPI_STAT_TXFF_MASK) {
			break; /* TX FIFO full */
		}

		if (spi_context_tx_on(ctx)) {
			uint8_t byte =
				spi_context_tx_buf_on(ctx) ? *(const uint8_t *)ctx->tx_buf : 0U;

			sys_write32(byte, base + UNICOMM_SPI_TXDATA);
			spi_context_update_tx(ctx, 1, 1);
		} else {
			if (count >= spi_context_rx_len_left(ctx, 1)) {
				break;
			}
			sys_write32(0U, base + UNICOMM_SPI_TXDATA);
		}
		count++;
	}
	return count;
}

static void spi_ti_unicomm_rx_drain(uint32_t base, struct spi_context *ctx)
{
	while (!(sys_read32(base + UNICOMM_SPI_STAT) & UNICOMMSPI_STAT_RXFE_MASK)) {
		uint8_t byte = (uint8_t)sys_read32(base + UNICOMM_SPI_RXDATA);

		if (spi_context_rx_buf_on(ctx)) {
			*(uint8_t *)ctx->rx_buf = byte;
		}
		spi_context_update_rx(ctx, 1, 1);
	}
}

/* Peripheral mode never sends dummy bytes, the controller drives SCLK */
static uint32_t spi_ti_unicomm_peripheral_tx_fill(uint32_t base, struct spi_context *ctx,
						  uint8_t fifo_depth)
{
	uint32_t count = 0;

	while (count < fifo_depth && spi_context_tx_on(ctx)) {
		if (sys_read32(base + UNICOMM_SPI_STAT) & UNICOMMSPI_STAT_TXFF_MASK) {
			break; /* TX FIFO full */
		}

		uint8_t byte = spi_context_tx_buf_on(ctx) ? *(const uint8_t *)ctx->tx_buf : 0U;

		sys_write32(byte, base + UNICOMM_SPI_TXDATA);
		spi_context_update_tx(ctx, 1, 1);
		count++;
	}
	return count;
}

static void spi_ti_unicomm_peripheral_rx_drain(uint32_t base, struct spi_context *ctx)
{
	while (!(sys_read32(base + UNICOMM_SPI_STAT) & UNICOMMSPI_STAT_RXFE_MASK)) {
		uint8_t byte = (uint8_t)sys_read32(base + UNICOMM_SPI_RXDATA);

		if (spi_context_rx_buf_on(ctx)) {
			*(uint8_t *)ctx->rx_buf = byte;
			spi_context_update_rx(ctx, 1, 1);
		}
	}
}

static void spi_ti_unicomm_flush_fifos(uint32_t base)
{
	while (!(sys_read32(base + UNICOMM_SPI_STAT) & UNICOMMSPI_STAT_RXFE_MASK)) {
		(void)sys_read32(base + UNICOMM_SPI_RXDATA);
	}

	UPDATE_REG(base + UNICOMM_SPI_IFLS, UNICOMMSPI_IFLS_TXCLR_MASK | UNICOMMSPI_IFLS_RXCLR_MASK,
		   UNICOMMSPI_IFLS_TXCLR_MASK | UNICOMMSPI_IFLS_RXCLR_MASK);
	UPDATE_REG(base + UNICOMM_SPI_IFLS, 0U,
		   UNICOMMSPI_IFLS_TXCLR_MASK | UNICOMMSPI_IFLS_RXCLR_MASK);

	for (uint32_t i = 0U; i < 1000U; i++) {
		if (sys_read32(base + UNICOMM_SPI_STAT) & UNICOMMSPI_STAT_RXFE_MASK) {
			break;
		}
	}

	/* A byte may have shifted in while clearing */
	while (!(sys_read32(base + UNICOMM_SPI_STAT) & UNICOMMSPI_STAT_RXFE_MASK)) {
		(void)sys_read32(base + UNICOMM_SPI_RXDATA);
	}
}

static int spi_ti_unicomm_configure(const struct device *dev, const struct spi_config *config)
{
	const struct spi_ti_unicomm_config *cfg = dev->config;
	struct spi_ti_unicomm_data *data = dev->data;

	uint32_t ctl0 = 0;
	uint32_t ctl1 = 0;
	uint32_t clock_rate;
	uint32_t scr;
	int ret;

	/* Not spi_context_configured(): callers may change a config in place */
	if (data->last_config.frequency == config->frequency &&
	    data->last_config.operation == config->operation) {
		return 0;
	}

	/* Only single line mode is supported */
	if (IS_ENABLED(CONFIG_SPI_EXTENDED_MODES) &&
	    (config->operation & SPI_LINES_MASK) != SPI_LINES_SINGLE) {
		return -EINVAL;
	}

	if (config->operation & SPI_FRAME_FORMAT_TI) {
		ctl0 = SPI_CTL0_FRF_TI;

		if (config->operation & SPI_HALF_DUPLEX) {
			return -ENOTSUP;
		}
	} else {
		ctl0 = SPI_CTL0_FRF_MOTOROLA_4WIRE;

		if (config->operation & SPI_HALF_DUPLEX) {
			ctl0 = SPI_CTL0_FRF_MOTOROLA_3WIRE;
		}

		if (config->operation & SPI_MODE_CPOL) {
			ctl0 |= SPI_CTL0_SPO_CPOL;
		}

		if (config->operation & SPI_MODE_CPHA) {
			ctl0 |= SPI_CTL0_SPH_CPHA;
		}
	}

	if (SPI_WORD_SIZE_GET(config->operation) != 8) {
		return -ENOTSUP;
	}
	ctl0 |= SPI_CTL0_DSS_8BIT;

	if (!(config->operation & SPI_TRANSFER_MSB)) {
		ctl1 |= UNICOMMSPI_CTL1_MSB_MASK;
	}

	if (config->operation & SPI_MODE_LOOP) {
		ctl1 |= UNICOMMSPI_CTL1_LBM_MASK;
	}

	if (SPI_OP_MODE_GET(config->operation) == SPI_OP_MODE_CONTROLLER) {
		ctl1 |= UNICOMMSPI_CTL1_CP_MASK;
	}

	/* f_SPI = BUSCLK / (2 * (1 + SCR)) */
	ret = clock_control_get_rate(cfg->clk_dev, (clock_control_subsys_t)&cfg->clk_subsys,
				     &clock_rate);
	if (ret < 0) {
		return ret;
	}

	if (config->frequency == 0 || config->frequency > clock_rate / 2) {
		return -EINVAL;
	}

	scr = DIV_ROUND_UP(clock_rate, 2 * config->frequency) - 1;
	if (scr > UNICOMMSPI_SCR_MAX) {
		return -EINVAL;
	}

	UPDATE_REG(cfg->unicomm_spi_base + UNICOMM_SPI_CTL1, SPI_CTL1_DISABLE,
		   UNICOMMSPI_CTL1_ENABLE_MASK);

	sys_write32(SPI_CLKDIV_DIVIDE_BY_1, cfg->unicomm_spi_base + UNICOMM_SPI_CLKDIV);
	sys_write32(SPI_CLKSEL_BUSCLK_ENABLE, cfg->unicomm_spi_base + UNICOMM_SPI_CLKSEL);

	UPDATE_REG(cfg->unicomm_spi_base + UNICOMM_SPI_CTL0, ctl0,
		   UNICOMMSPI_CTL0_FRF_MASK | UNICOMMSPI_CTL0_SPO_MASK | UNICOMMSPI_CTL0_SPH_MASK |
			   UNICOMMSPI_CTL0_DSS_MASK);

	UPDATE_REG(cfg->unicomm_spi_base + UNICOMM_SPI_CTL1, ctl1,
		   UNICOMMSPI_CTL1_PES_MASK | UNICOMMSPI_CTL1_PREN_MASK |
			   UNICOMMSPI_CTL1_PTEN_MASK | UNICOMMSPI_CTL1_MSB_MASK |
			   UNICOMMSPI_CTL1_CP_MASK | UNICOMMSPI_CTL1_LBM_MASK);

	UPDATE_REG(cfg->unicomm_spi_base + UNICOMM_SPI_CLKCTL, scr, UNICOMMSPI_CLKCTL_SCR_MASK);

	UPDATE_REG(cfg->unicomm_spi_base + UNICOMM_SPI_CTL1, SPI_CTL1_ENABLE,
		   UNICOMMSPI_CTL1_ENABLE_MASK);

	data->ctx.config = config;
	data->last_config = *config;

	return 0;
}

#ifdef CONFIG_SPI_TI_UNICOMM_DMA
static void spi_ti_unicomm_dma_cb(const struct device *dma_dev, void *user_data, uint32_t channel,
				  int status);

static int spi_ti_unicomm_dma_cleanup(const struct device *dev, bool wait_idle)
{
	const struct spi_ti_unicomm_config *cfg = dev->config;
	struct spi_ti_unicomm_data *data = dev->data;
	uint32_t base = cfg->unicomm_spi_base;
	int ret = 0;

	sys_write32(0U, base + UNICOMM_SPI_DMA_RX_IMASK);
	sys_write32(0U, base + UNICOMM_SPI_DMA_TX_IMASK);
	(void)dma_stop(cfg->dma_dev, cfg->dma_tx_channel);
	(void)dma_stop(cfg->dma_dev, cfg->dma_rx_channel);

	if (wait_idle) {
		/* Let the last frame leave the shift register, allow two 8-bit frame times */
		uint32_t timeout_us =
			DIV_ROUND_UP(2U * 8U * USEC_PER_SEC, data->ctx.config->frequency);

		if (!WAIT_FOR((sys_read32(base + UNICOMM_SPI_STAT) & UNICOMMSPI_STAT_BUSY_MASK) ==
				      0U,
			      timeout_us, k_busy_wait(1))) {
			ret = -ETIMEDOUT;
		}
	}

	sys_write32(0U, base + UNICOMM_SPI_IMASK);
	sys_write32(0xFFFFFFFFU, base + UNICOMM_SPI_ICLR);
	spi_ti_unicomm_flush_fifos(base);
	/* Thresholds were forced for DMA, restore the devicetree ones */
	UPDATE_REG(base + UNICOMM_SPI_IFLS,
		   ((uint32_t)cfg->rx_fifo_threshold << 4) | cfg->tx_fifo_threshold,
		   UNICOMMSPI_IFLS_RXIFLSEL_MASK | UNICOMMSPI_IFLS_TXIFLSEL_MASK);
	spi_context_cs_control(&data->ctx, false);
	data->transfer_active = false;

	return ret;
}

static void spi_ti_unicomm_dma_finish(const struct device *dev, int err)
{
	struct spi_ti_unicomm_data *data = dev->data;

	/* Both the SPI ISR (overflow) and the DMA ISR may get here, only one may finish */
	if (!atomic_cas(&data->dma_active, 1, 0)) {
		return;
	}

	if (err == 0) {
		err = spi_ti_unicomm_dma_cleanup(dev, true);
	} else {
		(void)spi_ti_unicomm_dma_cleanup(dev, false);
	}
	spi_context_complete(&data->ctx, dev, err);
}

static int spi_ti_unicomm_dma_chunk(const struct device *dev)
{
	const struct spi_ti_unicomm_config *cfg = dev->config;
	struct spi_ti_unicomm_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint32_t base = cfg->unicomm_spi_base;
	size_t len = MIN(spi_context_max_continuous_chunk(ctx), UNICOMM_DMA_MAX_CHUNK);
	struct dma_block_config blk = {.block_size = len};
	struct dma_config dcfg = {
		.source_data_size = 1,
		.dest_data_size = 1,
		.block_count = 1,
		.head_block = &blk,
		.dma_callback = spi_ti_unicomm_dma_cb,
		.user_data = (void *)dev,
	};
	int ret;

	data->dma_len = len;
	atomic_set(&data->dma_pending, UNICOMM_DMA_TX_PENDING | UNICOMM_DMA_RX_PENDING);

	/* RX: RXDATA -> rx buffer or sink */
	blk.source_address = base + UNICOMM_SPI_RXDATA;
	blk.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	if (spi_context_rx_buf_on(ctx)) {
		blk.dest_address = (uintptr_t)ctx->rx_buf;
		blk.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	} else {
		blk.dest_address = (uintptr_t)&spi_ti_unicomm_dma_sink;
		blk.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	}
	dcfg.channel_direction = PERIPHERAL_TO_MEMORY;
	dcfg.dma_slot = cfg->dma_rx_slot;
	ret = dma_config(cfg->dma_dev, cfg->dma_rx_channel, &dcfg);
	if (ret != 0) {
		return ret;
	}

	/* TX: tx buffer (or zeros) -> TXDATA */
	if (spi_context_tx_buf_on(ctx)) {
		blk.source_address = (uintptr_t)ctx->tx_buf;
		blk.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	} else {
		blk.source_address = (uintptr_t)&spi_ti_unicomm_dma_zero;
		blk.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	}
	blk.dest_address = base + UNICOMM_SPI_TXDATA;
	blk.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	dcfg.channel_direction = MEMORY_TO_PERIPHERAL;
	dcfg.dma_slot = cfg->dma_tx_slot;
	ret = dma_config(cfg->dma_dev, cfg->dma_tx_channel, &dcfg);
	if (ret != 0) {
		return ret;
	}

	/* RX first so no incoming byte is ever missed, then TX which starts the clock */
	ret = dma_start(cfg->dma_dev, cfg->dma_rx_channel);
	if (ret == 0) {
		ret = dma_start(cfg->dma_dev, cfg->dma_tx_channel);
	}
	return ret;
}

static void spi_ti_unicomm_dma_cb(const struct device *dma_dev, void *user_data, uint32_t channel,
				  int status)
{
	const struct device *dev = user_data;
	const struct spi_ti_unicomm_config *cfg = dev->config;
	struct spi_ti_unicomm_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	atomic_val_t bit =
		(channel == cfg->dma_tx_channel) ? UNICOMM_DMA_TX_PENDING : UNICOMM_DMA_RX_PENDING;
	int ret;

	ARG_UNUSED(dma_dev);

	/* Callbacks latched before an abort stopped the channels must not advance it */
	if (atomic_get(&data->dma_active) == 0) {
		return;
	}

	if (status < 0) {
		spi_ti_unicomm_dma_finish(dev, -EIO);
		return;
	}

	/* Proceed only on the last channel of the chunk, ignore repeats of a done channel */
	if (status != DMA_STATUS_COMPLETE || atomic_and(&data->dma_pending, ~bit) != bit) {
		return;
	}

	spi_context_update_tx(ctx, 1, data->dma_len);
	spi_context_update_rx(ctx, 1, data->dma_len);

	if (!spi_context_tx_on(ctx) && !spi_context_rx_on(ctx)) {
		spi_ti_unicomm_dma_finish(dev, 0);
		return;
	}

	ret = spi_ti_unicomm_dma_chunk(dev);
	if (ret != 0) {
		spi_ti_unicomm_dma_finish(dev, ret);
	}
}

static int spi_ti_unicomm_dma_start(const struct device *dev)
{
	const struct spi_ti_unicomm_config *cfg = dev->config;
	struct spi_ti_unicomm_data *data = dev->data;
	uint32_t base = cfg->unicomm_spi_base;
	int ret;

	/* Trigger on any RX byte so the tail bytes are not stranded */
	UPDATE_REG(base + UNICOMM_SPI_IFLS,
		   UNICOMMSPI_IFLS_RXIFLSEL_NOT_EMPTY | UNICOMMSPI_IFLS_TXIFLSEL_EMPTY,
		   UNICOMMSPI_IFLS_RXIFLSEL_MASK | UNICOMMSPI_IFLS_TXIFLSEL_MASK);
	sys_write32(0xFFFFFFFFU, base + UNICOMM_SPI_ICLR);

	/* Only overflow is handled by the CPU, everything else is DMA driven */
	sys_write32(UNICOMMSPI_INT_RXFIFO_OVF_MASK, base + UNICOMM_SPI_IMASK);
	sys_write32(UNICOMMSPI_INTCTL_INTEVAL, base + UNICOMM_SPI_INTCTL);
	sys_write32(UNICOMMSPI_INT_RX_MASK, base + UNICOMM_SPI_DMA_RX_IMASK);
	sys_write32(UNICOMMSPI_INT_TX_MASK, base + UNICOMM_SPI_DMA_TX_IMASK);

	atomic_set(&data->dma_active, 1);
	data->transfer_active = true;

	ret = spi_ti_unicomm_dma_chunk(dev);
	if (ret != 0 && atomic_cas(&data->dma_active, 1, 0)) {
		/* Error is reported to the caller, so do not signal completion as well */
		(void)spi_ti_unicomm_dma_cleanup(dev, false);
	}

	return ret;
}
#endif /* CONFIG_SPI_TI_UNICOMM_DMA */

static void spi_ti_unicomm_controller_isr(const struct device *dev)
{
	const struct spi_ti_unicomm_config *cfg = dev->config;
	struct spi_ti_unicomm_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint32_t base = cfg->unicomm_spi_base;
	uint32_t mis;
	uint32_t stat;

	/* RX data was lost, abort */
	mis = sys_read32(base + UNICOMM_SPI_MIS);
	if (mis & UNICOMMSPI_INT_RXFIFO_OVF_MASK) {
		data->isr_error = -EIO;
	}

#ifdef CONFIG_SPI_TI_UNICOMM_DMA
	/* DMA owns the FIFOs, the only CPU job is to abort on overflow */
	if (atomic_get(&data->dma_active) != 0) {
		sys_write32(mis, base + UNICOMM_SPI_ICLR);
		if (data->isr_error != 0) {
			spi_ti_unicomm_dma_finish(dev, data->isr_error);
		}
		return;
	}
#endif

	spi_ti_unicomm_rx_drain(base, ctx);

	/* Writing TXDATA is what clocks RX in controller mode */
	if (spi_context_tx_on(ctx) || spi_context_rx_on(ctx)) {
		spi_ti_unicomm_tx_fill(base, ctx, cfg->fifo_depth);
	}

	sys_write32(mis, base + UNICOMM_SPI_ICLR);

	if (!data->transfer_active) {
		return;
	}

	if (data->isr_error != 0) {
		sys_write32(0U, base + UNICOMM_SPI_IMASK);
		sys_write32(0xFFFFFFFFU, base + UNICOMM_SPI_ICLR);
		spi_ti_unicomm_flush_fifos(base);
		spi_context_cs_control(ctx, false);
		data->transfer_active = false;
		spi_context_complete(ctx, dev, data->isr_error);
		return;
	}

	stat = sys_read32(base + UNICOMM_SPI_STAT);

	if (!spi_context_tx_on(ctx) && !spi_context_rx_on(ctx) &&
	    (stat & UNICOMMSPI_STAT_TXFE_MASK) &&
	    !(stat & UNICOMMSPI_STAT_BUSY_MASK) &&
	    (stat & UNICOMMSPI_STAT_RXFE_MASK)) {
		sys_write32(0U, base + UNICOMM_SPI_IMASK);
		sys_write32(0xFFFFFFFFU, base + UNICOMM_SPI_ICLR);
		spi_ti_unicomm_flush_fifos(base);
		spi_context_cs_control(ctx, false);
		data->transfer_active = false;
		spi_context_complete(ctx, dev, 0);
	}
}

static void spi_ti_unicomm_peripheral_isr(const struct device *dev)
{
	const struct spi_ti_unicomm_config *cfg = dev->config;
	struct spi_ti_unicomm_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint32_t base = cfg->unicomm_spi_base;
	uint32_t mis = sys_read32(base + UNICOMM_SPI_MIS);

	spi_ti_unicomm_peripheral_rx_drain(base, ctx);

	if (mis & UNICOMMSPI_INT_TX_MASK) {
		spi_ti_unicomm_peripheral_tx_fill(base, ctx, cfg->fifo_depth);
	}

	if ((mis & UNICOMMSPI_INT_IDLE_MASK) && data->transfer_active) {
		spi_ti_unicomm_peripheral_rx_drain(base, ctx);

		sys_write32(0U, base + UNICOMM_SPI_IMASK);

		sys_write32(0xFFFFFFFFU, base + UNICOMM_SPI_ICLR);

		data->transfer_active = false;
		spi_context_complete(ctx, dev, data->isr_error);
		return;
	}

	/* TX is level triggered and refires forever once there is nothing left to send */
	sys_write32(UNICOMMSPI_INT_RX_MASK | UNICOMMSPI_INT_RXFULL_MASK | UNICOMMSPI_INT_IDLE_MASK |
			    (spi_context_tx_on(ctx) ? UNICOMMSPI_INT_TX_MASK : 0U),
		    base + UNICOMM_SPI_IMASK);

	sys_write32(mis, base + UNICOMM_SPI_ICLR);
}

static void spi_ti_unicomm_isr(const struct device *dev)
{
	const struct spi_ti_unicomm_config *cfg = dev->config;
	uint32_t base = cfg->unicomm_spi_base;

	uint32_t ctl1 = sys_read32(base + UNICOMM_SPI_CTL1);
	bool is_controller = FIELD_GET(UNICOMMSPI_CTL1_CP_MASK, ctl1);

	if (is_controller) {
		spi_ti_unicomm_controller_isr(dev);
	} else {
		spi_ti_unicomm_peripheral_isr(dev);
	}
}

static int spi_ti_unicomm_init(const struct device *dev)
{
	const struct spi_ti_unicomm_config *cfg = dev->config;
	struct spi_ti_unicomm_data *data = dev->data;
	int ret = 0;

	if (!device_is_ready(cfg->clk_dev)) {
		LOG_ERR("Clock device not ready");
		return -ENODEV;
	}

	sys_write32(SPI_CLKDIV_DIVIDE_BY_1, cfg->unicomm_spi_base + UNICOMM_SPI_CLKDIV);
	sys_write32(SPI_CLKSEL_BUSCLK_ENABLE, cfg->unicomm_spi_base + UNICOMM_SPI_CLKSEL);

	UPDATE_REG(cfg->unicomm_spi_base + UNICOMM_SPI_CTL0,
		   SPI_CTL0_FRF_MOTOROLA_4WIRE | SPI_CTL0_SPH_CPHA | SPI_CTL0_DSS_8BIT,
		   UNICOMMSPI_CTL0_FRF_MASK | UNICOMMSPI_CTL0_SPO_MASK | UNICOMMSPI_CTL0_SPH_MASK |
			   UNICOMMSPI_CTL0_DSS_MASK);

	UPDATE_REG(cfg->unicomm_spi_base + UNICOMM_SPI_CTL1,
		   UNICOMMSPI_CTL1_CP_MASK, UNICOMMSPI_CTL1_CP_MASK);

	UPDATE_REG(cfg->unicomm_spi_base + UNICOMM_SPI_IFLS,
		   (cfg->tx_fifo_threshold & UNICOMMSPI_IFLS_TXIFLSEL_MASK) |
			   ((cfg->rx_fifo_threshold << 4) & UNICOMMSPI_IFLS_RXIFLSEL_MASK),
		   UNICOMMSPI_IFLS_TXIFLSEL_MASK | UNICOMMSPI_IFLS_RXIFLSEL_MASK);

	sys_write32(0U, cfg->unicomm_spi_base + UNICOMM_SPI_IMASK);

	UPDATE_REG(cfg->unicomm_spi_base + UNICOMM_SPI_CTL1, SPI_CTL1_ENABLE,
		   UNICOMMSPI_CTL1_ENABLE_MASK);

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	ret = spi_context_cs_configure_all(&data->ctx);
	if (ret < 0) {
		return ret;
	}

#ifdef CONFIG_SPI_TI_UNICOMM_DMA
	if (cfg->dma_dev != NULL) {
		bool tx_ok = device_is_ready(cfg->dma_dev) &&
			     dma_request_channel(cfg->dma_dev, (void *)&cfg->dma_tx_channel) >= 0;

		data->dma_ready = tx_ok && dma_request_channel(cfg->dma_dev,
							       (void *)&cfg->dma_rx_channel) >= 0;

		if (!data->dma_ready) {
			if (tx_ok) {
				dma_release_channel(cfg->dma_dev, cfg->dma_tx_channel);
			}
			LOG_WRN("DMA setup failed, using interrupt-driven transfers");
		}
	}
#endif

	cfg->irq_config_func(dev);

	spi_context_unlock_unconditionally(&data->ctx);

	return 0;
}

static int spi_ti_unicomm_transceive_call(const struct device *dev, const struct spi_config *config,
					  const struct spi_buf_set *tx_bufs,
					  const struct spi_buf_set *rx_bufs, bool asynchronous,
					  spi_callback_t cb, void *userdata)
{
	const struct spi_ti_unicomm_config *cfg = dev->config;
	struct spi_ti_unicomm_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	uint32_t base = cfg->unicomm_spi_base;
	bool is_controller;
	int ret = 0;

	spi_context_lock(ctx, asynchronous, cb, userdata, config);

	ret = spi_ti_unicomm_configure(dev, config);
	if (ret != 0) {
		spi_context_release(&data->ctx, ret);
		return ret;
	}

	is_controller = SPI_OP_MODE_GET(config->operation) == SPI_OP_MODE_CONTROLLER;

	data->isr_error = 0;
	spi_context_buffers_setup(ctx, tx_bufs, rx_bufs, 1);

	if (!spi_context_tx_on(ctx) && !spi_context_rx_on(ctx)) {
		spi_context_release(ctx, 0);
		return 0;
	}

	if (is_controller) {
		spi_ti_unicomm_flush_fifos(base);

		spi_context_cs_control(ctx, true);

#ifdef CONFIG_SPI_TI_UNICOMM_DMA
		if (asynchronous && data->dma_ready) {
			ret = spi_ti_unicomm_dma_start(dev);
			/* Completion is signalled from the DMA callback */
			spi_context_release(ctx, ret);
			return ret;
		}
#endif

		spi_ti_unicomm_tx_fill(base, ctx, cfg->fifo_depth);

		data->transfer_active = true;

		sys_write32(0xFFFFFFFFU, base + UNICOMM_SPI_ICLR);

		sys_write32(UNICOMMSPI_TRANSFER_IMASK, base + UNICOMM_SPI_IMASK);

		sys_write32(UNICOMMSPI_INTCTL_INTEVAL, base + UNICOMM_SPI_INTCTL);
	} else {
		/* Preload TX, the ISR refills it as the controller clocks */
		spi_ti_unicomm_peripheral_tx_fill(base, ctx, cfg->fifo_depth);

		data->transfer_active = true;

		sys_write32(0xFFFFFFFFU, base + UNICOMM_SPI_ICLR);

		sys_write32(UNICOMMSPI_PERIPHERAL_IMASK, base + UNICOMM_SPI_IMASK);

		sys_write32(UNICOMMSPI_INTCTL_INTEVAL, base + UNICOMM_SPI_INTCTL);
	}

	ret = spi_context_wait_for_completion(ctx);

	if (ret != 0) {
		sys_write32(0U, base + UNICOMM_SPI_IMASK);
		sys_write32(0xFFFFFFFFU, base + UNICOMM_SPI_ICLR);
		spi_ti_unicomm_flush_fifos(base);
		if (is_controller) {
			spi_context_cs_control(ctx, false);
		}
		data->transfer_active = false;
	}

	spi_context_release(ctx, ret);
	return ret;
}

static int spi_ti_unicomm_transceive(const struct device *dev, const struct spi_config *config,
				     const struct spi_buf_set *tx_bufs,
				     const struct spi_buf_set *rx_bufs)
{
	return spi_ti_unicomm_transceive_call(dev, config, tx_bufs, rx_bufs, false, NULL, NULL);
}

#ifdef CONFIG_SPI_ASYNC
static int spi_ti_unicomm_transceive_async(const struct device *dev,
					   const struct spi_config *config,
					   const struct spi_buf_set *tx_bufs,
					   const struct spi_buf_set *rx_bufs, spi_callback_t cb,
					   void *userdata)
{
	return spi_ti_unicomm_transceive_call(dev, config, tx_bufs, rx_bufs, true, cb, userdata);
}
#endif /* CONFIG_SPI_ASYNC */

static int spi_ti_unicomm_release(const struct device *dev, const struct spi_config *config)
{
	struct spi_ti_unicomm_data *data = dev->data;
	const struct spi_ti_unicomm_config *cfg = dev->config;

	if (!spi_context_configured(&data->ctx, config)) {
		return -EINVAL;
	}

	if (sys_read32(cfg->unicomm_spi_base + UNICOMM_SPI_STAT) & UNICOMMSPI_STAT_BUSY_MASK) {
		return -EBUSY;
	}

	spi_context_unlock_unconditionally(&data->ctx);
	return 0;
}

static DEVICE_API(spi, spi_ti_unicomm_api) = {
	.transceive = spi_ti_unicomm_transceive,
#ifdef CONFIG_SPI_ASYNC
	.transceive_async = spi_ti_unicomm_transceive_async,
#endif
	.release = spi_ti_unicomm_release,
};

#define SPI_TI_UNICOMM_IRQ_FUNC(index)                                                             \
	static void spi_ti_unicomm_irq_config_##index(const struct device *dev)                    \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(index), DT_INST_IRQ(index, priority), spi_ti_unicomm_isr, \
			    DEVICE_DT_INST_GET(index), 0);                                         \
		irq_enable(DT_INST_IRQN(index));                                                   \
	}

#define SPI_TI_UNICOMM_DMA_CFG(index)                                                              \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(index, dmas),                                            \
		    (.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(index, tx)),               \
		     .dma_tx_channel = DT_INST_DMAS_CELL_BY_NAME(index, tx, channel),              \
		     .dma_rx_channel = DT_INST_DMAS_CELL_BY_NAME(index, rx, channel),              \
		     .dma_tx_slot = DT_INST_DMAS_CELL_BY_NAME(index, tx, trigger),                 \
		     .dma_rx_slot = DT_INST_DMAS_CELL_BY_NAME(index, rx, trigger),),               \
		    (.dma_dev = NULL,))

#define SPI_TI_UNICOMM_INIT(index)                                                                 \
	PINCTRL_DT_INST_DEFINE(index);                                                             \
                                                                                                   \
	SPI_TI_UNICOMM_IRQ_FUNC(index);                                                            \
                                                                                                   \
	static const struct spi_ti_unicomm_config spi_config_##index = {                           \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(index),                                     \
		.unicomm_spi_base =                                                                \
			(uint32_t)(DT_INST_REG_ADDR(index)) +                                      \
			COND_CODE_1(CONFIG_SOC_SERIES_MSPM33C,					   \
				     (MSPM33C_UCSPI_OFFSET), (0U)),                                \
				     .clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(index)),         \
				     .clk_subsys = MSPM0_CLOCK_SUBSYS_FN(index),                   \
				     .irq_config_func = spi_ti_unicomm_irq_config_##index,         \
			     .tx_fifo_threshold = DT_INST_PROP(index, tx_fifo_threshold),          \
			     .rx_fifo_threshold = DT_INST_PROP(index, rx_fifo_threshold),          \
			     .fifo_depth = DT_INST_PROP(index, fifo_depth),                        \
			     IF_ENABLED(CONFIG_SPI_TI_UNICOMM_DMA, (SPI_TI_UNICOMM_DMA_CFG(index)))\
	};                                                                                         \
                                                                                                   \
	static struct spi_ti_unicomm_data spi_data_##index = {                                     \
		SPI_CONTEXT_INIT_LOCK(spi_data_##index, ctx),                                      \
		SPI_CONTEXT_INIT_SYNC(spi_data_##index, ctx),                                      \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(index), ctx)};                         \
                                                                                                   \
	SPI_DEVICE_DT_INST_DEFINE(index, spi_ti_unicomm_init, NULL, &spi_data_##index,             \
				  &spi_config_##index, POST_KERNEL, CONFIG_SPI_INIT_PRIORITY,      \
				  &spi_ti_unicomm_api);

DT_INST_FOREACH_STATUS_OKAY(SPI_TI_UNICOMM_INIT)
