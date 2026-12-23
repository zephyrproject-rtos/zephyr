/*
 * Copyright (c) 2021 Linaro Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_DMA_DMA_STM32_H_
#define ZEPHYR_INCLUDE_DRIVERS_DMA_DMA_STM32_H_

#include <zephyr/devicetree.h>
#include <zephyr/devicetree/dma.h>
#include <zephyr/drivers/dma.h>

/* @brief linked_channel value to inform zephyr dma driver that
 * DMA channel will be handled by HAL
 */
#define STM32_DMA_HAL_OVERRIDE      0x7F

/* @brief gives the first DMA channel : 0 or 1 in the register map
 * when counting channels from 1 to N or from 0 to N-1
 */
#if defined(CONFIG_DMA_STM32U5)
/* from DTS the dma stream id is in range 0..N-1 */
#define STM32_DMA_STREAM_OFFSET 0
#elif !defined(CONFIG_DMA_STM32_V1)
/* from DTS the dma stream id is in range 1..N */
/* so decrease to set range from 0 from now on */
#define STM32_DMA_STREAM_OFFSET 1
#elif defined(CONFIG_DMA_STM32_V1) && defined(CONFIG_DMAMUX_STM32)
/* typically on the stm32H7 series, DMA V1 with mux */
#define STM32_DMA_STREAM_OFFSET 1
#else
/* from DTS the dma stream id is in range 0..N-1 */
#define STM32_DMA_STREAM_OFFSET 0
#endif /* ! CONFIG_DMA_STM32_V1 */

/** @cond INTERNAL_HIDDEN */
/* macro for dma slot (only for dma-v1 or dma-v2 types) */
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32_dma_v2bis)
#define STM32_DT_DMA_SLOT(node_id, dir) 0
#define STM32_DT_INST_DMA_SLOT(inst, dir) 0

#define STM32_DT_DMA_SLOT_BY_IDX(node_id, idx) 0
#define STM32_DT_INST_DMA_SLOT_BY_IDX(inst, idx) 0
#else
#define STM32_DT_DMA_SLOT(node_id, dir) DT_DMAS_CELL_BY_NAME(node_id, dir, slot)
#define STM32_DT_INST_DMA_SLOT(inst, dir) STM32_DT_DMA_SLOT(DT_DRV_INST(inst), dir)

#define STM32_DT_DMA_SLOT_BY_IDX(node_id, idx) DT_DMAS_CELL_BY_IDX(node_id, idx, slot)
#define STM32_DT_INST_DMA_SLOT_BY_IDX(inst, idx) STM32_DT_DMA_SLOT_BY_IDX(DT_DRV_INST(inst), idx)
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32_dma_v2) || \
	DT_HAS_COMPAT_STATUS_OKAY(st_stm32_dma_v2bis) || \
	DT_HAS_COMPAT_STATUS_OKAY(st_stm32_dmamux)
#define STM32_DT_DMA_FEATURES(node_id, dir) 0
#define STM32_DT_INST_DMA_FEATURES(inst, dir) 0
#else
#define STM32_DT_DMA_FEATURES(node_id, dir) DT_DMAS_CELL_BY_NAME(node_id, dir, features)
#define STM32_DT_INST_DMA_FEATURES(inst, dir) STM32_DT_DMA_FEATURES(DT_DRV_INST(inst), dir)
#endif

#define STM32_DT_DMA_CTLR(node_id, dir) DT_DMAS_CTLR_BY_NAME(node_id, dir)
#define STM32_DT_INST_DMA_CTLR(inst, dir) STM32_DT_DMA_CTLR(DT_DRV_INST(inst), dir)

#define STM32_DT_DMA_CHANNEL_CONFIG(node_id, dir)				\
		DT_DMAS_CELL_BY_NAME(node_id, dir, channel_config)
#define STM32_DT_INST_DMA_CHANNEL_CONFIG(inst, dir)				\
		STM32_DT_DMA_CHANNEL_CONFIG(DT_DRV_INST(inst), dir)

#define STM32_DT_DMA_CHANNEL_CONFIG_BY_IDX(node_id, idx)			\
		DT_DMAS_CELL_BY_IDX(node_id, idx, channel_config)
#define STM32_DT_INST_DMA_CHANNEL_CONFIG_BY_IDX(inst, idx)			\
		STM32_DT_DMA_CHANNEL_CONFIG_BY_IDX(DT_DRV_INST(inst), idx)

/* macros for channel-config */
/* enable circular buffer */
#define STM32_DMA_CONFIG_CYCLIC(config)                 ((config >> 5) & 0x1)
/* direction defined on bits 6-7 */
/* 0 -> MEM_TO_MEM, 1 -> MEM_TO_PERIPH, 2 -> PERIPH_TO_MEM */
#define STM32_DMA_CONFIG_DIRECTION(config)		((config >> 6) & 0x3)
/* periph increment defined on bit 9 as true/false */
#define STM32_DMA_CONFIG_PERIPHERAL_ADDR_INC(config)	((config >> 9) & 0x1)
/* mem increment defined on bit 10 as true/false */
#define STM32_DMA_CONFIG_MEMORY_ADDR_INC(config)	((config >> 10) & 0x1)
/* periph data size defined on bits 11-12 */
/* 0 -> 1 byte, 1 -> 2 bytes, 2 -> 4 bytes */
#define STM32_DMA_CONFIG_PERIPHERAL_DATA_SIZE(config)	\
						(1 << ((config >> 11) & 0x3))
/* memory data size defined on bits 13, 14 */
/* 0 -> 1 byte, 1 -> 2 bytes, 2 -> 4 bytes */
#define STM32_DMA_CONFIG_MEMORY_DATA_SIZE(config)	\
						(1 << ((config >> 13) & 0x3))
/* priority increment offset defined on bit 15 */
#define STM32_DMA_CONFIG_PERIPHERAL_INC_FIXED(config)	((config >> 15) & 0x1)
/* priority defined on bits 16-17 as 0, 1, 2, 3 */
#define STM32_DMA_CONFIG_PRIORITY(config)		((config >> 16) & 0x3)

/*
 * Fixed properties of a peripheral DMA stream, from the data flow: peripheral register
 * accesses never increment the address, memory buffers always do.
 */
#define STM32_DMA_ADDR_INC_PERIPHERAL	0
#define STM32_DMA_ADDR_INC_MEMORY	1

/* macro for features (only for dma-v1) */
#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32_dma_v1)
#define STM32_DMA_FEATURES_FIFO_THRESHOLD(features)	(features & 0x3)
#else
#define STM32_DMA_FEATURES_FIFO_THRESHOLD(features)	0
#endif

#if defined(CONFIG_SOC_SERIES_STM32H5X) || defined(CONFIG_SOC_SERIES_STM32H7RSX) ||                \
	defined(CONFIG_SOC_SERIES_STM32MP2X) || defined(CONFIG_SOC_SERIES_STM32N6X) ||             \
	defined(CONFIG_SOC_SERIES_STM32U3X) || defined(CONFIG_SOC_SERIES_STM32U5X) ||              \
	defined(CONFIG_SOC_SERIES_STM32WBAX)
#define STM32_DMA_GET_CHANNEL_INSTANCE LL_DMA_GET_CHANNEL_INSTANCE
#else
#define STM32_DMA_GET_CHANNEL_INSTANCE __LL_DMA_GET_CHANNEL_INSTANCE
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_stm32_dma_v1)
#define STM32_DMA_GET_INSTANCE(reg, channel)				\
		__LL_DMA_GET_STREAM_INSTANCE((reg), (channel) - STM32_DMA_STREAM_OFFSET);
#else
#define STM32_DMA_GET_INSTANCE(reg, channel)				\
		STM32_DMA_GET_CHANNEL_INSTANCE((reg), (channel) - STM32_DMA_STREAM_OFFSET);
#endif
/** @endcond */

/** @cond INTERNAL_HIDDEN */
#ifdef CONFIG_STM32_HAL2
#ifdef CONFIG_USE_STM32_HAL_DMA
/**
 * @brief Convert Zephyr DMA configuration to STM32 HAL DMA init structure.
 *
 * The function initializes all common hal_dma_handle_t fields that can be
 * derived from @p zephyr_config for HAL2 consumer drivers. It then calls
 * HAL_DMA_SetConfigDirectXfer() on behalf of the caller, which don't
 * need to call it.
 *
 * @warning This function is PRIVATE and intended for STM32 drivers only.  No
 * guarantee is provided to any external caller.
 *
 * @param dma Pointer to the DMA device structure
 * @param zephyr_config Pointer to Zephyr DMA configuration
 * @param hdma Pointer to HAL DMA handle structure
 * @param source_addr_adj Source address adjustment option
 * @param dest_addr_adj Destination address adjustment option
 *
 * @retval 0 on success
 * @retval -EINVAL if parameters are invalid or the configuration is inconsistent
 * @retval -EIO if HAL_DMA_SetConfigDirectXfer() fails
 */
int dma_stm32_configure_zcfg(const struct device *dma, const struct dma_config *zephyr_config,
			     hal_dma_handle_t *hdma, hal_dma_src_addr_increment_t source_addr_adj,
			     hal_dma_dest_addr_increment_t dest_addr_adj);
#endif /* CONFIG_USE_STM32_HAL_DMA */
#else /* CONFIG_STM32_HAL2 */
/**
 * @brief Convert Zephyr DMA configuration to STM32 HAL DMA init structure.
 *
 * This is a private STM32 DMA helper intended for direct-DMA users which
 * prepare DMA_InitTypeDef manually, typically when using HAL override.
 *
 * The function initializes all common DMA_InitTypeDef fields that can be
 * derived from @p zephyr_config. Callers may still override or fill additional
 * STM32-specific fields afterward if required by the peripheral.
 *
 * @warning This function is PRIVATE and intended for STM32 drivers only.  No
 * guarantee is provided to any external caller.
 *
 * @param dma Pointer to the DMA device structure
 * @param zephyr_config Pointer to Zephyr DMA configuration
 * @param hal_config Pointer to HAL DMA init structure to initialize
 * @param source_addr_adj Source address adjustment option
 * @param dest_addr_adj Destination address adjustment option
 *
 * @retval 0 on success
 * @retval -EINVAL if parameters are invalid or the configuration is inconsistent
 * @retval -ENOTSUP if the configuration cannot be represented with STM32 HAL DMA
 */
int dma_stm32_zcfg_to_halcfg(const struct device *dma, const struct dma_config *zephyr_config,
			     DMA_InitTypeDef *hal_config, uint16_t source_addr_adj,
			     uint16_t dest_addr_adj);
#endif /* CONFIG_STM32_HAL2 */
/** @endcond */

#endif /* ZEPHYR_INCLUDE_DRIVERS_DMA_DMA_STM32_H_ */
