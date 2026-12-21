/*
 * Copyright (c) 2026 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <soc.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/__assert.h>

#define DT_DRV_COMPAT nuvoton_npcx_pdma

LOG_MODULE_REGISTER(dma_npcx_pdma, CONFIG_DMA_LOG_LEVEL);

enum {
	DMA_NPCX_PDMA_ADDR_INCREMENT = 0,
	DMA_NPCX_PDMA_ADDR_FIXED = 3,
};

enum {
	DMA_NPCX_PDMA_CH_PRI_ROUND_ROBIN = 0,
	DMA_NPCX_PDMA_CH_PRI_FIXED = 1,
};

struct dma_npcx_ch_data {
	uint32_t channel_dir;
	void *user_data;
	dma_callback_t callback;
	bool is_software_request;
	uint32_t block_size;
	/* Configured descriptor control value, reused by dma_reload() */
	uint32_t ctl;
	/* Transfer width in bytes, 0 until the channel is configured */
	uint8_t width;
	/* Requested burst count (memory-to-memory only) */
	uint32_t burst_count;
};

/* Device config */
struct dma_npcx_pdma_config {
	/* DMA controller base address */
	struct pdma_reg *reg_base;
	/* DMA request source number supported by the controller */
	uint8_t max_dma_request_num;
	struct npcx_clk_cfg clk_cfg;
	void (*irq_config)(void);
};

struct dma_npcx_pdma_data {
	struct dma_context ctx;
	struct dma_npcx_ch_data *channels;
	/* Serializes CHCTL read-modify-write between channels */
	struct k_spinlock lock;
};

/* Stop a channel and reset its PDMA state; no transfer done follows */
static void dma_npcx_pdma_halt(const struct device *dev, uint32_t channel)
{
	const struct dma_npcx_pdma_config *const config = dev->config;
	struct pdma_reg *const reg_base = config->reg_base;
	struct dma_npcx_pdma_data *const data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	/* Write-only register: plain write, never read-modify-write */
	reg_base->STOP = BIT(channel);
	/* Clear all pending status bits */
	reg_base->TDSTS = BIT(channel);
	reg_base->ABTSTS = BIT(channel);
	reg_base->ALIGNF = BIT(channel);

	/* Toggle CHEN[x] to trigger PDMA CHEN[x] internal reset logic */
	reg_base->CHCTL |= BIT(channel);
	reg_base->CHCTL &= ~BIT(channel);

	k_spin_unlock(&data->lock, key);
}

static void dma_npcx_pdma_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dma_npcx_pdma_config *const config = dev->config;
	struct pdma_reg *const reg_base = config->reg_base;
	struct dma_npcx_pdma_data *const data = dev->data;
	struct dma_npcx_ch_data *channel_data;
	uint32_t ch_mask = BIT_MASK(data->ctx.dma_channels);
	uint32_t intsts = reg_base->INTSTS;
	uint32_t errsts = 0;
	uint32_t tdsts = 0;
	uint32_t channel;
	uint32_t bits;

	if (IS_BIT_SET(intsts, NPCX_PDMA_INTSTS_ABIF)) {
		uint32_t abtsts = reg_base->ABTSTS;

		LOG_ERR("Target abort 0x%08x", abtsts);
		reg_base->ABTSTS = abtsts;
		errsts |= abtsts;
	}

	if (IS_BIT_SET(intsts, NPCX_PDMA_INTSTS_N_ALIGNIF)) {
		uint32_t alignf = reg_base->ALIGNF;

		LOG_ERR("Xfer misaligned 0x%08x", alignf);
		reg_base->ALIGNF = alignf;
		errsts |= alignf;
	}

	/*
	 * A misaligned transfer keeps running and completes later; halt every failed
	 * channel so it reports only the error and stops writing memory.
	 */
	bits = errsts & ch_mask;
	while (bits != 0U) {
		channel = find_lsb_set(bits) - 1U;
		bits &= ~BIT(channel);

		dma_npcx_pdma_halt(dev, channel);
	}

	if (IS_BIT_SET(intsts, NPCX_PDMA_INTSTS_TDIF)) {
		/* Leave the transfer done bits of polled channels (no interrupt) untouched */
		tdsts = reg_base->TDSTS & reg_base->INTEN;
		/*
		 * Clear the handled transfer done bits before the callbacks: a callback may
		 * restart its channel, and that transfer's completion must not be cleared.
		 */
		reg_base->TDSTS = tdsts;
	}

	/* Report each channel once, with an error only if that channel failed */
	bits = (errsts | tdsts) & ch_mask;
	while (bits != 0U) {
		channel = find_lsb_set(bits) - 1U;
		bits &= ~BIT(channel);

		channel_data = &data->channels[channel];

		if (channel_data->callback != NULL) {
			int status = IS_BIT_SET(errsts, channel) ? -EIO : DMA_STATUS_COMPLETE;

			channel_data->callback(dev, channel_data->user_data, channel, status);
		}
	}
}

/*
 * CHEN stays set after a transfer completes until dma_stop(), and TDSTS is cleared by
 * the ISR, so neither shows whether a transfer is in flight. OPMODE returns to stop
 * when the descriptor task completes; dma_stop() clears CHEN but leaves OPMODE.
 */
static bool dma_npcx_pdma_is_chan_busy(struct pdma_reg *const reg_base, uint32_t channel)
{
	return IS_BIT_SET(reg_base->CHCTL, channel) &&
	       GET_FIELD(reg_base->DSCT[channel].CTL, NPCX_PDMA_DSCT_OPMODE) !=
		       NPCX_PDMA_OPMODE_STOP;
}

/* The descriptor TXCOUNT field holds the transfer count minus 1 */
#define DMA_NPCX_PDMA_MAX_TX_CNT BIT(GET_FIELD_SZ(NPCX_PDMA_DSCT_TXCOUNT))

/*
 * BURSIZE field value for a memory-to-memory transfer. The burst count must be a power
 * of 2, at most NPCX_PDMA_MAX_BURST_CNT, and divide the transfer count; otherwise use 1.
 */
static uint32_t dma_npcx_pdma_burst_size(uint32_t burst_count, uint32_t transfer_count)
{
	if (is_power_of_two(burst_count) && (burst_count <= NPCX_PDMA_MAX_BURST_CNT) &&
	    ((transfer_count % burst_count) == 0U)) {
		return 8U - find_lsb_set(burst_count);
	}

	return NPCX_PDMA_BURSTSIZE_1;
}

/* Check one block's addresses and size against the transfer width in bytes */
static int dma_npcx_pdma_check_block(uintptr_t src_addr, uintptr_t dst_addr, uint32_t size,
				     uint32_t width)
{
	if ((src_addr % width) != 0U) {
		LOG_ERR("Src addr 0x%lx unaligned", src_addr);
		return -EINVAL;
	}

	if ((dst_addr % width) != 0U) {
		LOG_ERR("Dst addr 0x%lx unaligned", dst_addr);
		return -EINVAL;
	}

	if ((size == 0U) || ((size % width) != 0U)) {
		LOG_ERR("Bad xfer size %u", size);
		return -EINVAL;
	}

	if ((size / width) > DMA_NPCX_PDMA_MAX_TX_CNT) {
		LOG_ERR("Xfer cnt %u > %lu", size / width, DMA_NPCX_PDMA_MAX_TX_CNT);
		return -EINVAL;
	}

	if (((src_addr + size) > dst_addr) && ((dst_addr + size) > src_addr)) {
		LOG_ERR("Src/dst overlap");
		return -EFAULT;
	}

	return 0;
}

static int dma_set_controller(const struct device *dev, uint32_t channel,
			      struct dma_config *dma_cfg)
{
	const struct dma_npcx_pdma_config *const config = dev->config;
	struct pdma_reg *const reg_base = config->reg_base;
	struct dma_npcx_pdma_data *const data = dev->data;
	struct dma_npcx_ch_data *channel_data = &data->channels[channel];
	uint32_t dsct_set_val = 0;
	uint32_t reqsel_reg_val;
	uint8_t reqsel_reg_idx;
	uint8_t reqsel_reg_offset;
	uint32_t transfer_count;
	k_spinlock_key_t key;

	/* Set property for source address */
	switch (dma_cfg->head_block->source_addr_adj) {
	case DMA_ADDR_ADJ_NO_CHANGE:
		SET_FIELD(dsct_set_val, NPCX_PDMA_DSCT_SAINC, DMA_NPCX_PDMA_ADDR_FIXED);
		break;
	case DMA_ADDR_ADJ_INCREMENT:
		SET_FIELD(dsct_set_val, NPCX_PDMA_DSCT_SAINC, DMA_NPCX_PDMA_ADDR_INCREMENT);
		break;
	case DMA_ADDR_ADJ_DECREMENT:
		__fallthrough;
	default:
		LOG_ERR("Bad src addr adj %d", dma_cfg->head_block->source_addr_adj);
		return -EINVAL;
	}

	/* Set property for destination address */
	switch (dma_cfg->head_block->dest_addr_adj) {
	case DMA_ADDR_ADJ_NO_CHANGE:
		SET_FIELD(dsct_set_val, NPCX_PDMA_DSCT_DAINC, DMA_NPCX_PDMA_ADDR_FIXED);
		break;
	case DMA_ADDR_ADJ_INCREMENT:
		SET_FIELD(dsct_set_val, NPCX_PDMA_DSCT_DAINC, DMA_NPCX_PDMA_ADDR_INCREMENT);
		break;
	case DMA_ADDR_ADJ_DECREMENT:
		__fallthrough;
	default:
		LOG_ERR("Bad dst addr adj %d", dma_cfg->head_block->dest_addr_adj);
		return -EINVAL;
	}

	/* Set Transfer Width Select */
	switch (dma_cfg->source_data_size) {
	case 1:
		SET_FIELD(dsct_set_val, NPCX_PDMA_DSCT_TXWIDTH, NPCX_PDMA_DATA_WIDTH_1B);
		break;
	case 2:
		SET_FIELD(dsct_set_val, NPCX_PDMA_DSCT_TXWIDTH, NPCX_PDMA_DATA_WIDTH_2B);
		break;
	case 4:
		SET_FIELD(dsct_set_val, NPCX_PDMA_DSCT_TXWIDTH, NPCX_PDMA_DATA_WIDTH_4B);
		break;
	default:
		LOG_ERR("Bad width %d", dma_cfg->source_data_size);
		return -ENOTSUP;
	}

	channel_data->block_size = dma_cfg->head_block->block_size;
	channel_data->width = dma_cfg->source_data_size;
	transfer_count = dma_cfg->head_block->block_size / dma_cfg->source_data_size;

	/* DMA request source ID = 0 implies it is a Memory-to-Memory transfer. */
	if (dma_cfg->dma_slot == 0) {
		uint32_t burst_count;
		uint32_t burst_size;

		/* Enable "BURST" request type for Memory-to-Memory transfer. */
		dsct_set_val &= ~BIT(NPCX_PDMA_DSCT_TXTYPE);

		/* BURST_SIZE needs to be DATA_WIDTH * 2 ^ N (N = 0 ~ 7) */
		burst_count = dma_cfg->source_burst_length / dma_cfg->source_data_size;
		burst_size = dma_npcx_pdma_burst_size(burst_count, transfer_count);
		if ((burst_size == NPCX_PDMA_BURSTSIZE_1) && (burst_count != 1U)) {
			LOG_ERR("Bad burst len %d, use 1", dma_cfg->source_burst_length);
		}
		SET_FIELD(dsct_set_val, NPCX_PDMA_DSCT_BURSIZE, burst_size);

		channel_data->burst_count = burst_count;
		channel_data->is_software_request = true;

	} else {
		/*
		 * Set Transfer Type to 1 (single transfer) because Burst transfer can be supported
		 * for Memory-to-Memory transfer only.
		 */
		dsct_set_val |= BIT(NPCX_PDMA_DSCT_TXTYPE);

		channel_data->is_software_request = false;
	}

	/* Set the operation mode to "Basic" */
	SET_FIELD(dsct_set_val, NPCX_PDMA_DSCT_OPMODE, NPCX_PDMA_OPMODE_BASIC);

	/*
	 * TXCOUNT field is zero-based and should be programmed with the actual transfer
	 * count minus 1.
	 */
	SET_FIELD(dsct_set_val, NPCX_PDMA_DSCT_TXCOUNT, transfer_count - 1);
	channel_data->ctl = dsct_set_val;

	/* CHCTL, REQSEL and INTEN are shared by all channels: serialize their read-modify-write */
	key = k_spin_lock(&data->lock);

	/*
	 * CHEN stays set after a completed transfer until dma_stop(). The channel is idle
	 * here (checked by the caller): disable it so writing a new descriptor does not arm
	 * it before dma_start(), which would also read the channel as busy.
	 */
	reg_base->CHCTL &= ~BIT(channel);

	/* Discard status from the previous transfer before enabling its interrupt. */
	reg_base->TDSTS = BIT(channel);
	reg_base->ABTSTS = BIT(channel);
	reg_base->ALIGNF = BIT(channel);

	/* Write final configuration to Description Table Control Register. */
	reg_base->DSCT[channel].CTL = dsct_set_val;

	/* Configure the source and destination address. */
	reg_base->DSCT[channel].SA = dma_cfg->head_block->source_address;
	reg_base->DSCT[channel].DA = dma_cfg->head_block->dest_address;

	/* Set Request ID (dma_slot) */
	reqsel_reg_idx = channel >> 2;
	reqsel_reg_offset = (channel & 0x3) << 3;
	reqsel_reg_val = reg_base->REQSEL[reqsel_reg_idx] & ~(0xFFUL << reqsel_reg_offset);
	reqsel_reg_val |= (dma_cfg->dma_slot << reqsel_reg_offset);
	reg_base->REQSEL[reqsel_reg_idx] = reqsel_reg_val;

	/* Enable/disable interrupt for PDMA transfer done */
	if (dma_cfg->dma_callback != NULL) {
		reg_base->INTEN |= BIT(channel);
	} else {
		reg_base->INTEN &= ~BIT(channel);
	}

	k_spin_unlock(&data->lock, key);

	/* Set the channel priority */
	if (dma_cfg->channel_priority == DMA_NPCX_PDMA_CH_PRI_FIXED) {
		/*
		 * Set channel priority to fixed. Writing 0 has no effect: plain write, never
		 * read-modify-write, which could re-set a bit another channel just cleared.
		 */
		reg_base->PRISET = BIT(channel);
	} else {
		/*
		 * Set channel priority to round-robin.
		 * Set "Fix Priority Clear register" to 1 means change the priority from fix to
		 * round-robin. Write-only register: plain write, never read-modify-write.
		 */
		reg_base->PRICLR = BIT(channel);
	}

	return 0;
}

static int dma_npcx_pdma_configure(const struct device *dev, uint32_t channel,
				   struct dma_config *dma_cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dma_npcx_pdma_config *const config = dev->config;
	struct dma_npcx_pdma_data *const data = dev->data;
	struct pdma_reg *reg_base = config->reg_base;
	struct dma_npcx_ch_data *channel_data;
	struct dma_block_config *head_block = dma_cfg->head_block;
	int ret;

	/* Check channel is valid */
	if (channel >= data->ctx.dma_channels) {
		LOG_ERR("Bad ch %d", channel);
		return -EINVAL;
	}

	if (head_block == NULL) {
		LOG_ERR("No block");
		return -EINVAL;
	}

	/* Only one block per transfer: no scatter-gather and no cyclic mode */
	if ((dma_cfg->block_count > 1U) || (dma_cfg->cyclic != 0U)) {
		LOG_ERR("No multi-block/cyclic (blk cnt %u)", dma_cfg->block_count);
		return -ENOTSUP;
	}

	if (dma_cfg->dma_slot >= config->max_dma_request_num) {
		LOG_ERR("Bad slot %d", dma_cfg->dma_slot);
		return -EINVAL;
	}

	if (dma_npcx_pdma_is_chan_busy(reg_base, channel)) {
		return -EBUSY;
	}

	channel_data = &data->channels[channel];

	if (dma_cfg->source_data_size != dma_cfg->dest_data_size) {
		LOG_ERR("Src/dst width mismatch");
		return -EINVAL;
	}

	/* Validate the width before it is used as a divisor below */
	if ((dma_cfg->source_data_size != 1U) && (dma_cfg->source_data_size != 2U) &&
	    (dma_cfg->source_data_size != 4U)) {
		LOG_ERR("Bad width %d", dma_cfg->source_data_size);
		return -ENOTSUP;
	}

	ret = dma_npcx_pdma_check_block(head_block->source_address, head_block->dest_address,
					head_block->block_size, dma_cfg->source_data_size);
	if (ret != 0) {
		return ret;
	}

	channel_data->channel_dir = dma_cfg->channel_direction;
	channel_data->callback = dma_cfg->dma_callback;
	channel_data->user_data = dma_cfg->user_data;

	return dma_set_controller(dev, channel, dma_cfg);
}

/*
 * Reuse the channel's last dma_config() settings with a new source, destination and size.
 * The transfer starts with dma_start().
 */
static int dma_npcx_pdma_reload(const struct device *dev, uint32_t channel, uint32_t src,
				uint32_t dst, size_t size)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dma_npcx_pdma_config *const config = dev->config;
	struct pdma_reg *const reg_base = config->reg_base;
	struct dma_npcx_pdma_data *const data = dev->data;
	struct dma_npcx_ch_data *channel_data;
	uint32_t transfer_count;
	k_spinlock_key_t key;
	uint32_t ctl;
	int ret;

	if (channel >= data->ctx.dma_channels) {
		LOG_ERR("Bad ch %d", channel);
		return -EINVAL;
	}

	channel_data = &data->channels[channel];
	if (channel_data->width == 0U) {
		LOG_ERR("Ch %d not configured", channel);
		return -EINVAL;
	}

	ret = dma_npcx_pdma_check_block(src, dst, size, channel_data->width);
	if (ret != 0) {
		return ret;
	}

	transfer_count = size / channel_data->width;
	ctl = channel_data->ctl;
	SET_FIELD(ctl, NPCX_PDMA_DSCT_TXCOUNT, transfer_count - 1U);
	if (channel_data->is_software_request) {
		SET_FIELD(ctl, NPCX_PDMA_DSCT_BURSIZE,
			  dma_npcx_pdma_burst_size(channel_data->burst_count, transfer_count));
	}

	key = k_spin_lock(&data->lock);

	if (dma_npcx_pdma_is_chan_busy(reg_base, channel)) {
		ret = -EBUSY;
		goto unlock;
	}

	/* As in dma_config(): do not arm the channel while writing its descriptor */
	reg_base->CHCTL &= ~BIT(channel);
	reg_base->DSCT[channel].CTL = ctl;
	reg_base->DSCT[channel].SA = src;
	reg_base->DSCT[channel].DA = dst;
	channel_data->block_size = size;

unlock:
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int dma_npcx_pdma_start(const struct device *dev, uint32_t channel)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dma_npcx_pdma_config *const config = dev->config;
	struct pdma_reg *const reg_base = config->reg_base;
	struct dma_npcx_pdma_data *const data = dev->data;
	struct dma_npcx_ch_data *channel_data;
	k_spinlock_key_t key;
	int ret = 0;

	if (channel >= data->ctx.dma_channels) {
		LOG_ERR("Bad ch %d", channel);
		return -EINVAL;
	}

	channel_data = &data->channels[channel];

	key = k_spin_lock(&data->lock);

	/* Check there is no PDMA transaction */
	if (dma_npcx_pdma_is_chan_busy(reg_base, channel)) {
		ret = -EBUSY;
		goto unlock;
	}

	/* Enable PDMA operation */
	reg_base->CHCTL |= BIT(channel);

	/* Software triggered PDMA request */
	if (channel_data->is_software_request) {
		/* Write-only register: plain write, never read-modify-write */
		reg_base->SWREQ = BIT(channel);
	}

unlock:
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int dma_npcx_pdma_stop(const struct device *dev, uint32_t channel)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct dma_npcx_pdma_data *const data = dev->data;

	if (channel >= data->ctx.dma_channels) {
		LOG_ERR("Bad ch %d", channel);
		return -EINVAL;
	}

	dma_npcx_pdma_halt(dev, channel);

	return 0;
}

/*
 * Called by dma_release_channel(): disable the channel interrupt and drop the callback so
 * the previous owner is never called back. It does not stop the channel; callers stop it
 * with dma_stop() before releasing it.
 */
static void dma_npcx_pdma_chan_release(const struct device *dev, uint32_t channel)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dma_npcx_pdma_config *const config = dev->config;
	struct dma_npcx_pdma_data *const data = dev->data;
	k_spinlock_key_t key;

	if (channel >= data->ctx.dma_channels) {
		return;
	}

	key = k_spin_lock(&data->lock);
	config->reg_base->INTEN &= ~BIT(channel);
	data->channels[channel].callback = NULL;
	data->channels[channel].user_data = NULL;
	k_spin_unlock(&data->lock, key);
}

static uint8_t dma_npcx_pdma_map_bus_width(struct pdma_reg *const reg_base, uint32_t channel)
{
	uint8_t reg_data_width = GET_FIELD(reg_base->DSCT[channel].CTL, NPCX_PDMA_DSCT_TXWIDTH);

	switch (reg_data_width) {
	case NPCX_PDMA_DATA_WIDTH_1B:
		return 1;
	case NPCX_PDMA_DATA_WIDTH_2B:
		return 2;
	case NPCX_PDMA_DATA_WIDTH_4B:
		return 4;
	default:
		return 0;
	}
}

static int dma_npcx_pdma_get_status(const struct device *dev, uint32_t channel,
				    struct dma_status *status)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dma_npcx_pdma_config *const config = dev->config;
	struct dma_npcx_pdma_data *const data = dev->data;
	struct dma_npcx_ch_data *channel_data;
	struct pdma_reg *reg_base = config->reg_base;
	uint32_t bus_width;

	if (channel >= data->ctx.dma_channels) {
		LOG_ERR("Bad ch %d", channel);
		return -EINVAL;
	}

	channel_data = &data->channels[channel];
	bus_width = dma_npcx_pdma_map_bus_width(reg_base, channel);

	status->dir = channel_data->channel_dir;

	status->busy = dma_npcx_pdma_is_chan_busy(reg_base, channel);

	if (status->busy) {
		uint32_t pending_cnt, pending_length;

		pending_cnt = GET_FIELD(reg_base->DSCT[channel].CTL, NPCX_PDMA_DSCT_TXCOUNT) + 1;
		pending_length = pending_cnt * bus_width;

		status->pending_length = pending_length;
		status->total_copied = channel_data->block_size - pending_length;
	} else {
		status->pending_length = 0;
		status->total_copied = channel_data->block_size;
	}

	return 0;
}

/* This API is called by dma_request_channel API */
static bool dma_npcx_pdma_channel_filter(const struct device *dev, int chan_id, void *param)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct dma_npcx_pdma_data *const data = dev->data;

	if (chan_id >= data->ctx.dma_channels) {
		LOG_ERR("Bad ch %d", chan_id);
		return false;
	}

	/*
	 * If no specific channel is requested, allow any available channel
	 * Otherwise, make sure the requested channel and candidate channel match.
	 */
	if ((param != NULL) && (*(uint32_t *)param != chan_id)) {
		return false;
	}

	return true;
}

static int dma_npcx_pdma_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct dma_npcx_pdma_config *const config = dev->config;
	const struct device *const clk_dev = DEVICE_DT_GET(NPCX_CLK_CTRL_NODE);
	int ret;

	if (!device_is_ready(clk_dev)) {
		LOG_ERR_DEVICE_NOT_READY(clk_dev);
		return -ENODEV;
	}

	ret = clock_control_on(clk_dev, (clock_control_subsys_t)&config->clk_cfg);
	if (ret < 0) {
		LOG_ERR("Clock on err %d", ret);
		return ret;
	}

	/* Configure DMA interrupt and enable it */
	config->irq_config();

	return 0;
}

static DEVICE_API(dma, dma_npcx_pdma_driver_api) = {
	.config = dma_npcx_pdma_configure,
	.reload = dma_npcx_pdma_reload,
	.start = dma_npcx_pdma_start,
	.stop = dma_npcx_pdma_stop,
	.get_status = dma_npcx_pdma_get_status,
	.chan_filter = dma_npcx_pdma_channel_filter,
	.chan_release = dma_npcx_pdma_chan_release,
};

#define DMA_NPCX_PDMA_INIT(n)                                                                      \
	static void dma_npcx_##n##_irq_config(void)                                                \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), dma_npcx_pdma_isr,          \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
	static struct dma_npcx_ch_data dma_npcx_##n##_channels[DT_INST_PROP(n, dma_channels)];     \
	ATOMIC_DEFINE(dma_npcx_ch_atomic_##n, DT_INST_PROP(n, dma_channels));                      \
	static struct dma_npcx_pdma_data dma_npcx_pdma_data_##n = {                                \
		.ctx.magic = DMA_MAGIC,                                                            \
		.ctx.dma_channels = DT_INST_PROP(n, dma_channels),                                 \
		.ctx.atomic = dma_npcx_ch_atomic_##n,                                              \
		.channels = dma_npcx_##n##_channels,                                               \
	};                                                                                         \
	static const struct dma_npcx_pdma_config npcx_pdma_config_##n = {                          \
		.reg_base = (struct pdma_reg *)DT_INST_REG_ADDR(n),                                \
		.max_dma_request_num = DT_INST_PROP(n, dma_requests),                              \
		.clk_cfg = NPCX_DT_CLK_CFG_ITEM(n),                                                \
		.irq_config = dma_npcx_##n##_irq_config,                                           \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, dma_npcx_pdma_init, NULL, &dma_npcx_pdma_data_##n,                \
			      &npcx_pdma_config_##n, PRE_KERNEL_1, CONFIG_DMA_INIT_PRIORITY,       \
			      &dma_npcx_pdma_driver_api);

DT_INST_FOREACH_STATUS_OKAY(DMA_NPCX_PDMA_INIT)
