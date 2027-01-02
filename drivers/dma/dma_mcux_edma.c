/*
 * Copyright 2020-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief Common part of DMA drivers for imx rt series.
 */

#define DT_DRV_COMPAT nxp_mcux_edma

#include <errno.h>
#include <soc.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/sys/barrier.h>

#include <fsl_common.h>
#include <fsl_edma.h>

#if defined(FSL_FEATURE_SOC_DMAMUX_COUNT) && FSL_FEATURE_SOC_DMAMUX_COUNT
#include <fsl_dmamux.h>
#endif

#if defined(FSL_FEATURE_MEMORY_HAS_ADDRESS_OFFSET) && FSL_FEATURE_MEMORY_HAS_ADDRESS_OFFSET
#include <fsl_memory.h>
#endif

#include <zephyr/logging/log.h>
#include <zephyr/irq.h>

LOG_MODULE_REGISTER(dma_mcux_edma, CONFIG_DMA_LOG_LEVEL);

#define HAS_CHANNEL_GAP(n)		DT_INST_NODE_HAS_PROP(n, channel_gap) ||
#define DMA_MCUX_HAS_CHANNEL_GAP	(DT_INST_FOREACH_STATUS_OKAY(HAS_CHANNEL_GAP) 0)

struct dma_mcux_edma_config {
	DEVICE_MMIO_NAMED_ROM(edma_mmio);
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
#if defined(FSL_FEATURE_SOC_DMAMUX_COUNT) && FSL_FEATURE_SOC_DMAMUX_COUNT
	DMAMUX_Type **dmamux_base;
#endif
	uint8_t channels_per_mux;
	uint8_t dmamux_reg_offset;
	int dma_requests;
	int dma_channels; /* number of channels */
	bool no_error_irq;
#if DMA_MCUX_HAS_CHANNEL_GAP
	uint32_t channel_gap[2];
#endif
#if defined(CONFIG_DMA_MCUX_EDMA)
	/* nxp,channel-priorities: <channel priority> pairs, NULL if absent */
	const uint8_t *channel_priorities;
	size_t channel_priorities_len; /* number of cells, two for each pair */
	bool channel_preemption;
#endif
	struct reset_dt_spec reset;
	/* From nxp,no-halt-on-error: do not halt the eDMA on a channel error */
	bool no_halt_on_error;
	void (*irq_config_func)(const struct device *dev);
	edma_tcd_t (*tcdpool)[CONFIG_DMA_TCD_QUEUE_SIZE];
};

struct dma_mcux_channel_transfer_edma_settings {
	uint32_t source_data_size;
	uint32_t dest_data_size;
	uint32_t source_burst_length;
	enum dma_channel_direction direction;
	edma_transfer_type_t transfer_type;
	/*
	 * Per-minor-loop address offsets (SOFF/DOFF) established at config time.
	 * These preserve any scatter/gather stride requested through
	 * dma_block_config across dma_reload(), which only carries src/dst/size.
	 */
	int16_t source_offset;
	int16_t dest_offset;
	/*
	 * True only when the caller requested an explicit scatter/gather stride
	 * (non-zero source_gather_interval/dest_scatter_interval). When false the
	 * SOFF/DOFF derived by EDMA_PrepareTransfer() are already correct.
	 */
	bool has_explicit_offset;
	/*
	 * Source minor-loop offset (eDMA SMLOE/MLOFF) derived at config time from
	 * the block's source-gather request (source_gather_en /
	 * source_gather_interval). The offset is stored in the TCD NBYTES
	 * (MLOFFYES layout) so it is wiped whenever NBYTES is (re)written by the
	 * cyclic ring build or a reload; cache it here so it can be re-applied to
	 * every TCD. When enabled the major-loop count (CITER/BITER) must be
	 * block_size / source_burst_length (frames) rather than
	 * block_size / source_data_size, because one minor loop now consumes a
	 * whole burst spanning source_burst_length bytes.
	 */
	bool minor_loop_offset_en;
	int32_t minor_loop_offset;
	bool valid;
	/* This var indicate it is dynamic SG mode or loop SG mode. */
	bool cyclic;
	/* These parameters are for cyclic mode only.
	 * Next empty TCD idx which can be used for transfer
	 */
	volatile uint8_t write_idx;
	/* How many TCDs in TCD pool is empty(can be used to write transfer parameters) */
	volatile uint8_t empty_tcds;
	/* Set while a single block is out as several descriptors. */
	bool split;
	/* Length of that block and where its memory side starts. */
	uint32_t split_size;
	uintptr_t split_start;
	/* TCD currently loaded in hardware, used to count completed cyclic TCDs. */
	uint8_t active_tcd;
};

/* CITER/BITER without channel linking. */
#define EDMA_MAX_MAJOR_LOOP 0x7FFFU

struct call_back {
	edma_transfer_config_t transferConfig;
	edma_handle_t edma_handle;
	const struct device *dev;
	void *user_data;
	dma_callback_t dma_callback;
	struct dma_mcux_channel_transfer_edma_settings transfer_settings;
	bool busy;
};

struct dma_mcux_edma_data {
	DEVICE_MMIO_NAMED_RAM(edma_mmio);
	struct dma_context dma_ctx;
	struct call_back *data_cb;
	atomic_t *channels_atomic;
};

#define DEV_CFG(dev) \
	((const struct dma_mcux_edma_config *const)dev->config)
#define DEV_DATA(dev) ((struct dma_mcux_edma_data *)dev->data)
#define DEV_BASE(dev) ((DMA_Type *)DEVICE_MMIO_NAMED_GET(dev, edma_mmio))

#define DEV_CHANNEL_DATA(dev, ch) \
	((struct call_back *)(&(DEV_DATA(dev)->data_cb[ch])))

#define DEV_EDMA_HANDLE(dev, ch) \
	((edma_handle_t *)(&(DEV_CHANNEL_DATA(dev, ch)->edma_handle)))

#if defined(FSL_FEATURE_SOC_DMAMUX_COUNT) && FSL_FEATURE_SOC_DMAMUX_COUNT
#define DEV_DMAMUX_BASE(dev, idx) ((DMAMUX_Type *)DEV_CFG(dev)->dmamux_base[idx])
#define DEV_DMAMUX_IDX(dev, ch)	(ch / DEV_CFG(dev)->channels_per_mux)

#define DEV_DMAMUX_CHANNEL(dev, ch) \
	(ch % DEV_CFG(dev)->channels_per_mux) ^ (DEV_CFG(dev)->dmamux_reg_offset)
#endif

/* Definitions for SW TCD fields */
#if defined(CONFIG_DMA_MCUX_EDMA) || defined(CONFIG_DMA_MCUX_EDMA_V3)
#define EDMA_TCD_SADDR(tcd, flag)     ((tcd)->SADDR)
#define EDMA_TCD_DADDR(tcd, flag)     ((tcd)->DADDR)
#define EDMA_TCD_BITER(tcd, flag)     ((tcd)->BITER)
#define EDMA_TCD_CITER(tcd, flag)     ((tcd)->CITER)
#define EDMA_TCD_CSR(tcd, flag)       ((tcd)->CSR)
#define EDMA_TCD_DLAST_SGA(tcd, flag) ((tcd)->DLAST_SGA)
#define EDMA_TCD_SOFF(tcd, flag)      ((tcd)->SOFF)
#define EDMA_TCD_DOFF(tcd, flag)      ((tcd)->DOFF)
#if defined(CONFIG_DMA_MCUX_EDMA_V3)
#define DMA_CSR_DREQ                  DMA_TCD_CSR_DREQ
#define EDMA_HW_TCD_CH_ACTIVE_MASK    (DMA_CH_CSR_ACTIVE_MASK)
#else
#define EDMA_HW_TCD_CH_ACTIVE_MASK    (DMA_CSR_ACTIVE_MASK)
#endif /* CONFIG_DMA_MCUX_EDMA_V3 */
#elif defined(CONFIG_DMA_MCUX_EDMA_V4)
/* Above macros have been defined in fsl_edma_core.h */
#define EDMA_HW_TCD_CH_ACTIVE_MASK (DMA_CH_CSR_ACTIVE_MASK)
#endif

/* Definitions for HW TCD fields */
#if defined(CONFIG_DMA_MCUX_EDMA)
#define EDMA_HW_TCD_SADDR(dev, ch) (DEV_BASE(dev)->TCD[ch].SADDR)
#define EDMA_HW_TCD_DADDR(dev, ch) (DEV_BASE(dev)->TCD[ch].DADDR)
#define EDMA_HW_TCD_BITER(dev, ch) (DEV_BASE(dev)->TCD[ch].BITER_ELINKNO)
#define EDMA_HW_TCD_CITER(dev, ch) (DEV_BASE(dev)->TCD[ch].CITER_ELINKNO)
#define EDMA_HW_TCD_CSR(dev, ch)   (DEV_BASE(dev)->TCD[ch].CSR)
#elif defined(CONFIG_DMA_MCUX_EDMA_V3)
#define EDMA_HW_TCD_SADDR(dev, ch) (DEV_BASE(dev)->CH[ch].TCD_SADDR)
#define EDMA_HW_TCD_DADDR(dev, ch) (DEV_BASE(dev)->CH[ch].TCD_DADDR)
#define EDMA_HW_TCD_BITER(dev, ch) (DEV_BASE(dev)->CH[ch].TCD_BITER_ELINKNO)
#define EDMA_HW_TCD_CITER(dev, ch) (DEV_BASE(dev)->CH[ch].TCD_CITER_ELINKNO)
#define EDMA_HW_TCD_CSR(dev, ch)   (DEV_BASE(dev)->CH[ch].TCD_CSR)
#elif defined(CONFIG_DMA_MCUX_EDMA_V4)
/*
 * For different EDMA IPs, the register read methods vary. Therefore, for devices
 * incorporating multiple EDMA types, hardware access must be abstracted and unified.
 */
#define EDMA_HW_TCD_SADDR(dev, ch) EDMA_TCD_SADDR(EDMA_TCD_BASE((void *)DEV_BASE(dev), ch), \
						  EDMA_TCD_TYPE((void *)DEV_BASE(dev)))
#define EDMA_HW_TCD_DADDR(dev, ch) EDMA_TCD_DADDR(EDMA_TCD_BASE((void *)DEV_BASE(dev), ch), \
				   EDMA_TCD_TYPE((void *)DEV_BASE(dev)))
#define EDMA_HW_TCD_BITER(dev, ch) EDMA_TCD_BITER(EDMA_TCD_BASE((void *)DEV_BASE(dev), ch), \
				   EDMA_TCD_TYPE((void *)DEV_BASE(dev)))
#define EDMA_HW_TCD_CITER(dev, ch) EDMA_TCD_CITER(EDMA_TCD_BASE((void *)DEV_BASE(dev), ch), \
				   EDMA_TCD_TYPE((void *)DEV_BASE(dev)))
#define EDMA_HW_TCD_CSR(dev, ch)   EDMA_TCD_CSR(EDMA_TCD_BASE((void *)DEV_BASE(dev), ch), \
				   EDMA_TCD_TYPE((void *)DEV_BASE(dev)))
#endif

/* Hardware request enable (ERQ) of a channel */
#if defined(CONFIG_DMA_MCUX_EDMA)
#define EDMA_HW_REQUEST_ENABLED(dev, ch) ((DEV_BASE(dev)->ERQ & BIT(ch)) != 0U)
#elif defined(CONFIG_DMA_MCUX_EDMA_V3)
#define EDMA_HW_REQUEST_ENABLED(dev, ch)                                                           \
	((DEV_BASE(dev)->CH[ch].CH_CSR & DMA_CH_CSR_ERQ_MASK) != 0U)
#elif defined(CONFIG_DMA_MCUX_EDMA_V4)
#define EDMA_HW_REQUEST_ENABLED(dev, ch)                                                           \
	((EDMA_CHANNEL_BASE((void *)DEV_BASE(dev), ch)->CH_CSR & DMA_CH_CSR_ERQ_MASK) != 0U)
#endif

#if defined(FSL_FEATURE_MEMORY_HAS_ADDRESS_OFFSET) && FSL_FEATURE_MEMORY_HAS_ADDRESS_OFFSET
#define EDMA_MMAP_ADDR(addr) MEMORY_ConvertMemoryMapAddress(addr, kMEMORY_Local2DMA)
#else
#define EDMA_MMAP_ADDR(addr) addr
#endif /* FSL_FEATURE_MEMORY_HAS_ADDRESS_OFFSET */

#if DMA_MCUX_HAS_CHANNEL_GAP
/*
 * The hardware channel (takes the gap into account) is used when access DMA registers.
 * For data structures in the shim driver still use the primitive channel.
 */
static ALWAYS_INLINE uint32_t dma_mcux_edma_add_channel_gap(const struct device *dev,
							    uint32_t channel)
{
	const struct dma_mcux_edma_config *config = DEV_CFG(dev);

	return (channel < config->channel_gap[0]) ? channel :
		(channel + 1 + config->channel_gap[1] - config->channel_gap[0]);
}

static ALWAYS_INLINE uint32_t dma_mcux_edma_remove_channel_gap(const struct device *dev,
								uint32_t channel)
{
	const struct dma_mcux_edma_config *config = DEV_CFG(dev);

	return (channel < config->channel_gap[0]) ? channel :
		(channel + config->channel_gap[0] - config->channel_gap[1] - 1);
}
#else
#define dma_mcux_edma_add_channel_gap(dev, channel) channel
#define dma_mcux_edma_remove_channel_gap(dev, channel) channel
#endif /* DMA_MCUX_HAS_CHANNEL_GAP */

#if defined(CONFIG_DMA_MCUX_EDMA)
/*
 * The eDMA arbitrates the channels in groups. A group has one channel for
 * each value of DCHPRIn[CHPRI], and the priorities in a group must be unique,
 * otherwise the eDMA reports a channel priority error (i.MX RT1170 RM rev. 5,
 * 6.5.5.2 and 6.5.5.18). FSL_FEATURE_EDMA_CHANNEL_GROUP_COUNT is not used: it
 * is 1 on parts that have two groups.
 */
#define EDMA_PRIORITY_COUNT          (DMA_DCHPRI0_CHPRI_MASK + 1U)
#define EDMA_PRIORITY_GROUP(channel) ((channel) / EDMA_PRIORITY_COUNT)

/**
 * @brief Find conflicting entries in nxp,channel-priorities.
 *
 * The build checks the range of each value. A pairwise compare is not
 * possible with the devicetree macros, so it is done here.
 *
 * @param config Driver configuration.
 *
 * @retval 0 if the list is valid.
 * @retval -EINVAL if a channel occurs two times, or if two channels of the
 *         same group request the same priority.
 */
static int dma_mcux_edma_check_priorities(const struct dma_mcux_edma_config *config)
{
	const uint8_t *pairs = config->channel_priorities;

	for (size_t i = 0; i < config->channel_priorities_len; i += 2) {
		for (size_t j = i + 2; j < config->channel_priorities_len; j += 2) {
			bool same_channel = pairs[i] == pairs[j];
			bool same_group =
				EDMA_PRIORITY_GROUP(pairs[i]) == EDMA_PRIORITY_GROUP(pairs[j]);
			bool same_priority = pairs[i + 1] == pairs[j + 1];

			if (same_channel || (same_group && same_priority)) {
				LOG_ERR("nxp,channel-priorities: <%u %u> conflicts with <%u %u>",
					pairs[i], pairs[i + 1], pairs[j], pairs[j + 1]);
				return -EINVAL;
			}
		}
	}

	return 0;
}

/**
 * @brief Give a priority to a channel in the priority table.
 *
 * The channel of the same group that has this priority gets the old priority
 * of the channel, so that the priorities in the group stay unique.
 *
 * @param chpri Priority table, one entry for each channel.
 * @param dma_channels Number of channels in the table.
 * @param channel Channel that gets the priority.
 * @param priority Requested priority.
 */
static void dma_mcux_edma_swap_priority(uint8_t *chpri, uint32_t dma_channels, uint32_t channel,
					uint8_t priority)
{
	uint32_t first = EDMA_PRIORITY_GROUP(channel) * EDMA_PRIORITY_COUNT;
	uint32_t end = MIN(first + EDMA_PRIORITY_COUNT, dma_channels);

	for (uint32_t other = first; other < end; other++) {
		if (chpri[other] == priority) {
			chpri[other] = chpri[channel];
			break;
		}
	}

	chpri[channel] = priority;
}

/**
 * @brief Apply nxp,channel-priorities and nxp,channel-preemption.
 *
 * Without these properties, the registers keep their reset values.
 * Otherwise the driver writes DCHPRIn of all channels, starting from the
 * reset priorities, so the result does not depend on an earlier setting.
 *
 * @param dev eDMA device.
 *
 * @retval 0 on success.
 * @retval -EINVAL if nxp,channel-priorities has conflicting entries.
 */
static int dma_mcux_edma_init_priorities(const struct device *dev)
{
	const struct dma_mcux_edma_config *config = DEV_CFG(dev);
	const uint8_t *pairs = config->channel_priorities;
	uint8_t chpri[FSL_FEATURE_EDMA_MODULE_CHANNEL];
	int ret;

	if (config->channel_priorities_len == 0 && !config->channel_preemption) {
		return 0;
	}

	ret = dma_mcux_edma_check_priorities(config);
	if (ret != 0) {
		return ret;
	}

	/* DCHPRIn[CHPRI] resets to the channel number in its group (6.5.5.18) */
	for (uint32_t ch = 0; ch < config->dma_channels; ch++) {
		chpri[ch] = ch % EDMA_PRIORITY_COUNT;
	}

	for (size_t i = 0; i < config->channel_priorities_len; i += 2) {
		dma_mcux_edma_swap_priority(chpri, config->dma_channels, pairs[i], pairs[i + 1]);
	}

	/*
	 * Two channels have the same priority for a short time between two
	 * writes. This does not cause a priority error: the eDMA checks the
	 * priorities only when a channel requests service (6.4.2), and no
	 * channel can do that yet, because EDMA_Init() cleared ERQ and no
	 * channel is started. DPA keeps its reset value 0.
	 */
	for (uint32_t ch = 0; ch < config->dma_channels; ch++) {
		edma_channel_Preemption_config_t prio_config = {
			.enableChannelPreemption = config->channel_preemption,
			.enablePreemptAbility = true,
			.channelPriority = chpri[ch],
		};

		EDMA_SetChannelPreemptionConfig(DEV_BASE(dev), ch, &prio_config);
	}

	return 0;
}
#endif /* CONFIG_DMA_MCUX_EDMA */

static bool data_size_valid(const size_t data_size)
{
	return IS_POWER_OF_TWO(data_size) &&
	       (data_size <= CONFIG_DMA_MCUX_MAX_DATA_SIZE);
}

#if defined(CONFIG_DMA_MCUX_EDMA_V3)
#define EDMA_SPLIT_INTMAJOR DMA_TCD_CSR_INTMAJOR_MASK
#else
#define EDMA_SPLIT_INTMAJOR DMA_CSR_INTMAJOR_MASK
#endif

static uint8_t dma_mcux_edma_completed_tcds(edma_handle_t *handle, struct call_back *data,
					    uint32_t channel)
{
	const uint32_t pool =
		EDMA_MMAP_ADDR((uint32_t)(uintptr_t)&DEV_CFG(data->dev)->tcdpool[channel][0]);
	const uint32_t next = EDMA_GetNextTCDAddress(handle);
	const uint32_t pool_size = CONFIG_DMA_TCD_QUEUE_SIZE * sizeof(edma_tcd_t);
	const uint8_t queued_tcds =
		(uint8_t)(CONFIG_DMA_TCD_QUEUE_SIZE - data->transfer_settings.empty_tcds);
	uint8_t completed_tcds = MIN(queued_tcds, (uint8_t)1U);

	if (next >= pool && next < pool + pool_size && ((next - pool) % sizeof(edma_tcd_t)) == 0U) {
		const uint8_t next_tcd = (next - pool) / sizeof(edma_tcd_t);
		const uint8_t active_tcd =
			(next_tcd + CONFIG_DMA_TCD_QUEUE_SIZE - 1U) % CONFIG_DMA_TCD_QUEUE_SIZE;

		completed_tcds = (active_tcd + CONFIG_DMA_TCD_QUEUE_SIZE -
				  data->transfer_settings.active_tcd) %
				 CONFIG_DMA_TCD_QUEUE_SIZE;
		if (completed_tcds == 0U) {
			/* Stale interrupt, unless a full ring ran out: DREQ then cleared ERQ */
			if (queued_tcds == CONFIG_DMA_TCD_QUEUE_SIZE &&
			    !EDMA_HW_REQUEST_ENABLED(data->dev, handle->channel)) {
				completed_tcds = queued_tcds;
			}
		} else {
			completed_tcds = MIN(completed_tcds, queued_tcds);
		}
		data->transfer_settings.active_tcd = active_tcd;
	}

	return completed_tcds;
}

static void nxp_edma_callback(edma_handle_t *handle, void *param, bool transferDone,
			      uint32_t tcds)
{
	int ret = -EIO;
	struct call_back *data = (struct call_back *)param;
	uint32_t channel = dma_mcux_edma_remove_channel_gap(data->dev, handle->channel);

	if (data->transfer_settings.cyclic) {
		const uint8_t completed_tcds = dma_mcux_edma_completed_tcds(handle, data, channel);

		if (completed_tcds == 0U) {
			LOG_DBG("cyclic interrupt without a completed TCD");
			return;
		}

		data->transfer_settings.empty_tcds += completed_tcds;
		/* In loop mode, DMA is always busy. */
		data->busy = true;
		ret = DMA_STATUS_COMPLETE;
		for (uint8_t i = 0U; i < completed_tcds; i++) {
			data->dma_callback(data->dev, data->user_data, channel, ret);
		}
		return;
	} else if (transferDone) {
		/* DMA is no longer busy when there are no remaining TCDs to transfer */
		data->busy = (handle->tcdPool != NULL) && (handle->tcdUsed > 0);
		ret = DMA_STATUS_COMPLETE;
	}
	LOG_DBG("transfer %d", tcds);
	data->dma_callback(data->dev, data->user_data, channel, ret);
}

static void dma_mcux_edma_irq_handler(const struct device *dev, uint32_t channel)
{
	uint32_t hw_channel = dma_mcux_edma_add_channel_gap(dev, channel);
	uint32_t flag = EDMA_GetChannelStatusFlags(DEV_BASE(dev), hw_channel);

	if (flag & kEDMA_InterruptFlag) {
		LOG_DBG("IRQ OCCURRED");
		/* EDMA interrupt flag is cleared here */
		EDMA_HandleIRQ(DEV_EDMA_HANDLE(dev, channel));
		LOG_DBG("IRQ DONE");
	}

#if DT_ANY_INST_HAS_BOOL_STATUS_OKAY(no_error_irq)
	/* Channel shares the same irq for error and transfer complete */
	else if (DEV_CFG(dev)->no_error_irq && ((flag & kEDMA_ErrorFlag) != 0U)) {
		EDMA_ClearChannelStatusFlags(DEV_BASE(dev), channel, 0xFFFFFFFF);
		EDMA_AbortTransfer(DEV_EDMA_HANDLE(dev, channel));
		DEV_CHANNEL_DATA(dev, channel)->busy = false;
		LOG_INF("channel %d error status is 0x%x", channel, flag);
	}
#endif
}

#if !DT_ALL_INST_HAS_BOOL_STATUS_OKAY(no_error_irq)
static void dma_mcux_edma_error_irq_handler(const struct device *dev)
{
	int i = 0;
	uint32_t hw_channel;

	for (i = 0; i < DEV_CFG(dev)->dma_channels; i++) {
		if (DEV_CHANNEL_DATA(dev, i)->busy) {
			hw_channel = dma_mcux_edma_add_channel_gap(dev, i);
			LOG_ERR("channel %d error status is 0x%x", hw_channel,
					EDMA_GetErrorStatusFlags(DEV_BASE(dev)));
			EDMA_AbortTransfer(DEV_EDMA_HANDLE(dev, i));
			EDMA_ClearChannelStatusFlags(DEV_BASE(dev), hw_channel, 0xFFFFFFFF);
			DEV_CHANNEL_DATA(dev, i)->busy = false;
		}
	}

#if defined(CONFIG_CPU_CORTEX_M4)
	barrier_dsync_fence_full();
#endif
}
#endif

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(channels_shared_irq_mask)
static void dma_mcux_edma_multi_channels_irq_handler(const struct device *dev, uint32_t idx,
			uint32_t *buf, uint32_t mask_width)
{
	uint32_t *num = &buf[mask_width * idx];
	uint32_t count = 0;

	for (int _i = 0; _i < mask_width; _i++) {
		uint32_t value = (*num);

		while (value > 0) {
			if ((value & 0x1) == 1) {
				dma_mcux_edma_irq_handler(dev, count);
			}
			value = value >> 1;
			count++;
		}
		num++;
	}
}
#endif

#if defined(FSL_FEATURE_SOC_DMAMUX_COUNT) && FSL_FEATURE_SOC_DMAMUX_COUNT
static void edma_configure_dmamux(const struct device *dev, uint32_t channel,
				   struct dma_config *config)
{
	uint8_t dmamux_channel = DEV_DMAMUX_CHANNEL(dev, channel);
	uint8_t dmamux_idx = DEV_DMAMUX_IDX(dev, channel);
	uint32_t slot = config->dma_slot;

#if DT_INST_PROP(0, nxp_a_on)
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);
	edma_transfer_type_t transfer_type = data->transfer_settings.transfer_type;

	if (config->source_handshake || config->dest_handshake ||
	    transfer_type == kEDMA_MemoryToMemory) {
		/*software trigger make the channel always on*/
		LOG_DBG("ALWAYS ON");
		DMAMUX_EnableAlwaysOn(DEV_DMAMUX_BASE(dev, dmamux_idx), dmamux_channel, true);
	} else {
		DMAMUX_SetSource(DEV_DMAMUX_BASE(dev, dmamux_idx), dmamux_channel, slot);
	}
#else
	DMAMUX_SetSource(DEV_DMAMUX_BASE(dev, dmamux_idx), dmamux_channel, slot);
#endif /* nxp_a_on */

	DMAMUX_EnableChannel(DEV_DMAMUX_BASE(dev, dmamux_idx), dmamux_channel);
}

static void edma_log_dmamux(const struct device *dev, uint32_t channel)
{
	uint8_t dmamux_idx = DEV_DMAMUX_IDX(dev, channel);
	uint8_t dmamux_channel = DEV_DMAMUX_CHANNEL(dev, channel);

	LOG_DBG("DMAMUX CHCFG 0x%x", DEV_DMAMUX_BASE(dev, dmamux_idx)->CHCFG[dmamux_channel]);
}
#else
#define edma_configure_dmamux(...)
#define edma_log_dmamux(...)
#endif /* FSL_FEATURE_SOC_DMA_MUX_COUNT */

static inline void dma_mcux_edma_configure_muxes(const struct device *dev, uint32_t channel,
						 struct dma_config *config)
{
	edma_configure_dmamux(dev, channel, config);

#if defined(FSL_FEATURE_EDMA_HAS_CHANNEL_MUX) && FSL_FEATURE_EDMA_HAS_CHANNEL_MUX
	uint32_t slot = config->dma_slot;
	uint32_t hw_channel = dma_mcux_edma_add_channel_gap(dev, channel);

	/* First release any peripheral previously associated with this channel */
	EDMA_SetChannelMux(DEV_BASE(dev), hw_channel, 0);
	EDMA_SetChannelMux(DEV_BASE(dev), hw_channel, slot);
#endif
}

/*
 * Re-apply the cached source minor-loop offset (eDMA SMLOE/MLOFF) to a TCD.
 *
 * The offset is encoded in the TCD NBYTES register (MLOFFYES layout), so it is
 * wiped every time NBYTES is rewritten. It MUST therefore be applied AFTER the
 * transfer config (which sets NBYTES) has been established, and must be
 * re-applied on every ring-build and reload.
 */
static inline void dma_mcux_edma_apply_minor_offset(const struct device *dev, uint32_t channel,
						    edma_tcd_t *tcd)
{
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);

	if (!data->transfer_settings.minor_loop_offset_en) {
		return;
	}

	edma_minor_offset_config_t minor_offset = {
		.enableSrcMinorOffset = true,
		.enableDestMinorOffset = false,
		.minorOffset =
			(uint32_t)data->transfer_settings.minor_loop_offset,
	};

#if defined(CONFIG_DMA_MCUX_EDMA_V4)
	EDMA_TcdSetMinorOffsetConfigExt(DEV_BASE(dev), tcd, &minor_offset);
#elif defined(CONFIG_DMA_MCUX_EDMA_V3) || defined(CONFIG_DMA_MCUX_EDMA)
	EDMA_TcdSetMinorOffsetConfig(tcd, &minor_offset);
#else
	ARG_UNUSED(minor_offset);
#endif
}

static int dma_mcux_edma_configure_sg_loop(const struct device *dev,
					   uint32_t channel,
					   struct dma_config *config,
					   edma_transfer_type_t transfer_type)
{
	uint32_t hw_channel = dma_mcux_edma_add_channel_gap(dev, channel);
	edma_handle_t *p_handle = DEV_EDMA_HANDLE(dev, channel);
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);
	struct dma_block_config *block_config = config->head_block;
	int ret = 0;
	edma_tcd_t *tcd = NULL;

	/* Loop SG mode */
	data->transfer_settings.write_idx = 0;
	data->transfer_settings.empty_tcds = CONFIG_DMA_TCD_QUEUE_SIZE;
	data->transfer_settings.active_tcd = 0U;

	EDMA_PrepareTransfer(
		&data->transferConfig, (void *)(uintptr_t)block_config->source_address,
		config->source_data_size, (void *)(uintptr_t)block_config->dest_address,
		config->dest_data_size, config->source_burst_length,
		block_config->block_size, transfer_type);

	/* Init all TCDs with the para in transfer config and link them. */
	for (int i = 0; i < CONFIG_DMA_TCD_QUEUE_SIZE; i++) {
#if defined(CONFIG_DMA_MCUX_EDMA_V4)
		EDMA_TcdSetTransferConfigExt(DEV_BASE(dev),
			&DEV_CFG(dev)->tcdpool[channel][i], &data->transferConfig,
			&DEV_CFG(dev)->tcdpool[channel][(i + 1) %
				CONFIG_DMA_TCD_QUEUE_SIZE]);
		/* Enable Major loop interrupt.*/
		EDMA_TcdEnableInterruptsExt(DEV_BASE(dev),
				&DEV_CFG(dev)->tcdpool[channel][i],
				kEDMA_MajorInterruptEnable);
#else
		EDMA_TcdSetTransferConfig(&DEV_CFG(dev)->tcdpool[channel][i],
				&data->transferConfig,
				&DEV_CFG(dev)->tcdpool[channel][(i + 1) %
				CONFIG_DMA_TCD_QUEUE_SIZE]);
		EDMA_TcdEnableInterrupts(&DEV_CFG(dev)->tcdpool[channel][i],
				kEDMA_MajorInterruptEnable);
#endif
	}

	/* Load valid transfer parameters */
	while (block_config != NULL && data->transfer_settings.empty_tcds > 0) {
		tcd = &(DEV_CFG(dev)->tcdpool[channel]
					     [data->transfer_settings.write_idx]);

		EDMA_TCD_SADDR(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) =
			EDMA_MMAP_ADDR(block_config->source_address);
		EDMA_TCD_DADDR(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) =
			EDMA_MMAP_ADDR(block_config->dest_address);
		/* Major-loop count. With a source minor-loop offset enabled one
		 * minor loop consumes a whole burst (source_burst_length bytes)
		 * spanning N peripheral registers, so the count is measured in
		 * bursts/frames, not single data units. Otherwise a minor loop is
		 * one data unit and the count is in data units (the SAI/I2S path).
		 */
		if (data->transfer_settings.minor_loop_offset_en) {
			EDMA_TCD_BITER(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) =
				block_config->block_size / config->source_burst_length;
			EDMA_TCD_CITER(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) =
				block_config->block_size / config->source_burst_length;
		} else {
			EDMA_TCD_BITER(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) =
				block_config->block_size / config->source_data_size;
			EDMA_TCD_CITER(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) =
				block_config->block_size / config->source_data_size;
		}

		/* Apply the per-minor-loop address strides (SOFF/DOFF) ONLY when
		 * the caller requested an explicit scatter/gather interleave
		 * stride. In that case the initial EDMA_PrepareTransfer() forces
		 * DOFF to the data size and drops the stride, so restore the
		 * cached offsets to land multi-channel interleaved captures at the
		 * right stride. For a plain peripheral stream (SAI/I2S) the
		 * prepare-derived SOFF/DOFF are already correct AND identical to
		 * the untouched reloaded TCDs; overwriting them here diverges the
		 * config-time TCD from the reload path and corrupts playback after
		 * the first ring buffer.
		 */
		if (data->transfer_settings.has_explicit_offset) {
			EDMA_TCD_SOFF(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) =
				data->transfer_settings.source_offset;
			EDMA_TCD_DOFF(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) =
				data->transfer_settings.dest_offset;
		}

		/*Enable auto stop for last transfer.*/
		if (block_config->next_block == NULL) {
			EDMA_TCD_CSR(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) |=
				DMA_CSR_DREQ(1U);
		} else {
			EDMA_TCD_CSR(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) &=
				~DMA_CSR_DREQ(1U);
		}

		/* NBYTES was rewritten above; re-encode the source minor-loop
		 * offset (SMLOE/MLOFF) into this TCD. No-op unless enabled.
		 */
		dma_mcux_edma_apply_minor_offset(dev, channel, tcd);

		data->transfer_settings.write_idx =
			(data->transfer_settings.write_idx + 1) %
			CONFIG_DMA_TCD_QUEUE_SIZE;
		data->transfer_settings.empty_tcds--;
		block_config = block_config->next_block;
	}

	if (block_config != NULL && data->transfer_settings.empty_tcds == 0) {
		/* User input more blocks than TCD number, return error */
		LOG_ERR("Too much request blocks,increase TCD buffer size!");
		ret = -ENOBUFS;
	}
	/* Push the 1st TCD into HW */
	EDMA_InstallTCD(p_handle->base, hw_channel,
			&DEV_CFG(dev)->tcdpool[channel][0]);

	return ret;
}

static inline int dma_mcux_edma_configure_sg_dynamic(const struct device *dev,
					      uint32_t channel,
					      struct dma_config *config,
					      edma_transfer_type_t transfer_type)
{
	edma_handle_t *p_handle = DEV_EDMA_HANDLE(dev, channel);
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);
	struct dma_block_config *block_config = config->head_block;
	edma_transfer_type_t block_transfer_type;

	/* Dynamic Scatter Gather mode */
	EDMA_InstallTCDMemory(p_handle, DEV_CFG(dev)->tcdpool[channel],
			      CONFIG_DMA_TCD_QUEUE_SIZE);

	while (block_config != NULL) {

		if (block_config->dest_addr_adj == DMA_ADDR_ADJ_NO_CHANGE &&
			block_config->source_addr_adj == DMA_ADDR_ADJ_NO_CHANGE) {
			block_transfer_type = kEDMA_PeripheralToPeripheral;
		} else {
			block_transfer_type = transfer_type;
		}

		EDMA_PrepareTransfer(&(data->transferConfig),
				     (void *)(uintptr_t)block_config->source_address,
				     config->source_data_size,
				     (void *)(uintptr_t)block_config->dest_address,
				     config->dest_data_size,
				     config->source_burst_length,
				     block_config->block_size, block_transfer_type);

		const status_t submit_status =
			EDMA_SubmitTransfer(p_handle, &(data->transferConfig));

		if (submit_status != kStatus_Success) {
			LOG_ERR("Error submitting EDMA Transfer: 0x%x", submit_status);
			return -EFAULT;
		}

		EDMA_TcdDisableInterrupts(&DEV_CFG(dev)->tcdpool[channel][p_handle->tcdUsed - 1],
			kEDMA_MajorInterruptEnable);

		block_config = block_config->next_block;
	}

	if (p_handle->tcdUsed > 1) {
		/* If more than 1 TCD is used, then disable the interrupt */
		EDMA_DisableChannelInterrupts(p_handle->base, channel, kEDMA_MajorInterruptEnable);
	}

	/* Enable Major loop interrupt for last entry in SG chain */
	EDMA_TcdEnableInterrupts(&DEV_CFG(dev)->tcdpool[channel][p_handle->tcdUsed - 1],
			kEDMA_MajorInterruptEnable);

	return 0;
}

static int dma_mcux_edma_configure_basic(const struct device *dev,
					      uint32_t channel,
					      struct dma_config *config,
					      edma_transfer_type_t transfer_type)
{
	edma_handle_t *p_handle = DEV_EDMA_HANDLE(dev, channel);
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);
	struct dma_mcux_channel_transfer_edma_settings *xfer_settings = &data->transfer_settings;
	struct dma_block_config *block_config = config->head_block;
	uint32_t hw_channel = dma_mcux_edma_add_channel_gap(dev, channel);
	int ret = 0;

	/* block_count shall be 1 */
	LOG_DBG("block size is: %d", block_config->block_size);

	/* A block too long for one descriptor goes out as several. */
	uint32_t burst = MAX(xfer_settings->source_burst_length, 1U);
	/* 64 bits: an m2m block collapsed into one burst overflows 32. */
	uint64_t span = (uint64_t)EDMA_MAX_MAJOR_LOOP * burst;
	uint32_t left = block_config->block_size;
	uintptr_t src = block_config->source_address;
	uintptr_t dst = block_config->dest_address;
	uint32_t pieces = (uint32_t)DIV_ROUND_UP((uint64_t)left, span);
	bool src_walks =
		transfer_type == kEDMA_MemoryToMemory || transfer_type == kEDMA_MemoryToPeripheral;
	bool dst_walks =
		transfer_type == kEDMA_MemoryToMemory || transfer_type == kEDMA_PeripheralToMemory;

	if (pieces > 1U) {
		/*
		 * The memory side tells how far a split block has got, and the
		 * channel link set later is written to the channel registers
		 * only, so it would act on the first piece alone.
		 */
		if (!src_walks && !dst_walks) {
			LOG_ERR("block of %u bytes needs %u descriptors, not split "
				"between two peripherals",
				block_config->block_size, pieces);
			return -EINVAL;
		}
		if (config->source_chaining_en || config->dest_chaining_en) {
			LOG_ERR("block of %u bytes needs %u descriptors, not split "
				"with channel linking",
				block_config->block_size, pieces);
			return -EINVAL;
		}
		if (config->cyclic) {
			LOG_ERR("block of %u bytes needs %u descriptors, not split "
				"for a cyclic transfer",
				block_config->block_size, pieces);
			return -EINVAL;
		}
		/*
		 * One slot per piece. The last piece has scatter/gather off,
		 * so the slot its link field names is never loaded, even when
		 * the pool wraps around to the first one.
		 */
		if (pieces > CONFIG_DMA_TCD_QUEUE_SIZE) {
			LOG_ERR("block of %u bytes needs %u descriptors, the pool holds %u",
				block_config->block_size, pieces,
				(uint32_t)CONFIG_DMA_TCD_QUEUE_SIZE);
			return -EINVAL;
		}

		EDMA_InstallTCDMemory(p_handle, DEV_CFG(dev)->tcdpool[channel],
				      CONFIG_DMA_TCD_QUEUE_SIZE);

		xfer_settings->split = true;
		xfer_settings->split_size = left;
		xfer_settings->split_start = EDMA_MMAP_ADDR(src_walks ? src : dst);
	}

	while (left > 0U) {
		uint32_t this_len = (uint32_t)MIN((uint64_t)left, span);

		EDMA_PrepareTransfer(&(data->transferConfig), (void *)src, config->source_data_size,
				     (void *)dst, config->dest_data_size, burst, this_len,
				     transfer_type);

		const status_t submit_status =
			EDMA_SubmitTransfer(p_handle, &(data->transferConfig));

		if (submit_status != kStatus_Success) {
			LOG_ERR("Error submitting EDMA Transfer: 0x%x", submit_status);
			return -EFAULT;
		}

		/* Only the side that walks memory advances between pieces. */
		if (src_walks) {
			src += this_len;
		}
		if (dst_walks) {
			dst += this_len;
		}
		left -= this_len;
	}

	/*
	 * Interrupt on the last piece only. The SDK gives every queued
	 * descriptor INTMAJOR, and the handler takes CSR.DONE as the end of
	 * the transfer. After an inner piece DONE stays set until the channel
	 * has loaded the next descriptor, so an interrupt serviced inside
	 * that window reports the whole block done with pieces still to go,
	 * and the caller stops the peripheral before they run. Nothing has
	 * started yet (the request is enabled by dma_start()), so the channel
	 * registers, which hold the first piece, can be edited here too.
	 */
	if (pieces > 1U) {
		EDMA_HW_TCD_CSR(dev, hw_channel) &= ~(uint16_t)EDMA_SPLIT_INTMAJOR;
		for (uint32_t i = 0U; i + 1U < pieces; i++) {
			EDMA_TCD_CSR(&DEV_CFG(dev)->tcdpool[channel][i],
				     EDMA_TCD_TYPE((void *)DEV_BASE(dev))) &=
				~(uint16_t)EDMA_SPLIT_INTMAJOR;
		}

		/*
		 * With the inner interrupts gone, the SDK handler would see
		 * one interrupt advance its queue by all the inner pieces. It
		 * then clears DONE as if a further descriptor were running,
		 * which leaves the finished last piece in the channel to run
		 * again on the next start. Mark the inner pieces retired now,
		 * so the handler meets the queue as it would after their
		 * interrupts, ends it as one finished descriptor and keeps
		 * DONE. Nothing else is queued while the block runs: a reload
		 * is refused until it completes.
		 */
		p_handle->header = (int8_t)(pieces - 1U);
		p_handle->tcdUsed = 1;
	}

	LOG_DBG("DMA TCD CSR 0x%x", EDMA_HW_TCD_CSR(dev, hw_channel));

	return ret;
}

static int dma_mcux_edma_configure_hardware(const struct device *dev, uint32_t channel,
					     struct dma_config *config)
{
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);
	edma_transfer_type_t transfer_type = data->transfer_settings.transfer_type;
	struct dma_block_config *block_config = config->head_block;
	bool sg_mode = block_config->source_gather_en || block_config->dest_scatter_en;
	bool request_paced_sg = false;
	uint32_t hw_channel = dma_mcux_edma_add_channel_gap(dev, channel);
	int ret;

	/* An external DMAMUX can pace SG through a request slot without an A_ON bit. */
#if defined(FSL_FEATURE_SOC_DMAMUX_COUNT) && FSL_FEATURE_SOC_DMAMUX_COUNT
	request_paced_sg = sg_mode && config->dma_slot != 0U;
#endif

	dma_mcux_edma_configure_muxes(dev, channel, config);

	if (transfer_type == kEDMA_MemoryToMemory && !DT_INST_PROP(0, nxp_a_on) &&
	    !request_paced_sg && (sg_mode || config->block_count > 1)) {
		LOG_WRN("mem2mem xfer scatter gather not supported");
		return -ENOTSUP;
	}

	if (sg_mode && config->cyclic) {
		ret = dma_mcux_edma_configure_sg_loop(dev, channel, config, transfer_type);
	} else if (sg_mode) {
		ret = dma_mcux_edma_configure_sg_dynamic(dev, channel, config, transfer_type);
	} else {
		ret = dma_mcux_edma_configure_basic(dev, channel, config, transfer_type);
	}
	if (ret != 0) {
		return ret;
	}

	if (config->dest_chaining_en) {
		LOG_DBG("link major channel %d", config->linked_channel);
		EDMA_SetChannelLink(DEV_BASE(dev), channel, kEDMA_MajorLink,
				    config->linked_channel);
	}
	if (config->source_chaining_en) {
		LOG_DBG("link minor channel %d", config->linked_channel);
		EDMA_SetChannelLink(DEV_BASE(dev), channel, kEDMA_MinorLink,
				    config->linked_channel);
	}

	EDMA_EnableChannelInterrupts(DEV_BASE(dev), hw_channel, kEDMA_ErrorInterruptEnable);

	return 0;
}

static inline int dma_mcux_edma_validate_cfg(const struct device *dev,
					     uint32_t channel,
					     struct dma_config *config)
{
	/* Check for invalid parameters before dereferencing them. */
	if (NULL == dev || NULL == config) {
		return -EINVAL;
	}

	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);
	struct dma_block_config *block_config = config->head_block;
	uint32_t slot = config->dma_slot;
	edma_transfer_type_t *type = &data->transfer_settings.transfer_type;

	if (slot >= DEV_CFG(dev)->dma_requests) {
		LOG_ERR("source number is out of scope %d", slot);
		return -ENOTSUP;
	}

	if (channel >= DEV_CFG(dev)->dma_channels) {
		LOG_ERR("out of DMA channel %d", channel);
		return -EINVAL;
	}
	LOG_DBG("channel is %d", channel);

	/* A single block is split below; a chain of them is not. */
	if (config->block_count > 1U) {
		uint32_t burst = MAX(config->source_burst_length, 1U);

		for (struct dma_block_config *blk = block_config; blk != NULL;
		     blk = blk->next_block) {
			if (DIV_ROUND_UP(blk->block_size, burst) > EDMA_MAX_MAJOR_LOOP) {
				LOG_ERR("block of %u bytes needs %u major loops, %u is the "
					"most a descriptor holds",
					blk->block_size, DIV_ROUND_UP(blk->block_size, burst),
					EDMA_MAX_MAJOR_LOOP);
				return -EINVAL;
			}
		}
	}

	data->transfer_settings.valid = false;

	if (!data_size_valid(config->source_data_size)) {
		LOG_ERR("Source unit size error, %d", config->source_data_size);
		return -EINVAL;
	}

	if (!data_size_valid(config->dest_data_size)) {
		LOG_ERR("Dest unit size error, %d", config->dest_data_size);
		return -EINVAL;
	}

	if (block_config->source_gather_en || block_config->dest_scatter_en) {
		if (config->block_count > CONFIG_DMA_TCD_QUEUE_SIZE) {
			LOG_ERR("please config DMA_TCD_QUEUE_SIZE as %d", config->block_count);
			return -EINVAL;
		}
	}

	switch (config->channel_direction) {
	case MEMORY_TO_MEMORY:
		*type = kEDMA_MemoryToMemory;
		break;
	case MEMORY_TO_PERIPHERAL:
		*type = kEDMA_MemoryToPeripheral;
		break;
	case PERIPHERAL_TO_MEMORY:
		*type = kEDMA_PeripheralToMemory;
		break;
	case PERIPHERAL_TO_PERIPHERAL:
		*type = kEDMA_PeripheralToPeripheral;
		break;
	default:
		LOG_ERR("not support transfer direction");
		return -EINVAL;
	}

	return 0;
}

/* fills out transfer settings struct based on api config */
static inline void dma_mcux_edma_set_xfer_settings(const struct device *dev, uint32_t channel,
						   struct dma_config *config)
{
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);
	struct dma_mcux_channel_transfer_edma_settings *xfer_settings = &data->transfer_settings;

	xfer_settings->source_burst_length = config->source_burst_length;
	xfer_settings->split = false;
	/* Collapse the minor loop into the whole block for m2m transfers that
	 * are NOT paced by an external always-on DMAMUX (nxp,a-on). When
	 * always-on is available the DMAMUX keeps triggering each minor loop,
	 * so the caller-chosen burst length must be preserved. Without it the
	 * channel is either V3 sw-triggered (one EDMA_TriggerChannelStart per
	 * start) or V4 with EDMA_StartTransfer setting TCD_CSR[START] only
	 * once -- in both cases CITER must be 1 to transfer the whole block.
	 * Also keep the user burst when dma_slot != 0 (peripheral-routed m2m,
	 * e.g. FlexIO LCDIF expects one minor loop per shifter round).
	 */
	if (xfer_settings->transfer_type == kEDMA_MemoryToMemory &&
	    !config->source_chaining_en && !DT_INST_PROP(0, nxp_a_on) &&
	    config->dma_slot == 0) {
		struct dma_block_config *block_config = config->head_block;

		xfer_settings->source_burst_length = block_config->block_size;
	}
	xfer_settings->source_data_size = config->source_data_size;
	xfer_settings->dest_data_size = config->dest_data_size;
	xfer_settings->direction = config->channel_direction;
	xfer_settings->valid = true;
	xfer_settings->cyclic = config->cyclic;

	/* The source minor-loop offset (eDMA SMLOE/MLOFF) is derived from the
	 * block's source-gather request below, once the head block is examined.
	 * Default to disabled here.
	 */
	xfer_settings->minor_loop_offset_en = false;
	xfer_settings->minor_loop_offset = 0;

	/*
	 * Capture the per-minor-loop address strides (SOFF/DOFF) so dma_reload()
	 * can re-arm the transfer with the same offsets (the plain src/dst/size
	 * reload cannot otherwise recover them).
	 */
	switch (xfer_settings->transfer_type) {
	case kEDMA_MemoryToPeripheral:
		xfer_settings->source_offset = (int16_t)config->source_data_size;
		xfer_settings->dest_offset = 0;
		break;
	case kEDMA_PeripheralToMemory:
		xfer_settings->source_offset = 0;
		xfer_settings->dest_offset = (int16_t)config->dest_data_size;
		break;
	case kEDMA_PeripheralToPeripheral:
		xfer_settings->source_offset = 0;
		xfer_settings->dest_offset = 0;
		break;
	case kEDMA_MemoryToMemory:
	default:
		xfer_settings->source_offset = (int16_t)config->source_data_size;
		xfer_settings->dest_offset = (int16_t)config->dest_data_size;
		break;
	}

	/*
	 * Only override the direction-derived offset when the caller explicitly
	 * requests a scatter/gather stride via a non-zero interval.
	 */
	struct dma_block_config *head = config->head_block;

	xfer_settings->has_explicit_offset = false;
	if (head != NULL && head->source_gather_en && head->source_gather_interval != 0U) {
		xfer_settings->source_offset = (int16_t)config->source_data_size;
		xfer_settings->has_explicit_offset = true;
		xfer_settings->minor_loop_offset_en = true;
		xfer_settings->minor_loop_offset = -(int32_t)head->source_gather_interval;
	}
	if (head != NULL && head->dest_scatter_en && head->dest_scatter_interval != 0U) {
		xfer_settings->dest_offset = (int16_t)head->dest_scatter_interval;
		xfer_settings->has_explicit_offset = true;
	}
}

/* stops, resets, and creates new MCUX SDK handle for a channel */
static inline void dma_mcux_edma_reset_channel(const struct device *dev, uint32_t channel)
{
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);
	edma_handle_t *p_handle = DEV_EDMA_HANDLE(dev, channel);
	uint32_t hw_channel = dma_mcux_edma_add_channel_gap(dev, channel);

	if (data->busy) {
		EDMA_AbortTransfer(p_handle);
	}

	/* Creating the handle resets the TCD but leaves DONE, which blocks link setup. */
	EDMA_ClearChannelStatusFlags(DEV_BASE(dev), hw_channel, kEDMA_DoneFlag);
	EDMA_CreateHandle(p_handle, DEV_BASE(dev), hw_channel);
	EDMA_SetCallback(p_handle, nxp_edma_callback, (void *)data);
}


/* Configure a channel */
static int dma_mcux_edma_configure(const struct device *dev, uint32_t channel,
				   struct dma_config *config)
{
	unsigned int key;
	int ret = 0;

	ret = dma_mcux_edma_validate_cfg(dev, channel, config);
	if (ret) {
		return ret;
	}

	dma_mcux_edma_set_xfer_settings(dev, channel, config);

	/* Lock and page in the channel configuration */
	key = irq_lock();

	dma_mcux_edma_reset_channel(dev, channel);

	/* Initialize all TCD pool as 0*/
	for (int i = 0; i < CONFIG_DMA_TCD_QUEUE_SIZE; i++) {
		memset(&DEV_CFG(dev)->tcdpool[channel][i], 0,
		       sizeof(DEV_CFG(dev)->tcdpool[channel][i]));
	}

	ret = dma_mcux_edma_configure_hardware(dev, channel, config);
	if (ret) {
		/* The channel was reset above and holds no usable transfer. */
		DEV_CHANNEL_DATA(dev, channel)->transfer_settings.valid = false;
		DEV_CHANNEL_DATA(dev, channel)->busy = false;
		irq_unlock(key);
		return ret;
	}

	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);

	data->busy = false;
	if (config->dma_callback) {
		LOG_DBG("INSTALL call back on channel %d", channel);
		data->user_data = config->user_data;
		data->dma_callback = config->dma_callback;
		data->dev = dev;
	}

	irq_unlock(key);

	return 0;
}

static int dma_mcux_edma_start(const struct device *dev, uint32_t channel)
{
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);

	LOG_DBG("START TRANSFER");

	edma_log_dmamux(dev, channel);

#if !defined(CONFIG_DMA_MCUX_EDMA_V3) && !defined(CONFIG_DMA_MCUX_EDMA_V4)
	LOG_DBG("DMA CR 0x%x", DEV_BASE(dev)->CR);
#endif
	data->busy = true;
	EDMA_StartTransfer(DEV_EDMA_HANDLE(dev, channel));
	/*
	 * Manually kick the first minor loop on instances where
	 * EDMA_StartTransfer does not auto-trigger:
	 *  - V3 builds without an external DMAMUX peripheral.
	 *  - V4 instances without a CH_MUX register (e.g. MCXE31x, i.MX 8MP).
	 * V4 instances that have a CH_MUX register self-trigger inside
	 * EDMA_StartTransfer when CH_MUX == 0, so skip on those to avoid
	 * a double trigger.
	 */
	if (data->transfer_settings.transfer_type == kEDMA_MemoryToMemory) {
#if defined(CONFIG_DMA_MCUX_EDMA_V3) && \
	(!defined(FSL_FEATURE_SOC_DMAMUX_COUNT) || (FSL_FEATURE_SOC_DMAMUX_COUNT == 0))
		EDMA_TriggerChannelStart(DEV_BASE(dev), channel);
#elif defined(CONFIG_DMA_MCUX_EDMA_V4) && defined(FSL_FEATURE_EDMA_HAS_CHANNEL_MUX)
		if (FSL_FEATURE_EDMA_INSTANCE_HAS_CHANNEL_MUXn((void *)DEV_BASE(dev)) == 0) {
			EDMA_TriggerChannelStart(DEV_BASE(dev), channel);
		}
#endif
	}
	return 0;
}

static int dma_mcux_edma_stop(const struct device *dev, uint32_t channel)
{
	struct dma_mcux_edma_data *data = DEV_DATA(dev);
	uint32_t hw_channel;

	hw_channel = dma_mcux_edma_add_channel_gap(dev, channel);

	data->data_cb[channel].transfer_settings.valid = false;

	if (!data->data_cb[channel].busy) {
		return 0;
	}

	EDMA_AbortTransfer(DEV_EDMA_HANDLE(dev, channel));
	EDMA_ClearChannelStatusFlags(DEV_BASE(dev), hw_channel,
				     kEDMA_DoneFlag | kEDMA_ErrorFlag |
				     kEDMA_InterruptFlag);
	EDMA_ResetChannel(DEV_BASE(dev), hw_channel);
	data->data_cb[channel].busy = false;
	return 0;
}

static int dma_mcux_edma_suspend(const struct device *dev, uint32_t channel)
{
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);

	if (data->transfer_settings.transfer_type == kEDMA_MemoryToMemory &&
	    !DT_INST_PROP(0, nxp_a_on)) {
		/* can't suspend this transfer, effectively a not implemented function */
		return -ENOSYS;
	}

	if (!data->busy) {
		return -EINVAL;
	}
	EDMA_StopTransfer(DEV_EDMA_HANDLE(dev, channel));
	return 0;
}

static int dma_mcux_edma_resume(const struct device *dev, uint32_t channel)
{
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);

	if (!data->busy) {
		return -EINVAL;
	}
	EDMA_StartTransfer(DEV_EDMA_HANDLE(dev, channel));
	return 0;
}

static void dma_mcux_edma_update_hw_tcd(const struct device *dev, uint32_t channel, uint32_t src,
					uint32_t dst, size_t size)
{
	EDMA_HW_TCD_SADDR(dev, channel) = EDMA_MMAP_ADDR(src);
	EDMA_HW_TCD_DADDR(dev, channel) = EDMA_MMAP_ADDR(dst);
	EDMA_HW_TCD_BITER(dev, channel) = size;
	EDMA_HW_TCD_CITER(dev, channel) = size;
	EDMA_HW_TCD_CSR(dev, channel) |= DMA_CSR_DREQ(1U);
}

static int edma_reload_loop(const struct device *dev, uint32_t channel,
				uint32_t src, uint32_t dst, size_t size)
{
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);
	edma_tcd_t *tcd = NULL;
	edma_tcd_t *pre_tcd = NULL;
	uint32_t hw_channel;
	uint32_t hw_id, sw_id;
	uint8_t pre_idx;

	hw_channel = dma_mcux_edma_add_channel_gap(dev, channel);

	if (data->transfer_settings.empty_tcds == 0) {
		LOG_ERR("TCD list is full in loop mode.");
		return -ENOBUFS;
	}

	/* Convert size (bytes) into major loop count. With a source minor-loop
	 * offset enabled one minor loop consumes a whole burst spanning several
	 * peripheral registers, so the count is bursts/frames (size /
	 * source_burst_length); otherwise a minor loop is one data unit.
	 */
	if (data->transfer_settings.minor_loop_offset_en) {
		size = size / data->transfer_settings.source_burst_length;
	} else {
		size = size / data->transfer_settings.dest_data_size;
	}

	/* Previous TCD index in circular list */
	pre_idx = data->transfer_settings.write_idx - 1;
	if (pre_idx >= CONFIG_DMA_TCD_QUEUE_SIZE) {
		pre_idx = CONFIG_DMA_TCD_QUEUE_SIZE - 1;
	}

	/* Configure a TCD for the transfer */
	tcd = &(DEV_CFG(dev)->tcdpool[channel][data->transfer_settings.write_idx]);
	pre_tcd = &(DEV_CFG(dev)->tcdpool[channel][pre_idx]);

	EDMA_TCD_SADDR(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) = EDMA_MMAP_ADDR(src);
	EDMA_TCD_DADDR(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) = EDMA_MMAP_ADDR(dst);
	EDMA_TCD_BITER(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) = size;
	EDMA_TCD_CITER(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) = size;
	/* Enable automatically stop */
	EDMA_TCD_CSR(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) |= DMA_CSR_DREQ(1U);

	/* Restore the per-minor-loop address strides (SOFF/DOFF) and the source
	 * minor-loop offset (NBYTES MLOFFYES) on the reloaded TCD. The reload
	 * writes above only touch SADDR/DADDR/CITER/BITER/CSR, but the cyclic
	 * reload cycles write_idx through every TCD pool slot -- and pool slots
	 * beyond the initial ring were seeded by EDMA_PrepareTransfer with a
	 * plain peripheral config (SOFF=0, no SMLOE/MLOFF). Without restoring
	 * them here a multi-FIFO interleaved capture (e.g. a single MICFIL/PDM
	 * channel draining N adjacent DATACH FIFOs per minor loop) collapses to
	 * reading one fixed source register on every reloaded block: the other
	 * FIFOs are never drained and overflow. This mirrors the offset restore
	 * that dma_mcux_edma_configure_sg_loop() performs when first arming the
	 * ring.
	 */
	if (data->transfer_settings.has_explicit_offset) {
		EDMA_TCD_SOFF(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) =
			data->transfer_settings.source_offset;
		EDMA_TCD_DOFF(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) =
			data->transfer_settings.dest_offset;
	}
	dma_mcux_edma_apply_minor_offset(dev, channel, tcd);

	sw_id = EDMA_TCD_DLAST_SGA(tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev)));

	/* Block the peripheral's hardware request trigger to prevent
	 * starting the DMA before updating the TCDs.  Make sure the
	 * code between EDMA_DisableChannelRequest() and
	 * EDMA_EnableChannelRequest() is minimum.
	 */
	EDMA_DisableChannelRequest(DEV_BASE(dev), hw_channel);

	/* Wait for the DMA to be inactive before updating the TCDs.
	 * The CSR[ACTIVE] bit will deassert quickly after the EDMA's
	 * minor loop burst completes.
	 */
	while (EDMA_HW_TCD_CSR(dev, hw_channel) & EDMA_HW_TCD_CH_ACTIVE_MASK) {
		;
	}

	/* Identify the current active TCD.  Use DLAST_SGA as the HW ID */
	hw_id = EDMA_GetNextTCDAddress(DEV_EDMA_HANDLE(dev, channel));
	if (data->transfer_settings.empty_tcds >= CONFIG_DMA_TCD_QUEUE_SIZE ||
	    hw_id == sw_id) {
		/* All transfers have been done.DMA is stopped automatically,
		 * invalid TCD has been loaded into the HW, update HW.
		 */
		if (data->transfer_settings.has_explicit_offset ||
		    data->transfer_settings.minor_loop_offset_en) {
			/* dma_mcux_edma_update_hw_tcd() pokes only
			 * SADDR/DADDR/BITER/CITER/CSR into the live HW TCD; it
			 * does NOT carry SOFF/DOFF or the NBYTES minor-loop
			 * offset. Install the pool TCD we just fully prepared above
			 * (it already has the strides, minor offset and auto-stop DREQ)
			 * so those survive the auto-stop reload.
			 */
			EDMA_InstallTCD(DEV_EDMA_HANDLE(dev, channel)->base,
					hw_channel, tcd);
		} else {
			dma_mcux_edma_update_hw_tcd(dev, hw_channel, src, dst, size);
		}
		LOG_DBG("Transfer done,auto stop");

	} else {
		/* Previous TCD can automatically start this TCD.
		 * Enable the peripheral DMA request in the previous TCD
		 */
		EDMA_TCD_CSR(pre_tcd, EDMA_TCD_TYPE((void *)DEV_BASE(dev))) &=
			~DMA_CSR_DREQ(1U);

		if (data->transfer_settings.empty_tcds == CONFIG_DMA_TCD_QUEUE_SIZE - 1 ||
		    hw_id == (uint32_t)(uintptr_t)tcd) {
			/* DMA is running on last transfer. HW has loaded the last one,
			 * we need ensure it's DREQ is cleared.
			 */
			EDMA_EnableAutoStopRequest(DEV_BASE(dev), hw_channel, false);
			LOG_DBG("Last transfer.");
		}
		LOG_DBG("Manu stop");
	}

#ifdef CONFIG_DMA_MCUX_EDMA
	/* It seems that there is HW issue which may cause ESG bit is cleared.
	 * This is a workaround. Clear the DONE bit before setting ESG bit.
	 */
	EDMA_ClearChannelStatusFlags(DEV_BASE(dev), channel, kEDMA_DoneFlag);
	EDMA_HW_TCD_CSR(dev, channel) |= DMA_CSR_ESG_MASK;
#elif (CONFIG_DMA_MCUX_EDMA_V3 || CONFIG_DMA_MCUX_EDMA_V4)
	/*We have not verified if this issue exist on V3/V4 HW, jut place a holder here. */
#endif
	/* TCDs are configured.  Resume DMA */
	EDMA_EnableChannelRequest(DEV_BASE(dev), hw_channel);

	/* Update the write index and available TCD numbers. */
	data->transfer_settings.write_idx =
		(data->transfer_settings.write_idx + 1) % CONFIG_DMA_TCD_QUEUE_SIZE;
	data->transfer_settings.empty_tcds--;

	LOG_DBG("w_idx:%d no:%d(ch:%d)", data->transfer_settings.write_idx,
		data->transfer_settings.empty_tcds, channel);

	return 0;
}

static int edma_reload_dynamic(const struct device *dev, uint32_t channel,
				uint32_t src, uint32_t dst, size_t size)
{
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);

	/* Dynamice Scatter/Gather mode:
	 * If the tcdPool is not in use (no s/g) then only a single TCD
	 * can be active at once.
	 */
	if (data->busy && data->edma_handle.tcdPool == NULL) {
		LOG_ERR("EDMA busy. Wait until the transfer completes before reloading.");
		return -EBUSY;
	}

	EDMA_PrepareTransfer(&(data->transferConfig), (void *)(uintptr_t)src,
			     data->transfer_settings.source_data_size, (void *)(uintptr_t)dst,
			     data->transfer_settings.dest_data_size,
			     data->transfer_settings.source_burst_length, size,
			     data->transfer_settings.transfer_type);

	const status_t submit_status =
		EDMA_SubmitTransfer(DEV_EDMA_HANDLE(dev, channel), &(data->transferConfig));

	if (submit_status != kStatus_Success) {
		LOG_ERR("Error submitting EDMA Transfer: 0x%x", submit_status);
		return -EFAULT;
	}

	return 0;
}

static int dma_mcux_edma_reload(const struct device *dev, uint32_t channel,
				uint32_t src, uint32_t dst, size_t size)
{
	struct call_back *data = DEV_CHANNEL_DATA(dev, channel);
	int ret = 0;

	/* Lock the channel configuration */
	const unsigned int key = irq_lock();

	if (!data->transfer_settings.valid) {
		LOG_ERR("Invalid EDMA settings on initial config. Configure DMA before reload.");
		ret = -EFAULT;
		goto cleanup;
	}

	/*
	 * A reload goes out as one descriptor; refuse what CITER cannot hold.
	 * The looped path counts in destination units, the dynamic one in
	 * bursts.
	 */
	uint32_t unit = data->transfer_settings.cyclic
				? MAX(data->transfer_settings.dest_data_size, 1U)
				: MAX(data->transfer_settings.source_burst_length, 1U);
	size_t loops = size / unit + ((size % unit) != 0U);

	if (loops > EDMA_MAX_MAJOR_LOOP) {
		LOG_ERR("reload of %zu bytes needs %zu major loops, %u is the most "
			"a descriptor holds",
			size, loops, EDMA_MAX_MAJOR_LOOP);
		ret = -EINVAL;
		goto cleanup;
	}

	/* A split block keeps its pieces in the pool until the last one ends. */
	if (data->transfer_settings.split) {
		if (data->busy) {
			LOG_ERR("EDMA busy with a split block. Wait until it completes "
				"before reloading.");
			ret = -EBUSY;
			goto cleanup;
		}
		data->transfer_settings.split = false;
	}

	if (data->transfer_settings.cyclic) {
		ret = edma_reload_loop(dev, channel, src, dst, size);
	} else {
		ret = edma_reload_dynamic(dev, channel, src, dst, size);
	}

cleanup:
	irq_unlock(key);
	return ret;
}

static int dma_mcux_edma_get_status(const struct device *dev, uint32_t channel,
				    struct dma_status *status)
{
	uint32_t hw_channel = dma_mcux_edma_add_channel_gap(dev, channel);

	struct dma_mcux_channel_transfer_edma_settings *xfer_settings =
		&DEV_CHANNEL_DATA(dev, channel)->transfer_settings;

	if (DEV_CHANNEL_DATA(dev, channel)->busy && xfer_settings->split) {
		/* The channel holds one piece; count from the memory side. */
		uintptr_t now = xfer_settings->transfer_type == kEDMA_PeripheralToMemory
					? EDMA_HW_TCD_DADDR(dev, hw_channel)
					: EDMA_HW_TCD_SADDR(dev, hw_channel);
		uint32_t done = MIN(now - xfer_settings->split_start, xfer_settings->split_size);

		status->busy = true;
		status->pending_length = xfer_settings->split_size - done;
	} else if (DEV_CHANNEL_DATA(dev, channel)->busy) {
		status->busy = true;
		/* pending_length is in bytes.  Multiply remaining major loop
		 * count by NBYTES for each minor loop
		 */
		status->pending_length =
			EDMA_GetRemainingMajorLoopCount(DEV_BASE(dev), hw_channel) *
			xfer_settings->source_data_size;
	} else {
		status->busy = false;
		status->pending_length = 0;
	}
	status->dir = DEV_CHANNEL_DATA(dev, channel)->transfer_settings.direction;

	edma_log_dmamux(dev, channel);

#if defined(CONFIG_DMA_MCUX_EDMA_V3)
	LOG_DBG("DMA MP_CSR 0x%x",  DEV_BASE(dev)->MP_CSR);
	LOG_DBG("DMA MP_ES 0x%x",   DEV_BASE(dev)->MP_ES);
	LOG_DBG("DMA CHx_ES 0x%x",  DEV_BASE(dev)->CH[hw_channel].CH_ES);
	LOG_DBG("DMA CHx_CSR 0x%x", DEV_BASE(dev)->CH[hw_channel].CH_CSR);
	LOG_DBG("DMA CHx_ES 0x%x",  DEV_BASE(dev)->CH[hw_channel].CH_ES);
	LOG_DBG("DMA CHx_INT 0x%x", DEV_BASE(dev)->CH[hw_channel].CH_INT);
	LOG_DBG("DMA TCD_CSR 0x%x", DEV_BASE(dev)->CH[hw_channel].TCD_CSR);
#elif defined(CONFIG_DMA_MCUX_EDMA_V4)
	LOG_DBG("DMA MP_CSR 0x%x",  EDMA_MP_BASE(DEV_BASE(dev))->MP_CSR);
	LOG_DBG("DMA MP_ES 0x%x",   EDMA_MP_BASE(DEV_BASE(dev))->MP_ES);
	LOG_DBG("DMA CHx_ES 0x%x",  EDMA_CHANNEL_BASE(DEV_BASE(dev), hw_channel)->CH_ES);
	LOG_DBG("DMA CHx_CSR 0x%x", EDMA_CHANNEL_BASE(DEV_BASE(dev), hw_channel)->CH_CSR);
	LOG_DBG("DMA CHx_ES 0x%x",  EDMA_CHANNEL_BASE(DEV_BASE(dev), hw_channel)->CH_ES);
	LOG_DBG("DMA CHx_INT 0x%x", EDMA_CHANNEL_BASE(DEV_BASE(dev), hw_channel)->CH_INT);
	LOG_DBG("DMA TCD_CSR 0x%x", EDMA_HW_TCD_CSR(dev, hw_channel));
	LOG_DBG("DMA TCD_SADDR 0x%x", EDMA_HW_TCD_SADDR(dev, hw_channel));
	LOG_DBG("DMA TCD_DADDR 0x%x", EDMA_HW_TCD_DADDR(dev, hw_channel));
#else
	LOG_DBG("DMA CR 0x%x", DEV_BASE(dev)->CR);
	LOG_DBG("DMA INT 0x%x", DEV_BASE(dev)->INT);
	LOG_DBG("DMA ERQ 0x%x", DEV_BASE(dev)->ERQ);
	LOG_DBG("DMA ES 0x%x", DEV_BASE(dev)->ES);
	LOG_DBG("DMA ERR 0x%x", DEV_BASE(dev)->ERR);
	LOG_DBG("DMA HRS 0x%x", DEV_BASE(dev)->HRS);
	LOG_DBG("data csr is 0x%x", DEV_BASE(dev)->TCD[hw_channel].CSR);
#endif
	return 0;
}

static bool dma_mcux_edma_channel_filter(const struct device *dev,
					 int channel_id, void *param)
{
	enum dma_channel_filter *filter = (enum dma_channel_filter *)param;

	if (filter && *filter == DMA_CHANNEL_PERIODIC) {
		if (channel_id > 3) {
			return false;
		}
	}
	return true;
}

static DEVICE_API(dma, dma_mcux_edma_api) = {
	.reload = dma_mcux_edma_reload,
	.config = dma_mcux_edma_configure,
	.start = dma_mcux_edma_start,
	.stop = dma_mcux_edma_stop,
	.suspend = dma_mcux_edma_suspend,
	.resume = dma_mcux_edma_resume,
	.get_status = dma_mcux_edma_get_status,
	.chan_filter = dma_mcux_edma_channel_filter,
};

static int dma_mcux_edma_init(const struct device *dev)
{
	const struct dma_mcux_edma_config *config = dev->config;
	struct dma_mcux_edma_data *data = dev->data;

	edma_config_t userConfig = { 0 };
	int ret;

	LOG_DBG("INIT NXP EDMA");

	DEVICE_MMIO_NAMED_MAP(dev, edma_mmio, K_MEM_CACHE_NONE | K_MEM_DIRECT_MAP);

	if (config->reset.dev != NULL) {
		if (!device_is_ready(config->reset.dev)) {
			LOG_ERR("reset controller not ready");
			return -ENODEV;
		}

		ret = reset_line_deassert_dt(&config->reset);
		if (ret != 0) {
			LOG_ERR("Failed to deassert reset line (%d)", ret);
			return ret;
		}
	}

	if (config->clock_dev != NULL) {
		if (!device_is_ready(config->clock_dev)) {
			LOG_ERR("clock controller not ready");
			return -ENODEV;
		}

		ret = clock_control_on(config->clock_dev, config->clock_subsys);
		if (ret != 0) {
			LOG_ERR("Failed to enable clock (%d)", ret);
			return ret;
		}
	}

#if defined(FSL_FEATURE_SOC_DMAMUX_COUNT) && FSL_FEATURE_SOC_DMAMUX_COUNT
	uint8_t i;

	for (i = 0; i < config->dma_channels / config->channels_per_mux; i++) {
		DMAMUX_Init(DEV_DMAMUX_BASE(dev, i));
	}
#endif

	EDMA_GetDefaultConfig(&userConfig);
	/*
	 * The HAL default enables halt-on-error: an error on any channel then
	 * halts the service of all channels until software clears HALT.
	 */
	if (config->no_halt_on_error) {
		userConfig.enableHaltOnError = false;
	}
	EDMA_Init(DEV_BASE(dev), &userConfig);
#ifdef CONFIG_DMA_MCUX_EDMA_V3
	/* Channel linking available and will be controlled by each channel's link settings */
	EDMA_EnableAllChannelLink(DEV_BASE(dev), true);
#endif
#if defined(CONFIG_DMA_MCUX_EDMA)
	ret = dma_mcux_edma_init_priorities(dev);
	if (ret != 0) {
		return ret;
	}
#endif
	config->irq_config_func(dev);
	data->dma_ctx.magic = DMA_MAGIC;
	data->dma_ctx.dma_channels = config->dma_channels;
	data->dma_ctx.atomic = data->channels_atomic;
	return 0;
}

/* The shared error interrupt (if have) must be declared as the last element in devicetree */
#define NUM_IRQS_WITHOUT_ERROR_IRQ(n)					\
	COND_CODE_1(DT_INST_PROP(n, no_error_irq),				\
		    (DT_NUM_IRQS(DT_DRV_INST(n))),			\
		    (UTIL_DEC(DT_NUM_IRQS(DT_DRV_INST(n)))))

#define IRQ_CONFIG(n, idx, fn)							\
	{									\
		IRQ_CONNECT(DT_INST_IRQN_BY_IDX(n, idx),			\
			    DT_INST_IRQ_BY_IDX(n, idx, priority),		\
			    fn,							\
			    DEVICE_DT_INST_GET(n), 0);				\
			    irq_enable(DT_INST_IRQN_BY_IDX(n, idx));	\
	}

#define EDMA_CHANNELS_MASK(n) static uint32_t edma_channel_mask_##n[] =  \
				DT_PROP(DT_DRV_INST(n), channels_shared_irq_mask);

#define GET_EDMA_CHANNEL_SHARED_IRQ_MASK_WIDTH(n) \
	DIV_ROUND_UP(DT_INST_PROP(n, dma_channels), 32)

#define EDMA_CHANNELS_SHARED_REGISTER_IN_IRQ(dev, idx, n) \
		dma_mcux_edma_multi_channels_irq_handler(dev, idx, edma_channel_mask_##n, \
			GET_EDMA_CHANNEL_SHARED_IRQ_MASK_WIDTH(n));

#define DMA_MCUX_EDMA_IRQ_DEFINE(idx, n)					\
	static void dma_mcux_edma_##n##_irq_##idx(const struct device *dev)	\
	{									\
		COND_CODE_1(DT_INST_NODE_HAS_PROP(n, channels_shared_irq_mask), \
			(EDMA_CHANNELS_SHARED_REGISTER_IN_IRQ(dev, idx, n)),	\
			(dma_mcux_edma_irq_handler(dev, idx);))	\
										\
		IF_ENABLED(UTIL_BOOL(DT_INST_PROP(n, irq_shared_offset)),	\
			  (dma_mcux_edma_irq_handler(dev,			\
			   idx + DT_INST_PROP(n, irq_shared_offset));))		\
										\
		IF_ENABLED(CONFIG_CPU_CORTEX_M4, (barrier_dsync_fence_full();))	\
	}

#define DMA_MCUX_EDMA_IRQ_CONFIG(idx, n)					\
	IRQ_CONFIG(n, idx, dma_mcux_edma_##n##_irq_##idx)

#define DMA_MCUX_EDMA_CONFIG_FUNC(n)						\
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, channels_shared_irq_mask), \
				(EDMA_CHANNELS_MASK(n))) \
	LISTIFY(NUM_IRQS_WITHOUT_ERROR_IRQ(n), DMA_MCUX_EDMA_IRQ_DEFINE, (), n) \
	static void dma_imx_config_func_##n(const struct device *dev)		\
	{									\
		ARG_UNUSED(dev);						\
										\
		LISTIFY(NUM_IRQS_WITHOUT_ERROR_IRQ(n),				\
			DMA_MCUX_EDMA_IRQ_CONFIG, (;), n)			\
										\
		COND_CODE_1(DT_INST_PROP(n, no_error_irq), (),			\
			(IRQ_CONFIG(n, NUM_IRQS_WITHOUT_ERROR_IRQ(n),		\
			dma_mcux_edma_error_irq_handler)))			\
										\
		LOG_DBG("install irq done");					\
	}

#if DMA_MCUX_HAS_CHANNEL_GAP
#define DMA_MCUX_EDMA_CHANNEL_GAP(n)						\
	.channel_gap = DT_INST_PROP_OR(n, channel_gap,				\
				{[0 ... 1] = DT_INST_PROP(n, dma_channels)}),
#else
#define DMA_MCUX_EDMA_CHANNEL_GAP(n)
#endif

#define DMA_MCUX_EDMA_HAS_PRIORITIES(n)						\
	(DT_INST_NODE_HAS_PROP(n, nxp_channel_priorities) ||			\
	 DT_INST_PROP(n, nxp_channel_preemption))

#if defined(CONFIG_DMA_MCUX_EDMA)
/* Even cells of nxp,channel-priorities are channels, odd cells are priorities */
#define DMA_MCUX_EDMA_PRIORITY_CELL_CHECK(node_id, prop, idx)			\
	BUILD_ASSERT((idx) % 2 != 0 ||						\
		     DT_PROP_BY_IDX(node_id, prop, idx) < DT_PROP(node_id, dma_channels), \
		     "nxp,channel-priorities: channel out of range");		\
	BUILD_ASSERT((idx) % 2 == 0 ||						\
		     DT_PROP_BY_IDX(node_id, prop, idx) < EDMA_PRIORITY_COUNT,	\
		     "nxp,channel-priorities: priority out of range");

#define DMA_MCUX_EDMA_PRIORITIES_DEFINE(n)					\
	BUILD_ASSERT(DT_INST_PROP_LEN_OR(n, nxp_channel_priorities, 0) % 2 == 0, \
		     "nxp,channel-priorities needs <channel priority> pairs");	\
	BUILD_ASSERT(!DMA_MCUX_EDMA_HAS_PRIORITIES(n) ||			\
		     DT_INST_PROP(n, dma_channels) <= FSL_FEATURE_EDMA_MODULE_CHANNEL, \
		     "dma-channels is larger than the eDMA channel count");	\
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, nxp_channel_priorities), (		\
		DT_INST_FOREACH_PROP_ELEM(n, nxp_channel_priorities,		\
					  DMA_MCUX_EDMA_PRIORITY_CELL_CHECK)	\
		static const uint8_t dma_channel_priorities_##n[] =		\
			DT_INST_PROP(n, nxp_channel_priorities);))

#define DMA_MCUX_EDMA_PRIORITIES_INIT(n)					\
	.channel_priorities = COND_CODE_1(					\
		DT_INST_NODE_HAS_PROP(n, nxp_channel_priorities),		\
		(dma_channel_priorities_##n), (NULL)),				\
	.channel_priorities_len = DT_INST_PROP_LEN_OR(n, nxp_channel_priorities, 0), \
	.channel_preemption = DT_INST_PROP(n, nxp_channel_preemption),
#else
#define DMA_MCUX_EDMA_PRIORITIES_DEFINE(n)					\
	BUILD_ASSERT(!DMA_MCUX_EDMA_HAS_PRIORITIES(n),				\
		     "nxp,channel-priorities and nxp,channel-preemption need nxp,version = <2>");
#define DMA_MCUX_EDMA_PRIORITIES_INIT(n)
#endif /* CONFIG_DMA_MCUX_EDMA */

#if defined(FSL_FEATURE_SOC_DMAMUX_COUNT) && FSL_FEATURE_SOC_DMAMUX_COUNT
#define DMA_MCUX_EDMA_MUX(idx, n)						\
	(DMAMUX_Type *)DT_INST_REG_ADDR_BY_IDX(n, UTIL_INC(idx))

#define DMAMUX_BASE_INIT_DEFINE(n)						\
	static DMAMUX_Type *dmamux_base_##n[] = {				\
		LISTIFY(UTIL_DEC(DT_NUM_REGS(DT_DRV_INST(n))),			\
			DMA_MCUX_EDMA_MUX, (,), n)				\
	};

#define DMAMUX_BASE_INIT(n) .dmamux_base = &dmamux_base_##n[0],
#define CHANNELS_PER_MUX(n) .channels_per_mux = DT_INST_PROP(n, dma_channels) /	\
						ARRAY_SIZE(dmamux_base_##n),

#else
#define DMAMUX_BASE_INIT_DEFINE(n)
#define DMAMUX_BASE_INIT(n)
#define CHANNELS_PER_MUX(n)
#endif

#define DMA_TCD_ALIGN_SIZE	sizeof(edma_tcd_t)

/*
 * Note: the TCD pool *must* be in non cacheable memory. All of the NXP SOCs
 * that support caching memory have their default SRAM regions defined as a
 * non cached memory region, but if the default SRAM region is changed EDMA
 * TCD pools would be moved to cacheable memory, resulting in DMA cache
 * coherency issues.
 */
#if !defined(CONFIG_CPU_HAS_DCACHE)
/* no cache means no worries */
#define EDMA_TCDPOOL_CACHE_ATTR
#elif defined(CONFIG_DMA_MCUX_USE_DTCM_FOR_DMA_DESCRIPTORS)
#define EDMA_TCDPOOL_CACHE_ATTR __dtcm_noinit_section
#elif defined(CONFIG_CPU_HAS_NXP_SYSMPU)
/* Kinetis LMEM parts keep the default SRAM region outside the cached area. */
#define EDMA_TCDPOOL_CACHE_ATTR
#elif defined(CONFIG_NOCACHE_MEMORY)
#define EDMA_TCDPOOL_CACHE_ATTR __nocache
#else
#error Unexpected or disallowed cache situation for dma descriptors
#endif

/*
 * define the dma
 */
/* nxp,no-halt-on-error is supported on eDMA v2 only (CR[HOE]): the tested version */
#if defined(CONFIG_DMA_MCUX_EDMA)
#define DMA_MCUX_EDMA_NO_HALT_CHECK(n)
#else
#define DMA_MCUX_EDMA_NO_HALT_CHECK(n)						\
	BUILD_ASSERT(!DT_INST_PROP(n, nxp_no_halt_on_error),			\
		     "nxp,no-halt-on-error needs nxp,version = <2>");
#endif

#define DMA_INIT(n)								\
	DMAMUX_BASE_INIT_DEFINE(n)						\
	DMA_MCUX_EDMA_NO_HALT_CHECK(n)						\
	DMA_MCUX_EDMA_PRIORITIES_DEFINE(n)					\
	static void dma_imx_config_func_##n(const struct device *dev);		\
	static __aligned(DMA_TCD_ALIGN_SIZE) EDMA_TCDPOOL_CACHE_ATTR edma_tcd_t	\
	dma_tcdpool##n[DT_INST_PROP(n, dma_channels)][CONFIG_DMA_TCD_QUEUE_SIZE];\
	static const struct dma_mcux_edma_config dma_config_##n = {		\
		DEVICE_MMIO_NAMED_ROM_INIT(edma_mmio, DT_DRV_INST(n)),		\
		.clock_dev = COND_CODE_1(DT_INST_NODE_HAS_PROP(n, clocks),	\
			(DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n))), (NULL)),	\
		.clock_subsys = COND_CODE_1(DT_INST_NODE_HAS_PROP(n, clocks),	\
			((clock_control_subsys_t)DT_INST_CLOCKS_CELL(n, name)),	\
			((clock_control_subsys_t)0U)),				\
		DMAMUX_BASE_INIT(n)						\
		.dma_requests = DT_INST_PROP(n, dma_requests),			\
		.dma_channels = DT_INST_PROP(n, dma_channels),			\
		.no_error_irq = DT_INST_PROP(n, no_error_irq),			\
		CHANNELS_PER_MUX(n)						\
		.irq_config_func = dma_imx_config_func_##n,			\
		.dmamux_reg_offset = DT_INST_PROP(n, dmamux_reg_offset),	\
		DMA_MCUX_EDMA_CHANNEL_GAP(n)					\
		DMA_MCUX_EDMA_PRIORITIES_INIT(n)				\
		.reset = RESET_DT_SPEC_INST_GET_OR(n, {0}),			\
		.no_halt_on_error = DT_INST_PROP(n, nxp_no_halt_on_error),	\
		.tcdpool = dma_tcdpool##n,					\
	};									\
										\
	static struct call_back							\
		dma_data_callback_##n[DT_INST_PROP(n, dma_channels)];		\
	static ATOMIC_DEFINE(							\
		dma_channels_atomic_##n, DT_INST_PROP(n, dma_channels));	\
	static struct dma_mcux_edma_data dma_data_##n = {			\
		.data_cb = dma_data_callback_##n,				\
		.channels_atomic = dma_channels_atomic_##n,			\
	};									\
										\
	DEVICE_DT_INST_DEFINE(n,						\
			      dma_mcux_edma_init, NULL,				\
			      &dma_data_##n, &dma_config_##n,			\
			      PRE_KERNEL_1, CONFIG_DMA_INIT_PRIORITY,		\
			      &dma_mcux_edma_api);				\
										\
	DMA_MCUX_EDMA_CONFIG_FUNC(n);

DT_INST_FOREACH_STATUS_OKAY(DMA_INIT)
