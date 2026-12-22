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
#define CDMA_CDESC_OFFSET       0x08U
#define CDMA_CDESC_MSB_OFFSET   0x0CU
#define CDMA_TDESC_OFFSET       0x10U
#define CDMA_TDESC_MSB_OFFSET   0x14U
#define CDMA_SRCADDR_OFFSET     0x18U
#define CDMA_SRCADDR_MSB_OFFSET 0x1CU
#define CDMA_DSTADDR_OFFSET     0x20U
#define CDMA_DSTADDR_MSB_OFFSET 0x24U
#define CDMA_BTT_OFFSET         0x28U

/* Control register */
#define CDMA_CR_RESET        BIT(2)
#define CDMA_CR_SGMODE       BIT(3)
#define CDMA_CR_IRQ_IOC_EN   BIT(12)
#define CDMA_CR_IRQ_ERR_EN   BIT(14)
#define CDMA_CR_IRQ_EN       (CDMA_CR_IRQ_IOC_EN | CDMA_CR_IRQ_ERR_EN)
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

/* Descriptors must be 64 byte aligned and must not share a cache line with other data */
#ifdef CONFIG_DCACHE_LINE_SIZE
#define CDMA_BD_ALIGN MAX(64, CONFIG_DCACHE_LINE_SIZE)
#else
#define CDMA_BD_ALIGN 64
#endif

/* Pad the array to whole cache lines so that no other data shares the last line */
#define CDMA_BD_COUNT ROUND_UP(CONFIG_DMA_AMD_CDMA_SG_DESCRIPTORS, CDMA_BD_ALIGN / 64)

/* Hardware scatter-gather buffer descriptor */
struct dma_amd_cdma_bd {
	uint32_t next_desc;
	uint32_t next_desc_msb;
	uint32_t src_addr;
	uint32_t src_addr_msb;
	uint32_t dst_addr;
	uint32_t dst_addr_msb;
	uint32_t control;
	uint32_t status;
	uint32_t reserved[8];
} __aligned(64);

BUILD_ASSERT(sizeof(struct dma_amd_cdma_bd) == 64, "Unexpected descriptor size");

/* The sum of the block sizes of a transfer is kept in 32 bits */
BUILD_ASSERT((uint64_t)CONFIG_DMA_AMD_CDMA_SG_DESCRIPTORS * CDMA_MAX_TRANSFER_LEN <= UINT32_MAX,
	     "Too many descriptors for a 32 bit transfer size");

struct dma_amd_cdma_config {
	DEVICE_MMIO_ROM;
	const struct device *const *clocks;
	struct dma_amd_cdma_bd *bds;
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
	uint32_t total_size;
	uint32_t max_transfer_len;
	uint16_t num_bds;
	bool has_sg;
	bool sg_transfer;
	bool configured;
	bool busy;
	/* The reset after an error or stop timed out, the engine state is unknown */
	bool faulted;
	bool error_callback_dis;
};

/* Reset the engine and re-enable the interrupts, which the reset clears */
static int cdma_reset(const struct device *dev)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	sys_write32(CDMA_CR_RESET, base + CDMA_CR_OFFSET);

	if (!WAIT_FOR((sys_read32(base + CDMA_CR_OFFSET) & CDMA_CR_RESET) == 0U,
		      CDMA_RESET_TIMEOUT_US, k_busy_wait(1))) {
		return -ETIMEDOUT;
	}

	sys_write32(CDMA_CR_IRQ_DEFAULT, base + CDMA_CR_OFFSET);

	return 0;
}

/* Cache maintenance is a no-op on cores without a data cache */
static int cdma_cache_status(int ret)
{
	return (ret == -ENOTSUP) ? 0 : ret;
}

static bool cdma_range_fits(uint8_t addr_width, uint64_t addr, uint64_t size)
{
	uint64_t limit = (addr_width >= 64U) ? UINT64_MAX : (BIT64(addr_width) - 1U);

	return (addr <= limit) && ((size - 1U) <= (limit - addr));
}

static int cdma_check_block(const struct device *dev, const struct dma_block_config *blk)
{
	const struct dma_amd_cdma_config *cfg = dev->config;
	const struct dma_amd_cdma_data *data = dev->data;
	uint64_t align_mask;

	/*
	 * The gather and scatter enable bits only matter with a non-zero count, the generic tests
	 * set them to mark chained blocks.
	 */
	if ((blk->source_addr_adj != DMA_ADDR_ADJ_INCREMENT) ||
	    (blk->dest_addr_adj != DMA_ADDR_ADJ_INCREMENT) ||
	    ((blk->source_gather_en != 0U) && (blk->source_gather_count != 0U)) ||
	    ((blk->dest_scatter_en != 0U) && (blk->dest_scatter_count != 0U))) {
		LOG_ERR("%s: only incrementing addresses are supported", dev->name);
		return -ENOTSUP;
	}

	if ((blk->block_size == 0U) || (blk->block_size > data->max_transfer_len)) {
		LOG_ERR("%s: invalid block size %u", dev->name, blk->block_size);
		return -EINVAL;
	}

	if (!cfg->has_dre) {
		align_mask = (cfg->data_width / 8U) - 1U;
		if ((((uint64_t)blk->source_address | (uint64_t)blk->dest_address) & align_mask) !=
		    0U) {
			LOG_ERR("%s: unaligned transfer without DRE", dev->name);
			return -EINVAL;
		}
	}

	if (!cdma_range_fits(cfg->addr_width, blk->source_address, blk->block_size) ||
	    !cdma_range_fits(cfg->addr_width, blk->dest_address, blk->block_size)) {
		LOG_ERR("%s: address out of the %u bit range", dev->name, cfg->addr_width);
		return -EINVAL;
	}

	return 0;
}

/* Build the descriptor chain, the last descriptor points to itself */
static void cdma_build_bds(const struct dma_amd_cdma_config *cfg,
			   const struct dma_block_config *head)
{
	const struct dma_block_config *blk = head;
	uint32_t i = 0;

	while (blk != NULL) {
		struct dma_amd_cdma_bd *bd = &cfg->bds[i];
		uint64_t next = (uintptr_t)((blk->next_block != NULL) ? &cfg->bds[i + 1U] : bd);
		uint64_t src = blk->source_address;
		uint64_t dst = blk->dest_address;

		bd->next_desc = (uint32_t)next;
		bd->next_desc_msb = (uint32_t)(next >> 32);
		bd->src_addr = (uint32_t)src;
		bd->src_addr_msb = (uint32_t)(src >> 32);
		bd->dst_addr = (uint32_t)dst;
		bd->dst_addr_msb = (uint32_t)(dst >> 32);
		bd->control = blk->block_size;
		bd->status = 0U;

		blk = blk->next_block;
		i++;
	}
}

static void dma_amd_cdma_isr(const struct device *dev)
{
	struct dma_amd_cdma_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	dma_callback_t callback;
	k_spinlock_key_t key;
	void *user_data;
	uint32_t irq;
	uint32_t sr;
	int status;

	key = k_spin_lock(&data->lock);

	sr = sys_read32(base + CDMA_SR_OFFSET);
	irq = sr & CDMA_SR_IRQ_ALL;
	if (irq == 0U) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	/* The interrupt status bits are cleared by writing them back */
	sys_write32(irq, base + CDMA_SR_OFFSET);

	if (data->faulted || !data->busy) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	if ((irq & CDMA_SR_IRQ_ERR) != 0U) {
		/* The current descriptor register points at the descriptor that failed */
		LOG_ERR("%s: transfer error, status 0x%08x, descriptor 0x%08x", dev->name, sr,
			sys_read32(base + CDMA_CDESC_OFFSET));
		status = -EIO;
		/*
		 * The engine halts on an error and only a reset recovers it. The reset completes
		 * within a few cycles, so the bounded wait in the ISR is short.
		 */
		if (cdma_reset(dev) != 0) {
			LOG_ERR("%s: reset after error timed out", dev->name);
			data->faulted = true;
		}
	} else {
		/* The coalesce threshold is the descriptor count: this is the last one */
		status = DMA_STATUS_COMPLETE;
	}

	data->busy = false;

	callback = data->callback;
	user_data = data->user_data;
	if ((status != DMA_STATUS_COMPLETE) && data->error_callback_dis) {
		callback = NULL;
	}

	k_spin_unlock(&data->lock, key);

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
	uint32_t num_blocks = 0U;
	uint32_t total_size = 0U;
	k_spinlock_key_t key;
	uint32_t max_blocks;
	int ret;

	if (channel != 0U) {
		return -EINVAL;
	}

	if ((dma_cfg == NULL) || (dma_cfg->head_block == NULL)) {
		return -EINVAL;
	}

	if (dma_cfg->channel_direction != MEMORY_TO_MEMORY) {
		LOG_ERR("%s: only memory to memory transfers are supported", dev->name);
		return -ENOTSUP;
	}

	if (dma_cfg->cyclic != 0U) {
		LOG_ERR("%s: cyclic transfers are not supported", dev->name);
		return -ENOTSUP;
	}

	max_blocks = data->has_sg ? CONFIG_DMA_AMD_CDMA_SG_DESCRIPTORS : 1U;

	for (blk = dma_cfg->head_block; blk != NULL; blk = blk->next_block) {
		if (num_blocks == max_blocks) {
			LOG_ERR("%s: more than %u blocks", dev->name, max_blocks);
			/* A simple-only build cannot chain blocks, else the list is too long */
			return data->has_sg ? -EINVAL : -ENOTSUP;
		}

		ret = cdma_check_block(dev, blk);
		if (ret != 0) {
			return ret;
		}

		num_blocks++;
		total_size += blk->block_size;
	}

	if ((dma_cfg->block_count != 0U) && (dma_cfg->block_count != num_blocks)) {
		LOG_ERR("%s: block_count %u does not match the %u linked blocks", dev->name,
			dma_cfg->block_count, num_blocks);
		return -EINVAL;
	}

	if ((num_blocks > 1U) && (dma_cfg->complete_callback_en != 0U)) {
		LOG_ERR("%s: callbacks per block are not supported", dev->name);
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);

	if (data->busy || data->faulted) {
		ret = -EBUSY;
	} else {
		if (num_blocks == 1U) {
			data->sg_transfer = false;
			data->src_addr = dma_cfg->head_block->source_address;
			data->dst_addr = dma_cfg->head_block->dest_address;
		} else {
			data->sg_transfer = true;
			cdma_build_bds(cfg, dma_cfg->head_block);
		}

		data->num_bds = num_blocks;
		data->total_size = total_size;
		data->callback = dma_cfg->dma_callback;
		data->user_data = dma_cfg->user_data;
		data->error_callback_dis = (dma_cfg->error_callback_dis != 0U);
		data->configured = true;
		ret = 0;
	}

	k_spin_unlock(&data->lock, key);

	return ret;
}

static int cdma_start_simple(const struct device *dev)
{
	const struct dma_amd_cdma_config *cfg = dev->config;
	struct dma_amd_cdma_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	data->busy = true;

	if (data->has_sg) {
		/* Leave scatter-gather mode and the coalesce threshold of a previous transfer */
		sys_write32(CDMA_CR_IRQ_DEFAULT, base + CDMA_CR_OFFSET);
	}

	sys_write32((uint32_t)data->src_addr, base + CDMA_SRCADDR_OFFSET);
	sys_write32((uint32_t)data->dst_addr, base + CDMA_DSTADDR_OFFSET);
	if (cfg->addr_width > 32U) {
		sys_write32((uint32_t)(data->src_addr >> 32), base + CDMA_SRCADDR_MSB_OFFSET);
		sys_write32((uint32_t)(data->dst_addr >> 32), base + CDMA_DSTADDR_MSB_OFFSET);
	}

	/* Writing the BTT register starts the transfer */
	sys_write32(data->total_size, base + CDMA_BTT_OFFSET);

	return 0;
}

static int cdma_start_sg(const struct device *dev)
{
	const struct dma_amd_cdma_config *cfg = dev->config;
	struct dma_amd_cdma_data *data = dev->data;
	uint64_t last = (uintptr_t)&cfg->bds[data->num_bds - 1U];
	uint64_t first = (uintptr_t)&cfg->bds[0];
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	/* The engine reads the descriptors, the data buffers are the caller's to maintain */
	if (!cfg->dma_coherent) {
		int ret = cdma_cache_status(
			sys_cache_data_flush_range(cfg->bds, data->num_bds * sizeof(cfg->bds[0])));

		if (ret != 0) {
			return ret;
		}
	}

	data->busy = true;

	/* The coalesce threshold is the descriptor count: one interrupt after the last one */
	sys_write32(CDMA_CR_IRQ_EN | CDMA_CR_SGMODE |
			    FIELD_PREP(CDMA_CR_COALESCE_MSK, data->num_bds),
		    base + CDMA_CR_OFFSET);

	sys_write32((uint32_t)first, base + CDMA_CDESC_OFFSET);
	if (cfg->addr_width > 32U) {
		sys_write32((uint32_t)(first >> 32), base + CDMA_CDESC_MSB_OFFSET);
	}

	/* The tail descriptor write starts the transfer, its MSB write with wide addresses */
	sys_write32((uint32_t)last, base + CDMA_TDESC_OFFSET);
	if (cfg->addr_width > 32U) {
		sys_write32((uint32_t)(last >> 32), base + CDMA_TDESC_MSB_OFFSET);
	}

	return 0;
}

static int dma_amd_cdma_start(const struct device *dev, uint32_t channel)
{
	struct dma_amd_cdma_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;
	int ret;

	if (channel != 0U) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	if (!data->configured) {
		ret = -EINVAL;
	} else if (data->busy || data->faulted ||
		   ((sys_read32(base + CDMA_SR_OFFSET) & CDMA_SR_IDLE) == 0U)) {
		ret = -EBUSY;
	} else if (data->sg_transfer) {
		ret = cdma_start_sg(dev);
	} else {
		ret = cdma_start_simple(dev);
	}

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

	/*
	 * The engine has no halt control, a reset aborts the transfer in flight. If the reset
	 * times out the engine may still own its descriptors, so stay faulted until a later stop()
	 * succeeds.
	 */
	ret = cdma_reset(dev);
	data->faulted = (ret != 0);
	data->busy = false;

	k_spin_unlock(&data->lock, key);

	return ret;
}

static int dma_amd_cdma_get_status(const struct device *dev, uint32_t channel,
				   struct dma_status *stat)
{
	struct dma_amd_cdma_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;
	bool busy;

	if ((channel != 0U) || (stat == NULL)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	busy = data->busy || data->faulted ||
	       ((sys_read32(base + CDMA_SR_OFFSET) & CDMA_SR_IDLE) == 0U);

	(void)memset(stat, 0, sizeof(*stat));
	stat->busy = busy;
	stat->dir = MEMORY_TO_MEMORY;
	/* The engine does not report progress, so a running transfer is pending as a whole */
	stat->pending_length = busy ? data->total_size : 0U;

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
	mm_reg_t base;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);

	for (uint8_t i = 0; i < cfg->num_clocks; i++) {
		ret = clock_control_on(cfg->clocks[i], NULL);
		if (ret < 0) {
			LOG_ERR("%s: failed to enable clock %u: %d", dev->name, i, ret);
			return ret;
		}
	}

	/* Scatter-gather support is a synthesis option that only the status register reports */
	data->has_sg = (sys_read32(base + CDMA_SR_OFFSET) & CDMA_SR_SGINCLD) != 0U;

	if (data->has_sg &&
	    !cdma_range_fits(cfg->addr_width, (uintptr_t)cfg->bds,
			     CONFIG_DMA_AMD_CDMA_SG_DESCRIPTORS * sizeof(cfg->bds[0]))) {
		LOG_ERR("%s: descriptors outside of the %u bit address range", dev->name,
			cfg->addr_width);
		return -EINVAL;
	}

	/* The lite build without scatter-gather limits a transfer to a single burst */
	if (cfg->is_lite && !data->has_sg) {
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
	static struct dma_amd_cdma_bd dma_amd_cdma##n##_bds[CDMA_BD_COUNT]                         \
		__aligned(CDMA_BD_ALIGN);                                                          \
	static void dma_amd_cdma##n##_irq_configure(void)                                          \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), dma_amd_cdma_isr,           \
			    DEVICE_DT_INST_GET(n), CDMA_IRQ_FLAGS(n));                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
	static const struct dma_amd_cdma_config dma_amd_cdma##n##_config = {                       \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clocks = CDMA_CLOCKS_GET(n),                                                      \
		.bds = dma_amd_cdma##n##_bds,                                                      \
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
