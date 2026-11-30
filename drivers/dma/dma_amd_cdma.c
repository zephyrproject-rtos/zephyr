/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amd_axi_cdma_1_00_a

#include <errno.h>
#include <string.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(dma_amd_cdma, CONFIG_DMA_LOG_LEVEL);

/* Register offsets */
#define CDMA_CR_OFFSET          0x00U
#define CDMA_SR_OFFSET          0x04U
#define CDMA_SRCADDR_OFFSET     0x18U
#define CDMA_SRCADDR_MSB_OFFSET 0x1CU
#define CDMA_DSTADDR_OFFSET     0x20U
#define CDMA_DSTADDR_MSB_OFFSET 0x24U
#define CDMA_BTT_OFFSET         0x28U

/* Control register */
#define CDMA_CR_RESET      BIT(2)
#define CDMA_CR_IRQ_IOC_EN BIT(12)
#define CDMA_CR_IRQ_ERR_EN BIT(14)
#define CDMA_CR_IRQ_EN     (CDMA_CR_IRQ_IOC_EN | CDMA_CR_IRQ_ERR_EN)
#define CDMA_CR_COALESCE_MSK GENMASK(23, 16)

/* The interrupt threshold is valid from 1, the reset value */
#define CDMA_CR_IRQ_DEFAULT (CDMA_CR_IRQ_EN | FIELD_PREP(CDMA_CR_COALESCE_MSK, 1U))

/* Status register, the interrupt status bits mirror the enable bits of the control register */
#define CDMA_SR_IDLE    BIT(1)
#define CDMA_SR_SGINCLD BIT(3)
#define CDMA_SR_IRQ_IOC BIT(12)
#define CDMA_SR_IRQ_ERR BIT(14)
#define CDMA_SR_IRQ_ALL (CDMA_SR_IRQ_IOC | CDMA_SR_IRQ_ERR)

/* The BTT register is 23 bits wide in all IP versions, newer versions can be configured wider */
#define CDMA_MAX_TRANSFER_LEN 0x7FFFFFU

#define CDMA_RESET_TIMEOUT_US 1000U

struct dma_amd_cdma_config {
	DEVICE_MMIO_ROM;
	const struct device *const *clocks;
	void (*irq_configure)(void);
	uint8_t num_clocks;
	uint16_t data_width;
	uint8_t addr_width;
	uint16_t max_burst_len;
	bool has_dre;
	bool is_lite;
	bool dma_coherent;
};

struct dma_amd_cdma_data {
	/* dma_context shall be the first member */
	struct dma_context ctx;
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
	dma_callback_t callback;
	void *user_data;
	uint64_t src_addr;
	uint64_t dst_addr;
	uint32_t block_size;
	uint32_t max_transfer_len;
	bool configured;
	bool busy;
	bool error_callback_dis;
};

static inline uint32_t cdma_read(const struct device *dev, uint32_t offset)
{
	return sys_read32(DEVICE_MMIO_GET(dev) + offset);
}

static inline void cdma_write(const struct device *dev, uint32_t offset, uint32_t val)
{
	sys_write32(val, DEVICE_MMIO_GET(dev) + offset);
}

/* Reset the engine and re-enable the interrupts, which the reset clears */
static int cdma_reset(const struct device *dev)
{
	cdma_write(dev, CDMA_CR_OFFSET, CDMA_CR_RESET);

	if (!WAIT_FOR((cdma_read(dev, CDMA_CR_OFFSET) & CDMA_CR_RESET) == 0U, CDMA_RESET_TIMEOUT_US,
		      k_busy_wait(1))) {
		return -ETIMEDOUT;
	}

	cdma_write(dev, CDMA_CR_OFFSET, CDMA_CR_IRQ_DEFAULT);

	return 0;
}

/* Cache maintenance is a no-op on cores without a data cache */
static int cdma_cache_status(int ret)
{
	return (ret == -ENOTSUP) ? 0 : ret;
}

static bool cdma_range_fits(uint8_t addr_width, uint64_t addr, uint32_t size)
{
	uint64_t limit = (addr_width >= 64U) ? UINT64_MAX : (BIT64(addr_width) - 1U);

	return (addr <= limit) && ((uint64_t)(size - 1U) <= (limit - addr));
}

static void dma_amd_cdma_isr(const struct device *dev)
{
	const struct dma_amd_cdma_config *cfg = dev->config;
	struct dma_amd_cdma_data *data = dev->data;
	dma_callback_t callback;
	void *user_data;
	uint64_t dst_addr;
	uint32_t block_size;
	uint32_t sr;
	uint32_t irq;
	int status;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);

	sr = cdma_read(dev, CDMA_SR_OFFSET);
	irq = sr & CDMA_SR_IRQ_ALL;
	if (irq == 0U) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	/* The interrupt status bits are cleared by writing them back */
	cdma_write(dev, CDMA_SR_OFFSET, irq);

	if ((irq & CDMA_SR_IRQ_ERR) != 0U) {
		LOG_ERR("%s: transfer error, status 0x%08x", dev->name, sr);
		status = -EIO;
		/*
		 * The engine halts on an error and only a reset recovers it. The reset completes
		 * within a few cycles, so the bounded wait in the ISR is short.
		 */
		if (cdma_reset(dev) != 0) {
			LOG_ERR("%s: reset after error timed out", dev->name);
		}
	} else if ((irq & CDMA_SR_IRQ_IOC) != 0U) {
		status = DMA_STATUS_COMPLETE;
	} else {
		k_spin_unlock(&data->lock, key);
		return;
	}

	data->busy = false;
	callback = data->callback;
	user_data = data->user_data;
	dst_addr = data->dst_addr;
	block_size = data->block_size;
	if (status != DMA_STATUS_COMPLETE && data->error_callback_dis) {
		callback = NULL;
	}

	k_spin_unlock(&data->lock, key);

	if (status == DMA_STATUS_COMPLETE && !cfg->dma_coherent) {
		int ret = cdma_cache_status(
			sys_cache_data_invd_range((void *)(uintptr_t)dst_addr, block_size));

		if (ret != 0) {
			LOG_ERR("%s: cache invalidate failed: %d", dev->name, ret);
			status = ret;
		}
	}

	if (callback != NULL) {
		callback(dev, user_data, 0, status);
	}
}

static int dma_amd_cdma_configure(const struct device *dev, uint32_t channel,
				  struct dma_config *dma_cfg)
{
	const struct dma_amd_cdma_config *cfg = dev->config;
	struct dma_amd_cdma_data *data = dev->data;
	const struct dma_block_config *blk;
	uint64_t align_mask;
	k_spinlock_key_t key;
	int ret = 0;

	if (channel != 0U) {
		return -EINVAL;
	}

	if ((dma_cfg == NULL) || (dma_cfg->head_block == NULL)) {
		return -EINVAL;
	}

	blk = dma_cfg->head_block;

	if (dma_cfg->channel_direction != MEMORY_TO_MEMORY) {
		LOG_ERR("%s: only memory to memory transfers are supported", dev->name);
		return -ENOTSUP;
	}

	if ((dma_cfg->block_count > 1U) || (blk->next_block != NULL)) {
		LOG_ERR("%s: only a single block is supported", dev->name);
		return -ENOTSUP;
	}

	if ((blk->source_addr_adj != DMA_ADDR_ADJ_INCREMENT) ||
	    (blk->dest_addr_adj != DMA_ADDR_ADJ_INCREMENT) || (blk->source_gather_en != 0U) ||
	    (blk->dest_scatter_en != 0U)) {
		LOG_ERR("%s: only incrementing addresses are supported", dev->name);
		return -ENOTSUP;
	}

	if (!cfg->has_dre) {
		align_mask = (cfg->data_width / 8U) - 1U;
		if ((((uint64_t)blk->source_address | (uint64_t)blk->dest_address) & align_mask) !=
		    0U) {
			LOG_ERR("%s: unaligned transfer without DRE", dev->name);
			return -EINVAL;
		}
	}

	key = k_spin_lock(&data->lock);

	if (data->busy) {
		ret = -EBUSY;
	} else if ((blk->block_size == 0U) || (blk->block_size > data->max_transfer_len)) {
		LOG_ERR("%s: invalid block size %u", dev->name, blk->block_size);
		ret = -EINVAL;
	} else if (!cdma_range_fits(cfg->addr_width, blk->source_address, blk->block_size) ||
		   !cdma_range_fits(cfg->addr_width, blk->dest_address, blk->block_size)) {
		LOG_ERR("%s: address out of the %u bit range", dev->name, cfg->addr_width);
		ret = -EINVAL;
	} else {
		data->src_addr = blk->source_address;
		data->dst_addr = blk->dest_address;
		data->block_size = blk->block_size;
		data->callback = dma_cfg->dma_callback;
		data->user_data = dma_cfg->user_data;
		data->error_callback_dis = (dma_cfg->error_callback_dis != 0U);
		data->configured = true;
	}

	k_spin_unlock(&data->lock, key);

	return ret;
}

static int dma_amd_cdma_start(const struct device *dev, uint32_t channel)
{
	const struct dma_amd_cdma_config *cfg = dev->config;
	struct dma_amd_cdma_data *data = dev->data;
	k_spinlock_key_t key;
	int ret = 0;

	if (channel != 0U) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	if (!data->configured) {
		ret = -EINVAL;
		goto unlock;
	}

	if (data->busy || ((cdma_read(dev, CDMA_SR_OFFSET) & CDMA_SR_IDLE) == 0U)) {
		ret = -EBUSY;
		goto unlock;
	}

	if (!cfg->dma_coherent) {
		ret = cdma_cache_status(sys_cache_data_flush_range(
			(void *)(uintptr_t)data->src_addr, data->block_size));
		if (ret != 0) {
			goto unlock;
		}

		/* Drop stale and dirty destination lines so they cannot overwrite the result */
		ret = cdma_cache_status(sys_cache_data_flush_and_invd_range(
			(void *)(uintptr_t)data->dst_addr, data->block_size));
		if (ret != 0) {
			goto unlock;
		}
	}

	data->busy = true;

	cdma_write(dev, CDMA_SRCADDR_OFFSET, (uint32_t)data->src_addr);
	cdma_write(dev, CDMA_DSTADDR_OFFSET, (uint32_t)data->dst_addr);
	if (cfg->addr_width > 32U) {
		cdma_write(dev, CDMA_SRCADDR_MSB_OFFSET, (uint32_t)(data->src_addr >> 32));
		cdma_write(dev, CDMA_DSTADDR_MSB_OFFSET, (uint32_t)(data->dst_addr >> 32));
	}

	/* Writing the BTT register starts the transfer */
	cdma_write(dev, CDMA_BTT_OFFSET, data->block_size);

unlock:
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int dma_amd_cdma_stop(const struct device *dev, uint32_t channel)
{
	struct dma_amd_cdma_data *data = dev->data;
	k_spinlock_key_t key;
	int ret;

	if (channel != 0U) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	/* The engine has no halt control, a reset aborts the transfer in flight */
	ret = cdma_reset(dev);
	data->busy = false;

	k_spin_unlock(&data->lock, key);

	return ret;
}

static int dma_amd_cdma_get_status(const struct device *dev, uint32_t channel,
				   struct dma_status *stat)
{
	struct dma_amd_cdma_data *data = dev->data;
	k_spinlock_key_t key;
	bool busy;

	if ((channel != 0U) || (stat == NULL)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	busy = data->busy || ((cdma_read(dev, CDMA_SR_OFFSET) & CDMA_SR_IDLE) == 0U);

	(void)memset(stat, 0, sizeof(*stat));
	stat->busy = busy;
	stat->dir = MEMORY_TO_MEMORY;
	/* The engine does not report progress, so a running transfer is pending as a whole */
	stat->pending_length = busy ? data->block_size : 0U;

	k_spin_unlock(&data->lock, key);

	return 0;
}

static DEVICE_API(dma, dma_amd_cdma_driver_api) = {
	.config = dma_amd_cdma_configure,
	.start = dma_amd_cdma_start,
	.stop = dma_amd_cdma_stop,
	.get_status = dma_amd_cdma_get_status,
};

static int dma_amd_cdma_init(const struct device *dev)
{
	const struct dma_amd_cdma_config *cfg = dev->config;
	struct dma_amd_cdma_data *data = dev->data;
	uint32_t word_bytes = cfg->data_width / 8U;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	for (uint8_t i = 0; i < cfg->num_clocks; i++) {
		ret = clock_control_on(cfg->clocks[i], NULL);
		if (ret < 0) {
			LOG_ERR("%s: failed to enable clock %u: %d", dev->name, i, ret);
			return ret;
		}
	}

	/* The lite build without scatter-gather limits a transfer to a single burst */
	if (cfg->is_lite && ((cdma_read(dev, CDMA_SR_OFFSET) & CDMA_SR_SGINCLD) == 0U)) {
		data->max_transfer_len =
			MIN(word_bytes * cfg->max_burst_len, CDMA_MAX_TRANSFER_LEN);
	} else {
		data->max_transfer_len = CDMA_MAX_TRANSFER_LEN;
	}

	ret = cdma_reset(dev);
	if (ret != 0) {
		LOG_ERR("%s: reset failed: %d", dev->name, ret);
		return ret;
	}

	cfg->irq_configure();

	return 0;
}

/* Not every interrupt controller has a flags cell */
#define CDMA_IRQ_FLAGS(n) COND_CODE_1(DT_INST_IRQ_HAS_CELL(n, flags), (DT_INST_IRQ(n, flags)), (0))

#define CDMA_CLOCK_GET(node_id, prop, idx) DEVICE_DT_GET(DT_PHANDLE_BY_IDX(node_id, prop, idx))

#define CDMA_CLOCKS_DEFINE(n)                                                                      \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, clocks),                                              \
		    (static const struct device *const dma_amd_cdma##n##_clocks[] = {           \
			     DT_INST_FOREACH_PROP_ELEM_SEP(n, clocks, CDMA_CLOCK_GET, (,))};),     \
		    ())

#define CDMA_CLOCKS_GET(n)                                                                         \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, clocks), (dma_amd_cdma##n##_clocks), (NULL))

#define AMD_CDMA_INIT(n)                                                                           \
	CDMA_CLOCKS_DEFINE(n)                                                                      \
	static ATOMIC_DEFINE(dma_amd_cdma##n##_channels, 1);                                       \
	static void dma_amd_cdma##n##_irq_configure(void)                                          \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), dma_amd_cdma_isr,           \
			    DEVICE_DT_INST_GET(n), CDMA_IRQ_FLAGS(n));                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
	static const struct dma_amd_cdma_config dma_amd_cdma##n##_config = {                       \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clocks = CDMA_CLOCKS_GET(n),                                                      \
		.irq_configure = dma_amd_cdma##n##_irq_configure,                                  \
		.num_clocks = DT_INST_PROP_LEN_OR(n, clocks, 0),                                   \
		.data_width = DT_INST_PROP(n, xlnx_datawidth),                                     \
		.addr_width = DT_INST_PROP(n, xlnx_addrwidth),                                     \
		.max_burst_len = DT_INST_PROP(n, xlnx_max_burst_len),                              \
		.has_dre = DT_INST_PROP(n, xlnx_include_dre),                                      \
		.is_lite = DT_INST_PROP(n, xlnx_lite_mode),                                        \
		.dma_coherent = DT_INST_PROP(n, dma_coherent),                                     \
	};                                                                                         \
	static struct dma_amd_cdma_data dma_amd_cdma##n##_data = {                                 \
		.ctx = {.magic = DMA_MAGIC,                                                        \
			.dma_channels = 1,                                                         \
			.atomic = dma_amd_cdma##n##_channels},                                     \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, dma_amd_cdma_init, NULL, &dma_amd_cdma##n##_data,                 \
			      &dma_amd_cdma##n##_config, POST_KERNEL, CONFIG_DMA_INIT_PRIORITY,    \
			      &dma_amd_cdma_driver_api);

DT_INST_FOREACH_STATUS_OKAY(AMD_CDMA_INIT)
