/*
 * Copyright (c) 2025 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuvoton_npcm_pdma

#include <errno.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/dt-bindings/dma/npcm_pdma.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>

#include "dma_npcm_pdma.h"

LOG_MODULE_REGISTER(dma_npcm_pdma, CONFIG_DMA_LOG_LEVEL);

#define NPCM_PDMA_SET_FIELD(reg, mask, value) ((reg) = ((reg) & ~(mask)) | FIELD_PREP(mask, value))

struct dma_npcm_channel {
	dma_callback_t cb;
	void *user_data;
	enum dma_channel_direction direction;
	uint32_t src_addr;
	uint32_t dst_addr;
	size_t block_size;
};

struct dma_npcm_config {
	struct pdma_reg *reg_base;
	uint32_t dma_channels;
	void (*irq_config)(void);
};

struct dma_npcm_data {
	struct dma_context ctx;
	struct dma_npcm_channel *channels;
	uint16_t dma_triggered;
};

static bool dma_npcm_channel_valid(const struct device *dev, uint32_t channel)
{
	const struct dma_npcm_config *cfg = dev->config;

	return channel < cfg->dma_channels;
}

static int dma_npcm_cache_maintain(const void *addr, size_t size, bool flush)
{
	int ret;

	if ((addr == NULL) || (size == 0U)) {
		return 0;
	}

	ret = flush ? sys_cache_data_flush_range((void *)addr, size)
		    : sys_cache_data_invd_range((void *)addr, size);
	if ((ret < 0) && (ret != -ENOTSUP)) {
		LOG_ERR("cache %s failed (%d)", flush ? "flush" : "invalidate", ret);
		return ret;
	}

	return 0;
}

static int dma_npcm_config(const struct device *dev, uint32_t channel, struct dma_config *dma_cfg)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct dma_npcm_data *data = dev->data;
	struct pdma_reg *pdma = cfg->reg_base;
	struct pdma_dsct_reg *dsct;
	uint32_t ctrl;
	uint32_t transfer_count;
	uint32_t tx_width;

	if (!dma_npcm_channel_valid(dev, channel)) {
		return -EINVAL;
	}

	if ((dma_cfg == NULL) || (dma_cfg->head_block == NULL)) {
		return -EINVAL;
	}

	if (dma_cfg->block_count != 1U) {
		return -ENOTSUP;
	}

	if ((dma_cfg->head_block->source_gather_en != 0U) ||
	    (dma_cfg->head_block->dest_scatter_en != 0U)) {
		return -ENOTSUP;
	}

	if ((dma_cfg->channel_direction != MEMORY_TO_PERIPHERAL) &&
	    (dma_cfg->channel_direction != PERIPHERAL_TO_MEMORY) &&
	    (dma_cfg->channel_direction != MEMORY_TO_MEMORY)) {
		return -ENOTSUP;
	}

#ifdef CONFIG_DMA_64BIT
	if ((dma_cfg->head_block->source_address > UINT32_MAX) ||
	    (dma_cfg->head_block->dest_address > UINT32_MAX)) {
		return -EINVAL;
	}
#endif

	if (dma_cfg->source_data_size != dma_cfg->dest_data_size) {
		return -EINVAL;
	}

	if ((dma_cfg->source_data_size != 1U) && (dma_cfg->source_data_size != 2U) &&
	    (dma_cfg->source_data_size != 4U)) {
		return -EINVAL;
	}

	if ((dma_cfg->head_block->source_addr_adj != DMA_ADDR_ADJ_INCREMENT) &&
	    (dma_cfg->head_block->source_addr_adj != DMA_ADDR_ADJ_NO_CHANGE)) {
		return -ENOTSUP;
	}

	if ((dma_cfg->head_block->dest_addr_adj != DMA_ADDR_ADJ_INCREMENT) &&
	    (dma_cfg->head_block->dest_addr_adj != DMA_ADDR_ADJ_NO_CHANGE)) {
		return -ENOTSUP;
	}

	if ((dma_cfg->head_block->source_address % dma_cfg->source_data_size) != 0U) {
		return -EINVAL;
	}

	if ((dma_cfg->head_block->dest_address % dma_cfg->dest_data_size) != 0U) {
		return -EINVAL;
	}

	if (dma_cfg->head_block->block_size < dma_cfg->source_data_size) {
		return -EINVAL;
	}

	if ((dma_cfg->head_block->block_size % dma_cfg->source_data_size) != 0U) {
		return -EINVAL;
	}

	transfer_count = dma_cfg->head_block->block_size / dma_cfg->source_data_size;
	if ((transfer_count == 0U) || (transfer_count > 16384U)) {
		return -EINVAL;
	}

	if ((pdma->PDMA_CHCTL & BIT(channel)) != 0U) {
		return -EBUSY;
	}

	dsct = &pdma->PDMA_DSCT[channel];
	tx_width = dma_cfg->source_data_size == 1U   ? NPCM_PDMA_DSCT_CTL_TX_WIDTH_8
		   : dma_cfg->source_data_size == 2U ? NPCM_PDMA_DSCT_CTL_TX_WIDTH_16
						     : NPCM_PDMA_DSCT_CTL_TX_WIDTH_32;

	if (dma_cfg->dma_slot > 0xffU) {
		return -EINVAL;
	}

	NPCM_PDMA_SET_FIELD(pdma->PDMA_REQSEL[channel / NPCM_PDMA_CHANNEL_PER_REQ],
			    GENMASK((channel % NPCM_PDMA_CHANNEL_PER_REQ) * 8U + 7U,
				    (channel % NPCM_PDMA_CHANNEL_PER_REQ) * 8U),
			    dma_cfg->dma_slot);

	ctrl = 0U;
	NPCM_PDMA_SET_FIELD(ctrl, NPCM_PDMA_DSCT_CTL_TXCNT, transfer_count - 1U);
	NPCM_PDMA_SET_FIELD(ctrl, NPCM_PDMA_DSCT_CTL_TXWIDTH, tx_width);
	NPCM_PDMA_SET_FIELD(ctrl, NPCM_PDMA_DSCT_CTL_DAINC,
			    dma_cfg->head_block->dest_addr_adj == DMA_ADDR_ADJ_NO_CHANGE
				    ? NPCM_PDMA_DSCT_CTL_DAINC_FIX
				    : 0U);
	NPCM_PDMA_SET_FIELD(ctrl, NPCM_PDMA_DSCT_CTL_SAINC,
			    dma_cfg->head_block->source_addr_adj == DMA_ADDR_ADJ_NO_CHANGE
				    ? NPCM_PDMA_DSCT_CTL_SAINC_FIX
				    : 0U);
	if ((dma_cfg->channel_direction == PERIPHERAL_TO_MEMORY) ||
	    (dma_cfg->channel_direction == MEMORY_TO_PERIPHERAL)) {
		NPCM_PDMA_SET_FIELD(ctrl, NPCM_PDMA_DSCT_CTL_TXTYPE_SINGLE, 1U);
	}
	NPCM_PDMA_SET_FIELD(ctrl, NPCM_PDMA_DSCT_CTL_OPMODE, NPCM_PDMA_DSCT_CTL_OPMODE_BASIC);

	dsct->CTL = ctrl;
	dsct->SA = dma_cfg->head_block->source_address;
	dsct->DA = dma_cfg->head_block->dest_address;
	dsct->NEXT = 0U;

	data->channels[channel].cb = dma_cfg->dma_callback;
	data->channels[channel].user_data = dma_cfg->user_data;
	data->channels[channel].direction = dma_cfg->channel_direction;
	data->channels[channel].src_addr = dma_cfg->head_block->source_address;
	data->channels[channel].dst_addr = dma_cfg->head_block->dest_address;
	data->channels[channel].block_size = dma_cfg->head_block->block_size;

	return 0;
}

static void dma_npcm_pdma_isr(const struct device *dev)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct dma_npcm_data *data = dev->data;
	struct pdma_reg *pdma = cfg->reg_base;
	uint32_t status = pdma->PDMA_INTSTS;
	bool handled = false;

	for (uint32_t channel = 0U; channel < cfg->dma_channels; channel++) {
		uint32_t bit = BIT(channel);
		int callback_status = DMA_STATUS_COMPLETE;

		if ((pdma->PDMA_ABTSTS & bit) != 0U) {
			pdma->PDMA_ABTSTS = bit;
			callback_status = -EIO;
		} else if ((pdma->PDMA_TDSTS & bit) != 0U) {
			pdma->PDMA_TDSTS = bit;
		} else if ((pdma->PDMA_SCATSTS & bit) != 0U) {
			pdma->PDMA_SCATSTS = bit;
			callback_status = -EIO;
		} else {
			continue;
		}

		pdma->PDMA_INTEN &= ~bit;
		pdma->PDMA_CHCTL &= ~bit;
		data->dma_triggered &= (uint16_t)~bit;
		handled = true;

		if (data->channels[channel].direction == PERIPHERAL_TO_MEMORY) {
			(void)dma_npcm_cache_maintain(
				(void *)(uintptr_t)data->channels[channel].dst_addr,
				data->channels[channel].block_size, false);
		} else if (data->channels[channel].direction == MEMORY_TO_MEMORY) {
			(void)dma_npcm_cache_maintain(
				(void *)(uintptr_t)data->channels[channel].dst_addr,
				data->channels[channel].block_size, false);
		}

		if (data->channels[channel].cb != NULL) {
			data->channels[channel].cb(dev, data->channels[channel].user_data, channel,
						   callback_status);
		}
	}

	if (!handled && (status != 0U)) {
		LOG_DBG("unknown interrupt, status=0x%x", status);
	}
}

static int dma_npcm_reload(const struct device *dev, uint32_t channel,
#ifdef CONFIG_DMA_64BIT
			   uint64_t src, uint64_t dst,
#else
			   uint32_t src, uint32_t dst,
#endif
			   size_t size)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct dma_npcm_data *data = dev->data;
	struct pdma_dsct_reg *dsct;
	uint32_t width;
	uint32_t transfer_count;

	if (!dma_npcm_channel_valid(dev, channel)) {
		return -EINVAL;
	}

	dsct = &cfg->reg_base->PDMA_DSCT[channel];
#ifdef CONFIG_DMA_64BIT
	if ((src > UINT32_MAX) || (dst > UINT32_MAX)) {
		return -EINVAL;
	}
#endif
	width = FIELD_GET(NPCM_PDMA_DSCT_CTL_TXWIDTH, dsct->CTL);
	if ((size == 0U) || (size % (1U << width)) != 0U) {
		return -EINVAL;
	}

	transfer_count = size / (1U << width);
	if ((transfer_count == 0U) || (transfer_count > 16384U)) {
		return -EINVAL;
	}

	if ((cfg->reg_base->PDMA_CHCTL & BIT(channel)) != 0U) {
		return -EBUSY;
	}

	dsct->SA = src;
	dsct->DA = dst;
	NPCM_PDMA_SET_FIELD(dsct->CTL, NPCM_PDMA_DSCT_CTL_TXCNT, transfer_count - 1U);
	dsct->NEXT = 0U;

	data->channels[channel].src_addr = src;
	data->channels[channel].dst_addr = dst;
	data->channels[channel].block_size = size;

	return 0;
}

static int dma_npcm_start(const struct device *dev, uint32_t channel)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct dma_npcm_data *data = dev->data;
	struct dma_npcm_channel *channel_data;
	struct pdma_reg *pdma = cfg->reg_base;
	uint32_t key;
	int ret;

	if (!dma_npcm_channel_valid(dev, channel)) {
		return -EINVAL;
	}

	channel_data = &data->channels[channel];
	if ((pdma->PDMA_CHCTL & BIT(channel)) != 0U) {
		return -EBUSY;
	}

	if (channel_data->direction == MEMORY_TO_PERIPHERAL) {
		ret = dma_npcm_cache_maintain((void *)(uintptr_t)channel_data->src_addr,
					      channel_data->block_size, true);
		if (ret < 0) {
			return ret;
		}
	} else if (channel_data->direction == PERIPHERAL_TO_MEMORY) {
		ret = dma_npcm_cache_maintain((void *)(uintptr_t)channel_data->dst_addr,
					      channel_data->block_size, false);
		if (ret < 0) {
			return ret;
		}
	} else if (channel_data->direction == MEMORY_TO_MEMORY) {
		ret = dma_npcm_cache_maintain((void *)(uintptr_t)channel_data->src_addr,
					      channel_data->block_size, true);
		if (ret < 0) {
			return ret;
		}
		ret = dma_npcm_cache_maintain((void *)(uintptr_t)channel_data->dst_addr,
					      channel_data->block_size, false);
		if (ret < 0) {
			return ret;
		}
	}

	key = irq_lock();
	if ((pdma->PDMA_TDSTS & BIT(channel)) != 0U) {
		pdma->PDMA_TDSTS = BIT(channel);
	}
	pdma->PDMA_INTEN |= BIT(channel);
	pdma->PDMA_CHCTL |= BIT(channel);
	if (channel_data->direction == MEMORY_TO_MEMORY) {
		pdma->PDMA_SWREQ = BIT(channel);
	}
	data->dma_triggered |= (uint16_t)BIT(channel);
	irq_unlock(key);

	return 0;
}

static int dma_npcm_stop(const struct device *dev, uint32_t channel)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct dma_npcm_data *data = dev->data;
	struct pdma_reg *pdma = cfg->reg_base;
	uint32_t key;

	if (!dma_npcm_channel_valid(dev, channel)) {
		return -EINVAL;
	}

	key = irq_lock();
	pdma->PDMA_INTEN &= ~BIT(channel);
	pdma->PDMA_CHCTL &= ~BIT(channel);
	pdma->PDMA_STOP = BIT(channel);
	pdma->PDMA_ABTSTS = BIT(channel);
	pdma->PDMA_TDSTS = BIT(channel);
	pdma->PDMA_SCATSTS = BIT(channel);
	data->dma_triggered &= (uint16_t)~BIT(channel);
	irq_unlock(key);

	return 0;
}

static int dma_npcm_get_status(const struct device *dev, uint32_t channel, struct dma_status *stat)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct dma_npcm_data *data = dev->data;
	struct pdma_dsct_reg *dsct;
	uint32_t remaining;
	uint32_t width;

	if (!dma_npcm_channel_valid(dev, channel)) {
		return -EINVAL;
	}

	if (stat == NULL) {
		return -EINVAL;
	}

	stat->busy = (cfg->reg_base->PDMA_CHCTL & BIT(channel)) != 0U;
	stat->dir = data->channels[channel].direction;

	dsct = &cfg->reg_base->PDMA_DSCT[channel];
	width = 1U << FIELD_GET(NPCM_PDMA_DSCT_CTL_TXWIDTH, dsct->CTL);
	remaining = FIELD_GET(NPCM_PDMA_DSCT_CTL_TXCNT, dsct->CTL) + 1U;
	stat->pending_length = stat->busy ? remaining * width : 0U;
	stat->total_copied = stat->busy ? data->channels[channel].block_size - stat->pending_length
					: data->channels[channel].block_size;

	return 0;
}

static int dma_npcm_suspend(const struct device *dev, uint32_t channel)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel);

	return -ENOSYS;
}

static int dma_npcm_resume(const struct device *dev, uint32_t channel)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel);

	return -ENOSYS;
}

static bool dma_npcm_chan_filter(const struct device *dev, int channel, void *filter_param)
{
	uint32_t *requested_channel = filter_param;

	if (!dma_npcm_channel_valid(dev, (uint32_t)channel)) {
		return false;
	}

	if ((filter_param != NULL) && (*requested_channel != (uint32_t)channel)) {
		return false;
	}

	return true;
}

static DEVICE_API(dma, dma_npcm_driver_api) = {
	.config = dma_npcm_config,
	.reload = dma_npcm_reload,
	.start = dma_npcm_start,
	.stop = dma_npcm_stop,
	.get_status = dma_npcm_get_status,
	.suspend = dma_npcm_suspend,
	.resume = dma_npcm_resume,
	.chan_filter = dma_npcm_chan_filter,
};

static int dma_npcm_init(const struct device *dev)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct dma_npcm_data *data = dev->data;
	struct pdma_reg *pdma = cfg->reg_base;

	pdma->PDMA_CHCTL = 0U;
	pdma->PDMA_INTEN = 0U;
	pdma->PDMA_STOP = 0U;
	pdma->PDMA_ABTSTS = GENMASK(cfg->dma_channels - 1U, 0U);
	pdma->PDMA_TDSTS = GENMASK(cfg->dma_channels - 1U, 0U);
	pdma->PDMA_SCATSTS = GENMASK(cfg->dma_channels - 1U, 0U);

	data->ctx.magic = DMA_MAGIC;
	data->ctx.dma_channels = (int)cfg->dma_channels;

	cfg->irq_config();

	LOG_DBG("Device %s initialized", dev->name);
	return 0;
}

#define NPCM_PDMA_INIT(n)                                                                          \
	static struct dma_npcm_channel dma_npcm_channels_##n[DT_INST_PROP(n, dma_channels)];       \
	ATOMIC_DEFINE(dma_npcm_atomic_##n, DT_INST_PROP(n, dma_channels));                         \
	static struct dma_npcm_data dma_npcm_data_##n = {                                          \
		.channels = dma_npcm_channels_##n,                                                 \
		.ctx.atomic = dma_npcm_atomic_##n,                                                 \
	};                                                                                         \
	static void dma_npcm_##n##_irq_config(void)                                                \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), dma_npcm_pdma_isr,          \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
	static const struct dma_npcm_config dma_npcm_config_##n = {                                \
		.reg_base = (struct pdma_reg *)DT_INST_REG_ADDR(n),                                \
		.dma_channels = DT_INST_PROP(n, dma_channels),                                     \
		.irq_config = dma_npcm_##n##_irq_config,                                           \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, dma_npcm_init, NULL, &dma_npcm_data_##n, &dma_npcm_config_##n,    \
			      PRE_KERNEL_1, CONFIG_DMA_INIT_PRIORITY, &dma_npcm_driver_api);

DT_INST_FOREACH_STATUS_OKAY(NPCM_PDMA_INIT)
