/*
 * Copyright (c) 2024 Daikin Comfort Technologies North America, Inc.
 * Copyright (c) 2025 Silicon Laboratories Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT silabs_eusart_spi

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/spi.h>
#include "spi_rtio.h"
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/clock_control_silabs.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/dma/dma_silabs_ldma.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/policy.h>
#include <zephyr/pm/device_runtime.h>

#include <sl_hal_eusart.h>

LOG_MODULE_REGISTER(spi_silabs_eusart, CONFIG_SPI_LOG_LEVEL);

/* Required by spi_context.h */
#include "spi_context.h"

#if defined(CONFIG_SPI_ASYNC) && !defined(CONFIG_SPI_SILABS_EUSART_DMA)
#warning "Silabs eusart SPI driver ASYNC without DMA is not supported"
#endif

#define SPI_WORD_SIZE           8
/* Datasheet: SCLK high/low time of 50 ns limits frequency to 10 MHz in peripheral mode */
#define SPI_PERIPHERAL_MAX_FREQ MHZ(10U)
#ifdef CONFIG_SPI_SILABS_EUSART_DMA
#define SPI_DMA_MAX_DESCRIPTOR_TRANSFER_SIZE (0x800U)

struct dma_channel {
	const struct device *dma_dev;
	uint8_t dma_slot;
	int chan_nb;
	struct dma_block_config dma_descriptors[CONFIG_SPI_SILABS_EUSART_DMA_MAX_BLOCKS];
};
#endif

struct spi_silabs_eusart_data {
	struct spi_context ctx;
#ifdef CONFIG_SPI_SILABS_EUSART_DMA
	struct dma_channel dma_chan_rx;
	struct dma_channel dma_chan_tx;
#endif
};

struct spi_silabs_eusart_config {
	EUSART_TypeDef *base;
	const struct device *clock_dev;
	const struct silabs_clock_control_cmu_config clock_cfg;
	uint32_t clock_frequency;
	const struct pinctrl_dev_config *pcfg;
	uint8_t sdo_overrun;
};

#ifdef CONFIG_SPI_SILABS_EUSART_DMA
static volatile uint8_t empty_buffer;
#endif

static bool spi_silabs_eusart_is_dma_enabled_instance(const struct device *dev)
{
#ifdef CONFIG_SPI_SILABS_EUSART_DMA
	struct spi_silabs_eusart_data *data = dev->data;

	__ASSERT_NO_MSG(!!data->dma_chan_tx.dma_dev == !!data->dma_chan_rx.dma_dev);

	return data->dma_chan_rx.dma_dev != NULL;
#else
	return false;
#endif
}

static int spi_silabs_eusart_calculate_clock_div(uint32_t ref_frequency, uint32_t spi_frequency,
						 uint32_t *div_output)
{
	/* Round the divider up so the requested frequency is never exceeded */
	uint32_t divider = DIV_ROUND_UP(ref_frequency, spi_frequency) - 1U;

	if (divider > FIELD_GET(_EUSART_CFG2_SDIV_MASK, _EUSART_CFG2_SDIV_MASK)) {
		LOG_ERR("SPI frequency too low");
		return -EINVAL;
	}

	*div_output = divider;

	return 0;
}

static int spi_silabs_eusart_setup(const struct device *dev, const struct spi_config *config)
{
	sl_hal_eusart_spi_advanced_init_t adv_init = SL_HAL_EUSART_SPI_ADVANCED_INIT_DEFAULT;
	sl_hal_eusart_spi_init_t init = SL_HAL_EUSART_SPI_MASTER_INIT_DEFAULT_HF;
	const struct spi_silabs_eusart_config *eusart_cfg = dev->config;
	struct spi_silabs_eusart_data *data = dev->data;
	bool peripheral = (config->operation & SPI_OP_MODE_PERIPHERAL) != 0U;
	uint32_t spi_frequency, ref_frequency;
	int err;

	if (config->operation & SPI_HALF_DUPLEX) {
		LOG_ERR("Half-duplex not supported");
		return -ENOTSUP;
	}

	if (SPI_WORD_SIZE_GET(config->operation) != SPI_WORD_SIZE) {
		LOG_ERR("Word size must be %d", SPI_WORD_SIZE);
		return -ENOTSUP;
	}

	if (IS_ENABLED(CONFIG_SPI_EXTENDED_MODES) &&
	    (config->operation & SPI_LINES_MASK) != SPI_LINES_SINGLE) {
		LOG_ERR("Only supports single mode");
		return -ENOTSUP;
	}

	if (peripheral) {
		if (!IS_ENABLED(CONFIG_SPI_PERIPHERAL)) {
			LOG_ERR("Peripheral mode requires CONFIG_SPI_PERIPHERAL");
			return -ENOTSUP;
		}

		if (!spi_silabs_eusart_is_dma_enabled_instance(dev)) {
			LOG_ERR("Peripheral mode requires DMA");
			return -ENOTSUP;
		}

		if (spi_cs_is_gpio(config)) {
			LOG_ERR("Peripheral mode requires CS through pinctrl");
			return -ENOTSUP;
		}

		if (config->frequency > SPI_PERIPHERAL_MAX_FREQ) {
			LOG_ERR("Peripheral mode supports up to %u Hz", SPI_PERIPHERAL_MAX_FREQ);
			return -EINVAL;
		}

		init.master = false;
	} else {
		err = clock_control_get_rate(eusart_cfg->clock_dev,
					     (clock_control_subsys_t)&eusart_cfg->clock_cfg,
					     &ref_frequency);
		if (err != 0) {
			return err;
		}
		/* Max supported SPI frequency is half the source clock */
		spi_frequency = ref_frequency / 2;

		/* Set frequency to the minimum of what the device supports, what the
		 * user has configured the controller to, and the max frequency for the
		 * transaction.
		 */
		if (eusart_cfg->clock_frequency > spi_frequency) {
			LOG_ERR("SPI clock-frequency too high");
			return -EINVAL;
		}
		spi_frequency = MIN(eusart_cfg->clock_frequency, spi_frequency);
		if (config->frequency != 0U) {
			spi_frequency = MIN(config->frequency, spi_frequency);
		}

		err = spi_silabs_eusart_calculate_clock_div(ref_frequency, spi_frequency,
							    &init.clock_div);
		if (err < 0) {
			return err;
		}
	}

	if (config->operation & SPI_MODE_LOOP) {
		init.loopback_enable = SL_HAL_EUSART_LOOPBACK_ENABLE;
	} else {
		init.loopback_enable = SL_HAL_EUSART_LOOPBACK_DISABLE;
	}

	/* Set Clock Mode */
	if (config->operation & SPI_MODE_CPOL) {
		if (config->operation & SPI_MODE_CPHA) {
			init.clock_mode = SL_HAL_EUSART_CLOCK_MODE_3;
		} else {
			init.clock_mode = SL_HAL_EUSART_CLOCK_MODE_2;
		}
	} else {
		if (config->operation & SPI_MODE_CPHA) {
			init.clock_mode = SL_HAL_EUSART_CLOCK_MODE_1;
		} else {
			init.clock_mode = SL_HAL_EUSART_CLOCK_MODE_0;
		}
	}

	if (config->operation & SPI_CS_ACTIVE_HIGH) {
		adv_init.cs_polarity = SL_HAL_EUSART_CS_ACTIVE_HIGH;
	} else {
		adv_init.cs_polarity = SL_HAL_EUSART_CS_ACTIVE_LOW;
	}

	adv_init.msb_first = !(config->operation & SPI_TRANSFER_LSB);
	adv_init.auto_cs_enable = !peripheral && !spi_cs_is_gpio(config);
	adv_init.default_tx_data = eusart_cfg->sdo_overrun;
	init.data_bits = SL_HAL_EUSART_DATA_BITS_8;
	init.advanced_config = &adv_init;

#ifdef CONFIG_SPI_SILABS_EUSART_DMA
	if (spi_silabs_eusart_is_dma_enabled_instance(dev)) {
		if (!device_is_ready(data->dma_chan_tx.dma_dev)) {
			return -ENODEV;
		}

		adv_init.tx_fifo_watermark = SL_HAL_EUSART_FIFO_INTERRUPT_WATERMARK_FRAMES_ONE;
		adv_init.rx_fifo_watermark = SL_HAL_EUSART_FIFO_INTERRUPT_WATERMARK_FRAMES_ONE;

		if (data->dma_chan_rx.chan_nb < 0) {
			data->dma_chan_rx.chan_nb =
				dma_request_channel(data->dma_chan_rx.dma_dev, NULL);
		}

		if (data->dma_chan_rx.chan_nb < 0) {
			LOG_ERR("DMA channel request failed");
			return -EAGAIN;
		}

		if (data->dma_chan_tx.chan_nb < 0) {
			data->dma_chan_tx.chan_nb =
				dma_request_channel(data->dma_chan_tx.dma_dev, NULL);
		}

		if (data->dma_chan_tx.chan_nb < 0) {
			dma_release_channel(data->dma_chan_rx.dma_dev, data->dma_chan_rx.chan_nb);
			data->dma_chan_rx.chan_nb = -1;
			LOG_ERR("DMA channel request failed");
			return -EAGAIN;
		}
	}
#endif
	/* Enable EUSART clock */
	err = clock_control_on(eusart_cfg->clock_dev,
			       (clock_control_subsys_t)&eusart_cfg->clock_cfg);
	if (err < 0 && err != -EALREADY) {
		goto exit;
	}

	/* Initialize the EUSART */
	sl_hal_eusart_init_spi(eusart_cfg->base, &init);

	data->ctx.config = config;

	return 0;

exit:
#ifdef CONFIG_SPI_SILABS_EUSART_DMA
	if (spi_silabs_eusart_is_dma_enabled_instance(dev)) {
		dma_release_channel(data->dma_chan_rx.dma_dev, data->dma_chan_rx.chan_nb);
		dma_release_channel(data->dma_chan_tx.dma_dev, data->dma_chan_tx.chan_nb);
		data->dma_chan_rx.chan_nb = -1;
		data->dma_chan_tx.chan_nb = -1;
	}
#endif
	return err;
}

static int spi_silabs_eusart_configure(const struct device *dev, const struct spi_config *config)
{
	struct spi_silabs_eusart_data *data = dev->data;
	const struct spi_silabs_eusart_config *eusart_cfg = dev->config;
	int err;

	if (!spi_context_configured(&data->ctx, config)) {
		/* Skip initial setup if context is already configured */
		err = spi_silabs_eusart_setup(dev, config);
		if (err) {
			return err;
		}
	}

	sl_hal_eusart_enable(eusart_cfg->base);
	sl_hal_eusart_enable_tx(eusart_cfg->base);
	sl_hal_eusart_enable_rx(eusart_cfg->base);

	return 0;
}

static inline void spi_silabs_eusart_pm_policy_get(const struct device *dev)
{
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
}

static inline void spi_silabs_eusart_pm_policy_put(const struct device *dev)
{
	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);
	pm_policy_state_lock_put(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
}

static int spi_silabs_eusart_pm_action(const struct device *dev, enum pm_device_action action)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct spi_silabs_eusart_config *eusart_config = dev->config;
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		ret = clock_control_on(eusart_config->clock_dev,
				       (clock_control_subsys_t)&eusart_config->clock_cfg);

		if (ret == -EALREADY) {
			ret = 0;
		} else if (ret < 0) {
			break;
		}

		pinctrl_apply_state(eusart_config->pcfg, PINCTRL_STATE_DEFAULT);

		break;
	case PM_DEVICE_ACTION_SUSPEND:
		pinctrl_apply_state(eusart_config->pcfg, PINCTRL_STATE_SLEEP);

		ret = clock_control_off(eusart_config->clock_dev,
					(clock_control_subsys_t)&eusart_config->clock_cfg);
		if (ret == -EALREADY) {
			ret = 0;
		}

		break;
	default:
		ret = -ENOTSUP;
	}

	return ret;
}

#ifdef CONFIG_SPI_SILABS_EUSART_DMA
static void spi_silabs_dma_rx_callback(const struct device *dev, void *user_data, uint32_t channel,
				       int status)
{
	const struct device *spi_dev = (const struct device *)user_data;
	const struct spi_silabs_eusart_config *config = spi_dev->config;
	struct spi_silabs_eusart_data *data = spi_dev->data;
	struct spi_context *instance_ctx = &data->ctx;

	ARG_UNUSED(dev);

	if (status >= 0 && status != DMA_STATUS_COMPLETE) {
		return;
	}

	if (status < 0) {
		dma_stop(data->dma_chan_tx.dma_dev, data->dma_chan_tx.chan_nb);
		dma_stop(data->dma_chan_rx.dma_dev, data->dma_chan_rx.chan_nb);
	} else {
		/* Mark all buffers as completed */
		while (spi_context_tx_on(instance_ctx)) {
			spi_context_update_tx(instance_ctx, 1, instance_ctx->tx_len);
		}
		while (spi_context_rx_on(instance_ctx)) {
			spi_context_update_rx(instance_ctx, 1, instance_ctx->rx_len);
		}
	}

	spi_context_cs_control(instance_ctx, false);
	sl_hal_eusart_disable_rx(config->base);
	sl_hal_eusart_disable_tx(config->base);
	sl_hal_eusart_wait_sync(config->base, EUSART_SYNCBUSY_RXDIS | EUSART_SYNCBUSY_TXDIS);
	sl_hal_eusart_disable(config->base);
	sl_hal_eusart_wait_ready(config->base);
	spi_silabs_eusart_pm_policy_put(spi_dev);
	spi_context_complete(instance_ctx, spi_dev, status);
}

static void spi_silabs_eusart_clear_txrx_fifos(EUSART_TypeDef *eusart)
{
	sl_hal_eusart_clear_tx(eusart);
	sl_hal_eusart_clear_rx(eusart);
}

static size_t spi_silabs_longest_transfer_size(struct spi_context *instance_ctx)
{
	uint32_t tx_transfer_size = spi_context_total_tx_len(instance_ctx);
	uint32_t rx_transfer_size = spi_context_total_rx_len(instance_ctx);

	return MAX(tx_transfer_size, rx_transfer_size);
}

static int spi_silabs_dma_config(const struct device *dev,
				 struct dma_channel *channel,
				 uint32_t block_count, bool is_tx)
{
	struct dma_config cfg = {
		.channel_direction = is_tx ? MEMORY_TO_PERIPHERAL : PERIPHERAL_TO_MEMORY,
		.complete_callback_en = 0,
		.source_data_size = 1,
		.dest_data_size = 1,
		.source_burst_length = 1,
		.dest_burst_length = 1,
		.block_count = block_count,
		.head_block = channel->dma_descriptors,
		.dma_slot = channel->dma_slot,
		.dma_callback = !is_tx ? &spi_silabs_dma_rx_callback : NULL,
		.user_data = (void *)dev,
	};

	return dma_config(channel->dma_dev, channel->chan_nb, &cfg);
}

static uint32_t spi_eusart_fill_desc(const struct spi_silabs_eusart_config *cfg,
				     struct dma_block_config *new_blk_cfg, uint8_t *buffer,
				     size_t requested_transaction_size, bool is_tx)
{
	/* Set-up source and destination address with increment behavior */
	if (is_tx) {
		new_blk_cfg->dest_address = (uint32_t)&cfg->base->TXDATA;
		new_blk_cfg->dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		if (buffer) {
			new_blk_cfg->source_address = (uint32_t)buffer;
			new_blk_cfg->source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		} else {
			/* Null buffer pointer means sending dummy byte */
			new_blk_cfg->source_address = (uint32_t)&(cfg->sdo_overrun);
			new_blk_cfg->source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		}
	} else {
		new_blk_cfg->source_address = (uint32_t)&cfg->base->RXDATA;
		new_blk_cfg->source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		if (buffer) {
			new_blk_cfg->dest_address = (uint32_t)buffer;
			new_blk_cfg->dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		} else {
			/* Null buffer pointer means rx to null byte */
			new_blk_cfg->dest_address = (uint32_t)&empty_buffer;
			new_blk_cfg->dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		}
	}
	/* Setup max transfer according to requested transaction size.
	 * Will top if bigger than the maximum transfer size.
	 */
	new_blk_cfg->block_size = MIN(requested_transaction_size,
				      SPI_DMA_MAX_DESCRIPTOR_TRANSFER_SIZE);
	return new_blk_cfg->block_size;
}

struct dma_block_config *spi_eusart_fill_data_desc(const struct spi_silabs_eusart_config *cfg,
						   struct dma_block_config *desc,
						   const struct spi_buf buffers[],
						   int buffer_count,
						   size_t transaction_len,
						   bool is_tx)
{
	__ASSERT(transaction_len > 0, "Not supported");

	size_t offset = 0;
	int i = 0;
	uint8_t *buffer = NULL;

	while (i != buffer_count) {
		if (!buffers[i].len) {
			i++;
			continue;
		}
		if (!desc) {
			return NULL;
		}
		buffer = buffers[i].buf ? (uint8_t *)buffers[i].buf + offset : NULL;
		offset += spi_eusart_fill_desc(cfg, desc,
					       buffer,
					       buffers[i].len - offset,
					       is_tx);
		if (offset == buffers[i].len) {
			transaction_len -= offset;
			offset = 0;
			i++;
		}
		if (transaction_len) {
			desc = desc->next_block;
		}
	}

	while (transaction_len) {
		if (!desc) {
			return NULL;
		}

		transaction_len -= spi_eusart_fill_desc(cfg, desc, NULL, transaction_len, is_tx);
		if (transaction_len) {
			desc = desc->next_block;
		}
	}

	desc->next_block = NULL;
	return desc;
}

static void spi_eusart_reset_desc(struct dma_channel *channel)
{
	int i;

	memset(channel->dma_descriptors, 0, sizeof(channel->dma_descriptors));
	for (i = 0; i < ARRAY_SIZE(channel->dma_descriptors) - 1; i++) {
		channel->dma_descriptors[i].next_block = &channel->dma_descriptors[i + 1];
	}
}

static int spi_eusart_prepare_dma_channel(const struct device *spi_dev,
					  const struct spi_buf *buffer,
					  size_t buffer_count,
					  struct dma_channel *channel,
					  size_t padded_transaction_size,
					  bool is_tx)
{
	const struct spi_silabs_eusart_config *cfg = spi_dev->config;
	struct dma_block_config *desc;
	int ret = 0;

	spi_eusart_reset_desc(channel);
	desc = spi_eusart_fill_data_desc(cfg, channel->dma_descriptors,
					 buffer, buffer_count, padded_transaction_size, is_tx);
	if (!desc) {
		return -ENOMEM;
	}

	ret = spi_silabs_dma_config(spi_dev, channel,
				    ARRAY_INDEX(channel->dma_descriptors, desc),
				    is_tx);

	return ret;
}

static int spi_eusart_prepare_dma_transaction(const struct device *dev,
					      size_t padded_transaction_size)
{
	int ret;
	struct spi_silabs_eusart_data *data = dev->data;

	if (padded_transaction_size == 0) {
		/* Nothing to do */
		return 0;
	}

	ret = spi_eusart_prepare_dma_channel(dev, data->ctx.current_tx, data->ctx.tx_count,
					     &data->dma_chan_tx, padded_transaction_size,
					     true);
	if (ret) {
		return ret;
	}

	ret = spi_eusart_prepare_dma_channel(dev, data->ctx.current_rx, data->ctx.rx_count,
					     &data->dma_chan_rx, padded_transaction_size, false);
	return ret;
}

#endif

static void spi_silabs_eusart_send(EUSART_TypeDef *eusart, uint8_t frame)
{
	/* Write frame to register */
	sl_hal_eusart_tx(eusart, frame);

	/* Wait until the transfer ends */
	while (!(eusart->STATUS & EUSART_STATUS_TXC)) {
	}
}

static uint8_t spi_silabs_eusart_recv(EUSART_TypeDef *eusart)
{
	/* Return data inside rx register */
	return sl_hal_eusart_rx(eusart);
}

static bool spi_silabs_eusart_transfer_ongoing(struct spi_silabs_eusart_data *data)
{
	return spi_context_tx_on(&data->ctx) || spi_context_rx_on(&data->ctx);
}

static inline uint8_t spi_silabs_eusart_next_tx(struct spi_silabs_eusart_data *data)
{
	uint8_t tx_frame = 0;

	if (spi_context_tx_buf_on(&data->ctx)) {
		tx_frame = UNALIGNED_GET((uint8_t *)(data->ctx.tx_buf));
	}

	return tx_frame;
}

static int spi_silabs_eusart_shift_frames(EUSART_TypeDef *eusart,
					  struct spi_silabs_eusart_data *data)
{
	uint8_t tx_frame;
	uint8_t rx_frame;

	tx_frame = spi_silabs_eusart_next_tx(data);
	spi_silabs_eusart_send(eusart, tx_frame);
	spi_context_update_tx(&data->ctx, 1, 1);

	rx_frame = spi_silabs_eusart_recv(eusart);

	if (spi_context_rx_buf_on(&data->ctx)) {
		UNALIGNED_PUT(rx_frame, (uint8_t *)data->ctx.rx_buf);
	}

	spi_context_update_rx(&data->ctx, 1, 1);

	return 0;
}

static int spi_silabs_eusart_xfer_dma(const struct device *dev, const struct spi_config *config)
{
#ifdef CONFIG_SPI_SILABS_EUSART_DMA
	const struct spi_silabs_eusart_config *eusart_config = dev->config;
	struct spi_silabs_eusart_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	int ret = 0;

	size_t padded_transaction_size = spi_silabs_longest_transfer_size(ctx);

	if (padded_transaction_size == 0) {
		return -EINVAL;
	}

	spi_silabs_eusart_clear_txrx_fifos(eusart_config->base);

	ret = spi_eusart_prepare_dma_transaction(dev, padded_transaction_size);
	if (ret) {
		return ret;
	}

	spi_silabs_eusart_pm_policy_get(dev);

	spi_context_cs_control(ctx, true);

	/* RX channel needs to be ready before TX channel actually starts */
	ret = dma_start(data->dma_chan_rx.dma_dev, data->dma_chan_rx.chan_nb);
	if (ret) {
		goto force_transaction_close;
	}

	ret = dma_start(data->dma_chan_tx.dma_dev, data->dma_chan_tx.chan_nb);
	if (ret) {

		goto force_transaction_close;
	}

	ret = spi_context_wait_for_completion(&data->ctx);
	if (ret < 0) {
		goto force_transaction_close;
	}

	/* Successful transaction. DMA transfer done interrupt ended the transaction.
	 * In peripheral mode, ret is the number of received frames.
	 */
	return ret;

force_transaction_close:
	dma_stop(data->dma_chan_rx.dma_dev, data->dma_chan_rx.chan_nb);
	dma_stop(data->dma_chan_tx.dma_dev, data->dma_chan_tx.chan_nb);
	spi_context_cs_control(ctx, false);
	sl_hal_eusart_disable_rx(eusart_config->base);
	sl_hal_eusart_disable_tx(eusart_config->base);
	sl_hal_eusart_wait_sync(eusart_config->base, EUSART_SYNCBUSY_RXDIS | EUSART_SYNCBUSY_TXDIS);
	sl_hal_eusart_disable(eusart_config->base);
	sl_hal_eusart_wait_ready(eusart_config->base);
	spi_silabs_eusart_pm_policy_put(dev);
	return ret;
#else
	return -ENOTSUP;
#endif
}

static int spi_silabs_eusart_xfer_polling(const struct device *dev,
					  const struct spi_config *config)
{
	const struct spi_silabs_eusart_config *eusart_config = dev->config;
	struct spi_silabs_eusart_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	int ret;

	spi_silabs_eusart_pm_policy_get(dev);
	spi_context_cs_control(ctx, true);

	ret = 0;
	while (!ret && spi_silabs_eusart_transfer_ongoing(data)) {
		ret = spi_silabs_eusart_shift_frames(eusart_config->base, data);
	}

	spi_context_cs_control(ctx, false);
	spi_context_complete(ctx, dev, 0);
	sl_hal_eusart_disable_rx(eusart_config->base);
	sl_hal_eusart_disable_tx(eusart_config->base);
	sl_hal_eusart_wait_sync(eusart_config->base, EUSART_SYNCBUSY_RXDIS | EUSART_SYNCBUSY_TXDIS);
	sl_hal_eusart_disable(eusart_config->base);
	sl_hal_eusart_wait_ready(eusart_config->base);
	spi_silabs_eusart_pm_policy_put(dev);
	return ret;
}

static int spi_silabs_eusart_transceive(const struct device *dev,
					const struct spi_config *config,
					const struct spi_buf_set *tx_bufs,
					const struct spi_buf_set *rx_bufs,
					bool asynchronous,
					spi_callback_t cb,
					void *userdata)
{
	struct spi_silabs_eusart_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	int ret;

	spi_context_lock(ctx, asynchronous, cb, userdata, config);

	ret = spi_silabs_eusart_configure(dev, config);
	if (ret) {
		goto out;
	}

	spi_context_buffers_setup(ctx, tx_bufs, rx_bufs, 1);

	if (spi_silabs_eusart_is_dma_enabled_instance(dev)) {
		/* DMA transfer handle a/synchronous transfers */
		ret = spi_silabs_eusart_xfer_dma(dev, config);
	} else if (!asynchronous) {
		ret = spi_silabs_eusart_xfer_polling(dev, config);
	} else {
		/* Asynchronous transfers without DMA is not implemented,
		 * please configure the device tree
		 * instance with the proper DMA configuration.
		 */
		ret = -ENOTSUP;
	}

out:
	spi_context_release(ctx, ret);

	return ret;
}

/* API Functions */
static int spi_silabs_eusart_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct spi_silabs_eusart_data *data = dev->data;
	int err;

	err = spi_context_cs_configure_all(&data->ctx);
	if (err < 0) {
		return err;
	}

	spi_context_unlock_unconditionally(&data->ctx);

	return pm_device_driver_init(dev, spi_silabs_eusart_pm_action);
}

static int spi_silabs_eusart_transceive_sync(const struct device *dev,
					     const struct spi_config *config,
					     const struct spi_buf_set *tx_bufs,
					     const struct spi_buf_set *rx_bufs)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return spi_silabs_eusart_transceive(dev,
					    config,
					    tx_bufs,
					    rx_bufs,
					    false,
					    NULL,
					    NULL);
}

#ifdef CONFIG_SPI_ASYNC
static int spi_silabs_eusart_transceive_async(const struct device *dev,
					      const struct spi_config *config,
					      const struct spi_buf_set *tx_bufs,
					      const struct spi_buf_set *rx_bufs,
					      spi_callback_t cb,
					      void *userdata)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return spi_silabs_eusart_transceive(dev, config, tx_bufs, rx_bufs, true, cb, userdata);
}
#endif

static int spi_silabs_eusart_release(const struct device *dev, const struct spi_config *config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct spi_silabs_eusart_config *eusart_config = dev->config;
	struct spi_silabs_eusart_data *data = dev->data;

	spi_context_unlock_unconditionally(&data->ctx);

	if (!(eusart_config->base->STATUS & EUSART_STATUS_TXIDLE)) {
		return -EBUSY;
	}

	return 0;
}

/* Device Instantiation */
static DEVICE_API(spi, spi_silabs_eusart_api) = {
	.transceive = spi_silabs_eusart_transceive_sync,
#ifdef CONFIG_SPI_ASYNC
	.transceive_async = spi_silabs_eusart_transceive_async,
#endif
#ifdef CONFIG_SPI_RTIO
	.iodev_submit = spi_rtio_iodev_default_submit,
#endif
	.release = spi_silabs_eusart_release,
};

#ifdef CONFIG_SPI_SILABS_EUSART_DMA
#define SPI_SILABS_EUSART_DMA_CHANNEL_INIT(index, dir)						\
	.dma_chan_##dir = {									\
		.chan_nb = -1,									\
		.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(index, dir)),		\
		.dma_slot =									\
			SILABS_LDMA_REQSEL_TO_SLOT(DT_INST_DMAS_CELL_BY_NAME(index, dir, slot)),\
	},
#define SPI_SILABS_EUSART_DMA_CHANNEL(index, dir) \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(index, dmas), \
		    (SPI_SILABS_EUSART_DMA_CHANNEL_INIT(index, dir)), ())
#else
#define SPI_SILABS_EUSART_DMA_CHANNEL(index, dir)
#endif

#define SPI_INIT(n) \
	PINCTRL_DT_INST_DEFINE(n); \
	static struct spi_silabs_eusart_data spi_silabs_eusart_data_##n = { \
		SPI_CONTEXT_INIT_LOCK(spi_silabs_eusart_data_##n, ctx), \
		SPI_CONTEXT_INIT_SYNC(spi_silabs_eusart_data_##n, ctx), \
		SPI_CONTEXT_CS_GPIOS_INITIALIZE(DT_DRV_INST(n), ctx) \
		SPI_SILABS_EUSART_DMA_CHANNEL(n, rx) \
		SPI_SILABS_EUSART_DMA_CHANNEL(n, tx) \
	}; \
	static const struct spi_silabs_eusart_config spi_silabs_eusart_cfg_##n = { \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n), \
		.base = (EUSART_TypeDef *)DT_INST_REG_ADDR(n), \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)), \
		.clock_cfg = SILABS_DT_INST_CLOCK_CFG(n), \
		.sdo_overrun = (uint8_t)SPI_SDO_OVERRUN_DT(n), \
		.clock_frequency = DT_INST_PROP_OR(n, clock_frequency, 1000000), \
	}; \
	PM_DEVICE_DT_INST_DEFINE(n, spi_silabs_eusart_pm_action); \
	SPI_DEVICE_DT_INST_DEFINE(n, spi_silabs_eusart_init, PM_DEVICE_DT_INST_GET(n), \
				  &spi_silabs_eusart_data_##n, &spi_silabs_eusart_cfg_##n, \
				  POST_KERNEL, CONFIG_SPI_INIT_PRIORITY, &spi_silabs_eusart_api);

DT_INST_FOREACH_STATUS_OKAY(SPI_INIT)
