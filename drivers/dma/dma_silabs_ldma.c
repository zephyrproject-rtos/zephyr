/*
 * Copyright (c) 2024 Silicon Laboratories Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/clock_control_silabs.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_silabs_ldma.h>
#include <zephyr/logging/log.h>
#include <zephyr/irq.h>

#include <sl_device_peripheral.h>
#include <sl_dma_manager.h>
#include <sl_hal_ldma.h>

#define DT_DRV_COMPAT silabs_ldma

LOG_MODULE_REGISTER(silabs_dma, CONFIG_DMA_LOG_LEVEL);

#if (_LDMA_IPVERSION_RESETVALUE == 0x00000000UL)
#define LDMA_REQUEST_STICKY 1
#endif

struct dma_silabs_desc {
	sl_hal_ldma_descriptor_t hw; /* Hardware descriptor */
	uint32_t block_tail_bytes;   /* 0 if the first desc, else remaining bytes in the block */
};

BUILD_ASSERT(offsetof(struct dma_silabs_desc, hw) == 0);

struct dma_silabs_channel {
	enum dma_channel_direction dir;
	uint32_t complete_callback_en;
	atomic_t busy;
	void *user_data;
	dma_callback_t cb;
	dma_callback_t error_cb;
	sl_hal_ldma_transfer_init_t xfer_config;
	sl_hal_ldma_descriptor_t *desc;
	/* Pending length while the channel isn't running */
	uint32_t pending_bytes;
};

struct dma_silabs_config {
	struct sl_dma_handle *handle;
	LDMA_TypeDef *ldma;
	void (*config)(const struct device *dev);
	const struct device *clock_dev;
	const struct silabs_clock_control_cmu_config clock_cfg;
	const struct silabs_clock_control_cmu_config clock_cfg_xbar;
};

struct dma_silabs_data {
	struct dma_context dma_ctx;
	struct dma_silabs_channel *dma_chan_table;
	struct k_mem_slab *dma_desc_pool;
	struct k_spinlock lock;
};

static int dma_silabs_get_blocksize(uint32_t src_blen, uint32_t dst_blen, uint32_t src_dsize)
{
	const static struct {
		int native;
		int efr;
	} ldma_blocksize_map[] = {
		{ 0x0001, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_1 },
		{ 0x0002, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_2 },
		{ 0x0003, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_3 },
		{ 0x0004, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_4 },
		{ 0x0006, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_6 },
		{ 0x0008, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_8 },
		{ 0x0010, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_16 },
		{ 0x0020, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_32 },
		{ 0x0040, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_64 },
		{ 0x0080, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_128 },
		{ 0x0100, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_256 },
		{ 0x0200, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_512 },
		{ 0x0400, SL_HAL_LDMA_CTRL_BLOCK_SIZE_UNIT_1024 }
	};
	uint32_t arb_unit;

	if (src_blen != dst_blen) {
		LOG_ERR("Source burst length (%u) and destination burst length(%u) must be equal",
			src_blen, dst_blen);
		return -ENOTSUP;
	}

	if (src_blen % src_dsize) {
		LOG_ERR("burst length (%u) and data size (%u) mismatch", src_blen, dst_blen);
		return -EINVAL;
	}

	arb_unit = src_blen / src_dsize;

	for (int i = 0; i < ARRAY_SIZE(ldma_blocksize_map); i++) {
		if (ldma_blocksize_map[i].native == arb_unit) {
			return ldma_blocksize_map[i].efr;
		}
	}
	return -EINVAL;
}

static int32_t dma_silabs_desc_offset(uint16_t addr_adj, uint32_t bytes)
{
	switch (addr_adj) {
	case DMA_ADDR_ADJ_INCREMENT:
		return bytes;
	case DMA_ADDR_ADJ_DECREMENT:
		return -(int32_t)bytes;
	default:
		return 0;
	}
}

static void dma_silabs_block_to_descriptor(struct dma_config *config,
					   struct dma_block_config *block,
					   sl_hal_ldma_descriptor_t *desc, int *offset,
					   bool done_ifs)
{
	int src_size = config->source_data_size;
	int loc_offset = *offset;
	int xfer_count = (block->block_size - loc_offset * src_size) / src_size;

	memset(desc, 0, sizeof(*desc));
	CONTAINER_OF(desc, struct dma_silabs_desc, hw)->block_tail_bytes =
		loc_offset != 0 ? (uint32_t)(xfer_count * src_size) : 0U;

	if (config->channel_direction == MEMORY_TO_MEMORY) {
		desc->xfer.struct_req = 1;
	}

	desc->xfer.size = LOG2(src_size);

	if (xfer_count > SL_HAL_LDMA_DESCRIPTOR_MAX_XFER_SIZE) {
		desc->xfer.xfer_count = SL_HAL_LDMA_DESCRIPTOR_MAX_XFER_SIZE - 1;
		*offset = loc_offset + SL_HAL_LDMA_DESCRIPTOR_MAX_XFER_SIZE;
	} else {
		desc->xfer.xfer_count = xfer_count - 1;
		*offset = 0;
		desc->xfer.done_ifs = done_ifs;
	}

	/* Warning : High LDMA block size (high burst) means a large transfer
	 *           without LDMA controller re-arbitration.
	 */
	desc->xfer.block_size = dma_silabs_get_blocksize(config->source_burst_length,
							 config->dest_burst_length, src_size);

	if (config->channel_direction == PERIPHERAL_TO_MEMORY ||
	    config->channel_direction == MEMORY_TO_PERIPHERAL) {
		if (block->flow_control_mode) {
			desc->xfer.req_mode = SL_HAL_LDMA_CTRL_REQ_MODE_ALL;
		} else {
			desc->xfer.req_mode = SL_HAL_LDMA_CTRL_REQ_MODE_BLOCK;
		}
	} else {
		desc->xfer.req_mode = SL_HAL_LDMA_CTRL_REQ_MODE_ALL;
	}

	if (block->source_addr_adj == DMA_ADDR_ADJ_NO_CHANGE) {
		desc->xfer.src_inc = SL_HAL_LDMA_CTRL_SRC_INC_NONE;
	} else {
		desc->xfer.src_inc = SL_HAL_LDMA_CTRL_SRC_INC_ONE;
	}

	if (block->dest_addr_adj == DMA_ADDR_ADJ_NO_CHANGE) {
		desc->xfer.dst_inc = SL_HAL_LDMA_CTRL_DST_INC_NONE;
	} else {
		desc->xfer.dst_inc = SL_HAL_LDMA_CTRL_DST_INC_ONE;
	}

	desc->xfer.src_addr_mode = SL_HAL_LDMA_CTRL_SRC_ADDR_MODE_ABS;
	desc->xfer.dst_addr_mode = SL_HAL_LDMA_CTRL_DST_ADDR_MODE_ABS;

	desc->xfer.src_addr = block->source_address +
			      dma_silabs_desc_offset(block->source_addr_adj, loc_offset * src_size);
	desc->xfer.dst_addr = block->dest_address +
			      dma_silabs_desc_offset(block->dest_addr_adj, loc_offset * src_size);
}

static int dma_silabs_check_config(struct dma_config *config)
{
	if (config->head_block == NULL) {
		return -EINVAL;
	}

	if (config->source_data_size != config->dest_data_size) {
		LOG_ERR("Source data size(%u) and destination data size(%u) must be equal",
			config->source_data_size, config->dest_data_size);
		return -ENOTSUP;
	}

	/* The LDMA moves BYTE, HALFWORD and WORD units only. */
	if (config->source_data_size != 1 && config->source_data_size != 2 &&
	    config->source_data_size != 4) {
		return -ENOTSUP;
	}

	if (dma_silabs_get_blocksize(config->source_burst_length, config->dest_burst_length,
				     config->source_data_size) < 0) {
		return -EINVAL;
	}

	return 0;
}

static bool dma_silabs_adj_matches_sign(uint16_t addr_adj, bool negative)
{
	if (addr_adj == DMA_ADDR_ADJ_NO_CHANGE) {
		return true;
	}

	return (addr_adj == DMA_ADDR_ADJ_DECREMENT) == negative;
}

static int dma_silabs_check_block(struct dma_config *config, struct dma_silabs_channel *chan_conf,
				  struct dma_block_config *block)
{
	const sl_hal_ldma_transfer_init_t *xfer = &chan_conf->xfer_config;

	if (block->dest_scatter_count != 0U || block->source_gather_count != 0U ||
	    block->source_gather_interval != 0U || block->dest_scatter_interval != 0U ||
	    block->dest_reload_en != 0U || block->source_reload_en != 0U) {
		return -ENOTSUP;
	}

	/* The LDMA moves whole units, at least one. */
	if (block->block_size == 0U || block->block_size % config->source_data_size != 0U) {
		return -EINVAL;
	}

	if (block->source_addr_adj > DMA_ADDR_ADJ_NO_CHANGE ||
	    block->dest_addr_adj > DMA_ADDR_ADJ_NO_CHANGE) {
		return -EINVAL;
	}

	/* The sign of source/destination address changes must be the same for all blocks */
	if (!dma_silabs_adj_matches_sign(block->source_addr_adj,
					 xfer->src_inc_sign == SL_HAL_LDMA_CFG_SRC_INC_SIGN_NEG) ||
	    !dma_silabs_adj_matches_sign(block->dest_addr_adj,
					 xfer->dst_inc_sign == SL_HAL_LDMA_CFG_DST_INC_SIGN_NEG)) {
		return -ENOTSUP;
	}

	if ((block->source_gather_en != 0U || block->dest_scatter_en != 0U) &&
	    config->block_count == 1U) {
		LOG_WRN("DMA scatter-gather enabled but there is only one descriptor configured");
	}
	if (block->source_address == 0) {
		LOG_WRN("source_buffer address is null.");
	}
	if (block->dest_address == 0) {
		LOG_WRN("dest_buffer address is null.");
	}

	return 0;
}

static void dma_silabs_release_descriptor(struct dma_silabs_data *data,
					  sl_hal_ldma_descriptor_t **list)
{
	sl_hal_ldma_descriptor_t *head_desc, *next_desc;
	sl_hal_ldma_descriptor_t *desc = *list;

	*list = NULL;
	head_desc = desc;
	while (desc) {
		next_desc = SL_HAL_LDMA_DESCRIPTOR_LINKABS_LINKADDR_TO_ADDR(desc->xfer.link_addr);
		k_mem_slab_free(data->dma_desc_pool,
				CONTAINER_OF(desc, struct dma_silabs_desc, hw));
		desc = next_desc;
		/* Protection against descriptor loop*/
		if (desc == head_desc) {
			break;
		}
	}
}

static int dma_silabs_configure_descriptor(struct dma_config *config, struct dma_silabs_data *data,
					   struct dma_silabs_channel *chan_conf)
{
	struct dma_block_config *head_block = config->head_block;
	struct dma_block_config *block = config->head_block;
	sl_hal_ldma_descriptor_t *desc, *prev_desc;
	struct dma_silabs_desc *entry;
	int ret, offset;

	/* Descriptors configuration
	 * block refers to user configured block (dma_block_config structure from dma.h)
	 * desc refers to driver configured block (sl_hal_ldma_descriptor_t structure from silabs
	 * hal)
	 */
	prev_desc = NULL;
	offset = 0;
	while (block) {
		/* Each block is checked before its first descriptor. */
		if (offset == 0) {
			ret = dma_silabs_check_block(config, chan_conf, block);
			if (ret != 0) {
				goto err;
			}
		}

		ret = k_mem_slab_alloc(data->dma_desc_pool, (void **)&entry, K_NO_WAIT);
		if (ret != 0) {
			goto err;
		}
		desc = &entry->hw;

		dma_silabs_block_to_descriptor(config, block, desc, &offset,
					       config->complete_callback_en != 0U);

		if (!prev_desc) {
			chan_conf->desc = desc;
		} else {
			prev_desc->xfer.link_addr =
				SL_HAL_LDMA_DESCRIPTOR_LINKABS_ADDR_TO_LINKADDR(desc);
			prev_desc->xfer.link_mode = SL_HAL_LDMA_LINK_MODE_ABS;
			prev_desc->xfer.link = 1;
		}

		prev_desc = desc;
		if (!offset) {
			block = block->next_block;
			if (block == head_block || (block == NULL && config->cyclic != 0U)) {
				block = NULL;
				prev_desc->xfer.link_addr =
					SL_HAL_LDMA_DESCRIPTOR_LINKABS_ADDR_TO_LINKADDR(
						chan_conf->desc);
				prev_desc->xfer.link_mode = SL_HAL_LDMA_LINK_MODE_ABS;
				prev_desc->xfer.link = 1;
			}
		}
	}

	return 0;
err:
	/* Free all eventually allocated descriptor */
	dma_silabs_release_descriptor(data, &chan_conf->desc);

	return ret;
}

static inline bool dma_silabs_desc_loaded(LDMA_TypeDef *ldma, uint32_t channel,
					  sl_hal_ldma_descriptor_t *head)
{
	/* LINK register can only hold the head pointer with the LINK bit clear before first load */
	return ldma->CH[channel].LINK != (uintptr_t)head;
}

/* Bytes of a descriptor's units, plus the rest of its block in the descriptor it links to */
static uint32_t dma_silabs_xfer_bytes(uint32_t xfer_count, uint32_t size,
				      const sl_hal_ldma_descriptor_t *next)
{
	uint32_t bytes = (xfer_count + 1) << size;

	if (next != NULL) {
		bytes += CONTAINER_OF(next, struct dma_silabs_desc, hw)->block_tail_bytes;
	}

	return bytes;
}

static uint32_t dma_silabs_remaining_bytes(LDMA_TypeDef *ldma, uint32_t channel)
{
	sl_hal_ldma_descriptor_t *next = NULL;
	uint32_t ctrl, link;

	do {
		link = ldma->CH[channel].LINK;
		ctrl = ldma->CH[channel].CTRL;
	} while (link != ldma->CH[channel].LINK);

	/* A pending interrupt means the block is complete */
	if (((ldma->CHDONE | ldma->IF) & BIT(channel)) != 0U) {
		return 0;
	}

	if ((link & LDMA_CH_LINK_LINK) != 0U) {
		next = (sl_hal_ldma_descriptor_t *)(link & _LDMA_CH_LINK_LINKADDR_MASK);
	}

	return dma_silabs_xfer_bytes(FIELD_GET(_LDMA_CH_CTRL_XFERCNT_MASK, ctrl),
				     FIELD_GET(_LDMA_CH_CTRL_SIZE_MASK, ctrl), next);
}

static uint32_t dma_silabs_block_bytes(const sl_hal_ldma_descriptor_t *desc)
{
	sl_hal_ldma_descriptor_t *next = NULL;

	if (desc->xfer.link != 0U) {
		next = SL_HAL_LDMA_DESCRIPTOR_LINKABS_LINKADDR_TO_ADDR(desc->xfer.link_addr);
	}

	return dma_silabs_xfer_bytes(desc->xfer.xfer_count, desc->xfer.size, next);
}

static void dma_silabs_start_channel(LDMA_TypeDef *ldma, uint32_t channel,
				     struct dma_silabs_channel *chan,
				     sl_hal_ldma_descriptor_t *desc)
{
	sl_hal_ldma_init_transfer(ldma, channel, &chan->xfer_config, desc);
	sl_hal_ldma_clear_interrupts(ldma, BIT(channel));
	sl_hal_ldma_enable_interrupts(ldma, BIT(channel) | LDMA_IEN_ERROR);
	sl_hal_ldma_start_transfer(ldma, channel);
	chan->pending_bytes = dma_silabs_block_bytes(desc);
}

static void dma_silabs_irq_handler(const struct device *dev, uint32_t id)
{
	const struct dma_silabs_config *config = dev->config;
	struct dma_silabs_data *data = dev->data;
	struct dma_silabs_channel *chan;
	uint32_t pending, chnum, error_mask, error_chnum;

	pending = sl_hal_ldma_get_enabled_pending_interrupts(config->ldma);
#if defined(LDMA_IF_ERROR)
	error_mask = LDMA_IF_ERROR;
	error_chnum = FIELD_GET(_LDMA_STATUS_CHERROR_MASK, sl_hal_ldma_get_status(config->ldma));
#endif

	for (chnum = 0; chnum < data->dma_ctx.dma_channels; chnum++) {
		chan = &data->dma_chan_table[chnum];
#if !defined(LDMA_IF_ERROR)
		error_mask = BIT(_LDMA_IF_ERROR0_SHIFT + chnum);
		error_chnum = chnum;
#endif

		if ((pending & error_mask) && (error_chnum == chnum)) {
			K_SPINLOCK(&data->lock) {
				sl_hal_ldma_stop_transfer(config->ldma, chnum);
				chan->pending_bytes =
					dma_silabs_remaining_bytes(config->ldma, chnum);
				sl_hal_ldma_clear_interrupts(config->ldma, error_mask | BIT(chnum));
				atomic_clear(&chan->busy);
			}
			if (chan->error_cb) {
				chan->error_cb(dev, chan->user_data, chnum, -EIO);
			}
		} else if (pending & BIT(chnum)) {
			k_spinlock_key_t key;
			bool report = false;
			bool done = false;

			/* A start(), stop() or append() from a higher priority interrupt must not
			 * come between the read of `done` and the update of `chan->busy`.
			 */
			key = k_spin_lock(&data->lock);

			/* A stop() from a higher priority interrupt can have ended the transfer */
			if ((sl_hal_ldma_get_enabled_pending_interrupts(config->ldma) &
			     BIT(chnum)) != 0U) {
				sl_hal_ldma_clear_interrupts(config->ldma, BIT(chnum));
				done = sl_hal_ldma_transfer_is_done(config->ldma, chnum);

				/* The transfer is done but a new descriptor was appended, restart
				 * the channel.
				 */
				if (done && (config->ldma->CH[chnum].LINK &
					     _LDMA_CH_LINK_LINK_MASK) != 0U) {
					dma_silabs_start_channel(config->ldma, chnum, chan,
								 chan->desc);
					done = false;
				}

				if (done) {
					report = atomic_clear(&chan->busy) != 0;
					chan->pending_bytes = 0;
				} else {
					report = true;
				}
			}

			k_spin_unlock(&data->lock, key);

			if (!report || chan->cb == NULL) {
				continue;
			}
			/* Only one callback is emitted no matter how many blocks were completed:
			 * the complete callback if the transfer ended, else the block callback.
			 */
			if (done) {
				chan->cb(dev, chan->user_data, chnum, DMA_STATUS_COMPLETE);
			} else if (chan->complete_callback_en != 0U) {
				chan->cb(dev, chan->user_data, chnum, DMA_STATUS_BLOCK);
			} else {
				/* No callback configured */
			}
		}
	}
}

static int dma_silabs_configure(const struct device *dev, uint32_t channel,
				struct dma_config *config)
{
	const struct dma_silabs_config *cfg = dev->config;
	struct dma_silabs_data *data = dev->data;
	sl_hal_ldma_transfer_init_t *xfer_config;
	struct dma_silabs_channel *chan_conf;
	int ret;

	if (channel >= data->dma_ctx.dma_channels) {
		return -EINVAL;
	}

	chan_conf = &data->dma_chan_table[channel];
	xfer_config = &chan_conf->xfer_config;

	if (!config) {
		return -EINVAL;
	}

	if (atomic_get(&chan_conf->busy)) {
		LOG_ERR("DMA channel %u is busy", channel);
		return -EBUSY;
	}

	/* Release previously owned descriptor for this channel*/
	dma_silabs_release_descriptor(data, &chan_conf->desc);

	ret = dma_silabs_check_config(config);
	if (ret != 0) {
		return ret;
	}

	if (config->source_handshake || config->dest_handshake || config->source_chaining_en ||
	    config->dest_chaining_en || config->linked_channel) {
		return -ENOTSUP;
	}

	sl_hal_ldma_stop_transfer(cfg->ldma, channel);

	chan_conf->user_data = config->user_data;
	chan_conf->cb = config->dma_callback;
	chan_conf->error_cb = config->error_callback_dis ? NULL : config->dma_callback;
	chan_conf->dir = config->channel_direction;
	chan_conf->complete_callback_en = config->complete_callback_en;

	memset(xfer_config, 0, sizeof(*xfer_config));

	switch (config->channel_direction) {
	case MEMORY_TO_MEMORY:
		break;
	case PERIPHERAL_TO_MEMORY:
	case MEMORY_TO_PERIPHERAL:
		xfer_config->request_sel = SILABS_LDMA_SLOT_TO_REQSEL(config->dma_slot);
		break;
	case PERIPHERAL_TO_PERIPHERAL:
	case HOST_TO_MEMORY:
	case MEMORY_TO_HOST:
	default:
		return -ENOTSUP;
	}

	/* Directly transform channel_priority into efr priority */
	if (config->channel_priority < SL_HAL_LDMA_CFG_ARBSLOTS_ONE ||
	    config->channel_priority > SL_HAL_LDMA_CFG_ARBSLOTS_EIGHT) {
		return -EINVAL;
	}
	xfer_config->arb_slots = config->channel_priority;

	switch (config->head_block->source_addr_adj) {
	case DMA_ADDR_ADJ_INCREMENT:
		xfer_config->src_inc_sign = SL_HAL_LDMA_CFG_SRC_INC_SIGN_POS;
		break;
	case DMA_ADDR_ADJ_DECREMENT:
		xfer_config->src_inc_sign = SL_HAL_LDMA_CFG_SRC_INC_SIGN_NEG;
		break;
	case DMA_ADDR_ADJ_NO_CHANGE:
		xfer_config->src_inc_sign = SL_HAL_LDMA_CFG_SRC_INC_SIGN_POS;
		break;
	default:
		LOG_ERR("Addr Adjustment error %d", config->head_block->source_addr_adj);
		break;
	}

	switch (config->head_block->dest_addr_adj) {
	case DMA_ADDR_ADJ_INCREMENT:
		xfer_config->dst_inc_sign = SL_HAL_LDMA_CFG_DST_INC_SIGN_POS;
		break;
	case DMA_ADDR_ADJ_DECREMENT:
		xfer_config->dst_inc_sign = SL_HAL_LDMA_CFG_DST_INC_SIGN_NEG;
		break;
	case DMA_ADDR_ADJ_NO_CHANGE:
		xfer_config->dst_inc_sign = SL_HAL_LDMA_CFG_DST_INC_SIGN_POS;
		break;
	default:
		break;
	}

	ret = dma_silabs_configure_descriptor(config, data, chan_conf);
	if (ret) {
		return ret;
	}

	chan_conf->pending_bytes = dma_silabs_block_bytes(chan_conf->desc);
	atomic_set_bit(data->dma_ctx.atomic, channel);

	return 0;
}

static int dma_silabs_start(const struct device *dev, uint32_t channel)
{
	const struct dma_silabs_config *config = dev->config;
	struct dma_silabs_data *data = dev->data;
	struct dma_silabs_channel *chan;

	if (channel >= data->dma_ctx.dma_channels) {
		return -EINVAL;
	}

	chan = &data->dma_chan_table[channel];

	if (chan->desc == NULL) {
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		atomic_set(&chan->busy, 1);
		dma_silabs_start_channel(config->ldma, channel, chan, chan->desc);
	}

	return 0;
}

static void dma_silabs_clear_channel(LDMA_TypeDef *ldma, uint32_t channel, bool busy)
{
	ldma->CH[channel].CTRL = 0;
	ldma->CH[channel].LINK = 0;

	if (IS_ENABLED(LDMA_REQUEST_STICKY) && busy) {
		/* If a REQMODE ALL transfer is stopped mid transfer, its request stays active and
		 * the next descriptor the channel loads runs with it. Clear it while the channel
		 * waits for the LDMA, or let the channel move its last unit to a scratch word.
		 */
		static uint32_t stop_word;

		ldma->CH[channel].SRC = (uint32_t)&stop_word;
		ldma->CH[channel].DST = (uint32_t)&stop_word;
		ldma->REQCLEAR = BIT(channel);
		sl_hal_ldma_enable_channel(ldma, channel);
		sl_hal_ldma_disable_channel(ldma, channel);

		while (sl_hal_ldma_channel_is_active(ldma, channel)) {
		}
	}

	ldma->CHDONE_CLR = BIT(channel);
	sl_hal_ldma_clear_interrupts(ldma, BIT(channel));
}

static int dma_silabs_stop(const struct device *dev, uint32_t channel)
{
	const struct dma_silabs_config *config = dev->config;
	struct dma_silabs_data *data = dev->data;
	struct dma_silabs_channel *chan;
	bool busy;

	if (channel >= data->dma_ctx.dma_channels) {
		return -EINVAL;
	}

	chan = &data->dma_chan_table[channel];

	/* An append from an interrupt must not restart the channel between these. */
	K_SPINLOCK(&data->lock) {
		sl_hal_ldma_stop_transfer(config->ldma, channel);

		while (sl_hal_ldma_channel_is_active(config->ldma, channel)) {
		}

		busy = atomic_clear(&chan->busy) != 0;
		if (busy && dma_silabs_desc_loaded(config->ldma, channel, chan->desc)) {
			chan->pending_bytes = dma_silabs_remaining_bytes(config->ldma, channel);
		}

		dma_silabs_clear_channel(config->ldma, channel, busy);
	}

	return 0;
}

static int dma_silabs_get_status(const struct device *dev, uint32_t channel,
				 struct dma_status *status)
{
	const struct dma_silabs_config *config = dev->config;
	const struct dma_silabs_data *data = dev->data;
	struct dma_silabs_channel *chan;

	if (channel >= data->dma_ctx.dma_channels) {
		return -EINVAL;
	}

	chan = &data->dma_chan_table[channel];
	if (chan->desc == NULL) {
		return -EINVAL;
	}

	/* Until the LDMA loads the first descriptor, its registers hold the previous transfer */
	if (atomic_get(&chan->busy) != 0 &&
	    dma_silabs_desc_loaded(config->ldma, channel, chan->desc)) {
		status->pending_length = dma_silabs_remaining_bytes(config->ldma, channel);
	} else {
		status->pending_length = chan->pending_bytes;
	}
	status->busy = chan->busy;
	status->dir = chan->dir;

	return 0;
}

bool dma_silabs_chan_filter(const struct device *dev, int channel, void *filter_param)
{
	const struct dma_silabs_config *config = dev->config;
	sl_status_t status;

	ARG_UNUSED(filter_param);

	status = sl_dma_manager_reserve_channel(config->handle, (uint8_t)channel);

	return (status == SL_STATUS_OK);
}

void dma_silabs_chan_release(const struct device *dev, uint32_t channel)
{
	const struct dma_silabs_config *config = dev->config;
	struct dma_silabs_data *data = dev->data;
	struct dma_silabs_channel *chan;
	sl_status_t status;

	/* The next owner of the channel must not run this owner's transfer. */
	if (dma_silabs_stop(dev, channel) != 0) {
		return;
	}

	chan = &data->dma_chan_table[channel];
	chan->cb = NULL;
	chan->error_cb = NULL;
	chan->user_data = NULL;
	dma_silabs_release_descriptor(data, &chan->desc);

	status = sl_dma_manager_free_channel(config->handle, (uint8_t)channel);

	__ASSERT_NO_MSG(status == SL_STATUS_OK);
}

static int dma_silabs_init(const struct device *dev)
{
	const struct dma_silabs_config *config = dev->config;
	int err;

	err = clock_control_on(config->clock_dev, (clock_control_subsys_t)&config->clock_cfg);
	if (err < 0 && err != -EALREADY) {
		return err;
	}

	err = clock_control_on(config->clock_dev, (clock_control_subsys_t)&config->clock_cfg_xbar);
	if (err < 0 && err != -EALREADY) {
		return err;
	}

	config->config(dev);

	return 0;
}

static DEVICE_API(dma, dma_funcs) = {
	.config = dma_silabs_configure,
	.start = dma_silabs_start,
	.stop = dma_silabs_stop,
	.get_status = dma_silabs_get_status,
	.chan_filter = dma_silabs_chan_filter,
	.chan_release = dma_silabs_chan_release
};

int silabs_ldma_append_block(const struct device *dev, uint32_t channel, struct dma_config *config)
{
	const struct dma_silabs_config *cfg = dev->config;
	struct dma_silabs_data *data = dev->data;
	struct dma_block_config *block_config = config->head_block;
	struct dma_silabs_channel *chan_conf;
	sl_hal_ldma_descriptor_t *desc;
	int ret, offset;
	uint32_t error;

	offset = 0;

	if (channel >= data->dma_ctx.dma_channels) {
		return -EINVAL;
	}

#if defined(LDMA_IF_ERROR)
	error = LDMA_IF_ERROR;
#else
	error = BIT(_LDMA_IF_ERROR0_SHIFT + channel);
#endif

	chan_conf = &data->dma_chan_table[channel];
	desc = chan_conf->desc;

	__ASSERT(!((uintptr_t)desc & ~_LDMA_CH_LINK_LINKADDR_MASK),
		 "DMA Descriptor is not 32 bits aligned");

	if (desc == NULL) {
		return -EINVAL;
	}

	ret = dma_silabs_check_config(config);
	if (ret != 0) {
		return ret;
	}

	/* DMA Channel already have loaded a descriptor with a linkaddr
	 * so we can't append a new block just after the current transfer.
	 * You can't also append a descriptor list.
	 * This check is here to not use the function in a wrong way
	 */
	if (desc->xfer.link_addr || config->head_block->next_block) {
		return -EINVAL;
	}

	/* A link is already set by a previous call to the function */
	if (sys_test_bit((mem_addr_t)&cfg->ldma->CH[channel].LINK, _LDMA_CH_LINK_LINK_SHIFT)) {
		return -EINVAL;
	}

	ret = dma_silabs_check_block(config, chan_conf, block_config);
	if (ret) {
		return ret;
	}

	/* A block larger than the transfer capacity of a single hardware LDMA descriptor is
	 * not supported with the append function.
	 */
	if (block_config->block_size / config->source_data_size >
	    SL_HAL_LDMA_DESCRIPTOR_MAX_XFER_SIZE) {
		return -EINVAL;
	}

	/* The block must not overwrite the descriptor before the LDMA loads it. A load that
	 * fails sets the error flag instead. LDMA_CHSTATUS can read 0 until the load.
	 */
	while (atomic_get(&chan_conf->busy) != 0 &&
	       !dma_silabs_desc_loaded(cfg->ldma, channel, desc) &&
	       (sl_hal_ldma_get_pending_interrupts(cfg->ldma) & error) == 0U) {
	}

	dma_silabs_block_to_descriptor(config, block_config, desc, &offset,
				       chan_conf->complete_callback_en != 0U);

	K_SPINLOCK(&data->lock) {
		atomic_set(&chan_conf->busy, 1);

		if (sl_hal_ldma_channel_is_enabled(cfg->ldma, channel) ||
		    (sl_hal_ldma_get_enabled_pending_interrupts(cfg->ldma) & BIT(channel)) != 0U) {
			/*
			 * Split across two writes to separate the write of the link address and the
			 * link bit. This way there is always an address when the link bit is set.
			 */
			sys_write32((uintptr_t)desc, (mem_addr_t)&cfg->ldma->CH[channel].LINK);
			sys_set_bit((mem_addr_t)&cfg->ldma->CH[channel].LINK,
				    _LDMA_CH_LINK_LINK_SHIFT);
		} else {
			dma_silabs_start_channel(cfg->ldma, channel, chan_conf, desc);
		}
	}

	return 0;
}

#define SILABS_DMA_IRQ_CONNECT(n, inst)                                                            \
	IRQ_CONNECT(DT_INST_IRQ_BY_IDX(inst, n, irq), DT_INST_IRQ_BY_IDX(inst, n, priority),       \
		    dma_silabs_irq_handler, DEVICE_DT_INST_GET(inst), 0);                          \
	irq_enable(DT_INST_IRQ_BY_IDX(inst, n, irq));

#define CONFIGURE_ALL_IRQS(inst, n) LISTIFY(n, SILABS_DMA_IRQ_CONNECT, (), inst)

#define DMA_SILABS_LDMA_INIT(inst)                                                                 \
	static const uint32_t ldma_bus_clock_##inst = DT_INST_CLOCKS_CELL(inst, enable);           \
	static const sl_peripheral_dma_val_t ldma_peripheral_##inst = {                            \
		.base = DT_INST_REG_ADDR(inst),                                                    \
		.clk_branch = DT_INST_CLOCKS_CELL(inst, branch),                                   \
		.bus_clock =                                                                       \
			(DT_INST_CLOCKS_CELL(inst, enable) != 0xFFFFFFFFU ? &ldma_bus_clock_##inst \
									  : NULL),                 \
		.dual_destination_map = 0,                                                         \
		.rule_based_interleaving_map = 0,                                                  \
		.nbr_channel = DT_INST_PROP(inst, dma_channels),                                   \
		.nbr_sync = DT_INST_PROP(inst, dma_channels),                                      \
	};                                                                                         \
	static sl_dma_manager_channel_irq_callback_t                                               \
		ldma_cb_##inst[DT_INST_PROP(inst, dma_channels)];                                  \
	static void *ldma_user_data_##inst[DT_INST_PROP(inst, dma_channels)];                      \
	static struct sl_dma_handle ldma_handle_##inst;                                            \
                                                                                                   \
	static void silabs_dma_configure_##inst(const struct device *dev)                          \
	{                                                                                          \
		const struct dma_silabs_config *config = dev->config;                              \
                                                                                                   \
		sli_dma_manager_init_advanced(config->handle, &ldma_peripheral_##inst,             \
					      ldma_cb_##inst, ldma_user_data_##inst,               \
					      DT_INST_PROP(inst, dma_channels));                   \
                                                                                                   \
		CONFIGURE_ALL_IRQS(inst, DT_NUM_IRQS(DT_DRV_INST(inst)));                          \
	};                                                                                         \
                                                                                                   \
	const struct dma_silabs_config dma_silabs_config_##inst = {                                \
		.handle = &ldma_handle_##inst,                                                     \
		.ldma = (LDMA_TypeDef *)DT_INST_REG_ADDR(inst),                                    \
		.config = silabs_dma_configure_##inst,                                             \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                             \
		.clock_cfg = SILABS_DT_INST_CLOCK_CFG(inst),                                       \
		.clock_cfg_xbar = SILABS_DT_INST_CLOCK_CFG_BY_NAME(inst, xbar),                    \
	};                                                                                         \
                                                                                                   \
	static ATOMIC_DEFINE(dma_channels_atomic_##inst, DT_INST_PROP(inst, dma_channels));        \
                                                                                                   \
	static struct dma_silabs_channel                                                           \
		dma_silabs_channel_##inst[DT_INST_PROP(inst, dma_channels)];                       \
                                                                                                   \
	K_MEM_SLAB_DEFINE_STATIC_TYPE(desc_pool_##inst, struct dma_silabs_desc,                    \
				      CONFIG_DMA_MAX_DESCRIPTOR);                                  \
                                                                                                   \
	static struct dma_silabs_data dma_silabs_data_##inst = {                                   \
		.dma_ctx.magic = DMA_MAGIC,                                                        \
		.dma_ctx.dma_channels = DT_INST_PROP(inst, dma_channels),                          \
		.dma_ctx.atomic = dma_channels_atomic_##inst,                                      \
		.dma_chan_table = dma_silabs_channel_##inst,                                       \
		.dma_desc_pool = &desc_pool_##inst,                                                \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, dma_silabs_init, NULL, &dma_silabs_data_##inst,                \
			      &dma_silabs_config_##inst, PRE_KERNEL_1, CONFIG_DMA_INIT_PRIORITY,   \
			      &dma_funcs);

DT_INST_FOREACH_STATUS_OKAY(DMA_SILABS_LDMA_INIT);
