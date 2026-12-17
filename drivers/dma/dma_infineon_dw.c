/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT infineon_datawire_dma

#include <zephyr/cache.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/mux.h>
#include <zephyr/dt-bindings/mux/infineon-trigmux.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/sys_io.h>

LOG_MODULE_REGISTER(dma_ifx_dw, CONFIG_DMA_LOG_LEVEL);

#define DW_CTL          0x0000U
#define DW_CTL_ENABLED  BIT(31)
#define DW_CH(ch)       (0x8000U + (ch) * 0x40U)
#define DW_CH_CTL       0x00U
#define DW_CH_STATUS    0x04U
#define DW_CH_IDX       0x08U
#define DW_CH_CURR_PTR  0x0CU
#define DW_CH_INTR      0x10U
#define DW_CH_INTR_MASK 0x18U
#define DW_CH_TR_CMD    0x28U

#ifdef CY_REMAP_ADDRESS_CBUS_TO_SAHB
#define DW_ADDR(addr)                                                                              \
	((uint32_t)(uintptr_t)CY_REMAP_ADDRESS_CBUS_TO_SAHB((void *)(uintptr_t)(addr)))
#else
#define DW_ADDR(addr) (addr)
#endif

#define DW_IRQ_STEP                                                                                \
	COND_CODE_1(CONFIG_MULTI_LEVEL_INTERRUPTS, (BIT(CONFIG_1ST_LEVEL_INTERRUPT_BITS)), (1U))

#define DW_CH_CTL_PRIO(prio)    ((uint32_t)(prio) << 8)
#define DW_CH_CTL_PRIO_MAX      3U
#define DW_CH_CTL_ENABLED       BIT(31)
#define DW_CH_STATUS_INTR_CAUSE GENMASK(3, 0)
#define DW_CH_STATUS_PENDING    BIT(31)
#define DW_CH_IDX_X             GENMASK(7, 0)
#define DW_CH_IDX_Y             GENMASK(15, 8)
#define DW_CH_INTR_CH           BIT(0)
#define DW_CH_TR_CMD_ACTIVATE   BIT(0)
#define DW_CAUSE_COMPLETION     1U
#define DW_CAUSE_CH_DISABLED    7U

#define DW_DESCR_INTR_TYPE   GENMASK(3, 2)
#define DW_DESCR_TR_OUT_TYPE GENMASK(5, 4)
#define DW_DESCR_TR_IN_TYPE  GENMASK(7, 6)
#define DW_DESCR_CH_DISABLE  BIT(24)
#define DW_DESCR_SRC_WORD    BIT(26)
#define DW_DESCR_DST_WORD    BIT(27)
#define DW_DESCR_DATA_SIZE   GENMASK(29, 28)
#define DW_DESCR_TYPE        GENMASK(31, 30)
#define DW_DESCR_TYPE_1D     1U
#define DW_DESCR_TYPE_2D     2U
#define DW_DESCR_SRC_INCR    GENMASK(11, 0)
#define DW_DESCR_DST_INCR    GENMASK(23, 12)
#define DW_DESCR_COUNT       GENMASK(31, 24)
#define DW_TRIG_DESCR        2U
#define DW_TRIG_DESCR_CHAIN  3U

#define DW_DESCR_LOOP(src_incr, dst_incr, count)                                                   \
	(FIELD_PREP(DW_DESCR_SRC_INCR, src_incr) | FIELD_PREP(DW_DESCR_DST_INCR, dst_incr) |       \
	 FIELD_PREP(DW_DESCR_COUNT, count))

struct ifx_dw_dma_descr {
	uint32_t ctl;
	uint32_t src;
	uint32_t dst;
	uint32_t x_ctl;
	uint32_t y_ctl;
	uint32_t next;
};

struct ifx_dw_dma_channel {
	dma_callback_t callback;
	void *user_data;
	uint8_t dir;
	bool error_callback_dis;
	bool sw_triggered;
	uint8_t prio;
};

/* Channels channel to channel + count - 1 are driven by outputs output to output + count - 1 */
struct ifx_dw_dma_trig_route {
	uint8_t channel;
	uint8_t count;
	uint8_t group;
	uint8_t output;
};

struct ifx_dw_dma_config {
	mm_reg_t base;
	void (*irq_configure)(void);
	struct ifx_dw_dma_descr (*descr)[CONFIG_DMA_INFINEON_DESCRIPTOR_COUNT];
	const struct device *trig_dev;
	const struct ifx_dw_dma_trig_route *trig;
	uint16_t irq;
	uint8_t num_channels;
	uint8_t trig_count;
	bool enable_chaining;
};

static uint32_t ifx_dw_dma_incr(uint16_t addr_adj)
{
	if (addr_adj == DMA_ADDR_ADJ_INCREMENT) {
		return 1U;
	}

	if (addr_adj == DMA_ADDR_ADJ_DECREMENT) {
		return UINT32_MAX;
	}

	return 0U;
}

static const struct ifx_dw_dma_descr *ifx_dw_dma_next(const struct ifx_dw_dma_descr *descr)
{
	uint32_t next = (FIELD_GET(DW_DESCR_TYPE, descr->ctl) == DW_DESCR_TYPE_2D) ? descr->next
										   : descr->y_ctl;

	if (next == (uint32_t)(uintptr_t)descr) {
		return NULL;
	}

	return (const struct ifx_dw_dma_descr *)(uintptr_t)next;
}

static uint32_t ifx_dw_dma_count(uint32_t loop_ctl)
{
	return FIELD_GET(DW_DESCR_COUNT, loop_ctl) + 1U;
}

static uint32_t ifx_dw_dma_descr_count(const struct ifx_dw_dma_descr *descr)
{
	uint32_t count = ifx_dw_dma_count(descr->x_ctl);

	if (FIELD_GET(DW_DESCR_TYPE, descr->ctl) == DW_DESCR_TYPE_2D) {
		count *= ifx_dw_dma_count(descr->y_ctl);
	}

	return count;
}

/* Connect the trigger multiplexer output that drives the trigger input of the channel */
static int ifx_dw_dma_trig_connect(const struct ifx_dw_dma_config *config, uint32_t channel,
				   const struct dma_config *cfg)
{
	uint32_t cells[2];
	const struct mux_control control = {.cells = cells, .len = ARRAY_SIZE(cells)};
	const struct ifx_dw_dma_trig_route *trig = NULL;
	uint8_t i;

	/* Slot 0 leaves the trigger route of the channel unchanged */
	if ((cfg->channel_direction == MEMORY_TO_MEMORY) || (cfg->dma_slot == 0U)) {
		return 0;
	}

	for (i = 0U; i < config->trig_count; i++) {
		trig = &config->trig[i];
		if ((channel >= trig->channel) && (channel < (trig->channel + trig->count))) {
			break;
		}
	}

	if (i == config->trig_count) {
		return -EINVAL;
	}

	if (config->trig_dev == NULL) {
		return -ENODEV;
	}

	cells[0] = trig->group;
	cells[1] = trig->output + (channel - trig->channel);

	return mux_control_set(config->trig_dev, &control, cfg->dma_slot | IFX_TRIGMUX_LEVEL);
}

static int ifx_dw_dma_config(const struct device *dev, uint32_t channel, struct dma_config *cfg)
{
	const struct ifx_dw_dma_config *config = dev->config;
	struct ifx_dw_dma_channel *ch = (struct ifx_dw_dma_channel *)dev->data + channel;
	struct dma_block_config *block = cfg->head_block;
	struct ifx_dw_dma_descr *head = config->descr[channel];
	struct ifx_dw_dma_descr *descr = head;
	uint32_t size = cfg->dest_data_size;
	uint32_t burst = cfg->dest_burst_length;
	uint32_t count = cfg->block_count;
	uint32_t prio = cfg->channel_priority;
	uint32_t *next;
	uint32_t ctl;
	uint32_t elements;
	uint32_t src_incr;
	uint32_t dst_incr;
	mm_reg_t ch_base;
	int ret;

	if (channel >= config->num_channels) {
		return -EINVAL;
	}

	if ((size != cfg->source_data_size) || ((size != 1U) && (size != 2U) && (size != 4U))) {
		LOG_ERR("Unsupported data size %u/%u", (uint32_t)cfg->source_data_size, size);
		return -EINVAL;
	}

	if ((burst > 256U) || ((burst % size) != 0U)) {
		LOG_ERR("Unsupported burst length %u", burst);
		return -EINVAL;
	}

	if ((block->block_size < size) || ((burst <= 1U) && (block->block_size > 256U)) ||
	    ((burst > 0U) && (block->block_size > (burst * 256U))) ||
	    ((burst != 0U) && ((block->block_size % burst) != 0U))) {
		LOG_ERR("Unsupported block size %u", block->block_size);
		return -EINVAL;
	}

	if (prio > DW_CH_CTL_PRIO_MAX) {
		LOG_ERR("Unsupported priority %u", prio);
		return -EINVAL;
	}

	if (count > CONFIG_DMA_INFINEON_DESCRIPTOR_COUNT) {
		LOG_ERR("Not enough descriptors");
		return -ENOMEM;
	}

	ret = ifx_dw_dma_trig_connect(config, channel, cfg);
	if (ret < 0) {
		LOG_ERR("Trigger route of channel %u not connected (%d)", channel, ret);
		return ret;
	}

	burst >>= size >> 1;

	ch->callback = cfg->dma_callback;
	ch->user_data = cfg->user_data;
	ch->dir = (uint8_t)cfg->channel_direction;
	ch->error_callback_dis = cfg->error_callback_dis != 0U;
	ch->sw_triggered =
		(cfg->channel_direction == MEMORY_TO_MEMORY) || (cfg->source_handshake != 0U);
	ch->prio = (uint8_t)prio;

	ctl = FIELD_PREP(DW_DESCR_INTR_TYPE,
			 ((cfg->complete_callback_en != 0U) || config->enable_chaining)
				 ? DW_TRIG_DESCR
				 : DW_TRIG_DESCR_CHAIN) |
	      FIELD_PREP(DW_DESCR_TR_OUT_TYPE, DW_TRIG_DESCR_CHAIN) |
	      FIELD_PREP(DW_DESCR_DATA_SIZE, size >> 1) |
	      FIELD_PREP(DW_DESCR_TYPE, (burst != 0U) ? DW_DESCR_TYPE_2D : DW_DESCR_TYPE_1D);

	if ((cfg->source_burst_length != 1U) || (cfg->channel_direction == MEMORY_TO_MEMORY)) {
		ctl |= FIELD_PREP(DW_DESCR_TR_IN_TYPE, DW_TRIG_DESCR_CHAIN);
	}

	if (count <= 1U) {
		ctl |= DW_DESCR_CH_DISABLE;
	}

	if (cfg->channel_direction == PERIPHERAL_TO_MEMORY) {
		ctl |= DW_DESCR_SRC_WORD;
	} else if (cfg->channel_direction == MEMORY_TO_PERIPHERAL) {
		ctl |= DW_DESCR_DST_WORD;
	}

	for (uint32_t i = 1U; i <= count; i++) {
		src_incr = ifx_dw_dma_incr(block->source_addr_adj);
		dst_incr = ifx_dw_dma_incr(block->dest_addr_adj);
		elements = block->block_size >> (size >> 1);

		descr->ctl = ctl;
		descr->src = DW_ADDR(block->source_address);
		descr->dst = DW_ADDR(block->dest_address);

		if (burst != 0U) {
			descr->x_ctl = DW_DESCR_LOOP(src_incr, dst_incr, burst - 1U);
			descr->y_ctl = DW_DESCR_LOOP(src_incr * burst, dst_incr * burst,
						     DIV_ROUND_UP(elements, burst) - 1U);
			next = &descr->next;
		} else {
			if (block->dest_scatter_interval != 0U) {
				dst_incr *= block->dest_scatter_interval;
			}
			descr->x_ctl = DW_DESCR_LOOP(src_incr, dst_incr, elements - 1U);
			next = &descr->y_ctl;
		}

		if (i < count) {
			*next = (uint32_t)(uintptr_t)(descr + 1);
		} else {
			*next = config->enable_chaining ? (uint32_t)(uintptr_t)descr : 0U;
		}

		block = block->next_block;
		descr++;
	}

	ch_base = config->base + DW_CH(channel);
	sys_write32((uint32_t)(uintptr_t)head, ch_base + DW_CH_CURR_PTR);
	sys_write32(0U, ch_base + DW_CH_IDX);
	sys_write32(DW_CH_CTL_PRIO(prio), ch_base + DW_CH_CTL);
	sys_write32(DW_CH_INTR_CH, ch_base + DW_CH_INTR_MASK);

	irq_enable(config->irq + channel * DW_IRQ_STEP);

	return 0;
}

static int ifx_dw_dma_start(const struct device *dev, uint32_t channel)
{
	const struct ifx_dw_dma_config *config = dev->config;
	const struct ifx_dw_dma_channel *ch = (struct ifx_dw_dma_channel *)dev->data + channel;
	mm_reg_t ch_base = config->base + DW_CH(channel);

	if (channel >= config->num_channels) {
		return -EINVAL;
	}

	(void)sys_cache_data_flush_range(config->descr[channel], sizeof(config->descr[channel]));

	sys_write32(DW_CH_CTL_PRIO(ch->prio) | DW_CH_CTL_ENABLED, ch_base + DW_CH_CTL);

	if (ch->sw_triggered) {
		sys_write32(DW_CH_TR_CMD_ACTIVATE, ch_base + DW_CH_TR_CMD);
	}

	return 0;
}

static int ifx_dw_dma_stop(const struct device *dev, uint32_t channel)
{
	const struct ifx_dw_dma_config *config = dev->config;
	const struct ifx_dw_dma_channel *ch = (struct ifx_dw_dma_channel *)dev->data + channel;

	if (channel >= config->num_channels) {
		return -EINVAL;
	}

	sys_write32(DW_CH_CTL_PRIO(ch->prio), config->base + DW_CH(channel) + DW_CH_CTL);

	return 0;
}

static int ifx_dw_dma_reload(const struct device *dev, uint32_t channel, uint32_t src, uint32_t dst,
			     size_t size)
{
	const struct ifx_dw_dma_config *config = dev->config;
	const struct ifx_dw_dma_channel *ch = (struct ifx_dw_dma_channel *)dev->data + channel;
	struct ifx_dw_dma_descr *head = config->descr[channel];
	mm_reg_t ch_base;
	uint32_t data_size;
	uint32_t burst = 0U;
	uint32_t count;

	if (channel >= config->num_channels) {
		return -EINVAL;
	}

	data_size = FIELD_GET(DW_DESCR_DATA_SIZE, head->ctl);

	if (FIELD_GET(DW_DESCR_TYPE, head->ctl) == DW_DESCR_TYPE_2D) {
		burst = ifx_dw_dma_count(head->x_ctl) << data_size;
	}

	if ((size < BIT(data_size)) || (size > (MAX(burst, 1U) * 256U)) ||
	    ((burst != 0U) && ((size % burst) != 0U))) {
		return -EINVAL;
	}

	if (burst != 0U) {
		count = FIELD_PREP(DW_DESCR_COUNT, (size / burst) - 1U);
		head->y_ctl = (head->y_ctl & ~DW_DESCR_COUNT) | count;
	} else {
		count = FIELD_PREP(DW_DESCR_COUNT, (size >> data_size) - 1U);
		head->x_ctl = (head->x_ctl & ~DW_DESCR_COUNT) | count;
	}

	head->src = DW_ADDR(src);
	head->dst = DW_ADDR(dst);

	(void)sys_cache_data_flush_range(head, sizeof(*head));

	ch_base = config->base + DW_CH(channel);
	sys_write32((uint32_t)(uintptr_t)head, ch_base + DW_CH_CURR_PTR);
	sys_write32(0U, ch_base + DW_CH_IDX);
	sys_write32(DW_CH_CTL_PRIO(ch->prio) | DW_CH_CTL_ENABLED, ch_base + DW_CH_CTL);

	return 0;
}

static int ifx_dw_dma_get_status(const struct device *dev, uint32_t channel,
				 struct dma_status *stat)
{
	const struct ifx_dw_dma_config *config = dev->config;
	const struct ifx_dw_dma_channel *ch = (struct ifx_dw_dma_channel *)dev->data + channel;
	const struct ifx_dw_dma_descr *head = config->descr[channel];
	const struct ifx_dw_dma_descr *descr;
	const struct ifx_dw_dma_descr *curr;
	mm_reg_t ch_base = config->base + DW_CH(channel);
	uint32_t total = 0U;
	uint32_t done = 0U;
	uint32_t idx;

	if ((channel >= config->num_channels) || (stat == NULL)) {
		return -EINVAL;
	}

	stat->busy = (sys_read32(ch_base + DW_CH_STATUS) & DW_CH_STATUS_PENDING) != 0U;
	stat->pending_length = 0U;

	if ((head->src != 0U) || (head->dst != 0U)) {
		for (descr = head; descr != NULL; descr = ifx_dw_dma_next(descr)) {
			total += ifx_dw_dma_descr_count(descr);
		}

		curr = (const struct ifx_dw_dma_descr *)(uintptr_t)sys_read32(ch_base +
									      DW_CH_CURR_PTR);
		if (curr == NULL) {
			done = total;
		} else {
			for (descr = head; (descr != NULL) && (descr != curr);
			     descr = ifx_dw_dma_next(descr)) {
				done += ifx_dw_dma_descr_count(descr);
			}

			idx = sys_read32(ch_base + DW_CH_IDX);
			done += FIELD_GET(DW_CH_IDX_X, idx) +
				FIELD_GET(DW_CH_IDX_Y, idx) * ifx_dw_dma_count(curr->x_ctl);
		}

		stat->pending_length = (total - done) << FIELD_GET(DW_DESCR_DATA_SIZE, head->ctl);
	}

	stat->dir = (enum dma_channel_direction)ch->dir;

	return 0;
}

static void ifx_dw_dma_isr(const struct device *dev, uint32_t channel)
{
	const struct ifx_dw_dma_config *config = dev->config;
	const struct ifx_dw_dma_channel *ch = (struct ifx_dw_dma_channel *)dev->data + channel;
	mm_reg_t ch_base = config->base + DW_CH(channel);
	uint32_t cause = FIELD_GET(DW_CH_STATUS_INTR_CAUSE, sys_read32(ch_base + DW_CH_STATUS));
	int status = 0;

	sys_write32(DW_CH_INTR_CH, ch_base + DW_CH_INTR);
	(void)sys_read32(ch_base + DW_CH_INTR);

	if (cause == DW_CAUSE_CH_DISABLED) {
		return;
	}

	if (cause != DW_CAUSE_COMPLETION) {
		LOG_ERR("Channel %u error cause %u", channel, cause);
		status = -EIO;
	} else if (sys_read32(ch_base + DW_CH_CURR_PTR) != 0U) {
		status = DMA_STATUS_BLOCK;
	} else {
		status = DMA_STATUS_COMPLETE;
	}

	if ((ch->callback == NULL) || ((status < 0) && ch->error_callback_dis)) {
		return;
	}

	ch->callback(dev, ch->user_data, channel, status);
}

static int ifx_dw_dma_init(const struct device *dev)
{
	const struct ifx_dw_dma_config *config = dev->config;
	mm_reg_t base = config->base;

	sys_write32(sys_read32(base + DW_CTL) | DW_CTL_ENABLED, base + DW_CTL);

	config->irq_configure();

	return 0;
}

#ifdef CONFIG_PM_DEVICE
static int ifx_dw_dma_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct ifx_dw_dma_config *config = dev->config;
	mm_reg_t base = config->base;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		for (uint32_t ch = 0U; ch < config->num_channels; ch++) {
			if ((sys_read32(base + DW_CH(ch) + DW_CH_STATUS) & DW_CH_STATUS_PENDING) !=
			    0U) {
				return -EBUSY;
			}
		}
		sys_write32(sys_read32(base + DW_CTL) & ~DW_CTL_ENABLED, base + DW_CTL);
		break;
	case PM_DEVICE_ACTION_RESUME:
		sys_write32(sys_read32(base + DW_CTL) | DW_CTL_ENABLED, base + DW_CTL);
		break;
#if defined(CONFIG_PM_S2RAM) || defined(CONFIG_PM_DEVICE_POWER_DOMAIN)
	case PM_DEVICE_ACTION_TURN_ON:
		return ifx_dw_dma_init(dev);
#endif
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif

static DEVICE_API(dma, ifx_dw_dma_api) = {
	.config = ifx_dw_dma_config,
	.start = ifx_dw_dma_start,
	.stop = ifx_dw_dma_stop,
	.reload = ifx_dw_dma_reload,
	.get_status = ifx_dw_dma_get_status,
};

#define IFX_DW_DMA_IRQ_CHECK(i, n)                                                                 \
	BUILD_ASSERT(DT_INST_IRQN_BY_IDX(n, i) == DT_INST_IRQN(n) + (i) * DW_IRQ_STEP,             \
		     "channel interrupts must be consecutive on one interrupt line")

#define IFX_DW_DMA_IRQ_CONNECT(i, n)                                                               \
	IRQ_CONNECT(DT_INST_IRQN_BY_IDX(n, i), DT_INST_IRQ_BY_IDX(n, i, priority),                 \
		    ifx_dw_dma_isr_##n, (const void *)(uintptr_t)i, 0)

#define IFX_DW_DMA_HAS_TRIG(n) DT_INST_NODE_HAS_PROP(n, mux_controls)

#define IFX_DW_DMA_TRIG_CHANNEL(i, n) DT_INST_PROP_BY_IDX(n, infineon_trigger_channels, UTIL_X2(i))

#define IFX_DW_DMA_TRIG_COUNT(i, n)                                                                \
	DT_INST_PROP_BY_IDX(n, infineon_trigger_channels, UTIL_INC(UTIL_X2(i)))

#define IFX_DW_DMA_TRIG(i, n)                                                                      \
	{                                                                                          \
		.channel = IFX_DW_DMA_TRIG_CHANNEL(i, n),                                          \
		.count = IFX_DW_DMA_TRIG_COUNT(i, n),                                              \
		.group = DT_INST_PHA_BY_IDX(n, mux_controls, i, group),                            \
		.output = DT_INST_PHA_BY_IDX(n, mux_controls, i, output),                          \
	}

#define IFX_DW_DMA_TRIG_CHECK(i, n)                                                                \
	BUILD_ASSERT((IFX_DW_DMA_TRIG_CHANNEL(i, n) + IFX_DW_DMA_TRIG_COUNT(i, n)) <=              \
			     DT_INST_PROP(n, dma_channels),                                        \
		     "infineon,trigger-channels exceeds dma-channels");                            \
	BUILD_ASSERT(DT_SAME_NODE(DT_INST_PHANDLE_BY_IDX(n, mux_controls, i),                      \
				  DT_INST_PHANDLE_BY_IDX(n, mux_controls, 0)),                     \
		     "mux-controls entries must use the same trigger multiplexer");

#define IFX_DW_DMA_TRIG_ORDER(i, n)                                                                \
	BUILD_ASSERT((IFX_DW_DMA_TRIG_CHANNEL(i, n) + IFX_DW_DMA_TRIG_COUNT(i, n)) <=              \
			     IFX_DW_DMA_TRIG_CHANNEL(UTIL_INC(i), n),                              \
		     "infineon,trigger-channels must ascend without overlap");

#define IFX_DW_DMA_TRIG_DEV(n)                                                                     \
	COND_CODE_1(CONFIG_MUX_INFINEON_TRIGMUX,                                                   \
		    (DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE_BY_IDX(n, mux_controls, 0))), (NULL))

#define IFX_DW_DMA_TRIG_DEFINE(n)                                                                  \
	BUILD_ASSERT(DT_INST_PROP_LEN_OR(n, infineon_trigger_channels, 0) ==                       \
			     (2 * DT_INST_PROP_LEN(n, mux_controls)),                              \
		     "infineon,trigger-channels needs one pair per mux-controls entry");           \
	LISTIFY(DT_INST_PROP_LEN(n, mux_controls), IFX_DW_DMA_TRIG_CHECK, (), n)                   \
	LISTIFY(UTIL_DEC(DT_INST_PROP_LEN(n, mux_controls)), IFX_DW_DMA_TRIG_ORDER, (), n)         \
	static const struct ifx_dw_dma_trig_route                                                  \
		ifx_dw_dma_trig_route_##n[] = {                                                    \
			LISTIFY(DT_INST_PROP_LEN(n, mux_controls), IFX_DW_DMA_TRIG, (,), n)}

#define IFX_DW_DMA_INIT(n)                                                                         \
	BUILD_ASSERT(DT_INST_PROP(n, dma_channels) == DT_NUM_IRQS(DT_DRV_INST(n)),                 \
		     "dma-channels must match the number of interrupts");                          \
	LISTIFY(DT_NUM_IRQS(DT_DRV_INST(n)), IFX_DW_DMA_IRQ_CHECK, (;), n);                        \
	IF_ENABLED(IFX_DW_DMA_HAS_TRIG(n), (IFX_DW_DMA_TRIG_DEFINE(n);))                           \
                                                                                                   \
	static void ifx_dw_dma_isr_##n(const void *arg)                                            \
	{                                                                                          \
		ifx_dw_dma_isr(DEVICE_DT_INST_GET(n), (uint32_t)(uintptr_t)arg);                   \
	}                                                                                          \
                                                                                                   \
	static void ifx_dw_dma_irq_configure_##n(void)                                             \
	{                                                                                          \
		LISTIFY(DT_NUM_IRQS(DT_DRV_INST(n)), IFX_DW_DMA_IRQ_CONNECT, (;), n);              \
	}                                                                                          \
                                                                                                   \
	static struct ifx_dw_dma_descr ifx_dw_dma_descr_##n[DT_INST_PROP(n, dma_channels)]         \
		[CONFIG_DMA_INFINEON_DESCRIPTOR_COUNT] __aligned(8);                            \
	static struct ifx_dw_dma_channel ifx_dw_dma_channels_##n[DT_INST_PROP(n, dma_channels)];   \
                                                                                                   \
	static const struct ifx_dw_dma_config ifx_dw_dma_config_##n = {                            \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.irq_configure = ifx_dw_dma_irq_configure_##n,                                     \
		.descr = ifx_dw_dma_descr_##n,                                                     \
		.trig_dev = COND_CODE_1(IFX_DW_DMA_HAS_TRIG(n), (IFX_DW_DMA_TRIG_DEV(n)),          \
					(NULL)),                                                   \
		.trig = COND_CODE_1(IFX_DW_DMA_HAS_TRIG(n), (ifx_dw_dma_trig_route_##n),           \
					(NULL)),                                                   \
		.irq = DT_INST_IRQN(n),                                                            \
		.num_channels = DT_INST_PROP(n, dma_channels),                                     \
		.trig_count = DT_INST_PROP_LEN_OR(n, mux_controls, 0),                             \
		.enable_chaining = DT_INST_PROP(n, enable_chaining),                               \
	};                                                                                         \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE(n, ifx_dw_dma_pm_action);                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, ifx_dw_dma_init, PM_DEVICE_DT_INST_GET(n),                        \
			      ifx_dw_dma_channels_##n, &ifx_dw_dma_config_##n, PRE_KERNEL_1,       \
			      CONFIG_DMA_INIT_PRIORITY, &ifx_dw_dma_api);

DT_INST_FOREACH_STATUS_OKAY(IFX_DW_DMA_INIT)
