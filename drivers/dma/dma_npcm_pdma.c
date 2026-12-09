/*
 * Copyright (c) 2025 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuvoton_npcm_pdma

#include <errno.h>
#include <string.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/dt-bindings/dma/npcm_pdma.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>

#include "dma_npcm_pdma.h"

LOG_MODULE_REGISTER(dma_npcm_pdma, CONFIG_DMA_LOG_LEVEL);

#define NPCM_PDMA_SET_FIELD(reg, mask, value) ((reg) = ((reg) & ~(mask)) | FIELD_PREP(mask, value))

#ifdef CONFIG_DMA_64BIT
typedef uint64_t dma_addr_t;
#else
typedef uint32_t dma_addr_t;
#endif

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
	struct dma_npcm_channel *channels;
	atomic_t *atomic;
	void (*irq_config)(void);
};

struct dma_npcm_data {
	struct dma_context ctx;
};

static bool dma_npcm_channel_valid(const struct device *dev, uint32_t channel)
{
	const struct dma_npcm_config *cfg = dev->config;

	return channel < cfg->dma_channels;
}

enum dma_npcm_cache_op {
	NPCM_CACHE_FLUSH,
	NPCM_CACHE_INVD,
	NPCM_CACHE_FLUSH_INVD,
};

static int dma_npcm_cache_maintain(const void *addr, size_t size, enum dma_npcm_cache_op op)
{
	int ret;

	if (addr == NULL || size == 0U) {
		return 0;
	}

	switch (op) {
	case NPCM_CACHE_FLUSH:
		ret = sys_cache_data_flush_range((void *)addr, size);
		break;
	case NPCM_CACHE_INVD:
		ret = sys_cache_data_invd_range((void *)addr, size);
		break;
	case NPCM_CACHE_FLUSH_INVD:
		ret = sys_cache_data_flush_and_invd_range((void *)addr, size);
		break;
	default:
		return -EINVAL;
	}

	if (ret < 0 && ret != -ENOTSUP) {
		LOG_ERR("cache maintenance (%d) failed (%d)", op, ret);
		return ret;
	}

	return 0;
}

/* Invalidating a range that shares a cache line with other data is undefined. */
static bool dma_npcm_dst_cache_aligned(dma_addr_t dst, size_t size)
{
	size_t line = sys_cache_data_line_size_get();

	if (!IS_ENABLED(CONFIG_CACHE_MANAGEMENT) || line == 0U) {
		return true;
	}

	if (dst % line != 0U || size % line != 0U) {
		LOG_ERR("destination address and size must be %zu byte aligned", line);
		return false;
	}

	return true;
}

static int dma_npcm_config(const struct device *dev, uint32_t channel, struct dma_config *dma_cfg)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct pdma_reg *pdma = cfg->reg_base;
	struct pdma_dsct_reg *dsct;
	uint32_t ctrl;
	uint32_t key;
	uint32_t req_mask;
	uint32_t transfer_count;
	uint32_t tx_width;

	if (!dma_npcm_channel_valid(dev, channel)) {
		return -EINVAL;
	}

	if (dma_cfg == NULL || dma_cfg->head_block == NULL) {
		return -EINVAL;
	}

	if (dma_cfg->block_count != 1U) {
		return -ENOTSUP;
	}

	if (dma_cfg->head_block->source_gather_en != 0U ||
	    dma_cfg->head_block->dest_scatter_en != 0U) {
		return -ENOTSUP;
	}

	if (dma_cfg->channel_direction != MEMORY_TO_PERIPHERAL &&
	    dma_cfg->channel_direction != PERIPHERAL_TO_MEMORY &&
	    dma_cfg->channel_direction != MEMORY_TO_MEMORY) {
		return -ENOTSUP;
	}

#ifdef CONFIG_DMA_64BIT
	if (dma_cfg->head_block->source_address > UINT32_MAX ||
	    dma_cfg->head_block->dest_address > UINT32_MAX) {
		return -EINVAL;
	}
#endif

	if (dma_cfg->source_data_size != dma_cfg->dest_data_size) {
		return -EINVAL;
	}

	if (dma_cfg->source_data_size != 1U && dma_cfg->source_data_size != 2U &&
	    dma_cfg->source_data_size != 4U) {
		return -EINVAL;
	}

	if (dma_cfg->head_block->source_addr_adj != DMA_ADDR_ADJ_INCREMENT &&
	    dma_cfg->head_block->source_addr_adj != DMA_ADDR_ADJ_NO_CHANGE) {
		return -ENOTSUP;
	}

	if (dma_cfg->head_block->dest_addr_adj != DMA_ADDR_ADJ_INCREMENT &&
	    dma_cfg->head_block->dest_addr_adj != DMA_ADDR_ADJ_NO_CHANGE) {
		return -ENOTSUP;
	}

	if (dma_cfg->head_block->source_address % dma_cfg->source_data_size != 0U) {
		return -EINVAL;
	}

	if (dma_cfg->head_block->dest_address % dma_cfg->dest_data_size != 0U) {
		return -EINVAL;
	}

	if (dma_cfg->head_block->block_size < dma_cfg->source_data_size) {
		return -EINVAL;
	}

	if (dma_cfg->head_block->block_size % dma_cfg->source_data_size != 0U) {
		return -EINVAL;
	}

	transfer_count = dma_cfg->head_block->block_size / dma_cfg->source_data_size;
	if (transfer_count == 0U || transfer_count > 16384U) {
		return -EINVAL;
	}

	if (dma_cfg->channel_direction != MEMORY_TO_PERIPHERAL &&
	    !dma_npcm_dst_cache_aligned(dma_cfg->head_block->dest_address,
					dma_cfg->head_block->block_size)) {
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

	req_mask = NPCM_PDMA_REQSEL_CHANNEL(channel % NPCM_PDMA_CHANNEL_PER_REQ);
	key = irq_lock();
	NPCM_PDMA_SET_FIELD(pdma->PDMA_REQSEL[channel / NPCM_PDMA_CHANNEL_PER_REQ], req_mask,
			    dma_cfg->dma_slot);
	irq_unlock(key);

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
	if (dma_cfg->channel_direction == PERIPHERAL_TO_MEMORY ||
	    dma_cfg->channel_direction == MEMORY_TO_PERIPHERAL) {
		NPCM_PDMA_SET_FIELD(ctrl, NPCM_PDMA_DSCT_CTL_TXTYPE_SINGLE, 1U);
	}
	NPCM_PDMA_SET_FIELD(ctrl, NPCM_PDMA_DSCT_CTL_OPMODE, NPCM_PDMA_DSCT_CTL_OPMODE_BASIC);

	dsct->CTL = ctrl;
	dsct->SA = dma_cfg->head_block->source_address;
	dsct->DA = dma_cfg->head_block->dest_address;
	dsct->NEXT = 0U;

	cfg->channels[channel].cb = dma_cfg->dma_callback;
	cfg->channels[channel].user_data = dma_cfg->user_data;
	cfg->channels[channel].direction = dma_cfg->channel_direction;
	cfg->channels[channel].src_addr = dma_cfg->head_block->source_address;
	cfg->channels[channel].dst_addr = dma_cfg->head_block->dest_address;
	cfg->channels[channel].block_size = dma_cfg->head_block->block_size;

	return 0;
}

static void dma_npcm_pdma_isr(const struct device *dev)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct pdma_reg *pdma = cfg->reg_base;
	uint32_t status = pdma->PDMA_INTSTS;
	uint32_t inten = pdma->PDMA_INTEN;
	bool handled = false;

	for (uint32_t channel = 0U; channel < cfg->dma_channels; channel++) {
		uint32_t bit = BIT(channel);
		uint32_t abt = pdma->PDMA_ABTSTS & bit;
		uint32_t td = pdma->PDMA_TDSTS & bit;
		uint32_t scat = pdma->PDMA_SCATSTS & bit;
		int callback_status = DMA_STATUS_COMPLETE;

		if ((inten & bit) == 0U || (abt == 0U && td == 0U && scat == 0U)) {
			continue;
		}

		if (abt != 0U) {
			pdma->PDMA_ABTSTS = bit;
			callback_status = -EIO;
		}
		if (td != 0U) {
			pdma->PDMA_TDSTS = bit;
		}
		if (scat != 0U) {
			pdma->PDMA_SCATSTS = bit;
		}

		pdma->PDMA_INTEN &= ~bit;
		pdma->PDMA_CHCTL &= ~bit;
		handled = true;

		if (cfg->channels[channel].direction != MEMORY_TO_PERIPHERAL) {
			(void)dma_npcm_cache_maintain(
				(void *)(uintptr_t)cfg->channels[channel].dst_addr,
				cfg->channels[channel].block_size, NPCM_CACHE_INVD);
		}

		if (cfg->channels[channel].cb != NULL) {
			cfg->channels[channel].cb(dev, cfg->channels[channel].user_data, channel,
						  callback_status);
		}
	}

	if (!handled && status != 0U) {
		LOG_DBG("unknown interrupt, status=0x%x", status);
	}
}

static int dma_npcm_reload(const struct device *dev, uint32_t channel, dma_addr_t src,
			   dma_addr_t dst, size_t size)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct pdma_dsct_reg *dsct;
	uint32_t ctrl;
	uint32_t data_size;
	uint32_t transfer_count;

	if (!dma_npcm_channel_valid(dev, channel)) {
		return -EINVAL;
	}

	dsct = &cfg->reg_base->PDMA_DSCT[channel];
#ifdef CONFIG_DMA_64BIT
	if (src > UINT32_MAX || dst > UINT32_MAX) {
		return -EINVAL;
	}
#endif
	ctrl = dsct->CTL;
	data_size = 1U << FIELD_GET(NPCM_PDMA_DSCT_CTL_TXWIDTH, ctrl);
	if (size == 0U || size % data_size != 0U) {
		return -EINVAL;
	}

	if (src % data_size != 0U || dst % data_size != 0U) {
		return -EINVAL;
	}

	transfer_count = size / data_size;
	if (transfer_count == 0U || transfer_count > 16384U) {
		return -EINVAL;
	}

	if (cfg->channels[channel].direction != MEMORY_TO_PERIPHERAL &&
	    !dma_npcm_dst_cache_aligned(dst, size)) {
		return -EINVAL;
	}

	if ((cfg->reg_base->PDMA_CHCTL & BIT(channel)) != 0U) {
		return -EBUSY;
	}

	NPCM_PDMA_SET_FIELD(ctrl, NPCM_PDMA_DSCT_CTL_TXCNT, transfer_count - 1U);
	NPCM_PDMA_SET_FIELD(ctrl, NPCM_PDMA_DSCT_CTL_OPMODE, NPCM_PDMA_DSCT_CTL_OPMODE_BASIC);

	dsct->SA = src;
	dsct->DA = dst;
	dsct->CTL = ctrl;
	dsct->NEXT = 0U;

	cfg->channels[channel].src_addr = src;
	cfg->channels[channel].dst_addr = dst;
	cfg->channels[channel].block_size = size;

	return 0;
}

static int dma_npcm_start(const struct device *dev, uint32_t channel)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct dma_npcm_channel *channel_data;
	struct pdma_reg *pdma = cfg->reg_base;
	uint32_t key;
	int ret;

	if (!dma_npcm_channel_valid(dev, channel)) {
		return -EINVAL;
	}

	channel_data = &cfg->channels[channel];
	if ((pdma->PDMA_CHCTL & BIT(channel)) != 0U) {
		return -EBUSY;
	}

	if (channel_data->direction == MEMORY_TO_PERIPHERAL) {
		ret = dma_npcm_cache_maintain((void *)(uintptr_t)channel_data->src_addr,
					      channel_data->block_size, NPCM_CACHE_FLUSH);
		if (ret < 0) {
			return ret;
		}
	} else if (channel_data->direction == PERIPHERAL_TO_MEMORY) {
		ret = dma_npcm_cache_maintain((void *)(uintptr_t)channel_data->dst_addr,
					      channel_data->block_size, NPCM_CACHE_FLUSH_INVD);
		if (ret < 0) {
			return ret;
		}
	} else if (channel_data->direction == MEMORY_TO_MEMORY) {
		ret = dma_npcm_cache_maintain((void *)(uintptr_t)channel_data->src_addr,
					      channel_data->block_size, NPCM_CACHE_FLUSH);
		if (ret < 0) {
			return ret;
		}
		ret = dma_npcm_cache_maintain((void *)(uintptr_t)channel_data->dst_addr,
					      channel_data->block_size, NPCM_CACHE_FLUSH_INVD);
		if (ret < 0) {
			return ret;
		}
	}

	key = irq_lock();
	pdma->PDMA_ABTSTS = BIT(channel);
	pdma->PDMA_TDSTS = BIT(channel);
	pdma->PDMA_SCATSTS = BIT(channel);
	pdma->PDMA_INTEN |= BIT(channel);
	pdma->PDMA_CHCTL |= BIT(channel);
	if (channel_data->direction == MEMORY_TO_MEMORY) {
		pdma->PDMA_SWREQ = BIT(channel);
	}
	irq_unlock(key);

	return 0;
}

static int dma_npcm_stop(const struct device *dev, uint32_t channel)
{
	const struct dma_npcm_config *cfg = dev->config;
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
	irq_unlock(key);

	return 0;
}

static int dma_npcm_get_status(const struct device *dev, uint32_t channel, struct dma_status *stat)
{
	const struct dma_npcm_config *cfg = dev->config;
	struct pdma_reg *pdma = cfg->reg_base;
	uint32_t remaining;
	uint32_t width;
	uint32_t ctl;
	uint32_t key;
	bool ch_en;

	if (!dma_npcm_channel_valid(dev, channel)) {
		return -EINVAL;
	}

	if (stat == NULL) {
		return -EINVAL;
	}

	memset(stat, 0, sizeof(*stat));

	key = irq_lock();
	ch_en = (pdma->PDMA_CHCTL & BIT(channel)) != 0U;
	ctl = pdma->PDMA_DSCT[channel].CTL;
	irq_unlock(key);

	/* The hardware clears OPMODE to stop mode when the task finishes. */
	stat->busy = ch_en &&
		     FIELD_GET(NPCM_PDMA_DSCT_CTL_OPMODE, ctl) != NPCM_PDMA_DSCT_CTL_OPMODE_STOP;
	stat->dir = cfg->channels[channel].direction;

	/* TXCNT + 1 cannot express zero items left, so report progress only while busy. */
	if (stat->busy) {
		width = 1U << FIELD_GET(NPCM_PDMA_DSCT_CTL_TXWIDTH, ctl);
		remaining = FIELD_GET(NPCM_PDMA_DSCT_CTL_TXCNT, ctl) + 1U;
		stat->pending_length = remaining * width;
		stat->total_copied = cfg->channels[channel].block_size - stat->pending_length;
	}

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

	if (filter_param != NULL && *requested_channel != (uint32_t)channel) {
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
	data->ctx.atomic = cfg->atomic;

	cfg->irq_config();

	LOG_DBG("Device %s initialized", dev->name);
	return 0;
}

#define NPCM_PDMA_INIT(n)                                                                          \
	static struct dma_npcm_channel dma_npcm_channels_##n[DT_INST_PROP(n, dma_channels)];       \
	ATOMIC_DEFINE(dma_npcm_atomic_##n, DT_INST_PROP(n, dma_channels));                         \
	static struct dma_npcm_data dma_npcm_data_##n;                                             \
	static void dma_npcm_##n##_irq_config(void)                                                \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), dma_npcm_pdma_isr,          \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
	static const struct dma_npcm_config dma_npcm_config_##n = {                                \
		.reg_base = (struct pdma_reg *)DT_INST_REG_ADDR(n),                                \
		.dma_channels = DT_INST_PROP(n, dma_channels),                                     \
		.channels = dma_npcm_channels_##n,                                                 \
		.atomic = dma_npcm_atomic_##n,                                                     \
		.irq_config = dma_npcm_##n##_irq_config,                                           \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, dma_npcm_init, NULL, &dma_npcm_data_##n, &dma_npcm_config_##n,    \
			      PRE_KERNEL_1, CONFIG_DMA_INIT_PRIORITY, &dma_npcm_driver_api);

DT_INST_FOREACH_STATUS_OKAY(NPCM_PDMA_INIT)
