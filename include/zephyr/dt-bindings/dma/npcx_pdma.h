/*
 * Copyright (c) 2026 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Devicetree binding constants for the Nuvoton NPCX PDMA controller.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_NPCX_PDMA
#define ZEPHYR_INCLUDE_DT_BINDINGS_NPCX_PDMA

/** Memory request source */
#define PDMA_REQSEL_MEM       0
/** I3C1 receive request source */
#define PDMA_REQSEL_I3C1_RX   1
/** I3C1 transmit request source */
#define PDMA_REQSEL_I3C1_TX   2
/** SPI2 transmit request source */
#define PDMA_REQSEL_SPI2_TX   3
/** SPI2 receive request source */
#define PDMA_REQSEL_SPI2_RX   4
/** SPI1 transmit request source */
#define PDMA_REQSEL_SPI1_TX   5
/** SPI1 receive request source */
#define PDMA_REQSEL_SPI1_RX   6
/** CR UART transmit request source */
#define PDMA_REQSEL_CRUART_TX 7
/** CR UART receive request source */
#define PDMA_REQSEL_CRUART_RX 8
/** I3C2 receive request source */
#define PDMA_REQSEL_I3C2_RX   9
/** I3C2 transmit request source */
#define PDMA_REQSEL_I3C2_TX   10
/** I3C3 receive request source */
#define PDMA_REQSEL_I3C3_RX   11
/** I3C3 transmit request source */
#define PDMA_REQSEL_I3C3_TX   12
/** I3C4 receive request source */
#define PDMA_REQSEL_I3C4_RX   13
/** I3C4 transmit request source */
#define PDMA_REQSEL_I3C4_TX   14

/**
 * @name Flags for the config cell of a PDMA specifier
 *
 * Combine one flag of each group with '|', for example:
 * <&pdma0 0 PDMA_REQSEL_SPI1_TX (NPCX_PDMA_MEMORY_TO_PERIPH | NPCX_PDMA_WIDTH_8BITS |
 *                                NPCX_PDMA_DST_FIXED)>
 * The PDMA driver does not read the cell; consumer drivers decode it with the helpers in
 * <zephyr/drivers/dma/dma_npcx_pdma.h>.
 * @{
 */

/** Direction on bits 6-7 */
#define NPCX_PDMA_CH_CFG_DIRECTION(val) (((val) & 0x3) << 6)
/** Memory-to-memory transfer direction */
#define NPCX_PDMA_MEMORY_TO_MEMORY      NPCX_PDMA_CH_CFG_DIRECTION(0)
/** Memory-to-peripheral transfer direction */
#define NPCX_PDMA_MEMORY_TO_PERIPH      NPCX_PDMA_CH_CFG_DIRECTION(1)
/** Peripheral-to-memory transfer direction */
#define NPCX_PDMA_PERIPH_TO_MEMORY      NPCX_PDMA_CH_CFG_DIRECTION(2)

/** Transfer width on bits 8-9; addresses must be aligned to it */
#define NPCX_PDMA_CH_CFG_WIDTH(val) (((val) & 0x3) << 8)
/** 8-bit transfer width */
#define NPCX_PDMA_WIDTH_8BITS       NPCX_PDMA_CH_CFG_WIDTH(0)
/** 16-bit transfer width */
#define NPCX_PDMA_WIDTH_16BITS      NPCX_PDMA_CH_CFG_WIDTH(1)
/** 32-bit transfer width */
#define NPCX_PDMA_WIDTH_32BITS      NPCX_PDMA_CH_CFG_WIDTH(2)

/** Destination address on bit 13: incremented after each transfer, or fixed */
#define NPCX_PDMA_CH_CFG_DST_FIXED(val) (((val) & 0x1) << 13)
/** Increment the destination address after each transfer */
#define NPCX_PDMA_DST_INC               NPCX_PDMA_CH_CFG_DST_FIXED(0)
/** Keep the destination address fixed */
#define NPCX_PDMA_DST_FIXED             NPCX_PDMA_CH_CFG_DST_FIXED(1)

/** Source address on bit 14: incremented after each transfer, or fixed */
#define NPCX_PDMA_CH_CFG_SRC_FIXED(val) (((val) & 0x1) << 14)
/** Increment the source address after each transfer */
#define NPCX_PDMA_SRC_INC               NPCX_PDMA_CH_CFG_SRC_FIXED(0)
/** Keep the source address fixed */
#define NPCX_PDMA_SRC_FIXED             NPCX_PDMA_CH_CFG_SRC_FIXED(1)

/** Channel priority on bit 15 */
#define NPCX_PDMA_CH_CFG_PRIORITY(val) (((val) & 0x1) << 15)
/** Select round-robin channel priority */
#define NPCX_PDMA_PRIORITY_ROUND_ROBIN NPCX_PDMA_CH_CFG_PRIORITY(0)
/** Select fixed channel priority */
#define NPCX_PDMA_PRIORITY_FIXED       NPCX_PDMA_CH_CFG_PRIORITY(1)

/** Default: memory-to-memory, 8-bit, both addresses incremented, round-robin */
#define NPCX_PDMA_DEFAULT                                                                          \
	(NPCX_PDMA_MEMORY_TO_MEMORY | NPCX_PDMA_WIDTH_8BITS | NPCX_PDMA_DST_INC |                  \
	 NPCX_PDMA_SRC_INC | NPCX_PDMA_PRIORITY_ROUND_ROBIN)

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_NPCX_PDMA */
