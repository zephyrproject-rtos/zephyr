/*
 * Copyright (c) 2023 Jeroen van Dooren, Nobleo Technology
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief Common part of BDMA drivers for stm32.
 */

#include "dma_stm32_bdma.h"

#include <zephyr/init.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_stm32.h>
#include <zephyr/dt-bindings/memory-attr/memory-attr-arm.h>

#include <zephyr/logging/log.h>
#include <zephyr/irq.h>

#include <string.h>

LOG_MODULE_REGISTER(dma_stm32_bdma, CONFIG_DMA_LOG_LEVEL);

#define DT_DRV_COMPAT st_stm32_bdma

#define BDMA_STM32_0_CHANNEL_COUNT 8

static const uint32_t table_m_size[] = {
	LL_BDMA_MDATAALIGN_BYTE,
	LL_BDMA_MDATAALIGN_HALFWORD,
	LL_BDMA_MDATAALIGN_WORD,
};

static const uint32_t table_p_size[] = {
	LL_BDMA_PDATAALIGN_BYTE,
	LL_BDMA_PDATAALIGN_HALFWORD,
	LL_BDMA_PDATAALIGN_WORD,
};

uint32_t bdma_stm32_id_to_channel(uint32_t id)
{
	static const uint32_t channel_nr[] = {
		LL_BDMA_CHANNEL_0,
		LL_BDMA_CHANNEL_1,
		LL_BDMA_CHANNEL_2,
		LL_BDMA_CHANNEL_3,
		LL_BDMA_CHANNEL_4,
		LL_BDMA_CHANNEL_5,
		LL_BDMA_CHANNEL_6,
		LL_BDMA_CHANNEL_7,
	};

	__ASSERT_NO_MSG(id < ARRAY_SIZE(channel_nr));

	return channel_nr[id];
}

#if !defined(CONFIG_DMAMUX_STM32)
uint32_t bdma_stm32_slot_to_channel(uint32_t slot)
{
	static const uint32_t channel_nr[] = {
		LL_BDMA_CHANNEL_0,
		LL_BDMA_CHANNEL_1,
		LL_BDMA_CHANNEL_2,
		LL_BDMA_CHANNEL_3,
		LL_BDMA_CHANNEL_4,
		LL_BDMA_CHANNEL_5,
		LL_BDMA_CHANNEL_6,
		LL_BDMA_CHANNEL_7,
	};

	__ASSERT_NO_MSG(slot < ARRAY_SIZE(channel_nr));

	return channel_nr[slot];
}
#endif

void bdma_stm32_clear_ht(BDMA_TypeDef *DMAx, uint32_t id)
{
	static const bdma_stm32_clear_flag_func func[] = {
		LL_BDMA_ClearFlag_HT0,
		LL_BDMA_ClearFlag_HT1,
		LL_BDMA_ClearFlag_HT2,
		LL_BDMA_ClearFlag_HT3,
		LL_BDMA_ClearFlag_HT4,
		LL_BDMA_ClearFlag_HT5,
		LL_BDMA_ClearFlag_HT6,
		LL_BDMA_ClearFlag_HT7,
	};

	__ASSERT_NO_MSG(id < ARRAY_SIZE(func));

	func[id](DMAx);
}

void bdma_stm32_clear_tc(BDMA_TypeDef *DMAx, uint32_t id)
{
	static const bdma_stm32_clear_flag_func func[] = {
		LL_BDMA_ClearFlag_TC0,
		LL_BDMA_ClearFlag_TC1,
		LL_BDMA_ClearFlag_TC2,
		LL_BDMA_ClearFlag_TC3,
		LL_BDMA_ClearFlag_TC4,
		LL_BDMA_ClearFlag_TC5,
		LL_BDMA_ClearFlag_TC6,
		LL_BDMA_ClearFlag_TC7,
	};

	__ASSERT_NO_MSG(id < ARRAY_SIZE(func));

	func[id](DMAx);
}

bool bdma_stm32_is_ht_active(BDMA_TypeDef *DMAx, uint32_t id)
{
	static const bdma_stm32_check_flag_func func[] = {
		LL_BDMA_IsActiveFlag_HT0,
		LL_BDMA_IsActiveFlag_HT1,
		LL_BDMA_IsActiveFlag_HT2,
		LL_BDMA_IsActiveFlag_HT3,
		LL_BDMA_IsActiveFlag_HT4,
		LL_BDMA_IsActiveFlag_HT5,
		LL_BDMA_IsActiveFlag_HT6,
		LL_BDMA_IsActiveFlag_HT7,
	};

	__ASSERT_NO_MSG(id < ARRAY_SIZE(func));

	return func[id](DMAx);
}

bool bdma_stm32_is_tc_active(BDMA_TypeDef *DMAx, uint32_t id)
{
	static const bdma_stm32_check_flag_func func[] = {
		LL_BDMA_IsActiveFlag_TC0,
		LL_BDMA_IsActiveFlag_TC1,
		LL_BDMA_IsActiveFlag_TC2,
		LL_BDMA_IsActiveFlag_TC3,
		LL_BDMA_IsActiveFlag_TC4,
		LL_BDMA_IsActiveFlag_TC5,
		LL_BDMA_IsActiveFlag_TC6,
		LL_BDMA_IsActiveFlag_TC7,
	};

	__ASSERT_NO_MSG(id < ARRAY_SIZE(func));

	return func[id](DMAx);
}

void bdma_stm32_clear_te(BDMA_TypeDef *DMAx, uint32_t id)
{
	static const bdma_stm32_clear_flag_func func[] = {
		LL_BDMA_ClearFlag_TE0,
		LL_BDMA_ClearFlag_TE1,
		LL_BDMA_ClearFlag_TE2,
		LL_BDMA_ClearFlag_TE3,
		LL_BDMA_ClearFlag_TE4,
		LL_BDMA_ClearFlag_TE5,
		LL_BDMA_ClearFlag_TE6,
		LL_BDMA_ClearFlag_TE7,
	};

	__ASSERT_NO_MSG(id < ARRAY_SIZE(func));

	func[id](DMAx);
}

void bdma_stm32_clear_gi(BDMA_TypeDef *DMAx, uint32_t id)
{
	static const bdma_stm32_clear_flag_func func[] = {
		LL_BDMA_ClearFlag_GI0,
		LL_BDMA_ClearFlag_GI1,
		LL_BDMA_ClearFlag_GI2,
		LL_BDMA_ClearFlag_GI3,
		LL_BDMA_ClearFlag_GI4,
		LL_BDMA_ClearFlag_GI5,
		LL_BDMA_ClearFlag_GI6,
		LL_BDMA_ClearFlag_GI7,
	};

	__ASSERT_NO_MSG(id < ARRAY_SIZE(func));

	func[id](DMAx);
}

bool bdma_stm32_is_te_active(BDMA_TypeDef *DMAx, uint32_t id)
{
	static const bdma_stm32_check_flag_func func[] = {
		LL_BDMA_IsActiveFlag_TE0,
		LL_BDMA_IsActiveFlag_TE1,
		LL_BDMA_IsActiveFlag_TE2,
		LL_BDMA_IsActiveFlag_TE3,
		LL_BDMA_IsActiveFlag_TE4,
		LL_BDMA_IsActiveFlag_TE5,
		LL_BDMA_IsActiveFlag_TE6,
		LL_BDMA_IsActiveFlag_TE7,
	};

	__ASSERT_NO_MSG(id < ARRAY_SIZE(func));

	return func[id](DMAx);
}

bool bdma_stm32_is_gi_active(BDMA_TypeDef *DMAx, uint32_t id)
{
	static const bdma_stm32_check_flag_func func[] = {
		LL_BDMA_IsActiveFlag_GI0,
		LL_BDMA_IsActiveFlag_GI1,
		LL_BDMA_IsActiveFlag_GI2,
		LL_BDMA_IsActiveFlag_GI3,
		LL_BDMA_IsActiveFlag_GI4,
		LL_BDMA_IsActiveFlag_GI5,
		LL_BDMA_IsActiveFlag_GI6,
		LL_BDMA_IsActiveFlag_GI7,
	};

	__ASSERT_NO_MSG(id < ARRAY_SIZE(func));

	return func[id](DMAx);
}

void stm32_bdma_dump_channel_irq(BDMA_TypeDef *dma, uint32_t id)
{
	LOG_INF("te: %d, ht: %d, tc: %d, gi: %d",
		bdma_stm32_is_te_active(dma, id),
		bdma_stm32_is_ht_active(dma, id),
		bdma_stm32_is_tc_active(dma, id),
		bdma_stm32_is_gi_active(dma, id));
}

inline bool stm32_bdma_is_tc_irq_active(BDMA_TypeDef *dma, uint32_t id)
{
	return LL_BDMA_IsEnabledIT_TC(dma, bdma_stm32_id_to_channel(id)) &&
	       bdma_stm32_is_tc_active(dma, id);
}

inline bool stm32_bdma_is_ht_irq_active(BDMA_TypeDef *dma, uint32_t id)
{
	return LL_BDMA_IsEnabledIT_HT(dma, bdma_stm32_id_to_channel(id)) &&
	       bdma_stm32_is_ht_active(dma, id);
}

static inline bool stm32_bdma_is_te_irq_active(BDMA_TypeDef *dma, uint32_t id)
{
	return LL_BDMA_IsEnabledIT_TE(dma, bdma_stm32_id_to_channel(id)) &&
	       bdma_stm32_is_te_active(dma, id);
}

bool stm32_bdma_is_irq_active(BDMA_TypeDef *dma, uint32_t id)
{
	return stm32_bdma_is_tc_irq_active(dma, id) ||
	       stm32_bdma_is_ht_irq_active(dma, id) ||
	       stm32_bdma_is_te_irq_active(dma, id);
}

void stm32_bdma_clear_channel_irq(BDMA_TypeDef *dma, uint32_t id)
{
	bdma_stm32_clear_gi(dma, id);
	bdma_stm32_clear_tc(dma, id);
	bdma_stm32_clear_ht(dma, id);
	bdma_stm32_clear_te(dma, id);
}

bool stm32_bdma_is_enabled_channel(BDMA_TypeDef *dma, uint32_t id)
{
	if (LL_BDMA_IsEnabledChannel(dma, bdma_stm32_id_to_channel(id)) == 1) {
		return true;
	}
	return false;
}

int stm32_bdma_disable_channel(BDMA_TypeDef *dma, uint32_t id)
{
	LL_BDMA_DisableChannel(dma, bdma_stm32_id_to_channel(id));

	if (!LL_BDMA_IsEnabledChannel(dma, bdma_stm32_id_to_channel(id))) {
		return 0;
	}

	return -EAGAIN;
}

void stm32_bdma_enable_channel(BDMA_TypeDef *dma, uint32_t id)
{
	LL_BDMA_EnableChannel(dma, bdma_stm32_id_to_channel(id));
}

static void bdma_stm32_dump_channel_irq(const struct device *dev, uint32_t id)
{
	const struct bdma_stm32_config *config = dev->config;
	BDMA_TypeDef *dma = (BDMA_TypeDef *)(config->base);

	stm32_bdma_dump_channel_irq(dma, id);
}

static void bdma_stm32_clear_channel_irq(const struct device *dev, uint32_t id)
{
	const struct bdma_stm32_config *config = dev->config;
	BDMA_TypeDef *dma = (BDMA_TypeDef *)(config->base);

	bdma_stm32_clear_tc(dma, id);
	bdma_stm32_clear_ht(dma, id);
	stm32_bdma_clear_channel_irq(dma, id);
	k_irq_clear_pending(config->irq_numbers[id]);
}

static void bdma_stm32_enable_channel_irq(const struct device *dev, uint32_t id)
{
	const struct bdma_stm32_config *config = dev->config;
	BDMA_TypeDef *bdma = (BDMA_TypeDef *)(config->base);
	struct bdma_stm32_channel *channel = &config->channels[id];
	uint32_t ch = bdma_stm32_id_to_channel(id);

	/* Always enable the transfer error interrupt */
	LL_BDMA_EnableIT_TE(bdma, ch);

	/* Enable transfer complete ISR if in non-cyclic mode or a callback is requested */
	if (!channel->cyclic || channel->bdma_callback != NULL) {
		LL_BDMA_EnableIT_TC(bdma, ch);
	}

	/* Enable Half-Transfer irq if circular mode is enabled and a callback is requested */
	if (channel->cyclic && channel->bdma_callback != NULL) {
		LL_BDMA_EnableIT_HT(bdma, ch);
	}
}

static void bdma_stm32_disable_channel_irq(const struct device *dev, uint32_t id)
{
	const struct bdma_stm32_config *config = dev->config;
	BDMA_TypeDef *bdma = (BDMA_TypeDef *)(config->base);
	uint32_t ch = bdma_stm32_id_to_channel(id);

	LL_BDMA_DisableIT_TE(bdma, ch);
	LL_BDMA_DisableIT_TC(bdma, ch);
	LL_BDMA_DisableIT_HT(bdma, ch);
}

static void bdma_stm32_irq_handler(const struct device *dev, uint32_t id)
{
	const struct bdma_stm32_config *config = dev->config;
	BDMA_TypeDef *dma = (BDMA_TypeDef *)(config->base);
	struct bdma_stm32_channel *channel;
	uint32_t callback_arg;
	int status;

	__ASSERT_NO_MSG(id < config->max_channels);

	channel = &config->channels[id];

	/* The busy channel is pertinent if not overridden by the HAL */
	if ((channel->hal_override != true) && (channel->busy == false)) {
		/*
		 * When DMA channel is not overridden by HAL,
		 * ignore irq if the channel is not busy anymore
		 */
		bdma_stm32_clear_channel_irq(dev, id);
		return;
	}

#ifdef CONFIG_DMAMUX_STM32
	callback_arg = channel->mux_channel;
#else
	callback_arg = id;
#endif /* CONFIG_DMAMUX_STM32 */


	/* the dma channel id is in range from 0..<dma-requests> */
	if (stm32_bdma_is_ht_irq_active(dma, id)) {
		/* Let HAL DMA handle flags on its own */
		if (!channel->hal_override) {
			bdma_stm32_clear_ht(dma, id);
		}
		status = 0;
	} else if (stm32_bdma_is_tc_irq_active(dma, id)) {
		/* Circular buffer never stops receiving as long as peripheral is enabled */
		if (!channel->cyclic) {
			channel->busy = false;
		}
		/* Let HAL DMA handle flags on its own */
		if (!channel->hal_override) {
			bdma_stm32_clear_tc(dma, id);
		}
		status = 0;
	} else {
		LOG_ERR("Transfer Error.");
		channel->busy = false;
		bdma_stm32_dump_channel_irq(dev, id);
		bdma_stm32_clear_channel_irq(dev, id);
		status = -EIO;
	}

	if (channel->bdma_callback != NULL) {
		channel->bdma_callback(dev, channel->user_data, callback_arg, status);
	}
}

static int bdma_stm32_get_priority(uint8_t priority, uint32_t *ll_priority)
{
	switch (priority) {
	case 0x0:
		*ll_priority = LL_BDMA_PRIORITY_LOW;
		break;
	case 0x1:
		*ll_priority = LL_BDMA_PRIORITY_MEDIUM;
		break;
	case 0x2:
		*ll_priority = LL_BDMA_PRIORITY_HIGH;
		break;
	case 0x3:
		*ll_priority = LL_BDMA_PRIORITY_VERYHIGH;
		break;
	default:
		LOG_ERR("Priority error. %d", priority);
		return -EINVAL;
	}

	return 0;
}

static int bdma_stm32_get_direction(enum dma_channel_direction direction,
				   uint32_t *ll_direction)
{
	switch (direction) {
	case MEMORY_TO_MEMORY:
		*ll_direction = LL_BDMA_DIRECTION_MEMORY_TO_MEMORY;
		break;
	case MEMORY_TO_PERIPHERAL:
		*ll_direction = LL_BDMA_DIRECTION_MEMORY_TO_PERIPH;
		break;
	case PERIPHERAL_TO_MEMORY:
		*ll_direction = LL_BDMA_DIRECTION_PERIPH_TO_MEMORY;
		break;
	default:
		LOG_ERR("Direction error. %d", direction);
		return -EINVAL;
	}

	return 0;
}

static int bdma_stm32_get_memory_increment(enum dma_addr_adj increment,
					  uint32_t *ll_increment)
{
	switch (increment) {
	case DMA_ADDR_ADJ_INCREMENT:
		*ll_increment = LL_BDMA_MEMORY_INCREMENT;
		break;
	case DMA_ADDR_ADJ_NO_CHANGE:
		*ll_increment = LL_BDMA_MEMORY_NOINCREMENT;
		break;
	case DMA_ADDR_ADJ_DECREMENT:
		return -ENOTSUP;
	default:
		LOG_ERR("Memory increment error. %d", increment);
		return -EINVAL;
	}

	return 0;
}

static int bdma_stm32_get_periph_increment(enum dma_addr_adj increment,
					  uint32_t *ll_increment)
{
	switch (increment) {
	case DMA_ADDR_ADJ_INCREMENT:
		*ll_increment = LL_BDMA_PERIPH_INCREMENT;
		break;
	case DMA_ADDR_ADJ_NO_CHANGE:
		*ll_increment = LL_BDMA_PERIPH_NOINCREMENT;
		break;
	case DMA_ADDR_ADJ_DECREMENT:
		return -ENOTSUP;
	default:
		LOG_ERR("Periph increment error. %d", increment);
		return -EINVAL;
	}

	return 0;
}

#if !defined(CONFIG_DMA_STM32_V1) && !defined(CONFIG_DMA_STM32_V2)
static int bdma_stm32_hal_map_direction(uint32_t z_dir, uint32_t *hal_dir)
{
	switch (z_dir) {
	case MEMORY_TO_MEMORY:
		*hal_dir = DMA_MEMORY_TO_MEMORY;
		return 0;
	case MEMORY_TO_PERIPHERAL:
		*hal_dir = DMA_MEMORY_TO_PERIPH;
		return 0;
	case PERIPHERAL_TO_MEMORY:
		*hal_dir = DMA_PERIPH_TO_MEMORY;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int bdma_stm32_hal_map_priority(uint32_t z_prio, uint32_t *hal_prio)
{
	switch (z_prio) {
	case 0:
		*hal_prio = DMA_PRIORITY_LOW;
		return 0;
	case 1:
		*hal_prio = DMA_PRIORITY_MEDIUM;
		return 0;
	case 2:
		*hal_prio = DMA_PRIORITY_HIGH;
		return 0;
	case 3:
		*hal_prio = DMA_PRIORITY_VERY_HIGH;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int bdma_stm32_hal_map_data_size(uint32_t z_size, uint32_t *hal_size, uint32_t hal_byte,
					uint32_t hal_halfword, uint32_t hal_word)
{
	switch (z_size) {
	case 1:
		*hal_size = hal_byte;
		return 0;
	case 2:
		*hal_size = hal_halfword;
		return 0;
	case 4:
		*hal_size = hal_word;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int bdma_stm32_hal_map_mode(const struct dma_config *cfg, uint32_t *hal_mode)
{
	if (cfg->cyclic) {
#ifdef DMA_CIRCULAR
		*hal_mode = DMA_CIRCULAR;
#else
		return -ENOTSUP;
#endif
	} else {
		*hal_mode = DMA_NORMAL;
	}

	return 0;
}

static int bdma_stm32_hal_map_addr_adj(enum dma_addr_adj z_adj, uint32_t *hal_inc,
				       uint32_t hal_inc_val, uint32_t hal_noinc_val)
{
	switch (z_adj) {
	case DMA_ADDR_ADJ_INCREMENT:
		*hal_inc = hal_inc_val;
		return 0;
	case DMA_ADDR_ADJ_NO_CHANGE:
		*hal_inc = hal_noinc_val;
		return 0;
	case DMA_ADDR_ADJ_DECREMENT:
		return -ENOTSUP;
	default:
		return -EINVAL;
	}
}

static int bdma_stm32_hal_config_widths(const struct dma_config *cfg, DMA_InitTypeDef *hal_config)
{
	uint32_t periph_dsize, mem_dsize;
	int ret;

	switch (cfg->channel_direction) {
	case PERIPHERAL_TO_MEMORY:
		periph_dsize = cfg->source_data_size;
		mem_dsize = cfg->dest_data_size;
		break;
	case MEMORY_TO_MEMORY:
		if (cfg->source_data_size != cfg->dest_data_size) {
			return -ENOTSUP;
		}
		__fallthrough;
	case MEMORY_TO_PERIPHERAL:
		periph_dsize = cfg->dest_data_size;
		mem_dsize = cfg->source_data_size;
		break;
	default:
		return -ENOTSUP;
	}

	ret = bdma_stm32_hal_map_data_size(periph_dsize, &hal_config->PeriphDataAlignment,
					   DMA_PDATAALIGN_BYTE, DMA_PDATAALIGN_HALFWORD,
					   DMA_PDATAALIGN_WORD);
	if (ret < 0) {
		return ret;
	}

	return bdma_stm32_hal_map_data_size(mem_dsize, &hal_config->MemDataAlignment,
					    DMA_MDATAALIGN_BYTE, DMA_MDATAALIGN_HALFWORD,
					    DMA_MDATAALIGN_WORD);
}

static int bdma_stm32_hal_config_increments(uint32_t direction, DMA_InitTypeDef *hal_config,
					    uint16_t source_addr_adj, uint16_t dest_addr_adj)
{
	enum dma_addr_adj periph_adj, mem_adj;
	int ret;

	switch (direction) {
	case MEMORY_TO_PERIPHERAL:
		mem_adj = source_addr_adj;
		periph_adj = dest_addr_adj;
		break;
	case PERIPHERAL_TO_MEMORY:
	case MEMORY_TO_MEMORY:
		mem_adj = dest_addr_adj;
		periph_adj = source_addr_adj;
		break;
	default:
		return -ENOTSUP;
	}

	ret = bdma_stm32_hal_map_addr_adj(periph_adj, &hal_config->PeriphInc, DMA_PINC_ENABLE,
					  DMA_PINC_DISABLE);
	if (ret < 0) {
		return ret;
	}

	return bdma_stm32_hal_map_addr_adj(mem_adj, &hal_config->MemInc, DMA_MINC_ENABLE,
					   DMA_MINC_DISABLE);
}

/*
 * Default BDMA driver configuration relies on these values,
 * in case the fields have not been initialized in the @p zephyr_config.
 *
 * hal_config->Request			= DMA_REQUEST_MEM2MEM;
 * hal_config->Direction		= DMA_PERIPH_TO_MEMORY;
 * hal_config->PeriphInc		= DMA_PINC_DISABLE;
 * hal_config->MemInc			= DMA_MINC_DISABLE;
 * hal_config->PeriphDataAlignment	= DMA_PDATAALIGN_BYTE;
 * hal_config->MemDataAlignment		= DMA_MDATAALIGN_BYTE;
 * hal_config->Mode			= DMA_NORMAL;
 * hal_config->Priority			= DMA_PRIORITY_LOW;
 * hal_config->FIFOMode			= DMA_FIFOMODE_DISABLE;
 * hal_config->FIFOThreshold		= DMA_FIFO_THRESHOLD_1QUARTERFULL;
 * hal_config->MemBurst			= DMA_MBURST_SINGLE;
 * hal_config->PeriphBurst		= DMA_PBURST_SINGLE;
 */
int dma_stm32_zcfg_to_halcfg(const struct device *dma, const struct dma_config *zephyr_config,
			     DMA_InitTypeDef *hal_config, uint16_t source_addr_adj,
			     uint16_t dest_addr_adj)
{
	int ret;

	__ASSERT_NO_MSG(dma != NULL && zephyr_config != NULL && hal_config != NULL);

	memset(hal_config, 0, sizeof(*hal_config));

	ret = bdma_stm32_hal_map_direction(zephyr_config->channel_direction,
					   &hal_config->Direction);
	if (ret < 0) {
		return ret;
	}

	ret = bdma_stm32_hal_map_priority(zephyr_config->channel_priority, &hal_config->Priority);
	if (ret < 0) {
		return ret;
	}

	ret = bdma_stm32_hal_config_widths(zephyr_config, hal_config);
	if (ret < 0) {
		return ret;
	}

	ret = bdma_stm32_hal_map_mode(zephyr_config, &hal_config->Mode);
	if (ret < 0) {
		return ret;
	}

	ret = bdma_stm32_hal_config_increments(zephyr_config->channel_direction, hal_config,
					       source_addr_adj, dest_addr_adj);
	if (ret < 0) {
		return ret;
	}

	hal_config->Request = zephyr_config->dma_slot;

#ifdef DMA_FIFOMODE_DISABLE
	hal_config->FIFOMode = DMA_FIFOMODE_DISABLE;
#endif

#ifdef DMA_FIFO_THRESHOLD_FULL
	hal_config->FIFOThreshold = DMA_FIFO_THRESHOLD_FULL;
#endif

#ifdef DMA_MBURST_SINGLE
	hal_config->MemBurst = DMA_MBURST_SINGLE;
#endif

#ifdef DMA_PBURST_SINGLE
	hal_config->PeriphBurst = DMA_PBURST_SINGLE;
#endif

	return 0;
}
#endif /* !CONFIG_DMA_STM32_V1 && !CONFIG_DMA_STM32_V2 */

static int bdma_stm32_disable_channel(BDMA_TypeDef *bdma, uint32_t id)
{
	int count = 0;

	for (;;) {
		if (stm32_bdma_disable_channel(bdma, id) == 0) {
			return 0;
		}
		/* After trying for 5 seconds, give up */
		if (count++ > (5 * 1000)) {
			return -EBUSY;
		}
		k_sleep(K_MSEC(1));
	}

	return 0;
}

static bool bdma_stm32_is_valid_memory_address(const uint32_t address, const uint32_t size)
{
	/* The BDMA can only access memory addresses in SRAM4 */

	const uint32_t sram4_start = DT_REG_ADDR(DT_NODELABEL(sram4));
	const uint32_t sram4_size = DT_REG_SIZE(DT_NODELABEL(sram4));

	if ((address < sram4_start) || (size > sram4_size)) {
		return false;
	}

	return (address - sram4_start) <= (sram4_size - size);
}

/* Bytes accessed from an address register: one element if it does not increment */
static uint32_t bdma_stm32_access_extent(uint32_t count, uint32_t elem_size, bool increment)
{
	if (count == 0U) {
		return 0U;
	}

	return increment ? (count * elem_size) : elem_size;
}

static int bdma_stm32_check_memory_addresses(BDMA_TypeDef *bdma, uint32_t id,
					     const struct bdma_stm32_channel *channel)
{
	uint32_t ll_channel = bdma_stm32_id_to_channel(id);
	uint32_t count = LL_BDMA_GetDataLength(bdma, ll_channel);
	uint32_t extent;

	/* The memory side of the transfer is always in the memory address register */
	extent = bdma_stm32_access_extent(count, channel->src_size,
					  LL_BDMA_GetMemoryIncMode(bdma, ll_channel) ==
						  LL_BDMA_MEMORY_INCREMENT);
	if (!bdma_stm32_is_valid_memory_address(LL_BDMA_GetMemoryAddress(bdma, ll_channel),
						extent)) {
		LOG_ERR("invalid %s address",
			channel->direction == MEMORY_TO_PERIPHERAL ? "source" : "destination");
		return -EINVAL;
	}

	/* In memory to memory mode the source is in the peripheral address register */
	if (channel->direction == MEMORY_TO_MEMORY) {
		extent = bdma_stm32_access_extent(count, channel->src_size,
						  LL_BDMA_GetPeriphIncMode(bdma, ll_channel) ==
							  LL_BDMA_PERIPH_INCREMENT);
		if (!bdma_stm32_is_valid_memory_address(LL_BDMA_GetPeriphAddress(bdma, ll_channel),
							extent)) {
			LOG_ERR("invalid source address");
			return -EINVAL;
		}
	}

	return 0;
}

static int bdma_stm32_configure(const struct device *dev,
				uint32_t id,
				struct dma_config *config)
{
	const struct bdma_stm32_config *dev_config = dev->config;
	struct bdma_stm32_channel *channel =
				&dev_config->channels[id];
	BDMA_TypeDef *bdma = (BDMA_TypeDef *)dev_config->base;
	LL_BDMA_InitTypeDef BDMA_InitStruct;
	int index;
	int ret;

	LL_BDMA_StructInit(&BDMA_InitStruct);

	if (id >= dev_config->max_channels) {
		LOG_ERR("cannot configure the bdma channel %d.", id);
		return -EINVAL;
	}

	if (channel->busy) {
		LOG_ERR("bdma channel %d is busy.", id);
		return -EBUSY;
	}

	if (bdma_stm32_disable_channel(bdma, id) != 0) {
		LOG_ERR("could not disable bdma channel %d.", id);
		return -EBUSY;
	}

	bdma_stm32_clear_channel_irq(dev, id);

	if (config->head_block->block_size > BDMA_STM32_MAX_DATA_ITEMS) {
		LOG_ERR("Data size too big: %d\n",
		       config->head_block->block_size);
		return -EINVAL;
	}

	if ((config->channel_direction == MEMORY_TO_MEMORY) &&
		(!dev_config->support_m2m)) {
		LOG_ERR("Memcopy not supported for device %s",
			dev->name);
		return -ENOTSUP;
	}

	/* support only the same data width for source and dest */
	if (config->dest_data_size != config->source_data_size) {
		LOG_ERR("source and dest data size differ.");
		return -EINVAL;
	}

	if (config->source_data_size != 4U &&
	    config->source_data_size != 2U &&
	    config->source_data_size != 1U) {
		LOG_ERR("source and dest unit size error, %d",
			config->source_data_size);
		return -EINVAL;
	}

	/*
	 * STM32's circular mode will auto reset both source address
	 * counter and destination address counter.
	 */
	if (config->head_block->source_reload_en !=
		config->head_block->dest_reload_en) {
		LOG_ERR("source_reload_en and dest_reload_en must "
			"be the same.");
		return -EINVAL;
	}

	channel->busy		= true;
	channel->bdma_callback	= config->dma_callback;
	channel->direction	= config->channel_direction;
	channel->user_data	= config->user_data;
	channel->src_size	= config->source_data_size;
	channel->dst_size	= config->dest_data_size;
	channel->cyclic		= config->head_block->source_reload_en;

	/* check dest or source memory address, warn if 0 */
	if (config->head_block->source_address == 0) {
		LOG_WRN("source_buffer address is null.");
	}

	if (config->head_block->dest_address == 0) {
		LOG_WRN("dest_buffer address is null.");
	}

	if (channel->direction == MEMORY_TO_PERIPHERAL) {
		BDMA_InitStruct.MemoryOrM2MDstAddress =
					config->head_block->source_address;
		BDMA_InitStruct.PeriphOrM2MSrcAddress =
					config->head_block->dest_address;
	} else {
		BDMA_InitStruct.PeriphOrM2MSrcAddress =
					config->head_block->source_address;
		BDMA_InitStruct.MemoryOrM2MDstAddress =
					config->head_block->dest_address;
	}

	uint16_t memory_addr_adj = 0, periph_addr_adj = 0;

	ret = bdma_stm32_get_priority(config->channel_priority,
				     &BDMA_InitStruct.Priority);
	if (ret < 0) {
		return ret;
	}

	ret = bdma_stm32_get_direction(config->channel_direction,
				      &BDMA_InitStruct.Direction);
	if (ret < 0) {
		return ret;
	}

	switch (config->channel_direction) {
	case MEMORY_TO_MEMORY:
	case PERIPHERAL_TO_MEMORY:
		memory_addr_adj = config->head_block->dest_addr_adj;
		periph_addr_adj = config->head_block->source_addr_adj;
		break;
	case MEMORY_TO_PERIPHERAL:
		memory_addr_adj = config->head_block->source_addr_adj;
		periph_addr_adj = config->head_block->dest_addr_adj;
		break;
	/* Direction has been asserted in bdma_stm32_get_direction. */
	default:
		LOG_ERR("Channel direction error (%d).",
				config->channel_direction);
		return -EINVAL;
	}

	ret = bdma_stm32_get_memory_increment(memory_addr_adj,
					&BDMA_InitStruct.MemoryOrM2MDstIncMode);
	if (ret < 0) {
		return ret;
	}
	ret = bdma_stm32_get_periph_increment(periph_addr_adj,
					&BDMA_InitStruct.PeriphOrM2MSrcIncMode);
	if (ret < 0) {
		return ret;
	}

	if (channel->cyclic) {
		BDMA_InitStruct.Mode = LL_BDMA_MODE_CIRCULAR;
	} else {
		BDMA_InitStruct.Mode = LL_BDMA_MODE_NORMAL;
	}

	channel->source_periph = (channel->direction == PERIPHERAL_TO_MEMORY);

	/* set the data width, when source_data_size equals dest_data_size */
	index = find_lsb_set(config->source_data_size) - 1;
	BDMA_InitStruct.PeriphOrM2MSrcDataSize = table_p_size[index];
	index = find_lsb_set(config->dest_data_size) - 1;
	BDMA_InitStruct.MemoryOrM2MDstDataSize = table_m_size[index];

	if (channel->source_periph) {
		BDMA_InitStruct.NbData = config->head_block->block_size /
					config->source_data_size;
	} else {
		BDMA_InitStruct.NbData = config->head_block->block_size /
					config->dest_data_size;
	}

#if defined(CONFIG_DMAMUX_STM32)
	/*
	 * with bdma mux,
	 * the request ID is stored in the dma_slot
	 */
	BDMA_InitStruct.PeriphRequest = config->dma_slot;
#endif
	LL_BDMA_Init(bdma, bdma_stm32_id_to_channel(id), &BDMA_InitStruct);

	return ret;
}

static int bdma_stm32_start(const struct device *dev, uint32_t id);

static int bdma_stm32_reload(const struct device *dev, uint32_t id,
			     uint32_t src, uint32_t dst,
			     size_t size)
{
	const struct bdma_stm32_config *config = dev->config;
	BDMA_TypeDef *bdma = (BDMA_TypeDef *)(config->base);
	struct bdma_stm32_channel *channel;

	if (id >= config->max_channels) {
		return -EINVAL;
	}

	channel = &config->channels[id];

	if (bdma_stm32_disable_channel(bdma, id) != 0) {
		return -EBUSY;
	}

	switch (channel->direction) {
	case MEMORY_TO_PERIPHERAL:
		LL_BDMA_SetMemoryAddress(bdma, bdma_stm32_id_to_channel(id), src);
		LL_BDMA_SetPeriphAddress(bdma, bdma_stm32_id_to_channel(id), dst);
		break;
	case MEMORY_TO_MEMORY:
	case PERIPHERAL_TO_MEMORY:
		LL_BDMA_SetPeriphAddress(bdma, bdma_stm32_id_to_channel(id), src);
		LL_BDMA_SetMemoryAddress(bdma, bdma_stm32_id_to_channel(id), dst);
		break;
	default:
		return -EINVAL;
	}

	if (channel->source_periph) {
		LL_BDMA_SetDataLength(bdma, bdma_stm32_id_to_channel(id),
				     size / channel->src_size);
	} else {
		LL_BDMA_SetDataLength(bdma, bdma_stm32_id_to_channel(id),
				     size / channel->dst_size);
	}

	/* STM32-specific historical quirk: reload() implies start() */
	return bdma_stm32_start(dev, id);
}

static int bdma_stm32_start(const struct device *dev, uint32_t id)
{
	const struct bdma_stm32_config *config = dev->config;
	BDMA_TypeDef *bdma = (BDMA_TypeDef *)(config->base);
	struct bdma_stm32_channel *channel;
	int ret;

	/* Only M2P or M2M mode can be started manually. */
	if (id >= config->max_channels) {
		return -EINVAL;
	}

	/* Repeated start : return now if channel is already started */
	if (stm32_bdma_is_enabled_channel(bdma, id)) {
		return 0;
	}

	channel = &config->channels[id];

	/* The BDMA can only access SRAM4 */
	ret = bdma_stm32_check_memory_addresses(bdma, id, channel);
	if (ret != 0) {
		return ret;
	}

	/* When starting the dma, the channel is busy before enabling */
	channel->busy = true;

	bdma_stm32_clear_channel_irq(dev, id);
	bdma_stm32_enable_channel_irq(dev, id);
	stm32_bdma_enable_channel(bdma, id);

	return 0;
}

static int bdma_stm32_stop(const struct device *dev, uint32_t id)
{
	const struct bdma_stm32_config *config = dev->config;
	struct bdma_stm32_channel *channel = &config->channels[id];
	BDMA_TypeDef *bdma = (BDMA_TypeDef *)(config->base);
	unsigned int key;

	if (id >= config->max_channels) {
		return -EINVAL;
	}

	if (channel->hal_override) {
		channel->busy = false;
		return 0;
	}

	key = irq_lock();
	bdma_stm32_disable_channel_irq(dev, id);
	bdma_stm32_clear_channel_irq(dev, id);
	irq_unlock(key);

	/* The channel is already disabled after a transfer error or a repeated stop */
	if (stm32_bdma_is_enabled_channel(bdma, id)) {
		bdma_stm32_disable_channel(bdma, id);
	}

	/* Finally, flag channel as free */
	channel->busy = false;

	return 0;
}

static int bdma_stm32_init(const struct device *dev)
{
	const struct bdma_stm32_config *config = dev->config;
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);

	if (clock_control_on(clk,
		(clock_control_subsys_t) &config->pclken) != 0) {
		LOG_ERR("clock op failed\n");
		return -EIO;
	}

	config->config_irq(dev);

	for (uint32_t i = 0; i < config->max_channels; i++) {
		config->channels[i].busy = false;
#ifdef CONFIG_DMAMUX_STM32
		/* each further channel->mux_channel is fixed here */
		config->channels[i].mux_channel = i + config->offset;
#endif /* CONFIG_DMAMUX_STM32 */
	}

	((struct bdma_stm32_data *)dev->data)->dma_ctx.magic = 0;
	((struct bdma_stm32_data *)dev->data)->dma_ctx.dma_channels = 0;
	((struct bdma_stm32_data *)dev->data)->dma_ctx.atomic = 0;

	/* The BDMA can only access SRAM4 and assumes it's uncached
	 * This check verifies that the nocache memory attribute is set in the devicetree.
	 * For example:
	 *	&sram4 {
	 *		zephyr,memory-attr = <DT_MEM_ARM_MPU_RAM_NOCACHE>;
	 *	};
	 */
#if DT_NODE_HAS_PROP(DT_NODELABEL(sram4), zephyr_memory_attr)
	if ((DT_PROP(DT_NODELABEL(sram4), zephyr_memory_attr) & DT_MEM_ARM_MPU_RAM_NOCACHE) == 0) {
		LOG_ERR("SRAM4 is not set as uncached.");
		return -EIO;
	}
#else
#error "BDMA driver expects SRAM4 to be set as uncached in devicetree"
#endif

	return 0;
}

static int bdma_stm32_get_status(const struct device *dev,
				uint32_t id, struct dma_status *stat)
{
	const struct bdma_stm32_config *config = dev->config;
	BDMA_TypeDef *bdma = (BDMA_TypeDef *)(config->base);
	struct bdma_stm32_channel *channel;

	if (id >= config->max_channels) {
		return -EINVAL;
	}

	channel = &config->channels[id];
	stat->pending_length = LL_BDMA_GetDataLength(bdma, bdma_stm32_id_to_channel(id));
	stat->dir = channel->direction;
	stat->busy = channel->busy;

	return 0;
}

static DEVICE_API(dma, dma_funcs) = {
	.reload		 = bdma_stm32_reload,
	.config		 = bdma_stm32_configure,
	.start		 = bdma_stm32_start,
	.stop		 = bdma_stm32_stop,
	.get_status	 = bdma_stm32_get_status,
};

#ifdef CONFIG_DMAMUX_STM32
#define BDMA_STM32_OFFSET_INIT(index)			\
	.offset = DT_INST_PROP(index, dma_offset),
#else
#define BDMA_STM32_OFFSET_INIT(index)
#endif /* CONFIG_DMAMUX_STM32 */

#define BDMA_STM32_IRQ_NUMBER(i, index) DT_INST_IRQ_BY_IDX(index, i, irq)

#define BDMA_STM32_INIT_DEV(index)						\
	static struct bdma_stm32_channel					\
		bdma_stm32_channels_##index[BDMA_STM32_##index##_CHANNEL_COUNT];\
										\
	static const uint16_t bdma_stm32_irq_numbers_##index[] = {		\
		LISTIFY(BDMA_STM32_##index##_CHANNEL_COUNT,			\
			BDMA_STM32_IRQ_NUMBER, (,), index)			\
	};									\
										\
	const struct bdma_stm32_config bdma_stm32_config_##index = {		\
		.pclken = STM32_DT_INST_CLOCK_INFO(index),			\
		.config_irq = bdma_stm32_config_irq_##index,			\
		.base = DT_INST_REG_ADDR(index),				\
		.support_m2m = DT_INST_PROP(index, st_mem2mem),			\
		.max_channels = BDMA_STM32_##index##_CHANNEL_COUNT,		\
		.irq_numbers = bdma_stm32_irq_numbers_##index,			\
		.channels = bdma_stm32_channels_##index,			\
		BDMA_STM32_OFFSET_INIT(index)					\
	};									\
										\
	static struct bdma_stm32_data bdma_stm32_data_##index;			\
										\
	DEVICE_DT_INST_DEFINE(index, bdma_stm32_init, NULL,			\
			      &bdma_stm32_data_##index,				\
			      &bdma_stm32_config_##index,			\
			      PRE_KERNEL_1,					\
			      CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,		\
			      &dma_funcs)

#define BDMA_STM32_DEFINE_IRQ_HANDLER(bdma, chan)				\
	static void bdma_stm32_irq_##bdma##_##chan(const struct device *dev)	\
	{									\
		bdma_stm32_irq_handler(dev, chan);				\
	}


#define BDMA_STM32_IRQ_CONNECT(bdma, chan)				\
	do {								\
		IRQ_CONNECT(DT_INST_IRQ_BY_IDX(bdma, chan, irq),	\
			    DT_INST_IRQ_BY_IDX(bdma, chan, priority),	\
			    bdma_stm32_irq_##bdma##_##chan,		\
			    DEVICE_DT_INST_GET(bdma), 0);		\
		irq_enable(DT_INST_IRQ_BY_IDX(bdma, chan, irq));	\
	} while (false)


#if DT_NODE_HAS_STATUS_OKAY(DT_DRV_INST(0))

#define BDMA_STM32_DEFINE_IRQ_HANDLER_GEN(i, _) \
	BDMA_STM32_DEFINE_IRQ_HANDLER(0, i)
LISTIFY(DT_NUM_IRQS(DT_DRV_INST(0)), BDMA_STM32_DEFINE_IRQ_HANDLER_GEN, (;));

static void bdma_stm32_config_irq_0(const struct device *dev)
{
	ARG_UNUSED(dev);

	#define BDMA_STM32_IRQ_CONNECT_GEN(i, _) \
		BDMA_STM32_IRQ_CONNECT(0, i);
	LISTIFY(DT_NUM_IRQS(DT_DRV_INST(0)), BDMA_STM32_IRQ_CONNECT_GEN, (;));
}

BDMA_STM32_INIT_DEV(0);

#endif /* DT_NODE_HAS_STATUS_OKAY(DT_DRV_INST(0)) */
