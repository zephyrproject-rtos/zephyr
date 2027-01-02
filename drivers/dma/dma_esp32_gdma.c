/*
 * Copyright (c) 2022-2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT espressif_esp32_gdma

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dma_esp32_gdma, CONFIG_DMA_LOG_LEVEL);

#include <hal/gdma_hal.h>
#include <hal/gdma_hal_ahb.h>
#if defined(SOC_AXI_GDMA_SUPPORTED)
#include <hal/gdma_hal_axi.h>
#include <hal/ahb_dma_ll.h>
#include <hal/axi_dma_ll.h>
#endif
#include <hal/gdma_channel.h>
#include <hal/gdma_ll.h>
#include <hal/dma_types.h>
#include <hal/gdma_types.h>
#include <zephyr/cache.h>

#include <soc.h>
#include <esp_memory_utils.h>
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_esp32.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/interrupt_controller/intc_esp32.h>
#include <zephyr/pm/policy.h>

#if CONFIG_SOC_FAMILY_ESPRESSIF_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP &&                         \
	SOC_GDMA_SUPPORT_SLEEP_RETENTION
#define GDMA_SLEEP_RETENTION_ENABLED 1
#else
#define GDMA_SLEEP_RETENTION_ENABLED 0
#endif

#if GDMA_SLEEP_RETENTION_ENABLED
#include <gdma_priv.h>
#include <esp_private/sleep_retention.h>

static esp_err_t gdma_create_sleep_retention_cb(void *arg)
{
	const gdma_retention_desc_t *ctx = (const gdma_retention_desc_t *)arg;

	return sleep_retention_entries_create(ctx->link_list, ctx->link_num,
					      REGDMA_LINK_PRI_GDMA, ctx->module_id);
}
#endif

#define DMA_MAX_CHANNEL GDMA_LL_PAIRS_PER_INST

/*
 * On some SoCs (ESP32-C2, ESP32-C3) RX and TX of a channel pair share a
 * single interrupt source. Detect this from DT by comparing the number of
 * interrupts against the number of channel pairs.
 */
#define DMA_ESP32_SHARED_IRQ (DT_NUM_IRQS(DT_DRV_INST(0)) == DT_INST_PROP(0, dma_channels) / 2)

#if defined(SOC_AXI_GDMA_SUPPORTED)
/*
 * On dual-bus SoCs the hal defines GDMA_LL_*_EVENT_MASK as the AHB variant,
 * but the driver also drives the AXI instance. Redefine them to pick the AXI
 * or AHB variant from the runtime is_axi flag so call sites stay bus-agnostic.
 */
#undef GDMA_LL_RX_EVENT_MASK
#undef GDMA_LL_TX_EVENT_MASK
#define GDMA_LL_RX_EVENT_MASK (data->is_axi ? AXI_DMA_LL_RX_EVENT_MASK : AHB_DMA_LL_RX_EVENT_MASK)
#define GDMA_LL_TX_EVENT_MASK (data->is_axi ? AXI_DMA_LL_TX_EVENT_MASK : AHB_DMA_LL_TX_EVENT_MASK)
#elif !defined(GDMA_LL_RX_EVENT_MASK)
/*
 * Some AHB-only SoCs (e.g. esp32c5) also dropped the generic event-mask
 * macros, exposing only the AHB variant. Fall back to it.
 */
#define GDMA_LL_RX_EVENT_MASK AHB_DMA_LL_RX_EVENT_MASK
#define GDMA_LL_TX_EVENT_MASK AHB_DMA_LL_TX_EVENT_MASK
#endif

struct dma_esp32_data {
	gdma_hal_context_t hal;
	/* Guards peripheral selection and channel descriptor state. */
	struct k_spinlock lock;
#if defined(SOC_AXI_GDMA_SUPPORTED)
	bool is_axi;
#endif
};

enum dma_channel_dir {
	DMA_RX,
	DMA_TX,
	DMA_UNCONFIGURED
};

struct irq_config {
	uint8_t irq_source;
	uint8_t irq_priority;
	int irq_flags;
};

/*
 * AXI DMA requires 8-byte aligned descriptors (16 bytes each); AHB-only SoCs
 * use 4-byte aligned ones (12 bytes). Use the larger type when AXI is present
 * so it works for both AHB and AXI instances.
 */
#if defined(SOC_AXI_GDMA_SUPPORTED)
typedef dma_descriptor_align8_t esp_dma_desc_t;
#else
typedef dma_descriptor_t esp_dma_desc_t;
#endif

/* CONFIG_DCACHE_LINE_SIZE can be narrower than the line the cache really
 * uses, so take the widest line in this build.
 */
#if defined(CONFIG_DCACHE)
#if defined(CONFIG_SOC_ESP32P4_CACHE_L2_LINE_SIZE)
#define DMA_ESP32_SOC_CACHE_LINE CONFIG_SOC_ESP32P4_CACHE_L2_LINE_SIZE
#elif defined(CONFIG_SOC_ESP32S3_DATA_CACHE_LINE_SIZE)
#define DMA_ESP32_SOC_CACHE_LINE CONFIG_SOC_ESP32S3_DATA_CACHE_LINE_SIZE
#else
#define DMA_ESP32_SOC_CACHE_LINE 0
#endif
#define DMA_ESP32_CACHE_LINE MAX(CONFIG_DCACHE_LINE_SIZE, DMA_ESP32_SOC_CACHE_LINE)
#endif

/* The controller reads the descriptors and writes them back, so where the
 * memory holding them is cached they get cache lines of their own: a line
 * shared with the channel's bookkeeping would be flushed with stale
 * descriptor words, or written back over the controller's updates.
 */
#if defined(CONFIG_DCACHE)
#define DMA_ESP32_DESC_ALIGN DMA_ESP32_CACHE_LINE
#else
#define DMA_ESP32_DESC_ALIGN __alignof__(esp_dma_desc_t)
#endif

struct dma_esp32_channel {
	uint8_t dir;
	uint8_t channel_id;
	int periph_id;
	/* The peripheral a memory-to-memory pair selects, but does not use */
	int m2m_periph_id;
	/* Burst length from dma_config(), applied again by dma_reload() */
	uint32_t burst_length;
	dma_callback_t cb;
	void *user_data;
	union {
		esp_dma_desc_t desc_list[CONFIG_DMA_ESP32_MAX_DESCRIPTOR_NUM];
		uint8_t desc_lines[ROUND_UP(CONFIG_DMA_ESP32_MAX_DESCRIPTOR_NUM *
						    sizeof(esp_dma_desc_t),
					    DMA_ESP32_DESC_ALIGN)];
	} __aligned(DMA_ESP32_DESC_ALIGN);
	/*
	 * TX reload with a transfer in flight: the halves of desc_list are
	 * used in turn, tail is the last descriptor of the chain, in_flight
	 * the chains not completed.
	 */
	esp_dma_desc_t *tail;
	esp_dma_desc_t *tail_prev;
	uint8_t next_slot;
	uint8_t in_flight;
	/* TX: from dma_start() until the last chain's EOF or dma_stop() */
	bool running;
	/* TX: a chain is linked behind the one in flight */
	bool restart_pending;
	/* A full replacement excludes append and RX ISR cache readers. */
	bool preparing;
	/* The inactive TX slot is reserved; stop may still quiesce the channel. */
	bool appending;
	uint32_t readers;
#if CONFIG_PM
	bool pm_lock_held;
#endif
};

struct dma_esp32_config {
	struct irq_config *irq_config;
	uint8_t irq_size;
	void **irq_handlers;
	uint8_t dma_channel_max;
	uint8_t sram_alignment;
	struct dma_esp32_channel dma_channel[DMA_MAX_CHANNEL * 2];
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
};

/*
 * A memory-to-memory pair still selects a peripheral ID, and a channel sharing
 * that ID with it, say the SPI2 one, then starves. Pick the highest ID that no
 * other channel selects; when it belongs to a real peripheral, configuring that
 * peripheral's channel later moves the pair off it.
 */
static int get_m2m_periph_id(const struct dma_esp32_config *config, uint8_t channel_id)
{
	uint32_t free_mask = GDMA_LL_M2M_FREE_PERIPH_ID_MASK;

	for (int i = 0; i < config->dma_channel_max; i++) {
		const struct dma_esp32_channel *ch = &config->dma_channel[i];
		int id = ch->periph_id == SOC_GDMA_TRIG_PERIPH_M2M0 ? ch->m2m_periph_id
								    : ch->periph_id;

		if (ch->dir != DMA_UNCONFIGURED && ch->channel_id != channel_id && id >= 0 &&
		    id < 32) {
			free_mask &= ~BIT(id);
		}
	}

	if (free_mask == 0) {
		return -EBUSY;
	}

	return 31 - __builtin_clz(free_mask);
}

/* LL wrappers: dual-bus SoCs have AHB and AXI; others use the unified API. */
#if defined(SOC_AXI_GDMA_SUPPORTED)

static inline bool dma_ll_rx_is_fsm_idle(struct dma_esp32_data *data, int ch)
{
	if (data->is_axi) {
		return axi_dma_ll_rx_is_desc_fsm_idle(data->hal.axi_dma_dev, ch);
	}
	return ahb_dma_ll_rx_is_desc_fsm_idle(data->hal.ahb_dma_dev, ch);
}

static inline bool dma_ll_tx_is_fsm_idle(struct dma_esp32_data *data, int ch)
{
	if (data->is_axi) {
		return axi_dma_ll_tx_is_desc_fsm_idle(data->hal.axi_dma_dev, ch);
	}
	return ahb_dma_ll_tx_is_desc_fsm_idle(data->hal.ahb_dma_dev, ch);
}

static inline intptr_t dma_ll_rx_get_prefetched_desc(struct dma_esp32_data *data, int ch)
{
	if (data->is_axi) {
		return axi_dma_ll_rx_get_prefetched_desc_addr(data->hal.axi_dma_dev, ch);
	}
	return ahb_dma_ll_rx_get_prefetched_desc_addr(data->hal.ahb_dma_dev, ch);
}

static inline intptr_t dma_ll_tx_get_prefetched_desc(struct dma_esp32_data *data, int ch)
{
	if (data->is_axi) {
		return axi_dma_ll_tx_get_prefetched_desc_addr(data->hal.axi_dma_dev, ch);
	}
	return ahb_dma_ll_tx_get_prefetched_desc_addr(data->hal.ahb_dma_dev, ch);
}

static inline intptr_t dma_ll_rx_get_suc_eof_desc(struct dma_esp32_data *data, int ch)
{
	if (data->is_axi) {
		return axi_dma_ll_rx_get_success_eof_desc_addr(data->hal.axi_dma_dev, ch);
	}
	return ahb_dma_ll_rx_get_success_eof_desc_addr(data->hal.ahb_dma_dev, ch);
}

static inline void dma_ll_force_reg_clock(struct dma_esp32_data *data, bool en)
{
	if (data->is_axi) {
		axi_dma_ll_force_enable_reg_clock(data->hal.axi_dma_dev, en);
	} else {
		ahb_dma_ll_force_enable_reg_clock(data->hal.ahb_dma_dev, en);
	}
}

#else /* !SOC_AXI_GDMA_SUPPORTED */

static inline bool dma_ll_rx_is_fsm_idle(struct dma_esp32_data *data, int ch)
{
	return gdma_ll_rx_is_desc_fsm_idle(data->hal.dev, ch);
}

static inline bool dma_ll_tx_is_fsm_idle(struct dma_esp32_data *data, int ch)
{
	return gdma_ll_tx_is_desc_fsm_idle(data->hal.dev, ch);
}

static inline intptr_t dma_ll_rx_get_prefetched_desc(struct dma_esp32_data *data, int ch)
{
	return gdma_ll_rx_get_prefetched_desc_addr(data->hal.dev, ch);
}

static inline intptr_t dma_ll_tx_get_prefetched_desc(struct dma_esp32_data *data, int ch)
{
	return gdma_ll_tx_get_prefetched_desc_addr(data->hal.dev, ch);
}

static inline intptr_t dma_ll_rx_get_suc_eof_desc(struct dma_esp32_data *data, int ch)
{
	return gdma_ll_rx_get_success_eof_desc_addr(data->hal.dev, ch);
}

static inline void dma_ll_force_reg_clock(struct dma_esp32_data *data, bool en)
{
	gdma_ll_force_enable_reg_clock(data->hal.dev, en);
}

#endif /* SOC_AXI_GDMA_SUPPORTED */

/* Select a peripheral ID for a memory-to-memory pair and reserve it */
static int dma_esp32_m2m_reserve(const struct device *dev, uint8_t channel_id)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;
	struct dma_esp32_channel *rx = &config->dma_channel[channel_id * 2];
	struct dma_esp32_channel *tx = &config->dma_channel[(channel_id * 2) + 1];
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int id;

	if (rx->preparing || rx->appending || rx->readers > 0U || tx->preparing || tx->appending ||
	    tx->readers > 0U) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}
	id = get_m2m_periph_id(config, channel_id);

	if (id >= 0) {
		rx->channel_id = channel_id;
		tx->channel_id = channel_id;
		rx->periph_id = SOC_GDMA_TRIG_PERIPH_M2M0;
		tx->periph_id = SOC_GDMA_TRIG_PERIPH_M2M0;
		rx->m2m_periph_id = id;
		tx->m2m_periph_id = id;
		rx->dir = DMA_RX;
		tx->dir = DMA_TX;
		rx->preparing = true;
		tx->preparing = true;
		gdma_hal_enable_intr(&data->hal, channel_id, GDMA_CHANNEL_DIRECTION_RX,
				     GDMA_LL_RX_EVENT_MASK, false);
		gdma_hal_enable_intr(&data->hal, channel_id, GDMA_CHANNEL_DIRECTION_TX,
				     GDMA_LL_TX_EVENT_MASK, false);
	}

	k_spin_unlock(&data->lock, key);

	return id;
}

/*
 * Move the memory-to-memory pairs off a peripheral ID a channel now selects.
 * A pair in the middle of a transfer selects its new ID at its next start.
 */
static int dma_esp32_m2m_evict(const struct device *dev, int periph_id)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int ret = 0;

	for (int i = 0; i + 1 < config->dma_channel_max; i += 2) {
		struct dma_esp32_channel *rx = &config->dma_channel[i];
		struct dma_esp32_channel *tx = &config->dma_channel[i + 1];
		int id;

		if (rx->dir == DMA_UNCONFIGURED || rx->periph_id != SOC_GDMA_TRIG_PERIPH_M2M0 ||
		    rx->m2m_periph_id != periph_id) {
			continue;
		}

		id = get_m2m_periph_id(config, rx->channel_id);
		if (id < 0) {
			ret = id;
			break;
		}

		rx->m2m_periph_id = id;
		tx->m2m_periph_id = id;

		if (!rx->preparing && !tx->preparing &&
		    dma_ll_rx_is_fsm_idle(data, rx->channel_id) &&
		    dma_ll_tx_is_fsm_idle(data, rx->channel_id)) {
			gdma_hal_connect_mem(&data->hal, rx->channel_id, GDMA_CHANNEL_DIRECTION_RX,
					     id);
			gdma_hal_connect_mem(&data->hal, rx->channel_id, GDMA_CHANNEL_DIRECTION_TX,
					     id);
		}
	}

	k_spin_unlock(&data->lock, key);

	return ret;
}

#if CONFIG_PM
static void IRAM_ATTR dma_esp32_pm_policy_state_lock_get(struct dma_esp32_channel *dma_channel_rx)
{
	unsigned int key = irq_lock();

	if (!dma_channel_rx->pm_lock_held) {
		dma_channel_rx->pm_lock_held = true;
		pm_policy_state_all_lock_get();
	}

	irq_unlock(key);
}

static void IRAM_ATTR dma_esp32_pm_policy_state_lock_put(struct dma_esp32_channel *dma_channel_rx)
{
	unsigned int key = irq_lock();

	if (dma_channel_rx->pm_lock_held) {
		dma_channel_rx->pm_lock_held = false;
		pm_policy_state_all_lock_put();
	}

	irq_unlock(key);
}
#endif

/* The GDMA writes dw0.length and dw0.owner back, so the cached copy goes
 * stale. Read them through the non-cacheable alias where the SoC has one,
 * which leaves the CPU-owned fields in the same line alone, and invalidate
 * where it does not.
 */
#if defined(SOC_NON_CACHEABLE_OFFSET_SRAM)
static inline esp_dma_desc_t *dma_esp32_desc_uncached(esp_dma_desc_t *desc)
{
	uintptr_t addr = (uintptr_t)desc;

	if (desc == NULL || addr < SOC_DRAM_LOW || addr >= SOC_DRAM_HIGH) {
		return desc;
	}

	return (esp_dma_desc_t *)(addr + SOC_NON_CACHEABLE_OFFSET_SRAM);
}
#else
static inline esp_dma_desc_t *dma_esp32_desc_uncached(esp_dma_desc_t *desc)
{
	if (desc != NULL) {
		sys_cache_data_invd_range(desc, sizeof(*desc));
	}

	return desc;
}
#endif

/* Validate the hardware address before forming a descriptor pointer. */
static inline esp_dma_desc_t *IRAM_ATTR dma_esp32_get_desc(struct dma_esp32_channel *dma_channel,
							   uintptr_t address)
{
	uintptr_t base = (uintptr_t)dma_channel->desc_list;
	uintptr_t offset;

	if (address < base) {
		return NULL;
	}

	offset = address - base;
	if (offset >= sizeof(dma_channel->desc_list) ||
	    offset % sizeof(dma_channel->desc_list[0]) != 0U) {
		return NULL;
	}

	/* The EOF latch can still name the tail of a previous, longer RX chain. */
	if (dma_channel->dir == DMA_RX &&
	    (dma_channel->tail == NULL || address > (uintptr_t)dma_channel->tail)) {
		return NULL;
	}

	return &dma_channel->desc_list[offset / sizeof(dma_channel->desc_list[0])];
}

/*
 * The descriptor list is owned by the CPU except for dw0.length and dw0.owner,
 * which the GDMA writes back. Walking the list on dw0.size and next is safe
 * without invalidating the descriptors themselves.
 */
static void dma_esp32_cache_flush_data(struct dma_esp32_channel *dma_channel)
{
	esp_dma_desc_t *desc = dma_channel->desc_list;

	for (int i = 0; i < ARRAY_SIZE(dma_channel->desc_list) && desc; ++i) {
		if (desc->buffer && desc->dw0.size) {
			sys_cache_data_flush_range(desc->buffer, desc->dw0.size);
		}
		desc = desc->next;
	}
}

/* Drop the cache over a buffer the GDMA wrote. Callers pass buffers that are
 * not cache-line aligned, so the first and last lines also hold data the CPU
 * owns and keeps writing during the transfer: save those bytes and put them
 * back, or they are lost. Writing the lines back instead would put a stale
 * copy of the buffer on top of the received data.
 */
static void IRAM_ATTR dma_esp32_invd_keep_edges(uint8_t *buf, size_t len)
{
#if defined(CONFIG_DCACHE)
	const size_t line = DMA_ESP32_CACHE_LINE;
	uint8_t head[DMA_ESP32_CACHE_LINE - 1];
	uint8_t tail[DMA_ESP32_CACHE_LINE - 1];
	uintptr_t start = (uintptr_t)buf;
	uintptr_t end = start + len;
	uintptr_t base;
	size_t head_len, tail_len;

	base = ROUND_DOWN(start, line);
	head_len = start - base;
	tail_len = ROUND_UP(end, line) - end;

	if (head_len > 0) {
		memcpy(head, (void *)base, head_len);
	}
	if (tail_len > 0) {
		memcpy(tail, (void *)end, tail_len);
	}

	sys_cache_data_invd_range((void *)base, ROUND_UP(end, line) - base);

	if (head_len > 0) {
		memcpy((void *)base, head, head_len);
	}
	if (tail_len > 0) {
		memcpy((void *)end, tail, tail_len);
	}
#else
	ARG_UNUSED(buf);
	ARG_UNUSED(len);
#endif
}

/* Before a transfer the CPU still owns the buffer: the controller may fill
 * only part of it, and the rest has to read back as the CPU left it. Write
 * the cached copy out and drop it, so memory holds the CPU data and no
 * stale line can later be written over what the controller delivers.
 */
static void dma_esp32_cache_prepare_data(struct dma_esp32_channel *dma_channel)
{
	esp_dma_desc_t *desc = dma_channel->desc_list;

	for (int i = 0; i < ARRAY_SIZE(dma_channel->desc_list) && desc; ++i) {
		if (desc->buffer && desc->dw0.size) {
			sys_cache_data_flush_and_invd_range(desc->buffer, desc->dw0.size);
		}
		desc = desc->next;
	}
}

static void IRAM_ATTR dma_esp32_cache_invd_data(struct dma_esp32_channel *dma_channel)
{
	esp_dma_desc_t *desc = dma_channel->desc_list;

	for (int i = 0; i < ARRAY_SIZE(dma_channel->desc_list) && desc; ++i) {
		if (desc->buffer && desc->dw0.size) {
			dma_esp32_invd_keep_edges(desc->buffer, desc->dw0.size);
		}
		desc = desc->next;
	}
}

static void IRAM_ATTR dma_esp32_isr_handle_rx(const struct device *dev,
					      struct dma_esp32_channel *rx, uint32_t intr_status)
{
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;
	int status = -EIO;
	bool pm_unlock = false;
	dma_callback_t cb;
	void *user_data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	intr_status &= gdma_hal_read_intr_status(&data->hal, rx->channel_id,
						 GDMA_CHANNEL_DIRECTION_RX, false);
	if (intr_status == 0U || rx->preparing) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	gdma_hal_clear_intr(&data->hal, rx->channel_id, GDMA_CHANNEL_DIRECTION_RX, intr_status);
	rx->readers++;
	cb = rx->cb;
	user_data = rx->user_data;
	k_spin_unlock(&data->lock, key);

	if (intr_status & GDMA_LL_EVENT_RX_SUC_EOF) {
		dma_esp32_cache_invd_data(rx);
		status = DMA_STATUS_COMPLETE;
		pm_unlock = true;
	} else if (intr_status & GDMA_LL_EVENT_RX_DONE) {
		dma_esp32_cache_invd_data(rx);
		status = DMA_STATUS_BLOCK;
#if defined(CONFIG_SOC_SERIES_ESP32S3)
	} else if (intr_status & GDMA_LL_EVENT_RX_WATER_MARK) {
		dma_esp32_cache_invd_data(rx);
		status = DMA_STATUS_BLOCK;
#endif
	} else {
		status = -intr_status;
		pm_unlock = true;
	}

	key = k_spin_lock(&data->lock);
	rx->readers--;
#if CONFIG_PM
	if (pm_unlock) {
		dma_esp32_pm_policy_state_lock_put(rx);
	}
#endif
	k_spin_unlock(&data->lock, key);

	if (cb) {
		cb(dev, user_data, rx->channel_id * 2, status);
	}
}

/* Bytes of a TX chain's tail kept in two descriptors of their own */
#define DMA_ESP32_TX_TAIL_SPLIT 32U

/*
 * The FSM fetches the tail while the descriptor before it is being sent.
 * Two small descriptors at the end leave the tail unfetched until then,
 * so a link written at the previous block's EOF is followed by itself.
 * Returns the new tail, or the old one when it cannot be split.
 */
static esp_dma_desc_t *dma_esp32_tx_split_tail(esp_dma_desc_t *tail, esp_dma_desc_t *limit)
{
	const uint32_t part = DMA_ESP32_TX_TAIL_SPLIT / 2U;
	uint32_t size = tail->dw0.size;
	uint8_t *buf = tail->buffer;

	if (tail + 2 >= limit || size <= DMA_ESP32_TX_TAIL_SPLIT || (size % 4U) != 0U) {
		return tail;
	}

	size -= DMA_ESP32_TX_TAIL_SPLIT;
	tail->dw0.size = size;
	tail->dw0.length = size;
	tail->dw0.suc_eof = 0;
	for (int i = 1; i <= 2; i++) {
		tail[i - 1].next = &tail[i];
		memset(&tail[i], 0, sizeof(tail[i]));
		tail[i].buffer = buf + size + (i - 1) * part;
		tail[i].dw0.size = part;
		tail[i].dw0.length = part;
		tail[i].dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
	}
	tail[2].dw0.suc_eof = 1;
	tail[2].next = NULL;

	return &tail[2];
}

static void IRAM_ATTR dma_esp32_isr_handle_tx(const struct device *dev,
					      struct dma_esp32_channel *tx, uint32_t intr_status)
{
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;

	bool completed = false;
	dma_callback_t cb;
	void *user_data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	/* The wrapper may have sampled an event before it was masked or cleared. */
	intr_status &= gdma_hal_read_intr_status(&data->hal, tx->channel_id,
						 GDMA_CHANNEL_DIRECTION_TX, false);
	if (intr_status == 0U || tx->preparing || tx->appending) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	gdma_hal_clear_intr(&data->hal, tx->channel_id, GDMA_CHANNEL_DIRECTION_TX, intr_status);
	if ((intr_status & GDMA_LL_EVENT_TX_EOF) != 0U) {
		intptr_t eof = (intptr_t)gdma_hal_get_eof_desc_addr(
			&data->hal, tx->channel_id, GDMA_CHANNEL_DIRECTION_TX, true);
		uint8_t before = tx->in_flight;

#if defined(SOC_NON_CACHEABLE_OFFSET_SRAM)
		if ((uintptr_t)eof >= (uintptr_t)SOC_DRAM_LOW + SOC_NON_CACHEABLE_OFFSET_SRAM &&
		    (uintptr_t)eof < (uintptr_t)SOC_DRAM_HIGH + SOC_NON_CACHEABLE_OFFSET_SRAM) {
			eof -= SOC_NON_CACHEABLE_OFFSET_SRAM;
		}
#endif
		/*
		 * EOF interrupts merge and trail; the EOF descriptor register
		 * names the last EOF: at the tail every chain is done, at the
		 * previous tail only the older one. A controller that names
		 * neither is counted per interrupt.
		 */
		if (tx->in_flight > 0U && eof == (intptr_t)tx->tail) {
			tx->in_flight = 0U;
		} else if (tx->in_flight == 2U && eof == (intptr_t)tx->tail_prev) {
			tx->in_flight = 1U;
		} else if (tx->in_flight > 0U && dma_esp32_get_desc(tx, (uintptr_t)eof) == NULL) {
			tx->in_flight--;
		}
		if (tx->in_flight == 0U) {
			tx->running = false;
		}
		completed = tx->in_flight != before;

		/*
		 * A link written after the tail was fetched needs a restart,
		 * harmless if the link was followed already. Before the
		 * tail's EOF it would send the tail's data again.
		 */
		if (tx->in_flight > 0U && tx->restart_pending) {
			tx->restart_pending = false;
			gdma_hal_append(&data->hal, tx->channel_id, GDMA_CHANNEL_DIRECTION_TX);
		}
	}
	cb = tx->cb;
	user_data = tx->user_data;
	k_spin_unlock(&data->lock, key);
	if (cb) {
		intr_status &= ~(GDMA_LL_EVENT_TX_TOTAL_EOF | GDMA_LL_EVENT_TX_DONE |
				 GDMA_LL_EVENT_TX_EOF);

		if (intr_status != 0U || completed) {
			cb(dev, user_data, tx->channel_id * 2 + 1, -intr_status);
		}
	}
}

#if DMA_ESP32_SHARED_IRQ
static void IRAM_ATTR dma_esp32_isr_handle(const struct device *dev, uint8_t rx_id, uint8_t tx_id)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;
	struct dma_esp32_channel *dma_channel_rx = &config->dma_channel[rx_id];
	struct dma_esp32_channel *dma_channel_tx = &config->dma_channel[tx_id];
	uint32_t intr_status = 0;

	intr_status = gdma_hal_read_intr_status(&data->hal, dma_channel_rx->channel_id,
						GDMA_CHANNEL_DIRECTION_RX, false);
	if (intr_status) {
		dma_esp32_isr_handle_rx(dev, dma_channel_rx, intr_status);
	}

	intr_status = gdma_hal_read_intr_status(&data->hal, dma_channel_tx->channel_id,
						GDMA_CHANNEL_DIRECTION_TX, false);
	if (intr_status) {
		dma_esp32_isr_handle_tx(dev, dma_channel_tx, intr_status);
	}
}
#endif

/* The caller has reserved the channel for descriptor replacement. */
static void dma_esp32_discard_descriptors(struct dma_esp32_channel *dma_channel)
{
	memset(dma_channel->desc_list, 0, sizeof(dma_channel->desc_list));
}

/* The caller holds the controller lock; all descriptor/cache work is complete. */
static void dma_esp32_publish_descriptors(struct dma_esp32_channel *dma_channel,
					  esp_dma_desc_t *tail, int result)
{
	if (dma_channel->tail != tail) {
		dma_channel->tail = tail;
	}
	dma_channel->tail_prev = NULL;
	dma_channel->next_slot = 1;
	dma_channel->in_flight = result == 0 ? 1U : 0U;
	dma_channel->running = false;
	dma_channel->restart_pending = false;
}

/* Return a candidate tail; the caller publishes it after cache maintenance. */
static int dma_esp32_config_descriptor(struct dma_esp32_channel *dma_channel,
				       struct dma_block_config *block, esp_dma_desc_t **tail)
{
	if (block == NULL) {
		LOG_ERR("At least one dma block is required");
		return -EINVAL;
	}

	uint32_t target_address = 0, block_size = 0;
	esp_dma_desc_t *desc_iter = dma_channel->desc_list;

	for (int i = 0; i < ARRAY_SIZE(dma_channel->desc_list); ++i) {
		if (block_size == 0) {
			if (dma_channel->dir == DMA_TX) {
				target_address = block->source_address;
			} else {
				target_address = block->dest_address;
			}

			bool dma_capable = esp_ptr_dma_capable((uint32_t *)target_address);

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM)
			dma_capable =
				dma_capable || esp_ptr_dma_ext_capable((uint32_t *)target_address);
#endif
#if defined(SOC_DMA_CAN_ACCESS_FLASH)
			/*
			 * On SoCs whose DMA can read flash-mapped memory, a TX
			 * source buffer may live in DROM (e.g. a const buffer).
			 * Flash is read-only, so only allow it for the TX path.
			 */
			if (dma_channel->dir == DMA_TX) {
				dma_capable =
					dma_capable || esp_ptr_in_drom((uint32_t *)target_address);
			}
#endif
			if (!dma_capable) {
				if (dma_channel->dir == DMA_TX) {
					LOG_ERR("Tx buffer not in DMA capable memory: %p",
						(uint32_t *)target_address);
				} else {
					LOG_ERR("Rx buffer not in DMA capable memory: %p",
						(uint32_t *)target_address);
				}

				goto invalid;
			}

			block_size = block->block_size;

			if (block_size == 0) {
				LOG_ERR("Zero-length DMA block is not allowed");
				goto invalid;
			}
		}

		uint32_t buffer_size;

		if (block_size > DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED) {
			buffer_size = DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED;
		} else {
			buffer_size = block_size;
		}

		memset(desc_iter, 0, sizeof(esp_dma_desc_t));
		desc_iter->buffer = (void *)target_address;
		desc_iter->dw0.size = buffer_size;
		if (dma_channel->dir == DMA_TX) {
			desc_iter->dw0.length = buffer_size;
		}
		desc_iter->dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;

		target_address += buffer_size;
		block_size -= buffer_size;

		if (!block_size) {
			if (block->next_block) {
				block = block->next_block;
			} else {
				desc_iter->next = NULL;
				if (dma_channel->dir == DMA_TX) {
					desc_iter->dw0.suc_eof = 1;
				}
				break;
			}
		}

		desc_iter->next = desc_iter + 1;
		desc_iter += 1;
	}

	if (desc_iter == dma_channel->desc_list + ARRAY_SIZE(dma_channel->desc_list)) {
		LOG_ERR("Run out of DMA descriptors. Increase CONFIG_DMA_ESP32_MAX_DESCRIPTOR_NUM");
		goto invalid;
	}

	if (dma_channel->dir == DMA_TX && dma_channel->periph_id != SOC_GDMA_TRIG_PERIPH_M2M0) {
		desc_iter = dma_esp32_tx_split_tail(
			desc_iter, dma_channel->desc_list + ARRAY_SIZE(dma_channel->desc_list) / 2);
	}

	/* Write back cache so the GDMA hardware sees fresh descriptor values.
	 * No-op when CACHE_MANAGEMENT is disabled (SoCs without a data cache).
	 */
	sys_cache_data_flush_range(dma_channel->desc_list, sizeof(dma_channel->desc_list));

	if (dma_channel->dir == DMA_TX) {
		dma_esp32_cache_flush_data(dma_channel);
	} else {
		dma_esp32_cache_prepare_data(dma_channel);
	}
	*tail = desc_iter;

	return 0;

invalid:
	if (desc_iter != dma_channel->desc_list) {
		dma_esp32_discard_descriptors(dma_channel);
		*tail = NULL;
	}
	return -EINVAL;
}

static void dma_esp32_channel_reset(struct dma_esp32_data *data, uint32_t channel_id,
				    gdma_channel_direction_t dir)
{
#if defined(SOC_AXI_GDMA_SUPPORTED)
	if (data->is_axi) {
		/* An AXI transfer cannot be reset while it is still in flight. */
		if (dir == GDMA_CHANNEL_DIRECTION_RX) {
			axi_dma_ll_rx_abort(data->hal.axi_dma_dev, channel_id, true);
			while (!axi_dma_ll_rx_is_reset_avail(data->hal.axi_dma_dev, channel_id)) {
			}
			axi_dma_ll_rx_reset_channel(data->hal.axi_dma_dev, channel_id);
			axi_dma_ll_rx_abort(data->hal.axi_dma_dev, channel_id, false);
		} else {
			axi_dma_ll_tx_abort(data->hal.axi_dma_dev, channel_id, true);
			while (!axi_dma_ll_tx_is_reset_avail(data->hal.axi_dma_dev, channel_id)) {
			}
			axi_dma_ll_tx_reset_channel(data->hal.axi_dma_dev, channel_id);
			axi_dma_ll_tx_abort(data->hal.axi_dma_dev, channel_id, false);
		}

		return;
	}
#endif /* SOC_AXI_GDMA_SUPPORTED */

	gdma_hal_reset(&data->hal, channel_id, dir);
}

static void dma_esp32_stop_barrier(struct dma_esp32_data *data, uint32_t channel_id,
				   gdma_channel_direction_t dir)
{
	uint32_t mask = GDMA_LL_TX_EVENT_MASK;

	if (dir == GDMA_CHANNEL_DIRECTION_RX) {
		mask = GDMA_LL_RX_EVENT_MASK;
	}

	dma_esp32_channel_reset(data, channel_id, dir);

	/* Reset leaves events the abandoned transfer already latched. */
	gdma_hal_clear_intr(&data->hal, channel_id, dir, mask);
}

/*
 * On the AHB GDMA v1 (ESP32-S3) the burst length also sets the size of the
 * blocks the GDMA reads and writes PSRAM in: 16, 32 or 64 bytes, even with
 * data bursts off. It writes whole aligned blocks, so an RX buffer in PSRAM
 * that does not start and end on one gets smaller blocks.
 */
#if defined(GDMA_LL_AHB_BURST_SIZE_ADJUSTABLE) && (SOC_AHB_GDMA_VERSION == 1)
#define DMA_ESP32_HAS_PSRAM_BLOCK_SIZE 1
#endif

#if defined(DMA_ESP32_HAS_PSRAM_BLOCK_SIZE)
#define DMA_ESP32_BURST_VALID(len)                                                                 \
	((len) == 0 || (IS_POWER_OF_TWO(len) && (len) <= GDMA_LL_MAX_BURST_SIZE_PSRAM))
#else
#define DMA_ESP32_BURST_VALID(len) true
#endif

/* A burst length of 0 turns bursts off */
static void dma_esp32_set_burst(struct dma_esp32_data *data, uint32_t channel_id,
				gdma_channel_direction_t dir, uint32_t burst_length, bool allowed)
{
	bool burst = burst_length != 0 && allowed;

	gdma_hal_enable_burst(&data->hal, channel_id, dir, burst, burst);
#if defined(DMA_ESP32_HAS_PSRAM_BLOCK_SIZE)
	gdma_hal_set_burst_size(&data->hal, channel_id, dir, burst ? MAX(burst_length, 16) : 16);
#endif
}

/* Largest burst length, up to the requested one, that an RX buffer is aligned to */
static uint32_t dma_esp32_rx_burst(uint32_t burst_length, uint32_t addr, uint32_t size)
{
#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM) && defined(GDMA_LL_AHB_RX_BURST_NEEDS_ALIGNMENT)
	if (esp_ptr_dma_ext_capable((void *)addr)) {
		while (burst_length > 16 && ((addr | size) & (burst_length - 1)) != 0) {
			burst_length /= 2;
		}
	}
#endif
	return burst_length;
}

static int dma_esp32_config_rx(const struct device *dev, struct dma_esp32_channel *dma_channel,
			       struct dma_config *config_dma, esp_dma_desc_t **tail)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;
	uint32_t burst_length = config_dma->dest_burst_length;

	for (struct dma_block_config *block = config_dma->head_block; block != NULL;
	     block = block->next_block) {
		burst_length =
			dma_esp32_rx_burst(burst_length, block->dest_address, block->block_size);
	}

	dma_esp32_set_burst(data, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX, burst_length,
			    config->sram_alignment >= 4);

	gdma_hal_set_strategy(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX, true,
			      false, false);
	gdma_hal_set_priority(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX,
			      config_dma->channel_priority);

	gdma_hal_clear_intr(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX,
			    GDMA_LL_RX_EVENT_MASK);

	return dma_esp32_config_descriptor(dma_channel, config_dma->head_block, tail);
}

static int dma_esp32_config_tx(const struct device *dev, struct dma_esp32_channel *dma_channel,
			       struct dma_config *config_dma, esp_dma_desc_t **tail)
{
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;

	dma_esp32_set_burst(data, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX,
			    config_dma->source_burst_length, true);

	gdma_hal_set_priority(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX,
			      config_dma->channel_priority);

	gdma_hal_clear_intr(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX,
			    GDMA_LL_TX_EVENT_MASK);

	return dma_esp32_config_descriptor(dma_channel, config_dma->head_block, tail);
}

/* The caller holds the controller lock. */
static void dma_esp32_connect(struct dma_esp32_data *data, struct dma_esp32_channel *channel)
{
	gdma_channel_direction_t dir =
		channel->dir == DMA_RX ? GDMA_CHANNEL_DIRECTION_RX : GDMA_CHANNEL_DIRECTION_TX;

	if (channel->periph_id == SOC_GDMA_TRIG_PERIPH_M2M0) {
		gdma_hal_connect_mem(&data->hal, channel->channel_id, dir, channel->m2m_periph_id);
	} else {
		gdma_hal_connect_peri(&data->hal, channel->channel_id, dir, channel->periph_id);
	}
}

static int dma_esp32_config(const struct device *dev, uint32_t channel,
			    struct dma_config *config_dma)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = dev->data;
	struct dma_esp32_channel *dma_channel;
	struct dma_esp32_channel *peer = NULL;
	esp_dma_desc_t *tail, *peer_tail = NULL;
	k_spinlock_key_t key;
	bool m2m;
	int ret = 0;

	if (channel >= config->dma_channel_max) {
		LOG_ERR("Unsupported channel");
		return -EINVAL;
	}

	dma_channel = &config->dma_channel[channel];

	if (!config_dma) {
		return -EINVAL;
	}

	if (config_dma->source_burst_length != config_dma->dest_burst_length) {
		LOG_ERR("Source and destination burst lengths must be equal");
		return -EINVAL;
	}

	if (config_dma->channel_priority > GDMA_LL_CHANNEL_MAX_PRIORITY) {
		LOG_ERR("Channel priority must be at most %d", GDMA_LL_CHANNEL_MAX_PRIORITY);
		return -EINVAL;
	}

	if (!DMA_ESP32_BURST_VALID(config_dma->source_burst_length)) {
		LOG_ERR("Unsupported burst length %u", config_dma->source_burst_length);
		return -EINVAL;
	}

	if (config_dma->channel_direction != MEMORY_TO_MEMORY &&
	    config_dma->channel_direction != PERIPHERAL_TO_MEMORY &&
	    config_dma->channel_direction != MEMORY_TO_PERIPHERAL) {
		LOG_ERR("Invalid Channel direction");
		return -EINVAL;
	}

	m2m = config_dma->channel_direction == MEMORY_TO_MEMORY;
	if (m2m) {
		ret = dma_esp32_m2m_reserve(dev, channel / 2);
		if (ret < 0) {
			return ret;
		}
	}

	key = k_spin_lock(&data->lock);
	if (m2m) {
		dma_channel = &config->dma_channel[(channel / 2) * 2];
		peer = dma_channel + 1;
		peer_tail = peer->tail;
	} else {
		if (dma_channel->preparing || dma_channel->appending || dma_channel->readers > 0U) {
			k_spin_unlock(&data->lock, key);
			return -EBUSY;
		}
		dma_channel->preparing = true;
		if (dma_channel->dir == DMA_RX) {
			gdma_hal_enable_intr(&data->hal, channel / 2, GDMA_CHANNEL_DIRECTION_RX,
					     GDMA_LL_RX_EVENT_MASK, false);
		} else if (dma_channel->dir == DMA_TX) {
			gdma_hal_enable_intr(&data->hal, channel / 2, GDMA_CHANNEL_DIRECTION_TX,
					     GDMA_LL_TX_EVENT_MASK, false);
		}
		dma_channel->periph_id = config_dma->dma_slot;
		dma_channel->channel_id = channel / 2;
		dma_channel->dir =
			config_dma->channel_direction == PERIPHERAL_TO_MEMORY ? DMA_RX : DMA_TX;
		gdma_hal_enable_intr(&data->hal, dma_channel->channel_id,
				     dma_channel->dir == DMA_RX ? GDMA_CHANNEL_DIRECTION_RX
								: GDMA_CHANNEL_DIRECTION_TX,
				     dma_channel->dir == DMA_RX ? GDMA_LL_RX_EVENT_MASK
								: GDMA_LL_TX_EVENT_MASK,
				     false);
	}
	tail = dma_channel->tail;
	k_spin_unlock(&data->lock, key);

	dma_esp32_channel_reset(data, dma_channel->channel_id,
				dma_channel->dir == DMA_RX ? GDMA_CHANNEL_DIRECTION_RX
							   : GDMA_CHANNEL_DIRECTION_TX);
	if (m2m) {
		dma_esp32_channel_reset(data, peer->channel_id, GDMA_CHANNEL_DIRECTION_TX);
	}
	if (dma_channel->dir == DMA_RX) {
		ret = dma_esp32_config_rx(dev, dma_channel, config_dma, &tail);
	} else {
		ret = dma_esp32_config_tx(dev, dma_channel, config_dma, &tail);
	}
	if (ret == 0 && m2m) {
		ret = dma_esp32_config_tx(dev, peer, config_dma, &peer_tail);
	}
	if (ret == 0 && !m2m) {
		ret = dma_esp32_m2m_evict(dev, dma_channel->periph_id);
	}
	key = k_spin_lock(&data->lock);
	dma_esp32_publish_descriptors(dma_channel, tail, ret);
	if (ret == 0) {
		dma_channel->burst_length = config_dma->dest_burst_length;
		dma_channel->cb = config_dma->dma_callback;
		dma_channel->user_data = config_dma->user_data;
		dma_esp32_connect(data, dma_channel);
	}
	dma_channel->preparing = false;
	if (m2m) {
		dma_esp32_publish_descriptors(peer, peer_tail, ret);
		if (ret == 0) {
			peer->cb = config_dma->dma_callback;
			peer->user_data = config_dma->user_data;
			dma_esp32_connect(data, peer);
		}
		peer->preparing = false;
	}
	k_spin_unlock(&data->lock, key);

	return ret;
}

/* An EOF leaves the channel running, and stopping it does not discard the
 * descriptors it has already prefetched or the events it latched. Clear all
 * of it before handing the channel a new list, so a transfer never inherits
 * the previous one.
 */
static void dma_esp32_rx_rearm(struct dma_esp32_data *data, int channel_id)
{
	gdma_hal_stop(&data->hal, channel_id, GDMA_CHANNEL_DIRECTION_RX);
	dma_esp32_stop_barrier(data, channel_id, GDMA_CHANNEL_DIRECTION_RX);
}

#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM) && defined(CONFIG_SOC_SERIES_ESP32S3)
#define DMA_ESP32_TX_PREFETCH 1

/* Worst case to fill the FIFO from PSRAM on the slowest MSPI clocks, with the
 * caches and the other GDMA channels contending: ~133 us. Allow twice that.
 */
#define DMA_ESP32_TX_PREFETCH_TIMEOUT_US 300

#define DMA_ESP32_TX_FIFO_L3 3

/* Peripherals start without waiting for their GDMA channel to have data. From
 * PSRAM that takes microseconds and an SPI master runs dry (OUTFIFO_EMPTY_ERR),
 * so wait for a full FIFO or a pushed descriptor.
 */
static int dma_esp32_tx_prefetch(struct dma_esp32_data *data, uint32_t channel_id)
{
	uint32_t timeout = k_us_to_cyc_ceil32(DMA_ESP32_TX_PREFETCH_TIMEOUT_US);
	uint32_t start = k_cycle_get_32();
	uint32_t events;

	do {
		if (gdma_ll_tx_is_fifo_full(data->hal.dev, channel_id, DMA_ESP32_TX_FIFO_L3)) {
			return 0;
		}
		events = gdma_ll_tx_get_interrupt_status(data->hal.dev, channel_id, true);
		if (events & GDMA_LL_EVENT_TX_DESC_ERROR) {
			return -EIO;
		}
		if (events & (GDMA_LL_EVENT_TX_DONE | GDMA_LL_EVENT_TX_EOF)) {
			return 0;
		}
	} while (k_cycle_get_32() - start < timeout);

	return -ETIMEDOUT;
}
#endif

static int dma_esp32_start_tx(struct dma_esp32_data *data, struct dma_esp32_channel *dma_channel)
{
	uint32_t channel_id = dma_channel->channel_id;
#ifdef DMA_ESP32_TX_PREFETCH
	bool from_psram = esp_ptr_external_ram(dma_channel->desc_list[0].buffer);
	int ret;

	if (from_psram) {
		/* Events left from the previous transfer would end the wait */
		gdma_hal_clear_intr(&data->hal, channel_id, GDMA_CHANNEL_DIRECTION_TX,
				    GDMA_LL_TX_EVENT_MASK);
	}
#endif

	gdma_hal_enable_intr(&data->hal, channel_id, GDMA_CHANNEL_DIRECTION_TX,
			     GDMA_LL_EVENT_TX_EOF, true);
	gdma_hal_start_with_desc(&data->hal, channel_id, GDMA_CHANNEL_DIRECTION_TX,
				 (intptr_t)dma_channel->desc_list);

#ifdef DMA_ESP32_TX_PREFETCH
	if (from_psram) {
		ret = dma_esp32_tx_prefetch(data, channel_id);
		if (ret < 0) {
			gdma_hal_enable_intr(&data->hal, channel_id, GDMA_CHANNEL_DIRECTION_TX,
					     GDMA_LL_TX_EVENT_MASK, false);
			gdma_hal_stop(&data->hal, channel_id, GDMA_CHANNEL_DIRECTION_TX);
			dma_esp32_stop_barrier(data, channel_id, GDMA_CHANNEL_DIRECTION_TX);
			dma_channel->in_flight = 0U;
			dma_channel->running = false;
			LOG_ERR("No TX data from PSRAM on channel pair %u (%d)", channel_id, ret);
			return ret;
		}
	}
#endif

	return 0;
}

static int dma_esp32_start(const struct device *dev, uint32_t channel)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;
	struct dma_esp32_channel *dma_channel;
	struct dma_esp32_channel *peer = NULL;
	k_spinlock_key_t key;
	int ret = 0;

	if (channel >= config->dma_channel_max) {
		LOG_ERR("Unsupported channel");
		return -EINVAL;
	}

	dma_channel = &config->dma_channel[channel];
	key = k_spin_lock(&data->lock);
	if (dma_channel->preparing) {
		ret = -EBUSY;
		goto out;
	}
	if (dma_channel->dir == DMA_TX && dma_channel->running &&
	    dma_channel->periph_id != SOC_GDMA_TRIG_PERIPH_M2M0) {
		goto out;
	}
	if (dma_channel->appending || dma_channel->readers > 0U) {
		ret = -EBUSY;
		goto out;
	}
	if (dma_channel->periph_id == SOC_GDMA_TRIG_PERIPH_M2M0) {
		peer = &config->dma_channel[channel ^ 1U];
		if (peer->preparing || peer->appending || peer->readers > 0U) {
			ret = -EBUSY;
			goto out;
		}
	}
	if (dma_channel->dir == DMA_UNCONFIGURED || dma_channel->tail == NULL ||
	    (peer != NULL && peer->tail == NULL)) {
		ret = -EINVAL;
		goto out;
	}
	dma_channel->preparing = true;
	if (peer != NULL) {
		peer->preparing = true;
	}
	if (dma_channel->dir == DMA_RX || peer != NULL) {
		gdma_hal_enable_intr(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX,
				     GDMA_LL_RX_EVENT_MASK, false);
	}
	if (peer != NULL) {
		gdma_hal_enable_intr(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX,
				     GDMA_LL_TX_EVENT_MASK, false);
	}
	k_spin_unlock(&data->lock, key);
	if (dma_channel->dir == DMA_RX || peer != NULL) {
		dma_esp32_rx_rearm(data, dma_channel->channel_id);
	}
	key = k_spin_lock(&data->lock);

	if (dma_channel->periph_id == SOC_GDMA_TRIG_PERIPH_M2M0) {
		struct dma_esp32_channel *dma_channel_rx =
			&config->dma_channel[dma_channel->channel_id * 2];
		struct dma_esp32_channel *dma_channel_tx =
			&config->dma_channel[(dma_channel->channel_id * 2) + 1];
#if CONFIG_PM
		dma_esp32_pm_policy_state_lock_get(dma_channel_rx);
#endif
		gdma_hal_enable_intr(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX,
				     GDMA_LL_EVENT_RX_SUC_EOF | GDMA_LL_EVENT_RX_DONE, true);
		gdma_hal_enable_intr(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX,
				     GDMA_LL_EVENT_TX_EOF, true);

		/* Select the ID dma_esp32_m2m_evict() may have moved the pair to */
		gdma_hal_connect_mem(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX,
				     dma_channel_rx->m2m_periph_id);
		gdma_hal_connect_mem(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX,
				     dma_channel_rx->m2m_periph_id);
		gdma_hal_start_with_desc(&data->hal, dma_channel->channel_id,
					 GDMA_CHANNEL_DIRECTION_RX,
					 (intptr_t)dma_channel_rx->desc_list);
		gdma_hal_start_with_desc(&data->hal, dma_channel->channel_id,
					 GDMA_CHANNEL_DIRECTION_TX,
					 (intptr_t)dma_channel_tx->desc_list);
		dma_esp32_publish_descriptors(dma_channel_tx, dma_channel_tx->tail, 0);
		dma_channel_tx->running = true;
	} else {
		if (dma_channel->dir == DMA_RX) {
			gdma_hal_enable_intr(
				&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX,
				GDMA_LL_EVENT_RX_SUC_EOF | GDMA_LL_EVENT_RX_DONE, true);
			gdma_hal_start_with_desc(&data->hal, dma_channel->channel_id,
						 GDMA_CHANNEL_DIRECTION_RX,
						 (intptr_t)dma_channel->desc_list);
		} else if (dma_channel->dir == DMA_TX) {
			dma_esp32_publish_descriptors(dma_channel, dma_channel->tail, 0);
			dma_channel->running = true;
			ret = dma_esp32_start_tx(data, dma_channel);
		}
	}
	dma_channel->preparing = false;
	if (peer != NULL) {
		peer->preparing = false;
	}

out:
	k_spin_unlock(&data->lock, key);
	return ret;
}

static int dma_esp32_stop(const struct device *dev, uint32_t channel)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;
	struct dma_esp32_channel *dma_channel;
	struct dma_esp32_channel *peer = NULL;
	k_spinlock_key_t key;

	if (channel >= config->dma_channel_max) {
		LOG_ERR("Unsupported channel");
		return -EINVAL;
	}

	dma_channel = &config->dma_channel[channel];
	key = k_spin_lock(&data->lock);
	if (dma_channel->preparing) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}
	if (dma_channel->periph_id == SOC_GDMA_TRIG_PERIPH_M2M0) {
		peer = &config->dma_channel[channel ^ 1U];
		if (peer->preparing) {
			k_spin_unlock(&data->lock, key);
			return -EBUSY;
		}
		peer->preparing = true;
	}
	dma_channel->preparing = true;
	if (dma_channel->dir == DMA_RX || peer != NULL) {
		gdma_hal_enable_intr(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX,
				     GDMA_LL_RX_EVENT_MASK, false);
	}
	if (dma_channel->dir == DMA_TX || peer != NULL) {
		gdma_hal_enable_intr(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX,
				     GDMA_LL_TX_EVENT_MASK, false);
	}
	k_spin_unlock(&data->lock, key);

	if (dma_channel->periph_id == SOC_GDMA_TRIG_PERIPH_M2M0) {
		gdma_hal_stop(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX);
		gdma_hal_stop(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX);
		dma_esp32_stop_barrier(data, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX);
		dma_esp32_stop_barrier(data, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX);
	} else if (dma_channel->dir == DMA_RX) {
		gdma_hal_stop(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX);
		dma_esp32_stop_barrier(data, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX);
	} else if (dma_channel->dir == DMA_TX) {
		gdma_hal_stop(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX);
		dma_esp32_stop_barrier(data, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX);
	}

	key = k_spin_lock(&data->lock);
#if CONFIG_PM
	if (peer != NULL) {
		dma_esp32_pm_policy_state_lock_put(&config->dma_channel[channel & ~1U]);
	}
#endif
	dma_esp32_publish_descriptors(dma_channel, dma_channel->tail, -ECANCELED);
	dma_channel->preparing = false;
	if (peer != NULL) {
		dma_esp32_publish_descriptors(peer, peer->tail, -ECANCELED);
		peer->preparing = false;
	}
	k_spin_unlock(&data->lock, key);

	return 0;
}

/* May run in interrupt context: no logging here. */
static int IRAM_ATTR dma_esp32_get_status(const struct device *dev, uint32_t channel,
					  struct dma_status *status)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;
	struct dma_esp32_channel *dma_channel;
	esp_dma_desc_t *desc;
	uintptr_t address;
	k_spinlock_key_t key;

	if (channel >= config->dma_channel_max) {
		return -EINVAL;
	}

	dma_channel = &config->dma_channel[channel];

	if (status == NULL) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	memset(status, 0, sizeof(struct dma_status));
	if (dma_channel->dir == DMA_RX) {
		status->busy = !dma_ll_rx_is_fsm_idle(data, dma_channel->channel_id);
		status->dir = PERIPHERAL_TO_MEMORY;
	} else if (dma_channel->dir == DMA_TX) {
		status->busy = dma_channel->running;
		status->dir = MEMORY_TO_PERIPHERAL;
	}
	if (dma_channel->preparing) {
		k_spin_unlock(&data->lock, key);
		return 0;
	}
	/* Keep the snapshot locked so an RX callback can rearm after it. */
	if (dma_channel->dir == DMA_RX) {
		address = (uintptr_t)dma_ll_rx_get_prefetched_desc(data, dma_channel->channel_id);
		desc = dma_esp32_get_desc(dma_channel, address);
		if (address == 0U) {
			/* The prefetched descriptor can read zero once the transfer
			 * has ended. Use the successful-EOF register to find the
			 * last descriptor written back.
			 *
			 * That register is a latch and survives a rearm, so
			 * only take it while the descriptor it names has been
			 * handed back by the controller.
			 */
			address = (uintptr_t)dma_ll_rx_get_suc_eof_desc(data,
									dma_channel->channel_id);
			desc = dma_esp32_get_desc(dma_channel, address);

			if (desc != NULL && dma_esp32_desc_uncached(desc)->dw0.owner ==
						    DMA_DESCRIPTOR_BUFFER_OWNER_DMA) {
				desc = NULL;
			}
		}

		if (desc != NULL) {
			esp_dma_desc_t *desc_nc = dma_esp32_desc_uncached(desc);

			status->read_position = desc - dma_channel->desc_list;
			status->total_copied = desc_nc->dw0.length;
			/* Earlier blocks can have different descriptor sizes. */
			for (uint32_t i = 0; i < status->read_position; i++) {
				status->total_copied += dma_channel->desc_list[i].dw0.size;
			}
		}
	} else if (dma_channel->dir == DMA_TX) {
		address = (uintptr_t)dma_ll_tx_get_prefetched_desc(data, dma_channel->channel_id);
		desc = dma_esp32_get_desc(dma_channel, address);
		if (desc != NULL) {
			status->write_position = desc - dma_channel->desc_list;
		}
	}

	k_spin_unlock(&data->lock, key);
	return 0;
}

/*
 * Links a buffer behind the chain in flight, into the half of desc_list that
 * chain does not end in. At most two chains in flight: -EBUSY otherwise.
 */
static int IRAM_ATTR dma_esp32_tx_append(struct dma_esp32_data *data,
					 struct dma_esp32_channel *dma_channel, uint32_t src,
					 size_t size)
{
	const size_t half = ARRAY_SIZE(dma_channel->desc_list) / 2;
	esp_dma_desc_t *slot, *desc_iter, *previous_tail;
	k_spinlock_key_t key;
	bool dma_capable;

	if (half == 0 || size > half * DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED) {
		return -ENOSPC;
	}

	dma_capable = esp_ptr_dma_capable((uint32_t *)src);
#if defined(CONFIG_SOC_FAMILY_ESPRESSIF_SPIRAM)
	dma_capable = dma_capable || esp_ptr_dma_ext_capable((uint32_t *)src);
#endif
#if defined(SOC_DMA_CAN_ACCESS_FLASH)
	dma_capable = dma_capable || esp_ptr_in_drom((uint32_t *)src);
#endif
	if (!dma_capable) {
		LOG_ERR("Tx buffer not in DMA capable memory: %p", (uint32_t *)src);
		return -EINVAL;
	}

	sys_cache_data_flush_range((void *)src, size);

	key = k_spin_lock(&data->lock);

	if (dma_channel->preparing || dma_channel->appending || dma_channel->dir != DMA_TX ||
	    dma_channel->periph_id == SOC_GDMA_TRIG_PERIPH_M2M0) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}
	if (!dma_channel->running || dma_channel->in_flight == 0U) {
		k_spin_unlock(&data->lock, key);
		return -EAGAIN;
	}
	if (dma_channel->tail == NULL) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	if (dma_channel->in_flight >= 2) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	/* The chain in flight must not reach into the slot, not only end in it. */
	slot = dma_channel->desc_list + (dma_channel->next_slot ? half : 0);
	if ((slot != dma_channel->desc_list && dma_channel->tail >= slot) ||
	    (slot == dma_channel->desc_list && dma_channel->tail < slot + half)) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	previous_tail = dma_channel->tail;
	dma_channel->appending = true;
	/* Preserve raw EOF events until the linked chain's state is published. */
	gdma_hal_enable_intr(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX,
			     GDMA_LL_TX_EVENT_MASK, false);
	k_spin_unlock(&data->lock, key);

	desc_iter = slot;
	for (size_t i = 0; i < half; ++i) {
		memset(desc_iter, 0, sizeof(esp_dma_desc_t));
		desc_iter->buffer = (void *)(src + DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED * i);
		desc_iter->dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
		if (size <= DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED) {
			desc_iter->dw0.size = size;
			desc_iter->dw0.length = size;
			desc_iter->dw0.suc_eof = 1;
			desc_iter->next = NULL;
			desc_iter = dma_esp32_tx_split_tail(desc_iter, slot + half);
			break;
		}
		desc_iter->dw0.size = DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED;
		desc_iter->dw0.length = DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED;
		size -= DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED;
		desc_iter->next = desc_iter + 1;
		desc_iter += 1;
	}

	sys_cache_data_flush_range(slot, half * sizeof(esp_dma_desc_t));

	/* A restart before the tail's EOF would send the tail's data again */
	previous_tail->next = slot;
	sys_cache_data_flush_range(previous_tail, sizeof(esp_dma_desc_t));

	key = k_spin_lock(&data->lock);
	if (dma_channel->preparing || !dma_channel->running || dma_channel->in_flight == 0U) {
		int ret;

		/* Keep the slot reserved until the abandoned link is removed. */
		k_spin_unlock(&data->lock, key);
		previous_tail->next = NULL;
		sys_cache_data_flush_range(previous_tail, sizeof(esp_dma_desc_t));
		key = k_spin_lock(&data->lock);
		dma_channel->appending = false;
		ret = dma_channel->preparing ? -EBUSY : -EAGAIN;
		k_spin_unlock(&data->lock, key);
		return ret;
	}
	dma_channel->appending = false;
	dma_channel->restart_pending = true;

	dma_channel->tail_prev = previous_tail;
	dma_channel->tail = desc_iter;
	dma_channel->next_slot ^= 1;
	dma_channel->in_flight++;
	gdma_hal_enable_intr(&data->hal, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX,
			     GDMA_LL_EVENT_TX_EOF, true);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int dma_esp32_reload(const struct device *dev, uint32_t channel, uint32_t src, uint32_t dst,
			    size_t size)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;
	struct dma_esp32_channel *dma_channel;
	esp_dma_desc_t *desc_iter;
	k_spinlock_key_t key;
	uint32_t buf;
	uint8_t direction;
	int periph_id;

	if (channel >= config->dma_channel_max) {
		LOG_ERR("Unsupported channel");
		return -EINVAL;
	}

	dma_channel = &config->dma_channel[channel];
	desc_iter = dma_channel->desc_list;

	if (size == 0) {
		LOG_ERR("Zero-length DMA block is not allowed for a reload");
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	direction = dma_channel->dir;
	periph_id = dma_channel->periph_id;
retry:
	if (dma_channel->preparing || dma_channel->appending || dma_channel->dir != direction ||
	    dma_channel->periph_id != periph_id) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}
	/* A running TX channel takes the buffer as the next one, as with eDMA. */
	if (dma_channel->dir == DMA_TX && dma_channel->periph_id != SOC_GDMA_TRIG_PERIPH_M2M0 &&
	    dma_channel->running && dma_channel->in_flight > 0U) {
		int ret;

		k_spin_unlock(&data->lock, key);
		ret = dma_esp32_tx_append(data, dma_channel, src, size);
		if (ret != -EAGAIN) {
			return ret;
		}
		/* EOF or stop may have made the channel idle before append committed. */
		key = k_spin_lock(&data->lock);
		goto retry;
	}

	if (size > ARRAY_SIZE(dma_channel->desc_list) *
		   DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED) {
		k_spin_unlock(&data->lock, key);
		LOG_ERR("Not enough DMA descriptors. Increase CONFIG_DMA_ESP32_MAX_DESCRIPTOR_NUM");
		return -EINVAL;
	}

	if (dma_channel->dir != DMA_RX && dma_channel->dir != DMA_TX) {
		k_spin_unlock(&data->lock, key);
		return -EINVAL;
	}
	if (dma_channel->readers > 0U) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}
	dma_channel->preparing = true;
	gdma_hal_enable_intr(
		&data->hal, dma_channel->channel_id,
		dma_channel->dir == DMA_RX ? GDMA_CHANNEL_DIRECTION_RX : GDMA_CHANNEL_DIRECTION_TX,
		dma_channel->dir == DMA_RX ? GDMA_LL_RX_EVENT_MASK : GDMA_LL_TX_EVENT_MASK, false);
	k_spin_unlock(&data->lock, key);

	/* Also drop the events of the previous transfer, if not handled yet */
	buf = direction == DMA_RX ? dst : src;
	if (dma_channel->dir == DMA_RX) {
		dma_esp32_stop_barrier(data, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX);
		dma_esp32_set_burst(data, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_RX,
				    dma_esp32_rx_burst(dma_channel->burst_length, dst, size),
				    config->sram_alignment >= 4);
	} else if (dma_channel->dir == DMA_TX) {
		dma_esp32_stop_barrier(data, dma_channel->channel_id, GDMA_CHANNEL_DIRECTION_TX);
	}

	for (int i = 0; i < ARRAY_SIZE(dma_channel->desc_list); ++i) {
		memset(desc_iter, 0, sizeof(esp_dma_desc_t));
		desc_iter->buffer = (void *)(buf + DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED * i);
		desc_iter->dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
		if (size <= DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED) {
			desc_iter->dw0.size = size;
			if (dma_channel->dir == DMA_TX) {
				desc_iter->dw0.length = size;
				desc_iter->dw0.suc_eof = 1;
			}
			desc_iter->next = NULL;
			break;
		}
		desc_iter->dw0.size = DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED;
		if (dma_channel->dir == DMA_TX) {
			desc_iter->dw0.length = DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED;
		}
		size -= DMA_DESCRIPTOR_BUFFER_MAX_SIZE_4B_ALIGNED;
		desc_iter->next = desc_iter + 1;
		desc_iter += 1;
	}

	if (desc_iter == dma_channel->desc_list + ARRAY_SIZE(dma_channel->desc_list)) {
		dma_esp32_discard_descriptors(dma_channel);
		key = k_spin_lock(&data->lock);
		dma_esp32_publish_descriptors(dma_channel, NULL, -EINVAL);
		dma_channel->preparing = false;
		k_spin_unlock(&data->lock, key);
		LOG_ERR("Not enough DMA descriptors. Increase CONFIG_DMA_ESP32_MAX_DESCRIPTOR_NUM");
		return -EINVAL;
	}

	if (dma_channel->dir == DMA_TX && dma_channel->periph_id != SOC_GDMA_TRIG_PERIPH_M2M0) {
		desc_iter = dma_esp32_tx_split_tail(
			desc_iter, dma_channel->desc_list + ARRAY_SIZE(dma_channel->desc_list) / 2);
	}

	sys_cache_data_flush_range(dma_channel->desc_list, sizeof(dma_channel->desc_list));

	if (dma_channel->dir == DMA_TX) {
		dma_esp32_cache_flush_data(dma_channel);
	} else {
		dma_esp32_cache_prepare_data(dma_channel);
	}

	key = k_spin_lock(&data->lock);
	dma_esp32_publish_descriptors(dma_channel, desc_iter, 0);
	dma_channel->preparing = false;
	k_spin_unlock(&data->lock, key);
	return 0;
}

static int dma_esp32_configure_irq(const struct device *dev)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = (struct dma_esp32_data *)dev->data;
	struct irq_config *irq_cfg = (struct irq_config *)config->irq_config;
	volatile uint32_t *status_reg;
	uint32_t status_mask;

	for (uint8_t i = 0; i < config->irq_size; i++) {
#if DMA_ESP32_SHARED_IRQ
		status_reg = gdma_ll_rx_get_interrupt_status_reg(data->hal.dev, i);
		status_mask = (GDMA_LL_RX_EVENT_MASK | GDMA_LL_TX_EVENT_MASK);
#else
		/* We assume device tree to feature RX/TX pairs */
		if (i % 2) {
			status_reg = (volatile uint32_t *)gdma_hal_get_intr_status_reg(
				&data->hal, i / 2, GDMA_CHANNEL_DIRECTION_TX);
			status_mask = GDMA_LL_TX_EVENT_MASK;
		} else {
			status_reg = (volatile uint32_t *)gdma_hal_get_intr_status_reg(
				&data->hal, i / 2, GDMA_CHANNEL_DIRECTION_RX);
			status_mask = GDMA_LL_RX_EVENT_MASK;
		}
#endif

		int ret = esp_intr_alloc_intrstatus(irq_cfg[i].irq_source,
			ESP_PRIO_TO_FLAGS(irq_cfg[i].irq_priority) |
				ESP_INT_FLAGS_CHECK(irq_cfg[i].irq_flags) | ESP_INTR_FLAG_IRAM,
			(uint32_t)status_reg,
			status_mask,
			(intr_handler_t)config->irq_handlers[i],
			(void *)dev,
			NULL);

		if (ret != 0) {
			LOG_ERR("Could not allocate interrupt handler");
			return ret;
		}
	}

	return 0;
}

static int dma_esp32_init(const struct device *dev)
{
	struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;
	struct dma_esp32_data *data = (struct dma_esp32_data *)dev->data;
	struct dma_esp32_channel *dma_channel;
	int ret = 0;

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	ret = clock_control_on(config->clock_dev, config->clock_subsys);
	if (ret < 0 && ret != -EALREADY) {
		LOG_ERR("Could not initialize clock (%d)", ret);
		return ret;
	}

	for (uint8_t i = 0; i < DMA_MAX_CHANNEL * 2; i++) {
		dma_channel = &config->dma_channel[i];
		dma_channel->cb = NULL;
		dma_channel->dir = DMA_UNCONFIGURED;
		dma_channel->periph_id = ESP_GDMA_TRIG_PERIPH_INVALID;
		dma_channel->m2m_periph_id = ESP_GDMA_TRIG_PERIPH_INVALID;
		memset(dma_channel->desc_list, 0, sizeof(dma_channel->desc_list));
	}

	int group_id;

#if defined(SOC_AXI_GDMA_SUPPORTED)
	/*
	 * Dual-bus SoCs have two gdma instances sharing the same compatible, told
	 * apart by base address: the AXI instance lives at DR_REG_AXI_DMA_BASE,
	 * the AHB instance does not. The hal init picks the matching register base.
	 */
	if ((uint32_t)data->hal.dev == DR_REG_AXI_DMA_BASE) {
		gdma_ll_enable_bus_clock(1, true);
		gdma_ll_reset_register(1);
		group_id = GDMA_LL_AXI_GROUP_START_ID;
		gdma_hal_config_t hal_config = {
			.group_id = group_id,
		};
		gdma_axi_hal_init(&data->hal, &hal_config);
		data->is_axi = true;
	} else {
		group_id = GDMA_LL_AHB_GROUP_START_ID;
		gdma_hal_config_t hal_config = {
			.group_id = group_id,
		};
		gdma_ahb_hal_init(&data->hal, &hal_config);
		data->is_axi = false;
	}
#else
	group_id = GDMA_LL_AHB_GROUP_START_ID;
	gdma_hal_config_t hal_config = {
		.group_id = group_id,
	};
	gdma_ahb_hal_init(&data->hal, &hal_config);
#endif
	dma_ll_force_reg_clock(data, true);

	ret = dma_esp32_configure_irq(dev);
	if (ret < 0) {
		LOG_ERR("Could not configure IRQ (%d)", ret);
		return ret;
	}

#if GDMA_SLEEP_RETENTION_ENABLED
	for (uint8_t pair = 0; pair < GDMA_LL_PAIRS_PER_INST; pair++) {
		const gdma_retention_desc_t *ctx =
			&gdma_retention_infos[group_id][pair];
		sleep_retention_module_init_param_t init_param = {
			.cbs = {.create = {.handle = gdma_create_sleep_retention_cb,
					   .arg = (void *)ctx}},
			.attribute = SLEEP_RETENTION_MODULE_ATTR_ATTACH,
			.depends = RETENTION_MODULE_BITMAP_INIT(CLOCK_SYSTEM),
		};
		esp_err_t err = sleep_retention_module_init(ctx->module_id, &init_param);

		if (err == ESP_OK) {
			err = sleep_retention_module_allocate(ctx->module_id);
		}
		if (err == ESP_OK) {
			err = sleep_retention_module_attach(ctx->module_id);
		}
		if (err != ESP_OK) {
			LOG_WRN("Failed to init GDMA sleep retention for pair %d", pair);
		}
	}
#endif

	return 0;
}

static DEVICE_API(dma, dma_esp32_api) = {
	.config = dma_esp32_config,
	.start = dma_esp32_start,
	.stop = dma_esp32_stop,
	.get_status = dma_esp32_get_status,
	.reload = dma_esp32_reload,
};

#if DMA_ESP32_SHARED_IRQ

#define DMA_ESP32_DEFINE_IRQ_HANDLER(channel)                                                      \
	__attribute__((unused)) static void IRAM_ATTR dma_esp32_isr_##channel(                     \
		const struct device *dev)                                                          \
	{                                                                                          \
		dma_esp32_isr_handle(dev, channel * 2, channel * 2 + 1);                           \
	}

#else

#define DMA_ESP32_DEFINE_IRQ_HANDLER(channel)                                                      \
	__attribute__((unused)) static void IRAM_ATTR dma_esp32_isr_##channel##_rx(                \
		const struct device *dev)                                                          \
	{                                                                                          \
		struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;          \
		struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;           \
		uint32_t intr_status = gdma_hal_read_intr_status(                                  \
			&data->hal, channel, GDMA_CHANNEL_DIRECTION_RX, false);                    \
		if (intr_status) {                                                                 \
			dma_esp32_isr_handle_rx(dev, &config->dma_channel[channel * 2],            \
						intr_status);                                      \
		}                                                                                  \
	}                                                                                          \
                                                                                                   \
	__attribute__((unused)) static void IRAM_ATTR dma_esp32_isr_##channel##_tx(                \
		const struct device *dev)                                                          \
	{                                                                                          \
		struct dma_esp32_config *config = (struct dma_esp32_config *)dev->config;          \
		struct dma_esp32_data *data = (struct dma_esp32_data *const)(dev)->data;           \
		uint32_t intr_status = gdma_hal_read_intr_status(                                  \
			&data->hal, channel, GDMA_CHANNEL_DIRECTION_TX, false);                    \
		if (intr_status) {                                                                 \
			dma_esp32_isr_handle_tx(dev, &config->dma_channel[channel * 2 + 1],        \
						intr_status);                                      \
		}                                                                                  \
	}

#endif

#if DMA_ESP32_SHARED_IRQ
#define ESP32_DMA_HANDLER(channel) dma_esp32_isr_##channel
#else
#define ESP32_DMA_HANDLER(channel) dma_esp32_isr_##channel##_rx, dma_esp32_isr_##channel##_tx
#endif

DMA_ESP32_DEFINE_IRQ_HANDLER(0)
#if DMA_MAX_CHANNEL >= 2
DMA_ESP32_DEFINE_IRQ_HANDLER(1)
#endif
#if DMA_MAX_CHANNEL >= 3
DMA_ESP32_DEFINE_IRQ_HANDLER(2)
#endif
#if DMA_MAX_CHANNEL >= 4
DMA_ESP32_DEFINE_IRQ_HANDLER(3)
#endif
#if DMA_MAX_CHANNEL >= 5
DMA_ESP32_DEFINE_IRQ_HANDLER(4)
#endif

static void *irq_handlers[] = {
	ESP32_DMA_HANDLER(0),
#if DMA_MAX_CHANNEL >= 2
	ESP32_DMA_HANDLER(1),
#endif
#if DMA_MAX_CHANNEL >= 3
	ESP32_DMA_HANDLER(2),
#endif
#if DMA_MAX_CHANNEL >= 4
	ESP32_DMA_HANDLER(3),
#endif
#if DMA_MAX_CHANNEL >= 5
	ESP32_DMA_HANDLER(4),
#endif
};

#define IRQ_NUM(idx) DT_NUM_IRQS(DT_DRV_INST(idx))
#define IRQ_ENTRY(n, idx)                                                                          \
	{DT_INST_IRQ_BY_IDX(idx, n, irq), DT_INST_IRQ_BY_IDX(idx, n, priority),                    \
	 DT_INST_IRQ_BY_IDX(idx, n, flags)},

/* clang-format off */
#define DMA_ESP32_INIT(idx)                                                  \
	static struct irq_config irq_config_##idx[] = {                      \
		LISTIFY(IRQ_NUM(idx), IRQ_ENTRY, (), idx)                    \
	};                                                                   \
	static struct dma_esp32_config dma_config_##idx = {                  \
		.irq_config = irq_config_##idx,                              \
		.irq_size = IRQ_NUM(idx),                                    \
		.irq_handlers = irq_handlers,                                \
		.dma_channel_max = DT_INST_PROP(idx, dma_channels),          \
		.sram_alignment =                                            \
			DT_INST_PROP(idx, dma_buf_addr_alignment),           \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(idx)),       \
		.clock_subsys =                                              \
			(void *)DT_INST_CLOCKS_CELL(idx, offset),            \
	};                                                                   \
	static struct dma_esp32_data dma_data_##idx = {                      \
		.hal = {                                                     \
			.dev = (void *)DT_INST_REG_ADDR(idx),                \
		},                                                           \
	};                                                                   \
	DEVICE_DT_INST_DEFINE(idx, dma_esp32_init, NULL,                     \
			      &dma_data_##idx, &dma_config_##idx,            \
			      PRE_KERNEL_1, CONFIG_DMA_INIT_PRIORITY,        \
			      &dma_esp32_api);
/* clang-format on */

DT_INST_FOREACH_STATUS_OKAY(DMA_ESP32_INIT)
