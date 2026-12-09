/*
 * Copyright (c) 2024 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_DMA_NPCM_PDMA_H_
#define ZEPHYR_DRIVERS_DMA_NPCM_PDMA_H_

struct pdma_dsct_reg {
	volatile uint32_t CTL;
	volatile uint32_t SA;
	volatile uint32_t DA;
	volatile uint32_t NEXT;
};

struct pdma_reg {
	/* 0x000 ~ 0x0DC: Descriptor Table Control Register 0 - 13 */
	struct pdma_dsct_reg PDMA_DSCT[14];
	volatile uint32_t reserved1[8];
	/* 0x100 ~ 0x134: Current Scatter-Gather Descriptor Table Address 0 - 13 */
	volatile uint32_t PDMA_CURSCAT[14];
	volatile uint32_t reserved2[178];
	/* 0x400: PDMA Channel Control Register */
	volatile uint32_t PDMA_CHCTL;
	/* 0x404: PDMA Stop Transfer Register */
	volatile uint32_t PDMA_STOP;
	/* 0x408: PDMA Software Request Register */
	volatile uint32_t PDMA_SWREQ;
	/* 0x40C: PDMA Request Active Flag Register */
	volatile uint32_t PDMA_TRGSTS;
	/* 0x410: PDMA Fixed Priority Setting Register */
	volatile uint32_t PDMA_PRISET;
	/* 0x414: PDMA Fixed Priority Clear Register */
	volatile uint32_t PDMA_PRICLR;
	/* 0x418: PDMA Interrupt Enable Control Register */
	volatile uint32_t PDMA_INTEN;
	/* 0x41C: PDMA PDMA Interrupt Status Register */
	volatile uint32_t PDMA_INTSTS;
	/* 0x420: PDMA Read/Write Target Abort Flag Register */
	volatile uint32_t PDMA_ABTSTS;
	/* 0x424: PDMA Transfer Done Flag Register */
	volatile uint32_t PDMA_TDSTS;
	/* 0x428: PDMA Scatter-Gather Transfer Done Flag Register */
	volatile uint32_t PDMA_SCATSTS;
	/* 0x42C: PDMA Transfer on Active Flag Register */
	volatile uint32_t PDMA_TACTSTS;
	volatile uint32_t reserved3[3];
	/* 0x43C: PDMA Scatter-Gather Descriptor Table Base Address Register */
	volatile uint32_t PDMA_SCATBA;
	volatile uint32_t reserved4[16];
	/* 0x480: PDMA Source Module Select Register 0 - 3 */
	volatile uint32_t PDMA_REQSEL[4];
};

#define NPCM_PDMA_INTSTS_TEIF  BIT(2)
#define NPCM_PDMA_INTSTS_TDIF  BIT(1)
#define NPCM_PDMA_INTSTS_ABTIF BIT(0)

#define NPCM_PDMA_SCATBA_16BITS GENMASK(31, 16)

#define NPCM_PDMA_REQSEL_CHANNEL(n) GENMASK((((n) * 8) + 7), ((n) * 8))

#define NPCM_PDMA_DSCT_CTL_TXCNT         GENMASK(29, 16)
#define NPCM_PDMA_DSCT_CTL_TXWIDTH       GENMASK(13, 12)
#define NPCM_PDMA_DSCT_CTL_TX_WIDTH_8    0x0
#define NPCM_PDMA_DSCT_CTL_TX_WIDTH_16   0x1
#define NPCM_PDMA_DSCT_CTL_TX_WIDTH_32   0x2
#define NPCM_PDMA_DSCT_CTL_DAINC         GENMASK(11, 10)
#define NPCM_PDMA_DSCT_CTL_DAINC_FIX     0x3
#define NPCM_PDMA_DSCT_CTL_SAINC         GENMASK(9, 8)
#define NPCM_PDMA_DSCT_CTL_SAINC_FIX     0x3
#define NPCM_PDMA_DSCT_CTL_TBINTDIS      BIT(7)
#define NPCM_PDMA_DSCT_CTL_BURSIZE       GENMASK(6, 4)
#define NPCM_PDMA_DSCT_CTL_TXTYPE_SINGLE BIT(2)
#define NPCM_PDMA_DSCT_CTL_OPMODE        GENMASK(1, 0)
#define NPCM_PDMA_DSCT_CTL_OPMODE_STOP   0x0
#define NPCM_PDMA_DSCT_CTL_OPMODE_BASIC  0x1
#define NPCM_PDMA_DSCT_CTL_OPMODE_SGM    0x2

#define NPCM_PDMA_DSCT_NEXT_DSCT_OFFSET GENMASK(15, 2)

/* n == pdma descriptor table address */
#define NPCM_PDMA_BASE(n)         ((n) & 0xFFFFFF00U)
#define NPCM_PDMA_DSCT_IDX(n)     (((n) - ((n) & 0xFFFFFF00U)) >> 4U)
#define NPCM_PDMA_CHANNEL_PER_REQ 0x4U

#endif /* ZEPHYR_DRIVERS_DMA_NPCM_PDMA_H_ */
