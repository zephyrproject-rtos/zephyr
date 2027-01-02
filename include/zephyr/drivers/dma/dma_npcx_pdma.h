/*
 * Copyright (c) 2026 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Helpers to decode the config cell of a nuvoton,npcx-pdma DMA specifier
 *
 * A consumer node refers to the PDMA controller with
 * <&pdma0 channel slot config>. The PDMA driver does not read the config cell;
 * these helpers let a consumer driver turn it into struct dma_config and
 * struct dma_block_config fields. Build the cell from the NPCX_PDMA_* flags in
 * <zephyr/dt-bindings/dma/npcx_pdma.h>.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_DMA_DMA_NPCX_PDMA_H_
#define ZEPHYR_INCLUDE_DRIVERS_DMA_DMA_NPCX_PDMA_H_

#include <zephyr/devicetree/dma.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/dt-bindings/dma/npcx_pdma.h>
#include <zephyr/sys/util_macro.h>

/** Mask for the channel direction field in the PDMA config cell */
#define NPCX_PDMA_CONFIG_DIR_MASK      NPCX_PDMA_CH_CFG_DIRECTION(0x3)

/** Mask for the data width field in the PDMA config cell */
#define NPCX_PDMA_CONFIG_WIDTH_MASK    NPCX_PDMA_CH_CFG_WIDTH(0x3)

/** Mask for the destination address adjustment field in the PDMA config cell */
#define NPCX_PDMA_CONFIG_DST_FIXED_BIT NPCX_PDMA_DST_FIXED

/** Mask for the source address adjustment field in the PDMA config cell */
#define NPCX_PDMA_CONFIG_SRC_FIXED_BIT NPCX_PDMA_SRC_FIXED

/** Mask for the channel priority field in the PDMA config cell */
#define NPCX_PDMA_CONFIG_PRIORITY_BIT  NPCX_PDMA_PRIORITY_FIXED

/**
 * @brief Get the config cell of a named dmas entry of a DT_DRV_COMPAT instance
 *
 * @param inst DT_DRV_COMPAT instance number
 * @param name lowercase-and-underscores dma-names entry, for example tx
 */
#define NPCX_PDMA_CHANNEL_CONFIG(inst, name) DT_INST_DMAS_CELL_BY_NAME(inst, name, config)

/** @brief Channel direction, for dma_config.channel_direction */
#define NPCX_PDMA_CONFIG_DIRECTION(config) FIELD_GET(NPCX_PDMA_CONFIG_DIR_MASK, config)

/* The direction flags use the enum dma_channel_direction values, so no mapping is needed */
BUILD_ASSERT(NPCX_PDMA_CONFIG_DIRECTION(NPCX_PDMA_MEMORY_TO_MEMORY) == MEMORY_TO_MEMORY);
BUILD_ASSERT(NPCX_PDMA_CONFIG_DIRECTION(NPCX_PDMA_MEMORY_TO_PERIPH) == MEMORY_TO_PERIPHERAL);
BUILD_ASSERT(NPCX_PDMA_CONFIG_DIRECTION(NPCX_PDMA_PERIPH_TO_MEMORY) == PERIPHERAL_TO_MEMORY);

/** @brief Data width in bytes, for dma_config.source_data_size and dest_data_size */
#define NPCX_PDMA_CONFIG_DATA_SIZE(config) (1U << FIELD_GET(NPCX_PDMA_CONFIG_WIDTH_MASK, config))

/** @brief Source address adjustment, for dma_block_config.source_addr_adj */
#define NPCX_PDMA_CONFIG_SRCADDR_ADJ(config)                                                       \
	((((config) & NPCX_PDMA_CONFIG_SRC_FIXED_BIT) != 0U) ? DMA_ADDR_ADJ_NO_CHANGE              \
							     : DMA_ADDR_ADJ_INCREMENT)

/** @brief Destination address adjustment, for dma_block_config.dest_addr_adj */
#define NPCX_PDMA_CONFIG_DSTADDR_ADJ(config)                                                       \
	((((config) & NPCX_PDMA_CONFIG_DST_FIXED_BIT) != 0U) ? DMA_ADDR_ADJ_NO_CHANGE              \
							     : DMA_ADDR_ADJ_INCREMENT)

/** @brief Channel priority, for dma_config.channel_priority: 1 fixed, 0 round-robin */
#define NPCX_PDMA_CONFIG_PRIORITY(config) (((config) & NPCX_PDMA_CONFIG_PRIORITY_BIT) != 0U)

#endif /* ZEPHYR_INCLUDE_DRIVERS_DMA_DMA_NPCX_PDMA_H_ */
