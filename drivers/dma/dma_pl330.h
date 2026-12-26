/*
 * Copyright 2020 Broadcom
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DMA_PL330_H
#define DMA_PL330_H

#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/spinlock.h>

#define DT_DRV_COMPAT arm_dma_pl330

/*
 * Burst length and burst size encoding for PL330 CCR:
 * Burst length: 0x0 = 1 beat .. 0xf = 16 beats
 * Burst size:   0x0 = 1B, 0x1 = 2B, 0x2 = 4B, 0x3 = 8B, 0x4 = 16B
 */
#define MAX_BURST_LEN		0xfU
#define MAX_BURST_SIZE_LOG2	4U

/* PL330 has 32-bit SAR/DAR/PC registers (4 GiB window without AXI extension) */
#define PL330_MAX_OFFSET	0x100000000ULL

/* Maximum loop counts for PL330 DMALP / DMALP1 */
#define PL330_LOOP_COUNTER0_MAX	0x100U
#define PL330_LOOP_COUNTER1_MAX	0x100U

/* PL330 register offsets */
#define DMAC_PL330_DSR		0x000U
#define DMAC_PL330_INTEN	0x020U
#define DMAC_PL330_INT_EVENT_RIS 0x024U
#define DMAC_PL330_INTMIS	0x028U
#define DMAC_PL330_INTCLR	0x02cU
#define DMAC_PL330_FSRD		0x030U
#define DMAC_PL330_FSRC		0x034U
#define DMAC_PL330_FTRD		0x038U
#define DMAC_PL330_FTR(ch)	(0x040U + ((ch) * 4U))
#define DMAC_PL330_CS0		0x100U
#define DMAC_PL330_DBGSTATUS	0xd00U
#define DMAC_PL330_DBGCMD	0xd04U
#define DMAC_PL330_DBGINST0	0xd08U
#define DMAC_PL330_DBGINST1	0xd0cU
#define DMAC_PL330_CR0		0xe00U
#define DMAC_PL330_CRD		0xe14U

#define DSR_DNS_BIT		BIT(9)
#define CRD_DATA_WIDTH_MASK	0x7U

#define DMA_TIMEOUT_US		100000U

#define CH_STATUS_MASK		0xfU
#define DATA_MASK		0x1U

#define DMA_INTSR1_SHIFT	24U
#define DMA_INTSR0_SHIFT	16U
#define DMA_INTSR0		0xa0U
#define DMA_SECURE_SHIFT	17U
#define DMA_CH_SHIFT		8U

#define CONTROL_OFFSET		0x4U
#define HIGHER_32_ADDR_MASK	0x0fU
#define DST_ADDR_SHIFT		0x4U

#define MICROCODE_SIZE_MAX	0x400U
#define GET_MAX_DMA_SIZE(byte_width, burst_len) \
	(PL330_LOOP_COUNTER0_MAX * PL330_LOOP_COUNTER1_MAX * \
	 (byte_width) * ((burst_len) + 1U))

#define CC_SRCINC_SHIFT		0U
#define CC_DSTINC_SHIFT		14U
#define CC_SRCPRI_SHIFT		8U
#define CC_DSTPRI_SHIFT		22U
#define CC_DSTNS_SHIFT		23U
#define CC_SRCBRSTLEN_SHIFT	4U
#define CC_DSTBRSTLEN_SHIFT	18U
#define CC_SRCBRSTSIZE_SHIFT	1U
#define CC_DSTBRSTSIZE_SHIFT	15U
#define CC_SRCCCTRL_SHIFT	11U
#define CC_SRCCCTRL_MASK	0x7U
#define CC_DSTCCTRL_SHIFT	25U
#define CC_DSTCCTRL_MASK	0x7U
#define CC_SWAP_SHIFT		28U
#define SRC_PRI_NONSEC_VALUE	0x2U
#define SRC_PRI_SEC_VALUE	0x0U

#define OP_DMA_END		0x00U
#define OP_DMA_KILL		0x01U
#define OP_DMA_LD		0x04U
#define OP_DMA_ST		0x08U
#define OP_DMA_LOOP		0x20U
#define OP_DMA_LOOP_COUNT1	0x22U
#define OP_DMA_SEV		0x34U
#define OP_DMA_LP_BK_JMP1	0x38U
#define OP_DMA_LP_BK_JMP2	0x3cU
#define OP_DMA_MOV		0xbcU
#define SZ_CMD_DMAMOV		0x6U

enum dmamov_type {
	/* Source Address Register */
	SAR = 0,
	/* Channel Control Register */
	CCR,
	/* Destination Address Register */
	DAR,
};

struct dma_pl330_ch_internal {
	uint64_t src_addr;
	uint64_t dst_addr;
	uint32_t src_burst_sz;
	uint32_t src_burst_len;
	uint32_t dst_burst_sz;
	uint32_t dst_burst_len;
	uint32_t trans_size;
	uint32_t src_cache_ctrl;
	uint32_t dst_cache_ctrl;
	uint32_t dst_inc;
	uint32_t src_inc;
	int nonsec_mode;
};

struct dma_pl330_ch_config {
	uint64_t src_addr;
	enum dma_addr_adj src_addr_adj;
	uint64_t dst_addr;
	enum dma_addr_adj dst_addr_adj;
	enum dma_channel_direction direction;
	uint32_t trans_size;
	uint64_t cur_src;
	uint64_t cur_dst;
	uint32_t cur_xfer_size;
	uint32_t cur_dst_cache_len;
	uint32_t remaining_size;
	uint32_t xfer_seq;
	void *user_data;
	dma_callback_t dma_callback;
	mem_addr_t dma_exec_addr;
	uint32_t dma_exec_phys;
	bool configured;
	bool running;
	bool error_callback_dis;
	struct dma_pl330_ch_internal internal;
};

struct dma_pl330_config {
	DEVICE_MMIO_NAMED_ROM(reg_base);
	mem_addr_t mcode_base;
	uint8_t *mcode_buf;
	uint32_t num_channels;
	void (*irq_config_func)(const struct device *dev);
	bool use_irq;
#ifdef CONFIG_DMA_64BIT
	bool has_control_regs;
	uintptr_t control_reg_phys;
	size_t control_reg_size;
#endif
};

struct dma_pl330_dev_data {
	struct dma_context ctx; /* must be first -- see dma_request_channel() */
	DEVICE_MMIO_NAMED_RAM(reg_base);
	struct dma_pl330_ch_config *channels;
	struct k_spinlock lock;
	uint32_t max_burst_sz;
	bool force_nonsec;
#ifdef CONFIG_DMA_64BIT
	mem_addr_t control_reg_base;
#endif
};

#endif /* DMA_PL330_H */
