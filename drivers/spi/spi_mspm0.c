/*
 * Copyright (c) 2026 Bang & Olufsen A/S, Denmark
 * Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_mspm0_spi

#include <errno.h>
#include <soc.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mspm0_clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(spi_mspm0, CONFIG_SPI_LOG_LEVEL);

/* This must be included after log module registration */
#include "spi_context.h"

/* SPI registers */
#define MSPM0_SPI_PWREN  0x800
#define MSPM0_SPI_CLKDIV 0x1000
#define MSPM0_SPI_CLKSEL 0x1004
#define MSPM0_SPI_IIDX   0x1020
#define MSPM0_SPI_IMASK  0x1028
#define MSPM0_SPI_ICLR   0x1048
#define MSPM0_SPI_CTL0   0x1100
#define MSPM0_SPI_CTL1   0x1104
#define MSPM0_SPI_CLKCTL 0x1108
#define MSPM0_SPI_IFLS   0x110C
#define MSPM0_SPI_STAT   0x1110
#define MSPM0_SPI_RXDATA 0x1130
#define MSPM0_SPI_TXDATA 0x1140

/* Power enable*/
#define MSPM0_SPI_PWREN_KEY         (0x26U << 24)
#define MSPM0_SPI_PWREN_ENABLE_MASK BIT(0)

/* Control register-0 */
#define MSPM0_SPI_CTL0_DSS_MASK GENMASK(4, 0)
#define MSPM0_SPI_CTL0_FRF_MASK GENMASK(6, 5)
#define MSPM0_SPI_CTL0_SPO_MASK BIT(8)
#define MSPM0_SPI_CTL0_SPH_MASK BIT(9)

/* Control register-0: hardware chip select line */
#define MSPM0_SPI_CTL0_CSSEL_MASK GENMASK(13, 12)
#define MSPM0_SPI_CTL0_CSCLR_MASK BIT(14)

/* Frame format selection */
#define MSPM0_SPI_CTL0_FRF_MOTOROLA_4WIRE FIELD_PREP(MSPM0_SPI_CTL0_FRF_MASK, 1)
#define MSPM0_SPI_CTL0_FRF_TI             FIELD_PREP(MSPM0_SPI_CTL0_FRF_MASK, 2)

/* Control register-1 */
#define MSPM0_SPI_CTL1_ENABLE_MASK BIT(0)
#define MSPM0_SPI_CTL1_LBM_MASK    BIT(1)
#define MSPM0_SPI_CTL1_CP_MASK     BIT(2)
#define MSPM0_SPI_CTL1_POD_MASK    BIT(3)
#define MSPM0_SPI_CTL1_MSB_MASK    BIT(4)

/* Clock control */
#define MSPM0_SPI_CLKCTL_SCR_MASK GENMASK(9, 0)

/* Range for SPI Serial Clock Rate (SCR) */
#define MSPM0_SPI_SCR_MIN	0
#define MSPM0_SPI_SCR_MAX	1023

/* Interrupt FIFO Level */
#define MSPM0_SPI_IFLS_RXIFLSEL_MASK      GENMASK(5, 3)
#define MSPM0_SPI_CONTROLLER_RX_FIFO_TRIG 2U
#define MSPM0_SPI_PERIPHERAL_RX_FIFO_TRIG 7U

/* Status register*/
#define MSPM0_SPI_STAT_TNF_MASK  BIT(1) /* TX FIFO not full */
#define MSPM0_SPI_STAT_RFE_MASK  BIT(2) /* RX FIFO empty */
#define MSPM0_SPI_STAT_BUSY_MASK BIT(4) /* Transfer status */

/* CPU_INT bit positions */
#define MSPM0_SPI_INT_RXFIFO_OVF_MASK      BIT(0)
#define MSPM0_SPI_INT_RX_MASK              BIT(3)
#define MSPM0_SPI_INT_END_OF_TRANSMIT_MASK BIT(6)
#define MSPM0_SPI_INT_RXFULL_MASK          BIT(10)

/* IIDX - interrupt index values */
#define MSPM0_SPI_IIDX_STAT_NONE            0x0U
#define MSPM0_SPI_IIDX_STAT_RXFIFO_OVF      0x1U
#define MSPM0_SPI_IIDX_STAT_RX              0x4U
#define MSPM0_SPI_IIDX_STAT_END_OF_TRANSMIT 0x7U
#define MSPM0_SPI_IIDX_STAT_RXFULL          0xBU

#define MSPM0_SPI_CLKDIV_RATIO    0U
#define MSPM0_SPI_MAX_FIFO_DEPTH  4U
#define MSPM0_SPI_IMASK_DISABLE   0U
#define MSPM0_SPI_ICLR_MASK       GENMASK(10, 0)
#define MSPM0_SPI_CTL1_ENABLE     FIELD_PREP(MSPM0_SPI_CTL1_ENABLE_MASK, 1)
#define MSPM0_SPI_CTL1_DISABLE    FIELD_PREP(MSPM0_SPI_CTL1_ENABLE_MASK, 0)
#define MSPM0_SPI_DSS_MAX         16U
#define MSPM0_SPI_BUSY_TIMEOUT_US 1000U
#define MSPM0_SPI_CS_LINE_MIN     0U
#define MSPM0_SPI_CS_LINE_MAX     3U

/* Minimum data size per mode */
#define MSPM0_SPI_CONTROLLER_DSS_MIN      4U
#define MSPM0_SPI_PERIPHERAL_DSS_MIN      7U

/* pinctrl state holding only the hardware CS pin */
#define PINCTRL_STATE_HW_CS PINCTRL_STATE_PRIV_START

/* Computes the minimum number of bytes per frame using word_size. */
#define BYTES_PER_FRAME(word_size) (((word_size) + 7) / 8)

/* Interrupts enabled */
#define MSPM0_SPI_IMASK_PERIPHERAL_ENABLE                                                          \
	(MSPM0_SPI_INT_RX_MASK | MSPM0_SPI_INT_RXFULL_MASK | MSPM0_SPI_INT_RXFIFO_OVF_MASK)

#define MSPM0_SPI_IMASK_CONTROLLER_ENABLE                                                          \
	(MSPM0_SPI_IMASK_PERIPHERAL_ENABLE | MSPM0_SPI_INT_END_OF_TRANSMIT_MASK)

/* Helper macros */
#define SPI_UPDATE_REG(reg_addr, value, mask)                                                   \
	{                                                                                       \
		uint32_t tmp = sys_read32(reg_addr);                                            \
		tmp = (tmp & ~(mask)) | ((value) & (mask));                                     \
		sys_write32(tmp, reg_addr);                                                     \
	}

struct spi_mspm0_config {
	uint32_t base;
	const struct mspm0_sys_clock *clock_subsys;
	const struct pinctrl_dev_config *pinctrl;
	const struct device *clk_dev;
#if defined(CONFIG_SPI_ASYNC) || defined(CONFIG_SPI_PERIPHERAL)
	void (*irq_config_func)(const struct device *dev);
#endif
};

struct spi_mspm0_data {
	struct spi_context spi_ctx;
	uint8_t bytes_per_word;
	size_t words_in_fifo;
	size_t words_left;
};

static void spi_mspm0_tx_fill(uint32_t base, struct spi_mspm0_data *data)
{
	struct spi_context *ctx = &data->spi_ctx;
	uint32_t tx_data;

	while (data->words_left && (sys_read32(base + MSPM0_SPI_STAT) & MSPM0_SPI_STAT_TNF_MASK) &&
	       (data->words_in_fifo < MSPM0_SPI_MAX_FIFO_DEPTH)) {

		tx_data = 0;
		if (spi_context_tx_buf_on(ctx)) {
			memcpy(&tx_data, ctx->tx_buf, data->bytes_per_word);
		}
		sys_write32(tx_data, base + MSPM0_SPI_TXDATA);
		spi_context_update_tx(ctx, data->bytes_per_word, 1);
		data->words_in_fifo++;
		data->words_left--;
	}
}

static void spi_mspm0_rx_drain(uint32_t base, struct spi_mspm0_data *data)
{
	struct spi_context *ctx = &data->spi_ctx;
	uint32_t rx_data;

	while (data->words_in_fifo &&
	       (!(sys_read32(base + MSPM0_SPI_STAT) & MSPM0_SPI_STAT_RFE_MASK))) {

		rx_data = sys_read32(base + MSPM0_SPI_RXDATA);
		data->words_in_fifo--;

		if (!spi_context_rx_on(ctx)) {
			continue; /* Drain excess frames without counting them in recv_frames */
		}
		if (spi_context_rx_buf_on(ctx)) {
			memcpy(ctx->rx_buf, &rx_data, data->bytes_per_word);
		}
		spi_context_update_rx(ctx, data->bytes_per_word, 1);
	}
}

static void spi_mspm0_finish(const struct device *dev, int status)
{
	const struct spi_mspm0_config *config = dev->config;
	struct spi_mspm0_data *data = dev->data;

	if (!spi_context_is_peripheral(&data->spi_ctx)) {
		/* Wait until transfer is completed */
		if (!WAIT_FOR(
			    !(sys_read32(config->base + MSPM0_SPI_STAT) & MSPM0_SPI_STAT_BUSY_MASK),
			    MSPM0_SPI_BUSY_TIMEOUT_US, NULL)) {
			LOG_WRN("SPI BUSY not cleared after transfer");
		}
		spi_context_cs_control(&data->spi_ctx, false);
	}
	spi_context_complete(&data->spi_ctx, dev, status);
}

static int spi_mspm0_pretransfer_clear(uint32_t base, struct spi_mspm0_data *data)
{
	int ret = 0;

	/* Drain leftover RX words */
	if (!WAIT_FOR(sys_read32(base + MSPM0_SPI_STAT) & MSPM0_SPI_STAT_RFE_MASK,
		      MSPM0_SPI_BUSY_TIMEOUT_US, (void)sys_read32(base + MSPM0_SPI_RXDATA))) {
		LOG_ERR("RX FIFO not empty before transfer");
		ret = -EBUSY;
	}
	sys_write32(MSPM0_SPI_ICLR_MASK, base + MSPM0_SPI_ICLR);
	sys_write32(MSPM0_SPI_IMASK_DISABLE, base + MSPM0_SPI_IMASK);
	data->words_in_fifo = 0;
	return ret;
}

static int spi_mspm0_configure(const struct device *dev, const struct spi_config *spi_cfg)
{
	const struct spi_mspm0_config *const config = dev->config;
	struct spi_mspm0_data *const data = dev->data;
	uint32_t ctl0 = 0;
	uint32_t ctl1 = 0;
	uint32_t clock_rate;
	uint32_t clock_scr = 0;
	bool peripheral = (SPI_OP_MODE_GET(spi_cfg->operation) == SPI_OP_MODE_PERIPHERAL);
	int ret;

	if (spi_context_configured(&data->spi_ctx, spi_cfg)) {
		/* This configuration is already in use */
		return 0;
	}

	if (IS_ENABLED(CONFIG_SPI_EXTENDED_MODES) &&
	    (spi_cfg->operation & SPI_LINES_MASK) != SPI_LINES_SINGLE) {
		return -ENOTSUP;
	}

	if (spi_cfg->operation & SPI_HALF_DUPLEX) {
		return -ENOTSUP; /* Does not support half-duplex mode */
	}

	if (!IN_RANGE(SPI_WORD_SIZE_GET(spi_cfg->operation),
		      peripheral ? MSPM0_SPI_PERIPHERAL_DSS_MIN : MSPM0_SPI_CONTROLLER_DSS_MIN,
		      MSPM0_SPI_DSS_MAX)) {
		return -ENOTSUP;
	}

	if (peripheral) {
#if defined(CONFIG_SPI_PERIPHERAL)
		ctl1 &= ~(MSPM0_SPI_CTL1_CP_MASK); /* peripheral mode */
		ctl0 |= MSPM0_SPI_CTL0_CSCLR_MASK;
		ctl1 &= ~MSPM0_SPI_CTL1_POD_MASK;
#else
		LOG_ERR("peripheral mode needs CONFIG_SPI_PERIPHERAL");
		return -ENOTSUP;
#endif
	} else {
		ctl1 |= MSPM0_SPI_CTL1_CP_MASK; /* controller mode */
		ret = clock_control_get_rate(
			config->clk_dev, (clock_control_subsys_t)(uintptr_t)config->clock_subsys,
			&clock_rate);
		if (ret < 0) {
			return ret;
		}

		if (spi_cfg->frequency == 0 || spi_cfg->frequency > clock_rate / 2) {
			return -EINVAL;
		}

		/* Ceil to prevent frequency overshoot */
		clock_scr = DIV_ROUND_UP(clock_rate, 2 * spi_cfg->frequency) - 1;
		if (!IN_RANGE(clock_scr, MSPM0_SPI_SCR_MIN, MSPM0_SPI_SCR_MAX)) {
			return -EINVAL;
		}
	}

	if (!peripheral && spi_cs_is_gpio(spi_cfg)) {
		ret = spi_context_cs_configure_all(&data->spi_ctx);
		if (ret < 0) {
			return ret;
		}
	} else {
		if (!IN_RANGE(spi_cfg->peripheral, MSPM0_SPI_CS_LINE_MIN, MSPM0_SPI_CS_LINE_MAX)) {
			LOG_ERR("CS line out of range (0..%u)", MSPM0_SPI_CS_LINE_MAX);
			return -EINVAL;
		}

		if (spi_cfg->operation & (SPI_CS_ACTIVE_HIGH | SPI_HOLD_ON_CS)) {
			LOG_ERR("CS does not support active-high/hold-on-cs");
			return -ENOTSUP;
		}

		ret = pinctrl_apply_state(config->pinctrl, PINCTRL_STATE_HW_CS);
		if (ret < 0) {
			return ret;
		}
		ctl0 |= FIELD_PREP(MSPM0_SPI_CTL0_CSSEL_MASK, spi_cfg->peripheral);
	}

	if (spi_cfg->operation & SPI_FRAME_FORMAT_TI) {
		ctl0 |= MSPM0_SPI_CTL0_FRF_TI;
	} else { /* CPOL/CPHA only supported in Motorola frame format */
		ctl0 |= MSPM0_SPI_CTL0_FRF_MOTOROLA_4WIRE;
		ctl0 |= (spi_cfg->operation & SPI_MODE_CPOL) ? MSPM0_SPI_CTL0_SPO_MASK : 0;
		ctl0 |= (spi_cfg->operation & SPI_MODE_CPHA) ? MSPM0_SPI_CTL0_SPH_MASK : 0;
	}

	data->bytes_per_word = BYTES_PER_FRAME(SPI_WORD_SIZE_GET(spi_cfg->operation));
	ctl0 |= FIELD_PREP(MSPM0_SPI_CTL0_DSS_MASK, (SPI_WORD_SIZE_GET(spi_cfg->operation) - 1));
	ctl1 |= (spi_cfg->operation & SPI_TRANSFER_LSB) ? 0 : MSPM0_SPI_CTL1_MSB_MASK;
	ctl1 |= (spi_cfg->operation & SPI_MODE_LOOP) ? MSPM0_SPI_CTL1_LBM_MASK : 0;

	SPI_UPDATE_REG(config->base + MSPM0_SPI_CTL1, MSPM0_SPI_CTL1_DISABLE,
		       MSPM0_SPI_CTL1_ENABLE_MASK)

	SPI_UPDATE_REG(config->base + MSPM0_SPI_CTL0, ctl0,
		       MSPM0_SPI_CTL0_DSS_MASK | MSPM0_SPI_CTL0_FRF_MASK | MSPM0_SPI_CTL0_SPO_MASK |
			       MSPM0_SPI_CTL0_SPH_MASK | MSPM0_SPI_CTL0_CSSEL_MASK |
			       MSPM0_SPI_CTL0_CSCLR_MASK)

	SPI_UPDATE_REG(config->base + MSPM0_SPI_CTL1, ctl1,
		       MSPM0_SPI_CTL1_POD_MASK | MSPM0_SPI_CTL1_LBM_MASK | MSPM0_SPI_CTL1_CP_MASK |
			       MSPM0_SPI_CTL1_MSB_MASK)
#if defined(CONFIG_SPI_ASYNC) || defined(CONFIG_SPI_PERIPHERAL)
	SPI_UPDATE_REG(config->base + MSPM0_SPI_IFLS,
		       FIELD_PREP(MSPM0_SPI_IFLS_RXIFLSEL_MASK,
				  peripheral ? MSPM0_SPI_PERIPHERAL_RX_FIFO_TRIG
					     : MSPM0_SPI_CONTROLLER_RX_FIFO_TRIG),
		       MSPM0_SPI_IFLS_RXIFLSEL_MASK)
#endif

	SPI_UPDATE_REG(config->base + MSPM0_SPI_CLKCTL,
		       FIELD_PREP(MSPM0_SPI_CLKCTL_SCR_MASK, clock_scr),
		       MSPM0_SPI_CLKCTL_SCR_MASK)

	SPI_UPDATE_REG(config->base + MSPM0_SPI_CTL1, MSPM0_SPI_CTL1_ENABLE,
		       MSPM0_SPI_CTL1_ENABLE_MASK)

	/* Cache SPI config for reuse, required by spi_context owner */
	data->spi_ctx.config = spi_cfg;

	return 0;
}

#if defined(CONFIG_SPI_ASYNC) || defined(CONFIG_SPI_PERIPHERAL)
static void spi_mspm0_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct spi_mspm0_config *config = dev->config;
	struct spi_mspm0_data *data = dev->data;
	uint32_t base = config->base;
	int isr_status = 0;
	uint32_t iidx = sys_read32(base + MSPM0_SPI_IIDX);

	if (iidx == MSPM0_SPI_IIDX_STAT_NONE) {
		return;
	}

	switch (iidx) {
	case MSPM0_SPI_IIDX_STAT_RX:
	case MSPM0_SPI_IIDX_STAT_RXFULL:
	case MSPM0_SPI_IIDX_STAT_END_OF_TRANSMIT:
		spi_mspm0_rx_drain(base, data);
		spi_mspm0_tx_fill(base, data);

		if (!data->words_left && !data->words_in_fifo) {
			goto exit; /* transfer finished */
		}
		break;

	case MSPM0_SPI_IIDX_STAT_RXFIFO_OVF:
		isr_status = -EIO;
		goto exit;

	default:
		break;
	}
	return;

exit:
	sys_write32(MSPM0_SPI_IMASK_DISABLE, base + MSPM0_SPI_IMASK);
	spi_mspm0_finish(dev, isr_status);
}
#endif /* CONFIG_SPI_ASYNC || CONFIG_SPI_PERIPHERAL */

static void spi_mspm0_transceive_sync(const struct device *dev)
{
	const struct spi_mspm0_config *config = dev->config;
	struct spi_mspm0_data *data = dev->data;

	while (data->words_in_fifo || data->words_left) {
		spi_mspm0_rx_drain(config->base, data);
		spi_mspm0_tx_fill(config->base, data);
	}
	spi_mspm0_finish(dev, 0U);
}

static int spi_mspm0_transceive_common(const struct device *dev, const struct spi_config *spi_cfg,
				       const struct spi_buf_set *tx_bufs,
				       const struct spi_buf_set *rx_bufs, bool asynchronous,
				       spi_callback_t cb, void *userdata)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct spi_mspm0_config *config = dev->config;
	struct spi_mspm0_data *data = dev->data;
	int ret;

	if (!tx_bufs && !rx_bufs) {
		return -EINVAL;
	}

	spi_context_lock(&data->spi_ctx, asynchronous, cb, userdata, spi_cfg);
	ret = spi_mspm0_configure(dev, spi_cfg);
	if (ret < 0) {
		goto exit;
	}

	spi_context_buffers_setup(&data->spi_ctx, tx_bufs, rx_bufs, data->bytes_per_word);
	data->words_left = MAX(spi_context_total_tx_len(&data->spi_ctx),
			       spi_context_total_rx_len(&data->spi_ctx)) / data->bytes_per_word;

	if (!data->words_left) {
		ret = 0; /* zero-length buffer handling */

		if (asynchronous) {
			spi_context_complete(&data->spi_ctx, dev, ret);
		}
		goto exit;
	}

	ret = spi_mspm0_pretransfer_clear(config->base, data);
	if (ret < 0) {
		goto exit;
	}

	if (!spi_context_is_peripheral(&data->spi_ctx)) { /* controller mode */
		spi_context_cs_control(&data->spi_ctx, true);
		if (asynchronous) {
			spi_mspm0_tx_fill(config->base, data);
			sys_write32(MSPM0_SPI_IMASK_CONTROLLER_ENABLE,
				    config->base + MSPM0_SPI_IMASK);
		} else {
			spi_mspm0_transceive_sync(dev);
		}
	} else { /* peripheral mode */
#if defined(CONFIG_SPI_PERIPHERAL)
		spi_mspm0_tx_fill(config->base, data);
		sys_write32(MSPM0_SPI_IMASK_PERIPHERAL_ENABLE, config->base + MSPM0_SPI_IMASK);
#endif
	}

	ret = spi_context_wait_for_completion(&data->spi_ctx);
exit:
	spi_context_release(&data->spi_ctx, ret);
	return ret;
}

static int spi_mspm0_transceive(const struct device *dev,
				const struct spi_config *spi_cfg,
				const struct spi_buf_set *tx_bufs,
				const struct spi_buf_set *rx_bufs)
{
	return spi_mspm0_transceive_common(dev, spi_cfg, tx_bufs, rx_bufs, false, NULL, NULL);
}

#ifdef CONFIG_SPI_ASYNC
static int spi_mspm0_transceive_async(const struct device *dev, const struct spi_config *spi_cfg,
				      const struct spi_buf_set *tx_bufs,
				      const struct spi_buf_set *rx_bufs, spi_callback_t cb,
				      void *userdata)
{
	return spi_mspm0_transceive_common(dev, spi_cfg, tx_bufs, rx_bufs, true, cb, userdata);
}
#endif /* CONFIG_SPI_ASYNC */

static int spi_mspm0_release(const struct device *dev, const struct spi_config *spi_cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct spi_mspm0_data *data = dev->data;

	if (!spi_context_configured(&data->spi_ctx, spi_cfg)) {
		return -EINVAL;
	}

	spi_context_unlock_unconditionally(&data->spi_ctx);
	return 0;
}

static DEVICE_API(spi, spi_mspm0_api) = {
	.transceive = spi_mspm0_transceive,
#ifdef CONFIG_SPI_ASYNC
	.transceive_async = spi_mspm0_transceive_async,
#endif
	.release = spi_mspm0_release,
};

static int spi_mspm0_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct spi_mspm0_config *config = dev->config;
	struct spi_mspm0_data *data = dev->data;
	int ret;

	if (!device_is_ready(config->clk_dev)) {
		LOG_ERR("Clock device not ready");
		return -ENODEV;
	}

	sys_write32(MSPM0_SPI_PWREN_KEY | MSPM0_SPI_PWREN_ENABLE_MASK,
		    config->base + MSPM0_SPI_PWREN);
	msp_delay_peripheral_startup();
	ret = pinctrl_apply_state(config->pinctrl, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	/* Select the functional clock source given by devicetree with no division */
	sys_write32(MSPM0_SPI_CLKDIV_RATIO, config->base + MSPM0_SPI_CLKDIV);
	sys_write32(MSPM0_CLOCK_PERIPH_REG_MASK(config->clock_subsys->clk),
		    config->base + MSPM0_SPI_CLKSEL);
#if defined(CONFIG_SPI_ASYNC) || defined(CONFIG_SPI_PERIPHERAL)
	config->irq_config_func(dev);
#endif
	spi_context_unlock_unconditionally(&data->spi_ctx);
	return 0;
}

#if defined(CONFIG_SPI_ASYNC) || defined(CONFIG_SPI_PERIPHERAL)
#define MSPM0_SPI_IRQ_FUNC(inst)                                                                   \
	BUILD_ASSERT(DT_INST_NODE_HAS_PROP(inst, interrupts),                                      \
		     "SPI async/peripheral mode requires interrupts in the SPI node");             \
	static void spi_mspm0_irq_config_##inst(const struct device *dev)                          \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), spi_mspm0_isr,        \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQN(inst));                                                    \
	}

#define MSPM0_SPI_IRQ_CFG(inst) .irq_config_func = spi_mspm0_irq_config_##inst,
#else
#define MSPM0_SPI_IRQ_FUNC(inst)
#define MSPM0_SPI_IRQ_CFG(inst)
#endif /* CONFIG_SPI_ASYNC || CONFIG_SPI_PERIPHERAL */

#define MSPM0_SPI_INIT(inst)									\
	PINCTRL_DT_INST_DEFINE(inst);								\
	MSPM0_SPI_IRQ_FUNC(inst)								\
												\
	static const struct mspm0_sys_clock mspm0_spi_sys_clock##inst =				\
		MSPM0_CLOCK_SUBSYS_FN(inst);							\
												\
	static const struct spi_mspm0_config spi_mspm0_config_##inst = {			\
		.base = (uint32_t)DT_INST_REG_ADDR(inst),					\
		.clock_subsys = &mspm0_spi_sys_clock##inst,					\
		.pinctrl = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),				\
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),				\
		MSPM0_SPI_IRQ_CFG(inst)								\
	};											\
												\
	static struct spi_mspm0_data spi_mspm0_data_##inst = {					\
		SPI_CONTEXT_INIT_LOCK(spi_mspm0_data_##inst, spi_ctx),				\
		SPI_CONTEXT_INIT_SYNC(spi_mspm0_data_##inst, spi_ctx),				\
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(inst), spi_ctx)			\
	};											\
												\
	DEVICE_DT_INST_DEFINE(inst, spi_mspm0_init, NULL, &spi_mspm0_data_##inst,		\
			      &spi_mspm0_config_##inst, POST_KERNEL, CONFIG_SPI_INIT_PRIORITY,	\
			      &spi_mspm0_api);

DT_INST_FOREACH_STATUS_OKAY(MSPM0_SPI_INIT)
