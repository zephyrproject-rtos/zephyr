/*
 * Copyright (c) 2026 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Intel ADSP DSP paging DMA (DPDMA).
 *
 * A DesignWare based DMA controller private to the audio DSP that only
 * performs memory to memory transfers between DSP local memory (HP and LP
 * SRAM), IMR and the L2 uncached host memory windows. It is meant for bulk
 * copies such as paging code and data between IMR and SRAM.
 */

#define DT_DRV_COMPAT intel_adsp_dpdma

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <adsp_interrupt.h>

#include "dma_dw_common.h"

LOG_MODULE_REGISTER(dma_intel_adsp_dpdma, CONFIG_DMA_LOG_LEVEL);

/* Capability register of the shim */
#define DPDMA_CAP		0x00
#define DPDMA_CAP_CHC		GENMASK(3, 0)
/* Largest transfer width as log2(width / 4 bytes), reads as zero when only 4 bytes */
#define DPDMA_CAP_MTW		GENMASK(11, 9)

/* Control register of the shim */
#define DPDMA_CTL		0x04
#define DPDMA_CTL_SPA		BIT(0)
#define DPDMA_CTL_CPA		BIT(8)
#define DPDMA_CTL_DCGD		BIT(30)

/* Make all writes of a channel non-posted, not only the last one of a block */
#define DPDMA_CFGL_ALL_NP_WR	BIT(2)

/* Global configuration register of the DMA IP */
#define DPDMA_GLOBAL_CFG			0x418
/*
 * Delay write data from the write command on the fabric. Without it a write to
 * IMR can stall a transfer running at the same time on another channel.
 */
#define DPDMA_GLOBAL_CFG_DISABLE_EARLY_DATA	BIT(3)

#define DPDMA_POWER_TIMEOUT_US	10000

/* Bursts on the DSP fabric are limited to 64 bytes */
#define DPDMA_MAX_BURST_BYTES	64

/* Controllers with a 32 byte data path require 32 byte transfers and alignment */
#define DPDMA_WIDE_DATA_SIZE	32

/* Transfers of 1 or 2 bytes do not move data correctly */
#define DPDMA_MIN_DATA_SIZE	4

/* The DMA only generates 32 bit addresses and uses the 32 bit descriptor layout */
BUILD_ASSERT(!IS_ENABLED(CONFIG_DMA_64BIT), "DPDMA does not support 64 bit addressing");

struct intel_adsp_dpdma_cfg {
	struct dw_dma_dev_cfg dw_cfg;
	uintptr_t shim;
	uint32_t channels;
	uint32_t buf_addr_alignment;
	uint32_t buf_size_alignment;
	uint32_t copy_alignment;
};

struct intel_adsp_dpdma_data {
	struct dw_dma_dev_data dw_data;
	/* channels holding a runtime PM reference between start and stop */
	ATOMIC_DEFINE(pm_held, DW_CHAN_COUNT);
};

static int intel_adsp_dpdma_pm_get(const struct device *dev, uint32_t channel)
{
	struct intel_adsp_dpdma_data *const data = dev->data;
	int ret;

	if (atomic_test_and_set_bit(data->pm_held, channel)) {
		return 0;
	}

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		atomic_clear_bit(data->pm_held, channel);
		return ret;
	}

	return 1;
}

static void intel_adsp_dpdma_pm_put(const struct device *dev, uint32_t channel)
{
	struct intel_adsp_dpdma_data *const data = dev->data;

	if (atomic_test_and_clear_bit(data->pm_held, channel)) {
		(void)pm_device_runtime_put(dev);
	}
}

/*
 * The controller only moves data correctly with bursts of at least two
 * transfers that are aligned to their own size: a burst crossing its alignment
 * can hang the channel, and single transfers to an address that is not aligned
 * to two transfers are written below their address.
 *
 * Return the longest such burst, in transfers, that every block is aligned to
 * and made of, or 0 if there is none.
 */
static uint32_t intel_adsp_dpdma_burst(const struct dma_config *cfg, uint32_t requested)
{
	const struct dma_block_config *block = cfg->head_block;
	const uint32_t data_size = cfg->source_data_size;
	uint32_t bits = 0;

	for (uint32_t i = 0; i < cfg->block_count; i++, block = block->next_block) {
		bits |= block->source_address | block->dest_address | block->block_size;
	}

	for (uint32_t bytes = DPDMA_MAX_BURST_BYTES; bytes >= 2U * data_size; bytes /= 2U) {
		if ((requested == 0U || requested == bytes / data_size) &&
		    (bits & (bytes - 1U)) == 0U) {
			return bytes / data_size;
		}
	}

	return 0;
}

static int intel_adsp_dpdma_check_config(const struct device *dev, uint32_t channel,
					 const struct dma_config *cfg, uint32_t *burst_length)
{
	const struct intel_adsp_dpdma_data *const data = dev->data;
	const uint32_t max_data_size = data->dw_data.max_data_size;
	const bool wide = max_data_size >= DPDMA_WIDE_DATA_SIZE;
	const struct dma_block_config *block = cfg->head_block;
	const uint32_t burst = cfg->source_burst_length;

	if (cfg->channel_direction != MEMORY_TO_MEMORY) {
		LOG_ERR("%s: channel %u only memory to memory is supported", dev->name, channel);
		return -ENOTSUP;
	}

	if (cfg->source_data_size != cfg->dest_data_size ||
	    cfg->source_burst_length != cfg->dest_burst_length) {
		LOG_ERR("%s: channel %u source and destination must match", dev->name, channel);
		return -EINVAL;
	}

	if (!IS_POWER_OF_TWO(cfg->source_data_size) ||
	    cfg->source_data_size < DPDMA_MIN_DATA_SIZE || cfg->source_data_size > max_data_size ||
	    (wide && cfg->source_data_size != DPDMA_WIDE_DATA_SIZE)) {
		LOG_ERR("%s: channel %u unsupported data size %u", dev->name, channel,
			cfg->source_data_size);
		return -EINVAL;
	}

	if (burst != 0U && (!IS_POWER_OF_TWO(burst) ||
			    burst > DPDMA_MAX_BURST_BYTES / cfg->source_data_size)) {
		LOG_ERR("%s: channel %u unsupported burst of %u x %u bytes", dev->name, channel,
			burst, cfg->source_data_size);
		return -EINVAL;
	}

	if (cfg->block_count == 0U || block == NULL) {
		return -EINVAL;
	}

	for (uint32_t i = 0; i < cfg->block_count; i++, block = block->next_block) {
		if (block == NULL) {
			return -EINVAL;
		}

		/* A zero sized block is a configuration error for the controller */
		if (block->block_size == 0U) {
			LOG_ERR("%s: channel %u block %u has no data", dev->name, channel, i);
			return -EINVAL;
		}

		if (((block->source_address | block->dest_address | block->block_size) &
		     (cfg->source_data_size - 1U)) != 0U) {
			LOG_ERR("%s: channel %u block %u not aligned to %u bytes", dev->name,
				channel, i, cfg->source_data_size);
			return -EINVAL;
		}
	}

	*burst_length = intel_adsp_dpdma_burst(cfg, burst);
	if (*burst_length == 0U) {
		LOG_ERR("%s: channel %u blocks are not aligned to whole bursts", dev->name,
			channel);
		return -EINVAL;
	}

	return 0;
}

static int intel_adsp_dpdma_config(const struct device *dev, uint32_t channel,
				   struct dma_config *cfg)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;
	struct intel_adsp_dpdma_data *const data = dev->data;
	struct dma_config dw_cfg;
	uint32_t burst_length;
	int ret;

	if (channel >= dev_cfg->channels) {
		return -EINVAL;
	}

	ret = intel_adsp_dpdma_check_config(dev, channel, cfg, &burst_length);
	if (ret != 0) {
		return ret;
	}

	dw_cfg = *cfg;
	dw_cfg.source_burst_length = burst_length;
	dw_cfg.dest_burst_length = burst_length;

	/* dw_dma_config() programs the channel interrupt masks of the controller */
	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		return ret;
	}

	ret = dw_dma_config(dev, channel, &dw_cfg);
	if (ret == 0) {
		/*
		 * Posted writes are never completed on ACE versions before 3.0,
		 * which leaves the channel waiting for them forever. Later
		 * versions make all writes non-posted anyway.
		 */
		data->dw_data.chan[channel].cfg_lo |= DPDMA_CFGL_ALL_NP_WR;
	}

	(void)pm_device_runtime_put(dev);

	return ret;
}

/*
 * The controller state is lost while it is powered off, so program the channel
 * interrupt masks again before a transfer is started.
 */
static void intel_adsp_dpdma_irq_setup(const struct device *dev, uint32_t channel)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;
	const struct intel_adsp_dpdma_data *const data = dev->data;
	const struct dw_dma_chan_data *chan_data = &data->dw_data.chan[channel];
	const uintptr_t base = dev_cfg->dw_cfg.base;

	dw_write(base, DW_CLEAR_TFR, DW_CHAN(channel));
	dw_write(base, DW_CLEAR_BLOCK, DW_CHAN(channel));
	dw_write(base, DW_CLEAR_SRC_TRAN, DW_CHAN(channel));
	dw_write(base, DW_CLEAR_DST_TRAN, DW_CHAN(channel));
	dw_write(base, DW_CLEAR_ERR, DW_CHAN(channel));

	if (chan_data->dma_blkcallback != NULL) {
		dw_write(base, DW_MASK_TFR, DW_CHAN_MASK(channel));
		dw_write(base, DW_MASK_BLOCK, DW_CHAN_UNMASK(channel));
	} else {
		dw_write(base, DW_MASK_BLOCK, DW_CHAN_MASK(channel));
		dw_write(base, DW_MASK_TFR, DW_CHAN_UNMASK(channel));
	}
	dw_write(base, DW_MASK_ERR, DW_CHAN_UNMASK(channel));
}

static int intel_adsp_dpdma_start(const struct device *dev, uint32_t channel)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;
	int held;
	int ret;

	if (channel >= dev_cfg->channels) {
		return -EINVAL;
	}

	/* Keep the controller powered until the channel is stopped or released */
	held = intel_adsp_dpdma_pm_get(dev, channel);
	if (held < 0) {
		return held;
	}

	if (held > 0) {
		intel_adsp_dpdma_irq_setup(dev, channel);
	}

	ret = dw_dma_start(dev, channel);
	if (ret != 0 && held > 0) {
		intel_adsp_dpdma_pm_put(dev, channel);
	}

	return ret;
}

static int intel_adsp_dpdma_stop(const struct device *dev, uint32_t channel)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;
	int ret;

	if (channel >= dev_cfg->channels) {
		return -EINVAL;
	}

	ret = dw_dma_stop(dev, channel);
	if (ret == 0) {
		intel_adsp_dpdma_pm_put(dev, channel);
	}

	return ret;
}

static int intel_adsp_dpdma_suspend(const struct device *dev, uint32_t channel)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;

	if (channel >= dev_cfg->channels) {
		return -EINVAL;
	}

	return dw_dma_suspend(dev, channel);
}

static int intel_adsp_dpdma_resume(const struct device *dev, uint32_t channel)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;

	if (channel >= dev_cfg->channels) {
		return -EINVAL;
	}

	return dw_dma_resume(dev, channel);
}

static void intel_adsp_dpdma_chan_release(const struct device *dev, uint32_t channel)
{
	if (intel_adsp_dpdma_stop(dev, channel) != 0) {
		LOG_ERR("%s: channel %u failed to stop on release", dev->name, channel);
	}
}

static int intel_adsp_dpdma_get_status(const struct device *dev, uint32_t channel,
				       struct dma_status *stat)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;
	struct intel_adsp_dpdma_data *const data = dev->data;
	const struct dw_dma_chan_data *chan_data;
	bool busy = false;

	if (channel >= dev_cfg->channels) {
		return -EINVAL;
	}

	chan_data = &data->dw_data.chan[channel];

	/*
	 * The channel can only be busy while it holds the controller powered.
	 * Hold a reference of our own for the register read, as the channel may
	 * be stopped and the controller powered off meanwhile.
	 */
	if (atomic_test_bit(data->pm_held, channel)) {
		int ret = pm_device_runtime_get(dev);

		/* the channel may be busy, it cannot be reported as idle */
		if (ret < 0) {
			return ret;
		}

		busy = (dw_read(dev_cfg->dw_cfg.base, DW_DMA_CHAN_EN) & DW_CHAN(channel)) != 0U;
		(void)pm_device_runtime_put(dev);
	}

	*stat = (struct dma_status) {
		.busy = busy,
		.dir = MEMORY_TO_MEMORY,
		.pending_length = busy ? chan_data->ptr_data.buffer_bytes : 0U,
	};

	return 0;
}

static int intel_adsp_dpdma_get_attribute(const struct device *dev, uint32_t type,
					  uint32_t *value)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;

	switch (type) {
	case DMA_ATTR_BUFFER_ADDRESS_ALIGNMENT:
		*value = dev_cfg->buf_addr_alignment;
		break;
	case DMA_ATTR_BUFFER_SIZE_ALIGNMENT:
		*value = dev_cfg->buf_size_alignment;
		break;
	case DMA_ATTR_COPY_ALIGNMENT:
		*value = dev_cfg->copy_alignment;
		break;
	case DMA_ATTR_MAX_BLOCK_COUNT:
		*value = CONFIG_DMA_DW_LLI_POOL_SIZE;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static bool intel_adsp_dpdma_chan_filter(const struct device *dev, int channel,
					 void *filter_param)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;

	ARG_UNUSED(filter_param);

	return channel >= 0 && (uint32_t)channel < dev_cfg->channels;
}

static int intel_adsp_dpdma_set_power(const struct device *dev, bool on)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;
	const mem_addr_t ctl = dev_cfg->shim + DPDMA_CTL;
	uint32_t val = sys_read32(ctl);

	/*
	 * Dynamic clock gating while the controller is powered can stall
	 * transfers to and from IMR, so keep the clock running while it is in use.
	 */
	if (on) {
		val |= DPDMA_CTL_SPA | DPDMA_CTL_DCGD;
	} else {
		val &= ~(DPDMA_CTL_SPA | DPDMA_CTL_DCGD);
	}
	sys_write32(val, ctl);

	/* The current power state follows the requested one once it is reached */
	if (!WAIT_FOR(((sys_read32(ctl) & DPDMA_CTL_CPA) != 0U) == on, DPDMA_POWER_TIMEOUT_US,
		      k_busy_wait(1))) {
		LOG_ERR("%s: power %s timeout", dev->name, on ? "up" : "down");
		return -ETIMEDOUT;
	}

	return 0;
}

static int intel_adsp_dpdma_read_caps(const struct device *dev)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;
	struct intel_adsp_dpdma_data *const data = dev->data;
	const bool powered = (sys_read32(dev_cfg->shim + DPDMA_CTL) & DPDMA_CTL_SPA) != 0U;
	uint32_t cap;
	int ret;

	if (!powered) {
		ret = intel_adsp_dpdma_set_power(dev, true);
		if (ret != 0) {
			return ret;
		}
	}

	cap = sys_read32(dev_cfg->shim + DPDMA_CAP);

	if (!powered) {
		ret = intel_adsp_dpdma_set_power(dev, false);
		if (ret != 0) {
			return ret;
		}
	}

	if (cap == UINT32_MAX) {
		LOG_ERR("%s: capability register not readable", dev->name);
		return -EIO;
	}

	if (FIELD_GET(DPDMA_CAP_CHC, cap) < dev_cfg->channels) {
		LOG_ERR("%s: %u channels configured but only %lu present", dev->name,
			dev_cfg->channels, FIELD_GET(DPDMA_CAP_CHC, cap));
		return -ENODEV;
	}

	/* The common DesignWare code handles transfers of up to 32 bytes */
	data->dw_data.max_data_size = MIN(4U << FIELD_GET(DPDMA_CAP_MTW, cap),
					  DPDMA_WIDE_DATA_SIZE);

	LOG_DBG("%s: cap %#x, max transfer width %u", dev->name, cap,
		data->dw_data.max_data_size);

	return 0;
}

static int intel_adsp_dpdma_power_on(const struct device *dev)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;
	int ret;

	ret = intel_adsp_dpdma_set_power(dev, true);
	if (ret != 0) {
		return ret;
	}

	/* The IP registers are reset whenever the controller is powered down */
	dw_write(dev_cfg->dw_cfg.base, DPDMA_GLOBAL_CFG, DPDMA_GLOBAL_CFG_DISABLE_EARLY_DATA);

	ret = dw_dma_setup(dev);
	if (ret != 0) {
		LOG_ERR("%s: setup failed %d", dev->name, ret);
		(void)intel_adsp_dpdma_set_power(dev, false);
		return ret;
	}

	/* Route the interrupts of all channels to the primary core */
	ACE_DINT[0].ie[ACE_INTL_DPDMA] = BIT_MASK(dev_cfg->channels);
	dev_cfg->dw_cfg.irq_config();

	LOG_DBG("%s: powered on", dev->name);

	return 0;
}

static int intel_adsp_dpdma_power_off(const struct device *dev)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;
	int ret;

	ACE_DINT[0].ie[ACE_INTL_DPDMA] = 0;
	dw_write(dev_cfg->dw_cfg.base, DW_DMA_CFG, 0);

	ret = intel_adsp_dpdma_set_power(dev, false);
	if (ret != 0) {
		/*
		 * The device stays active for runtime PM, so bring the controller
		 * back up rather than leave it disabled.
		 */
		(void)intel_adsp_dpdma_power_on(dev);
		return ret;
	}

	LOG_DBG("%s: powered off", dev->name);

	return 0;
}

static int intel_adsp_dpdma_pm_action(const struct device *dev, enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		return intel_adsp_dpdma_power_on(dev);
	case PM_DEVICE_ACTION_SUSPEND:
		return intel_adsp_dpdma_power_off(dev);
	case PM_DEVICE_ACTION_TURN_ON:
	case PM_DEVICE_ACTION_TURN_OFF:
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int intel_adsp_dpdma_init(const struct device *dev)
{
	const struct intel_adsp_dpdma_cfg *const dev_cfg = dev->config;
	struct dw_dma_dev_data *const dw_data = dev->data;
	int ret;

	dw_data->dma_ctx.magic = DMA_MAGIC;
	dw_data->dma_ctx.dma_channels = dev_cfg->channels;
	dw_data->dma_ctx.atomic = dw_data->channels_atomic;

	ret = intel_adsp_dpdma_read_caps(dev);
	if (ret != 0) {
		return ret;
	}

	return pm_device_driver_init(dev, intel_adsp_dpdma_pm_action);
}

static DEVICE_API(dma, intel_adsp_dpdma_driver_api) = {
	.config = intel_adsp_dpdma_config,
	.start = intel_adsp_dpdma_start,
	.stop = intel_adsp_dpdma_stop,
	.suspend = intel_adsp_dpdma_suspend,
	.resume = intel_adsp_dpdma_resume,
	.get_status = intel_adsp_dpdma_get_status,
	.get_attribute = intel_adsp_dpdma_get_attribute,
	.chan_filter = intel_adsp_dpdma_chan_filter,
	.chan_release = intel_adsp_dpdma_chan_release,
};

#define INTEL_ADSP_DPDMA_CHAN_ARB(i, _)	{ .class = 6, .weight = 0 }

#define INTEL_ADSP_DPDMA_INIT(inst)							\
	BUILD_ASSERT(DT_INST_PROP(inst, dma_channels) <= DW_CHAN_COUNT,			\
		     "too many DPDMA channels for CONFIG_DMA_DW_CHANNEL_COUNT");		\
											\
	static struct dw_drv_plat_data intel_adsp_dpdma##inst##_plat = {		\
		.chan = { LISTIFY(DW_CHAN_COUNT, INTEL_ADSP_DPDMA_CHAN_ARB, (,)) },	\
	};										\
											\
	static void intel_adsp_dpdma##inst##_irq_config(void)				\
	{										\
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), dw_dma_isr,	\
			    DEVICE_DT_INST_GET(inst), DT_INST_IRQ(inst, flags));		\
		irq_enable(DT_INST_IRQN(inst));						\
	}										\
											\
	static const struct intel_adsp_dpdma_cfg intel_adsp_dpdma##inst##_config = {	\
		.dw_cfg = {								\
			.base = DT_INST_REG_ADDR(inst),					\
			.irq_config = intel_adsp_dpdma##inst##_irq_config,		\
		},									\
		.shim = DT_INST_PROP_BY_IDX(inst, shim, 0),				\
		.channels = DT_INST_PROP(inst, dma_channels),				\
		.buf_addr_alignment = DT_INST_PROP(inst, dma_buf_addr_alignment),	\
		.buf_size_alignment = DT_INST_PROP(inst, dma_buf_size_alignment),	\
		.copy_alignment = DT_INST_PROP(inst, dma_copy_alignment),		\
	};										\
											\
	static struct intel_adsp_dpdma_data intel_adsp_dpdma##inst##_data = {		\
		.dw_data = {								\
			.channel_data = &intel_adsp_dpdma##inst##_plat,			\
		},									\
	};										\
											\
	PM_DEVICE_DT_INST_DEFINE(inst, intel_adsp_dpdma_pm_action);			\
											\
	DEVICE_DT_INST_DEFINE(inst, intel_adsp_dpdma_init, PM_DEVICE_DT_INST_GET(inst),	\
			      &intel_adsp_dpdma##inst##_data,					\
			      &intel_adsp_dpdma##inst##_config, POST_KERNEL,			\
			      CONFIG_DMA_INIT_PRIORITY, &intel_adsp_dpdma_driver_api);

DT_INST_FOREACH_STATUS_OKAY(INTEL_ADSP_DPDMA_INIT)
