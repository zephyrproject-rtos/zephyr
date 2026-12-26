/*
 * Copyright (c) 2015 Intel Corporation.
 * Copyright (c) 2023 Synopsys, Inc. All rights reserved.
 * Copyright (c) 2023 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT snps_designware_spi

/* spi_dw.c - Designware SPI driver implementation */

#define LOG_LEVEL CONFIG_SPI_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(spi_dw);

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/arch/cpu.h>

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/pm/device.h>

#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_IOAPIC
#include <zephyr/drivers/interrupt_controller/ioapic.h>
#endif

#include <zephyr/drivers/spi.h>
#include "spi_rtio.h"
#include <zephyr/irq.h>

#include "spi_dw.h"
#include "spi_context.h"

#ifdef CONFIG_PINCTRL
#include <zephyr/drivers/pinctrl.h>
#endif

static inline bool spi_dw_is_peripheral(struct spi_dw_data *spi)
{
	return (IS_ENABLED(CONFIG_SPI_PERIPHERAL) &&
		spi_context_is_peripheral(&spi->ctx));
}

static void completed(const struct device *dev, int error)
{
	struct spi_dw_data *spi = dev->data;
	struct spi_context *ctx = &spi->ctx;

	if (error) {
		goto out;
	}

	if (spi_context_tx_on(&spi->ctx) ||
	    spi_context_rx_on(&spi->ctx)) {
		return;
	}

out:
	/* BUSY is still clear right after the last write, so also wait for TFE */
	while ((!spi_dw_is_peripheral(spi) && !test_bit_sr_tfe(dev)) || test_bit_sr_busy(dev)) {
	}

	/* Disabling interrupts */
	write_imr(dev, DW_SPI_IMR_MASK);
	/* Disabling the controller */
	clear_bit_ssienr(dev);

	if (!spi_dw_is_peripheral(spi)) {
		if (spi_cs_is_gpio(ctx->config)) {
			spi_context_cs_control(ctx, false);
		} else {
			write_ser(dev, 0);
		}
	}

#ifdef CONFIG_SPI_ASYNC
	/*
	 * An asynchronous transfer keeps the device busy until it completes.
	 * Clear it before spi_context_complete() releases the context lock.
	 */
	if (ctx->asynchronous) {
		pm_device_busy_clear(dev);
	}
#endif /* CONFIG_SPI_ASYNC */

	LOG_DBG("SPI transaction completed %s error",
		    error ? "with" : "without");

	spi_context_complete(&spi->ctx, dev, error);
}

static void push_data(const struct device *dev)
{
	const struct spi_dw_config *info = dev->config;
	struct spi_dw_data *spi = dev->data;
	uint32_t data = 0U;
	uint32_t f_tx;

	if (spi_context_rx_on(&spi->ctx)) {
		f_tx = info->fifo_depth - read_txflr(dev) -
			read_rxflr(dev);
		if ((int)f_tx < 0) {
			f_tx = 0U; /* if rx-fifo is full, hold off tx */
		}
	} else {
		f_tx = info->fifo_depth - read_txflr(dev);
	}

	while (f_tx) {
		if (spi_context_tx_buf_on(&spi->ctx)) {
			switch (spi->dfs) {
			case 1:
				data = UNALIGNED_GET((uint8_t *)
						     (spi->ctx.tx_buf));
				break;
			case 2:
				data = UNALIGNED_GET((uint16_t *)
						     (spi->ctx.tx_buf));
				break;
			case 4:
				data = UNALIGNED_GET((uint32_t *)
						     (spi->ctx.tx_buf));
				break;
			}
		} else if (spi_context_rx_on(&spi->ctx)) {
			/* No need to push more than necessary */
			if ((int)(spi->ctx.rx_len - spi->fifo_diff) <= 0) {
				break;
			}

			data = 0U;
		} else if (spi_context_tx_on(&spi->ctx)) {
			data = 0U;
		} else {
			/* Nothing to push anymore */
			break;
		}

		write_dr(dev, data);

		spi_context_update_tx(&spi->ctx, spi->dfs, 1);
		spi->fifo_diff++;

		f_tx--;
	}

	if (!spi_context_tx_on(&spi->ctx)) {
		/* prevents any further interrupts demanding TX fifo fill */
		write_txftlr(dev, 0);
	}
}

static void pull_data(const struct device *dev)
{
	const struct spi_dw_config *info = dev->config;
	struct spi_dw_data *spi = dev->data;

	/*
	 * Use SR.RFNE instead of RXFLR.  RXFLR is a CDC-crossed counter
	 * that may read stale zero after RXFIS; RFNE is a single-bit
	 * status flag that settles faster on any bus interface.
	 */
	while (test_bit_sr_rfne(dev) != 0) {
		uint32_t data = read_dr(dev);

		if (spi_context_rx_buf_on(&spi->ctx)) {
			switch (spi->dfs) {
			case 1:
				UNALIGNED_PUT(data, (uint8_t *)spi->ctx.rx_buf);
				break;
			case 2:
				UNALIGNED_PUT(data, (uint16_t *)spi->ctx.rx_buf);
				break;
			case 4:
				UNALIGNED_PUT(data, (uint32_t *)spi->ctx.rx_buf);
				break;
			}
		}

		spi_context_update_rx(&spi->ctx, spi->dfs, 1);
		spi->fifo_diff--;
	}

	if (!spi->ctx.rx_len && spi->ctx.tx_len < info->fifo_depth) {
		write_rxftlr(dev, spi->ctx.tx_len - 1);
	} else {
		if (spi->ctx.rx_len > 0 &&
			read_rxftlr(dev) >= spi->ctx.rx_len) {
			write_rxftlr(dev, spi->ctx.rx_len - 1);
		}
	}
}

/*
 * Return the current rate of the SSI input clock. Prefer the clock
 * controller, which reports the live rate when the source clock is changed
 * at runtime, and fall back to the static devicetree clock-frequency when
 * there is no clock controller or it cannot report the rate.
 */
static uint32_t spi_dw_get_clock_rate(const struct device *dev)
{
	const struct spi_dw_config *info = dev->config;

#if defined(CONFIG_CLOCK_CONTROL)
	if (info->clk_dev != NULL) {
		uint32_t rate = 0U;
		int err = clock_control_get_rate(info->clk_dev, info->clk_id, &rate);

		if ((err == 0) && (rate != 0U)) {
			return rate;
		}

		LOG_DBG("(%s): Using clock-frequency, get_rate returned %d", dev->name, err);
	}
#endif

	return info->clock_frequency;
}

/*
 * Compute the BAUDR clock divider for the requested bus frequency. Round the
 * divider up so the bus never runs faster than requested, and round it up to
 * an even value since the hardware ignores bit 0 of SCKDV. Use 64-bit math
 * so the rounding cannot overflow.
 */
static int spi_dw_compute_baudr(uint32_t clock_hz, uint32_t frequency, uint32_t *baudr)
{
	uint64_t sckdv;

	if ((frequency == 0U) || (frequency > (clock_hz / DW_SPI_MIN_SCKDIV))) {
		return -EINVAL;
	}

	sckdv = DIV_ROUND_UP((uint64_t)clock_hz, (uint64_t)frequency);
	if (sckdv > DW_SPI_MAX_SCKDIV) {
		return -EINVAL;
	}

	*baudr = ROUND_UP((uint32_t)sckdv, 2U);

	return 0;
}

static int spi_dw_validate_config(const struct device *dev, const struct spi_config *config,
				  uint32_t clock_hz)
{
	const struct spi_dw_config *info = dev->config;
	uint32_t word_size = SPI_WORD_SIZE_GET(config->operation);

	if (config->operation & SPI_HALF_DUPLEX) {
		LOG_ERR("Half-duplex not supported");
		return -ENOTSUP;
	}

#if !IS_ENABLED(CONFIG_SPI_DW_HSSI)
	/* APB SSI: SSI_IS_MASTER is fixed in the netlist. */
	if (config->operation & SPI_OP_MODE_PERIPHERAL) {
		if (!(info->serial_target)) {
			LOG_ERR("Peripheral mode not supported");
			return -ENOTSUP;
		}
	} else {
		if (info->serial_target) {
			LOG_ERR("Controller mode not supported");
			return -ENOTSUP;
		}
	}
#else
	/* DWC SSI: CTRLR0[31] MST is the role. 1 = controller, 0 = peripheral. */
	if (((config->operation & SPI_OP_MODE_PERIPHERAL) != 0U) &&
	    !IS_ENABLED(CONFIG_SPI_PERIPHERAL)) {
		LOG_ERR("Peripheral mode not supported");
		return -ENOTSUP;
	}
#endif

	if ((config->operation & SPI_TRANSFER_LSB) ||
	    (IS_ENABLED(CONFIG_SPI_EXTENDED_MODES) &&
	     (config->operation & (SPI_LINES_DUAL |
				   SPI_LINES_QUAD | SPI_LINES_OCTAL)))) {
		LOG_ERR("Unsupported configuration");
		return -EINVAL;
	}

	if ((word_size < DW_SPI_MIN_DFS) || (word_size > info->max_xfer_size)) {
		LOG_ERR("Word size %u out of supported range [%u, %u]", word_size, DW_SPI_MIN_DFS,
			info->max_xfer_size);
		return -ENOTSUP;
	}

	/* zero frequency would cause DIV/0 in clk divider calc */
	if (!config->frequency) {
		LOG_ERR("(%s): Frequency must not be zero", dev->name);
		return -EINVAL;
	}

	/* return error if the expected bus frequency is
	 * greater than half of the input core clock frequency
	 */
	if (config->frequency > (clock_hz / DW_SPI_MIN_SCKDIV)) {
		LOG_ERR("(%s): Invalid bus frequency %u Hz for clock %u Hz", dev->name,
			config->frequency, clock_hz);
		return -EINVAL;
	}

	return 0;
}

static int spi_dw_configure(const struct device *dev,
			    struct spi_dw_data *spi,
			    const struct spi_config *config)
{
	const struct spi_dw_config *info = dev->config;
	bool peripheral = IS_ENABLED(CONFIG_SPI_PERIPHERAL) &&
			  ((config->operation & SPI_OP_MODE_PERIPHERAL) != 0U);
	uint32_t clock_hz;
	uint32_t baudr = 0U;
	uint32_t ctrlr0 = 0U;
	int ret;

	LOG_DBG("%p (prev %p)", config, spi->ctx.config);

	if (spi_context_configured(&spi->ctx, config)) {
		if (peripheral) {
			/* Nothing to do */
			return 0;
		}

		clock_hz = spi_dw_get_clock_rate(dev);
		if (clock_hz == spi->clock_frequency) {
			/* Nothing to do */
			return 0;
		}

		/*
		 * The input clock rate changed since the last configuration,
		 * so only the clock divider needs to be updated. The SSI is
		 * already disabled by the caller.
		 */
		ret = spi_dw_compute_baudr(clock_hz, config->frequency, &baudr);
		if (ret != 0) {
			LOG_ERR("(%s): Invalid bus frequency %u Hz for clock %u Hz", dev->name,
				config->frequency, clock_hz);
			return ret;
		}

		write_baudr(dev, baudr);
		spi->clock_frequency = clock_hz;

		LOG_DBG("Input clock changed to %uHz: freq %uHz (div = %u)", clock_hz,
			config->frequency, baudr);

		return 0;
	}

	clock_hz = spi_dw_get_clock_rate(dev);

	ret = spi_dw_validate_config(dev, config, clock_hz);
	if (ret != 0) {
		return ret;
	}

	if (!peripheral) {
		ret = spi_dw_compute_baudr(clock_hz, config->frequency, &baudr);
		if (ret != 0) {
			LOG_ERR("(%s): Invalid bus frequency %u Hz for clock %u Hz", dev->name,
				config->frequency, clock_hz);
			return ret;
		}
	}

	/* Word size */
	if (!IS_ENABLED(CONFIG_SPI_DW_HSSI) && (info->max_xfer_size == 32)) {
		ctrlr0 |= DW_SPI_CTRLR0_DFS_32(SPI_WORD_SIZE_GET(config->operation));
	} else {
		ctrlr0 |= DW_SPI_CTRLR0_DFS_16(SPI_WORD_SIZE_GET(config->operation));
	}

	/* Determine how many bytes are required per-frame */
	spi->dfs = SPI_WS_TO_DFS(SPI_WORD_SIZE_GET(config->operation));

	/* As there is no 24-bit type, it's assumed uint32_t to be used as the buffer base type. */
	if (spi->dfs == 3) {
		spi->dfs = 4;
	}

	/* Frame format: Motorola (default) or TI SSP */
	if (config->operation & SPI_FRAME_FORMAT_TI) {
		ctrlr0 |= DW_SPI_CTRLR0_FRF_TI_SSP;
		/*
		 * TI SSP uses frame-sync pulses; SCPH/SCPOL have no
		 * effect and per the DW SSI databook must be 0. If the
		 * caller set CPOL/CPHA alongside TI we ignore them
		 * silently (they're meaningless) rather than erroring,
		 * matching behavior.
		 */
	} else {
		/* SPI mode (only meaningful for Motorola frame format) */
		if (SPI_MODE_GET(config->operation) & SPI_MODE_CPOL) {
			ctrlr0 |= DW_SPI_CTRLR0_SCPOL;
		}
		if (SPI_MODE_GET(config->operation) & SPI_MODE_CPHA) {
			ctrlr0 |= DW_SPI_CTRLR0_SCPH;
		}
	}

	/* Loopback mode - only valid for Motorola frame format */
	if (SPI_MODE_GET(config->operation) & SPI_MODE_LOOP) {
		ctrlr0 |= DW_SPI_CTRLR0_SRL;
	}

#if IS_ENABLED(CONFIG_SPI_DW_HSSI)
	/* DWC_ssi stays a peripheral until this bit is set, so SCPOL never
	 * reaches SCLK.
	 */
	if (config->operation & SPI_OP_MODE_PERIPHERAL) {
		ctrlr0 &= ~(DW_SPI_CTRLR0_SSI_IS_MST);
	} else {
		ctrlr0 |= (DW_SPI_CTRLR0_SSI_IS_MST);
	}
#endif

	/* Installing the configuration */
	write_ctrlr0(dev, ctrlr0);

	/* At this point, it's mandatory to set this on the context! */
	spi->ctx.config = config;

	if (!spi_dw_is_peripheral(spi)) {
		/* Baud rate and peripheral select, for controller only */
		write_baudr(dev, baudr);
		spi->clock_frequency = clock_hz;
	}

	if (spi_dw_is_peripheral(spi)) {
		LOG_DBG("Installed peripheral config %p:"
				" ws/dfs %u/%u, mode %u/%u/%u, frf %s",
				config,
				SPI_WORD_SIZE_GET(config->operation), spi->dfs,
				(SPI_MODE_GET(config->operation) &
				SPI_MODE_CPOL) ? 1 : 0,
				(SPI_MODE_GET(config->operation) &
				SPI_MODE_CPHA) ? 1 : 0,
				(SPI_MODE_GET(config->operation) &
				SPI_MODE_LOOP) ? 1 : 0,
				(config->operation &
				SPI_FRAME_FORMAT_TI) ? "TI" : "Motorola");
	} else {
		LOG_DBG("Installed controller config %p: freq %uHz (div = %u),"
			" ws/dfs %u/%u, mode %u/%u/%u, frf %s, peripheral %u",
			config, config->frequency, baudr, SPI_WORD_SIZE_GET(config->operation),
			spi->dfs, (SPI_MODE_GET(config->operation) & SPI_MODE_CPOL) ? 1 : 0,
			(SPI_MODE_GET(config->operation) & SPI_MODE_CPHA) ? 1 : 0,
			(SPI_MODE_GET(config->operation) & SPI_MODE_LOOP) ? 1 : 0,
			(config->operation & SPI_FRAME_FORMAT_TI) ? "TI" : "Motorola",
			config->peripheral);
	}

	return 0;
}

static uint32_t spi_dw_compute_ndf(const struct spi_buf *rx_bufs,
				   size_t rx_count, uint8_t dfs)
{
	uint32_t len = 0U;

	for (; rx_count; rx_bufs++, rx_count--) {
		if (len > (UINT16_MAX - rx_bufs->len)) {
			goto error;
		}

		len += rx_bufs->len;
	}

	if (len) {
		return (len / dfs) - 1;
	}
error:
	return UINT32_MAX;
}

static void spi_dw_update_txftlr(const struct device *dev,
				 struct spi_dw_data *spi)
{
	const struct spi_dw_config *info = dev->config;
	uint32_t dw_spi_txftlr_dflt = (info->fifo_depth * 1) / 2;
	uint32_t reg_data = dw_spi_txftlr_dflt;

	if (spi_dw_is_peripheral(spi)) {
		if (!spi->ctx.tx_len) {
			reg_data = 0U;
		} else if (spi->ctx.tx_len < dw_spi_txftlr_dflt) {
			reg_data = spi->ctx.tx_len - 1;
		}
	} else {
#if defined(CONFIG_SPI_DW_HSSI) && defined(CONFIG_SPI_EXTENDED_MODES)
		/*
		 * TXFTLR field in the TXFTLR register is valid only for
		 * Controller mode operation
		 */
		if (!spi->ctx.tx_len) {
			reg_data = 0U;
		} else if (spi->ctx.tx_len < dw_spi_txftlr_dflt) {
			reg_data = (spi->ctx.tx_len - 1) << DW_SPI_TXFTLR_TXFTLR_SHIFT;
		}
#endif
	}

	LOG_DBG("TxFTLR: %u", reg_data);

	write_txftlr(dev, reg_data);
}

static int transceive(const struct device *dev,
		      const struct spi_config *config,
		      const struct spi_buf_set *tx_bufs,
		      const struct spi_buf_set *rx_bufs,
		      bool asynchronous,
		      spi_callback_t cb,
		      void *userdata)
{
	const struct spi_dw_config *info = dev->config;
	struct spi_dw_data *spi = dev->data;
	uint32_t tmod = DW_SPI_CTRLR0_TMOD_TX_RX;
	uint32_t dw_spi_rxftlr_dflt = (info->fifo_depth * 5) / 8;
	uint32_t reg_data;
	int ret;

	spi_context_lock(&spi->ctx, asynchronous, cb, userdata, config);

	pm_device_busy_set(dev);

	clear_bit_ssienr(dev);

	/* Configure */
	ret = spi_dw_configure(dev, spi, config);
	if (ret) {
		goto out;
	}

	if (!rx_bufs || !rx_bufs->buffers) {
		tmod = DW_SPI_CTRLR0_TMOD_TX;
	} else if (!tx_bufs || !tx_bufs->buffers) {
		tmod = DW_SPI_CTRLR0_TMOD_RX;
	}

	/* ToDo: add a way to determine EEPROM mode */

	if (tmod >= DW_SPI_CTRLR0_TMOD_RX &&
	    !spi_dw_is_peripheral(spi)) {
		reg_data = spi_dw_compute_ndf(rx_bufs->buffers,
					      rx_bufs->count,
					      spi->dfs);
		if (reg_data == UINT32_MAX) {
			ret = -EINVAL;
			goto out;
		}

		write_ctrlr1(dev, reg_data);
	} else {
		write_ctrlr1(dev, 0);
	}

	if (spi_dw_is_peripheral(spi)) {
		/* Enabling SDO line relevantly */
		if (tmod == DW_SPI_CTRLR0_TMOD_RX) {
			tmod |= DW_SPI_CTRLR0_SLV_OE;
		} else {
			tmod &= ~DW_SPI_CTRLR0_SLV_OE;
		}
	}

	/* Updating TMOD in CTRLR0 register */
	reg_data = read_ctrlr0(dev);
	reg_data &= ~DW_SPI_CTRLR0_TMOD_RESET;
	reg_data |= tmod;

	write_ctrlr0(dev, reg_data);

	/* Set buffers info */
	spi_context_buffers_setup(&spi->ctx, tx_bufs, rx_bufs, spi->dfs);

	spi->fifo_diff = 0U;

	/* Tx Threshold */
	spi_dw_update_txftlr(dev, spi);

	/* Does Rx thresholds needs to be lower? */
	reg_data = dw_spi_rxftlr_dflt;

	if (spi_dw_is_peripheral(spi)) {
		if (spi->ctx.rx_len &&
		    spi->ctx.rx_len < dw_spi_rxftlr_dflt) {
			reg_data = spi->ctx.rx_len - 1;
		}
	} else {
		if (spi->ctx.rx_len && spi->ctx.rx_len < info->fifo_depth) {
			reg_data = spi->ctx.rx_len - 1;
		}
	}

	/* Rx Threshold */
	write_rxftlr(dev, reg_data);

	/* Enable interrupts */
	reg_data = !rx_bufs ?
		DW_SPI_IMR_UNMASK & DW_SPI_IMR_MASK_RX :
		DW_SPI_IMR_UNMASK;

	if (!spi_dw_is_peripheral(spi)) {
		bool rx_only = (tmod == DW_SPI_CTRLR0_TMOD_RX);

		/* One dummy word starts the receive, each extra one restarts it */
		if (rx_only) {
			reg_data &= ~DW_SPI_IMR_TXEIM;
		}

		/*Controller enable the interrupt */
		write_imr(dev, reg_data);

		/* if cs is not defined as gpio, use hw cs */
		if (spi_cs_is_gpio(config)) {
			spi_context_cs_control(&spi->ctx, true);
		} else {
			write_ser(dev, BIT(config->peripheral));
		}

		LOG_DBG("Enabling controller");
		set_bit_ssienr(dev);

		if (rx_only) {
			write_dr(dev, 0U);
		}
	} else {
		/* Enable the peripheral , prefill the TX FIFO , and unmask
		 * the interrupts under irq_lock() some IPs gate DR until then.
		 */
		unsigned int key = irq_lock();

		LOG_DBG("Enabling peripheral");
		set_bit_ssienr(dev);

		if (tx_bufs != NULL && tx_bufs->buffers != NULL) {
			push_data(dev);
		}

		write_imr(dev, reg_data);

		irq_unlock(key);
	}

	ret = spi_context_wait_for_completion(&spi->ctx);

#ifdef CONFIG_SPI_PERIPHERAL
	if (spi_context_is_peripheral(&spi->ctx) && !ret) {
		ret = spi->ctx.recv_frames;
	}
#endif /* CONFIG_SPI_PERIPHERAL */

out:
	/*
	 * Clear the busy flag while still holding the context lock, so it
	 * cannot clear the flag set by the next owner. A started asynchronous
	 * transfer stays busy until completed().
	 */
	if (!asynchronous || (ret < 0)) {
		pm_device_busy_clear(dev);
	}

	spi_context_release(&spi->ctx, ret);

	return ret;
}

static int spi_dw_transceive(const struct device *dev,
			     const struct spi_config *config,
			     const struct spi_buf_set *tx_bufs,
			     const struct spi_buf_set *rx_bufs)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	LOG_DBG("%p, %p, %p", dev, tx_bufs, rx_bufs);

	return transceive(dev, config, tx_bufs, rx_bufs, false, NULL, NULL);
}

#ifdef CONFIG_SPI_ASYNC
static int spi_dw_transceive_async(const struct device *dev,
				   const struct spi_config *config,
				   const struct spi_buf_set *tx_bufs,
				   const struct spi_buf_set *rx_bufs,
				   spi_callback_t cb,
				   void *userdata)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	LOG_DBG("%p, %p, %p, %p, %p", dev, tx_bufs, rx_bufs, cb, userdata);

	return transceive(dev, config, tx_bufs, rx_bufs, true, cb, userdata);
}
#endif /* CONFIG_SPI_ASYNC */

static int spi_dw_release(const struct device *dev,
			  const struct spi_config *config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct spi_dw_data *spi = dev->data;

	if (!spi_context_configured(&spi->ctx, config)) {
		return -EINVAL;
	}

	spi_context_unlock_unconditionally(&spi->ctx);

	return 0;
}

void spi_dw_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	uint32_t int_status;
	int error;

	int_status = read_isr(dev);

	LOG_DBG("SPI %p int_status 0x%x - (tx: %d, rx: %d)", dev, int_status,
		read_txflr(dev), read_rxflr(dev));

	if (int_status == 0) {
		return;
	}

	if (int_status & DW_SPI_ISR_ERRORS_MASK) {
		error = -EIO;
		goto out;
	}

	error = 0;

	if (int_status & DW_SPI_ISR_RXFIS) {
		pull_data(dev);
	}

	if (int_status & DW_SPI_ISR_TXEIS) {
		push_data(dev);
	}

out:
	clear_interrupts(dev);
	completed(dev, error);
}

static DEVICE_API(spi, dw_spi_api) = {
	.transceive = spi_dw_transceive,
#ifdef CONFIG_SPI_ASYNC
	.transceive_async = spi_dw_transceive_async,
#endif /* CONFIG_SPI_ASYNC */
#ifdef CONFIG_SPI_RTIO
	.iodev_submit = spi_rtio_iodev_default_submit,
#endif
	.release = spi_dw_release,
};

static int spi_dw_turn_on(const struct device *dev)
{
	const struct spi_dw_config *info = dev->config;
	struct spi_dw_data *spi = dev->data;
	int err;

	ARG_UNUSED(info);
	ARG_UNUSED(spi);
	ARG_UNUSED(err);

#ifdef CONFIG_PINCTRL
	err = pinctrl_apply_state(info->pcfg, PINCTRL_STATE_DEFAULT);
	if ((err < 0) && (err != -ENOENT)) {
		LOG_ERR("Failed to apply the default pin state (%d)", err);
		return err;
	}
#endif

#if defined(CONFIG_CLOCK_CONTROL)
	if (info->clk_dev != NULL) {
		err = clock_control_on(info->clk_dev, info->clk_id);
		if ((err < 0) && (err != -EALREADY) && (err != -ENOSYS) && (err != -ENOTSUP)) {
			LOG_ERR("Failed to enable the clock (%d)", err);
			return err;
		}
	}
#endif

	/* Masking interrupt and making sure controller is disabled */
	write_imr(dev, DW_SPI_IMR_MASK);
	clear_bit_ssienr(dev);

#if !DT_ANY_INST_PROP_STATUS_OKAY(aux_reg)
	/* SSI component version */
	spi->version = read_ssi_comp_version(dev);
	LOG_DBG("Version: %c.%c%c%c", (spi->version >> 24) & 0xff,
		(spi->version >> 16) & 0xff, (spi->version >> 8) & 0xff,
		spi->version & 0xff);
#endif

	return 0;
}

static int spi_dw_turn_off(const struct device *dev)
{
	const struct spi_dw_config *info = dev->config;
	struct spi_dw_data *spi = dev->data;
	int err;

	ARG_UNUSED(info);
	ARG_UNUSED(err);

	/* The registers are lost, so the next transfer must reconfigure */
	spi->ctx.config = NULL;

#if defined(CONFIG_CLOCK_CONTROL)
	if (info->clk_dev != NULL) {
		err = clock_control_off(info->clk_dev, info->clk_id);
		if ((err < 0) && (err != -EALREADY) && (err != -ENOSYS) && (err != -ENOTSUP)) {
			LOG_ERR("Failed to disable the clock (%d)", err);
			return err;
		}
	}
#endif

#ifdef CONFIG_PINCTRL
	err = pinctrl_apply_state(info->pcfg, PINCTRL_STATE_SLEEP);
	if ((err < 0) && (err != -ENOENT)) {
		LOG_ERR("Failed to apply the sleep pin state (%d)", err);
		return err;
	}
#endif

	return 0;
}

static int spi_dw_pm_action(const struct device *dev, enum pm_device_action action)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
	case PM_DEVICE_ACTION_RESUME:
		return 0;
	case PM_DEVICE_ACTION_TURN_ON:
		return spi_dw_turn_on(dev);
	case PM_DEVICE_ACTION_TURN_OFF:
		return spi_dw_turn_off(dev);
	default:
		return -ENOTSUP;
	}
}

int spi_dw_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	int err;
	const struct spi_dw_config *info = dev->config;
	struct spi_dw_data *spi = dev->data;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	err = spi_context_cs_configure_all(&spi->ctx);
	if (err < 0) {
		return err;
	}

	spi_context_unlock_unconditionally(&spi->ctx);

	/* Bring up the hardware, which also masks its interrupts */
	err = pm_device_driver_init(dev, spi_dw_pm_action);
	if (err < 0) {
		return err;
	}

	/* Connect and enable the interrupts once they are masked */
	info->config_func();

	LOG_DBG("Designware SPI driver initialized on device: %p", dev);

	return 0;
}

#define SPI_CFG_IRQS_SINGLE_ERR_LINE(inst)					\
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, rx_avail, irq),		\
			    DT_INST_IRQ_BY_NAME(inst, rx_avail, priority),	\
			    spi_dw_isr, DEVICE_DT_INST_GET(inst),		\
			    0);							\
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, tx_req, irq),		\
			    DT_INST_IRQ_BY_NAME(inst, tx_req, priority),	\
			    spi_dw_isr, DEVICE_DT_INST_GET(inst),		\
			    0);							\
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, err_int, irq),		\
			    DT_INST_IRQ_BY_NAME(inst, err_int, priority),	\
			    spi_dw_isr, DEVICE_DT_INST_GET(inst),		\
			    0);							\
		irq_enable(DT_INST_IRQ_BY_NAME(inst, rx_avail, irq));		\
		irq_enable(DT_INST_IRQ_BY_NAME(inst, tx_req, irq));		\
		irq_enable(DT_INST_IRQ_BY_NAME(inst, err_int, irq));

#define SPI_CFG_IRQS_MULTIPLE_ERR_LINES(inst)					\
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, rx_avail, irq),		\
			    DT_INST_IRQ_BY_NAME(inst, rx_avail, priority),	\
			    spi_dw_isr, DEVICE_DT_INST_GET(inst),		\
			    0);							\
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, tx_req, irq),		\
			    DT_INST_IRQ_BY_NAME(inst, tx_req, priority),	\
			    spi_dw_isr, DEVICE_DT_INST_GET(inst),		\
			    0);							\
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, txo_err, irq),		\
			    DT_INST_IRQ_BY_NAME(inst, txo_err, priority),	\
			    spi_dw_isr, DEVICE_DT_INST_GET(inst),		\
			    0);							\
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, rxo_err, irq),		\
			    DT_INST_IRQ_BY_NAME(inst, rxo_err, priority),	\
			    spi_dw_isr, DEVICE_DT_INST_GET(inst),		\
			    0);							\
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, rxu_err, irq),		\
			    DT_INST_IRQ_BY_NAME(inst, rxu_err, priority),	\
			    spi_dw_isr, DEVICE_DT_INST_GET(inst),		\
			    0);							\
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, mst_err, irq),		\
			    DT_INST_IRQ_BY_NAME(inst, mst_err, priority),	\
			    spi_dw_isr, DEVICE_DT_INST_GET(inst),		\
			    0);							\
		irq_enable(DT_INST_IRQ_BY_NAME(inst, rx_avail, irq));		\
		irq_enable(DT_INST_IRQ_BY_NAME(inst, tx_req, irq));		\
		irq_enable(DT_INST_IRQ_BY_NAME(inst, txo_err, irq));		\
		irq_enable(DT_INST_IRQ_BY_NAME(inst, rxo_err, irq));		\
		irq_enable(DT_INST_IRQ_BY_NAME(inst, rxu_err, irq));		\
		irq_enable(DT_INST_IRQ_BY_NAME(inst, mst_err, irq));

#define SPI_DW_IRQ_HANDLER(inst)                                   \
void spi_dw_irq_config_##inst(void)                                \
{                                                                  \
COND_CODE_1(IS_EQ(DT_NUM_IRQS(DT_DRV_INST(inst)), 1),              \
	(IRQ_CONNECT(DT_INST_IRQN(inst),                           \
		DT_INST_IRQ(inst, priority),                       \
		spi_dw_isr, DEVICE_DT_INST_GET(inst),              \
		0);                                                \
	irq_enable(DT_INST_IRQN(inst));),                          \
	(COND_CODE_1(IS_EQ(DT_NUM_IRQS(DT_DRV_INST(inst)), 3),     \
		(SPI_CFG_IRQS_SINGLE_ERR_LINE(inst)),		   \
		(SPI_CFG_IRQS_MULTIPLE_ERR_LINES(inst)))))	   \
}

#if defined(CONFIG_CLOCK_CONTROL)
#define CLOCK_DW_CONFIG(n)                                                             \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, clocks),                                   \
		   (.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                  \
		    .clk_id = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, clkid),))
#else
#define CLOCK_DW_CONFIG(n)
#endif

#define SPI_DW_INIT(inst)                                                                   \
	IF_ENABLED(CONFIG_PINCTRL, (PINCTRL_DT_INST_DEFINE(inst);))                         \
	SPI_DW_IRQ_HANDLER(inst);                                                           \
	static struct spi_dw_data spi_dw_data_##inst = {                                    \
		SPI_CONTEXT_INIT_LOCK(spi_dw_data_##inst, ctx),                             \
		SPI_CONTEXT_INIT_SYNC(spi_dw_data_##inst, ctx),                             \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(inst), ctx)                     \
	};                                                                                  \
	static const struct spi_dw_config spi_dw_config_##inst = {                          \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(inst)),                                    \
		.clock_frequency = COND_CODE_1(                                             \
			DT_NODE_HAS_PROP(DT_INST_PHANDLE(inst, clocks), clock_frequency),   \
			(DT_INST_PROP_BY_PHANDLE(inst, clocks, clock_frequency)),           \
			(DT_INST_PROP(inst, clock_frequency))),                             \
		.config_func = spi_dw_irq_config_##inst,                                    \
		.serial_target = DT_INST_PROP(inst, serial_target),                         \
		.fifo_depth = DT_INST_PROP(inst, fifo_depth),                               \
		.max_xfer_size = DT_INST_PROP(inst, max_xfer_size),                         \
		IF_ENABLED(CONFIG_PINCTRL, (.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),)) \
		COND_CODE_1(DT_INST_PROP(inst, aux_reg),                                    \
			(.read_func = aux_reg_read,                                         \
			.write_func = aux_reg_write,                                        \
			.set_bit_func = aux_reg_set_bit,                                    \
			.clear_bit_func = aux_reg_clear_bit,                                \
			.test_bit_func = aux_reg_test_bit,),                                \
			(.read_func = reg_read,                                             \
			.write_func = reg_write,                                            \
			.set_bit_func = reg_set_bit,                                        \
			.clear_bit_func = reg_clear_bit,                                    \
			.test_bit_func = reg_test_bit,))                                    \
		CLOCK_DW_CONFIG(inst)                                                      \
	};                                                                                  \
	PM_DEVICE_DT_INST_DEFINE(inst, spi_dw_pm_action);                                   \
	SPI_DEVICE_DT_INST_DEFINE(inst,                                                     \
		spi_dw_init,                                                                \
		PM_DEVICE_DT_INST_GET(inst),                                                \
		&spi_dw_data_##inst,                                                        \
		&spi_dw_config_##inst,                                                      \
		POST_KERNEL,                                                                \
		CONFIG_SPI_INIT_PRIORITY,                                                   \
		&dw_spi_api);

DT_INST_FOREACH_STATUS_OKAY(SPI_DW_INIT)
