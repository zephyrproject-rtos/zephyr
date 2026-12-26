/*
 * Copyright 2020 Broadcom
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#ifdef CONFIG_MMU
#include <zephyr/kernel/internal/mm.h>
#endif
#include "dma_pl330.h"

#define LOG_LEVEL CONFIG_DMA_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dma_pl330);

#define DEV_CFG(dev)  ((const struct dma_pl330_config *)(dev)->config)
#define DEV_DATA(dev) ((struct dma_pl330_dev_data *)(dev)->data)

#define BYTE_WIDTH(burst_size) (1U << (burst_size))

static uintptr_t dma_pl330_virt_to_phys(void *virt)
{
#ifdef CONFIG_MMU
	return k_mem_phys_addr(virt);
#else
	return (uintptr_t)virt;
#endif
}

static void dma_pl330_cache_prepare(uint64_t src, uint32_t src_len,
				    uint64_t dst, uint32_t dst_len,
				    mem_addr_t mcode_addr, uint32_t mcode_len)
{
#ifdef CONFIG_DCACHE
	sys_cache_data_flush_range((void *)mcode_addr, mcode_len);
	sys_cache_data_flush_range((void *)(uintptr_t)src, src_len);
	sys_cache_data_flush_and_invd_range((void *)(uintptr_t)dst, dst_len);
#else
	ARG_UNUSED(src);
	ARG_UNUSED(src_len);
	ARG_UNUSED(dst);
	ARG_UNUSED(dst_len);
	ARG_UNUSED(mcode_addr);
	ARG_UNUSED(mcode_len);
#endif
	barrier_dsync_fence_full();
}

static void dma_pl330_cache_finish(uint64_t dst, uint32_t dst_len)
{
#ifdef CONFIG_DCACHE
	sys_cache_data_invd_range((void *)(uintptr_t)dst, dst_len);
#else
	ARG_UNUSED(dst);
	ARG_UNUSED(dst_len);
#endif
	barrier_dsync_fence_full();
}

static void dma_pl330_get_counter(struct dma_pl330_ch_internal *ch_handle,
				  uint32_t *psrc_byte_width,
				  uint32_t *pdst_byte_width,
				  uint32_t *ploop_counter,
				  uint32_t *presidue)
{
	uint32_t srcbytewidth, dstbytewidth;
	uint32_t loop_counter, residue;

	srcbytewidth = BYTE_WIDTH(ch_handle->src_burst_sz);
	dstbytewidth = BYTE_WIDTH(ch_handle->dst_burst_sz);

	loop_counter = ch_handle->trans_size /
		       (srcbytewidth * (ch_handle->src_burst_len + 1U));

	residue = ch_handle->trans_size -
		  loop_counter * (srcbytewidth * (ch_handle->src_burst_len + 1U));

	*psrc_byte_width = srcbytewidth;
	*pdst_byte_width = dstbytewidth;
	*ploop_counter = loop_counter;
	*presidue = residue;
}

static uint32_t dma_pl330_ch_ccr(struct dma_pl330_ch_internal *ch_handle)
{
	uint32_t ccr;
	uint32_t secure = ch_handle->nonsec_mode ? SRC_PRI_NONSEC_VALUE :
			  SRC_PRI_SEC_VALUE;

	ccr = ((ch_handle->dst_cache_ctrl & CC_DSTCCTRL_MASK) << CC_DSTCCTRL_SHIFT) |
	      (((uint32_t)ch_handle->nonsec_mode) << CC_DSTNS_SHIFT) |
	      (ch_handle->dst_burst_len << CC_DSTBRSTLEN_SHIFT) |
	      (ch_handle->dst_burst_sz << CC_DSTBRSTSIZE_SHIFT) |
	      (ch_handle->dst_inc << CC_DSTINC_SHIFT) |
	      ((ch_handle->src_cache_ctrl & CC_SRCCCTRL_MASK) << CC_SRCCCTRL_SHIFT) |
	      (secure << CC_SRCPRI_SHIFT) |
	      (ch_handle->src_burst_len << CC_SRCBRSTLEN_SHIFT) |
	      (ch_handle->src_burst_sz << CC_SRCBRSTSIZE_SHIFT) |
	      (ch_handle->src_inc << CC_SRCINC_SHIFT);

	return ccr;
}

static void dma_pl330_calc_burstsz_len(struct dma_pl330_dev_data *dev_data,
				       struct dma_pl330_ch_internal *ch_handle,
				       uint64_t dst, uint64_t src,
				       uint32_t size)
{
	uint32_t byte_width, burst_sz, burst_len;

	burst_sz = dev_data->max_burst_sz;
	while (burst_sz > 0U &&
	       ((src | dst | size) & (BYTE_WIDTH(burst_sz) - 1U))) {
		burst_sz--;
	}

	byte_width = BYTE_WIDTH(burst_sz);

	burst_len = MAX_BURST_LEN;
	while (burst_len > 0U) {
		if ((size % ((burst_len + 1U) * byte_width)) == 0U) {
			break;
		}
		burst_len--;
	}

	ch_handle->src_burst_len = burst_len;
	ch_handle->src_burst_sz = burst_sz;
	ch_handle->dst_burst_len = burst_len;
	ch_handle->dst_burst_sz = burst_sz;
}

#ifdef CONFIG_DMA_64BIT
static void dma_pl330_cfg_dmac_add_control(mem_addr_t control_reg_base,
					   uint64_t dst, uint64_t src,
					   uint32_t ch)
{
	uint32_t src_h = (uint32_t)(src >> 32);
	uint32_t dst_h = (uint32_t)(dst >> 32);
	uint32_t dmac_higher_addr;

	dmac_higher_addr = ((dst_h & HIGHER_32_ADDR_MASK) << DST_ADDR_SHIFT) |
			   (src_h & HIGHER_32_ADDR_MASK);

	sys_write32(dmac_higher_addr,
		    control_reg_base + (ch * CONTROL_OFFSET));
}
#endif

static void dma_pl330_config_channel(struct dma_pl330_dev_data *dev_data,
				     struct dma_pl330_ch_config *ch_cfg,
				     uint64_t dst, uint64_t src, uint32_t size)
{
	struct dma_pl330_ch_internal *ch_handle = &ch_cfg->internal;

	ch_handle->src_addr = src;
	ch_handle->dst_addr = dst;
	ch_handle->trans_size = size;
	ch_handle->src_inc = (ch_cfg->src_addr_adj == DMA_ADDR_ADJ_INCREMENT) ? 1U : 0U;
	ch_handle->dst_inc = (ch_cfg->dst_addr_adj == DMA_ADDR_ADJ_INCREMENT) ? 1U : 0U;
	ch_handle->nonsec_mode = (IS_ENABLED(CONFIG_ARMV8_A_NS) ||
				  dev_data->force_nonsec) ? 1 : 0;
}

static inline uint32_t dma_pl330_gen_mov(mem_addr_t buf,
					 enum dmamov_type type,
					 uint32_t val)
{
	sys_write8(OP_DMA_MOV, buf);
	sys_write8((uint8_t)type, buf + 1U);
	sys_write8((uint8_t)(val & 0xffU), buf + 2U);
	sys_write8((uint8_t)((val >> 8) & 0xffU), buf + 3U);
	sys_write8((uint8_t)((val >> 16) & 0xffU), buf + 4U);
	sys_write8((uint8_t)((val >> 24) & 0xffU), buf + 5U);

	return SZ_CMD_DMAMOV;
}

static inline void dma_pl330_gen_op(uint8_t opcode, mem_addr_t addr,
				    uint32_t val)
{
	sys_write8(opcode, addr);
	sys_write8((uint8_t)(val & 0xffU), addr + 1U);
}

static int dma_pl330_setup_ch(const struct device *dev,
			      struct dma_pl330_ch_internal *ch_dat,
			      uint32_t ch, uint32_t *mcode_len)
{
	const struct dma_pl330_config *const dev_cfg = dev->config;
	struct dma_pl330_dev_data *const dev_data = dev->data;
	struct dma_pl330_ch_config *channel_cfg = &dev_data->channels[ch];
	mem_addr_t dma_exec_addr = channel_cfg->dma_exec_addr;
	uint32_t offset = 0U, ccr;
	uint32_t lp0_start, lp1_start;
	uint32_t loop_counter0, loop_counter1;
	uint32_t srcbytewidth, dstbytewidth;
	uint32_t loop_counter, residue;
	uint32_t secure = ch_dat->nonsec_mode ? SRC_PRI_NONSEC_VALUE :
			  SRC_PRI_SEC_VALUE;

	offset += dma_pl330_gen_mov(dma_exec_addr + offset, SAR,
				    (uint32_t)ch_dat->src_addr);
	offset += dma_pl330_gen_mov(dma_exec_addr + offset, DAR,
				    (uint32_t)ch_dat->dst_addr);

	ccr = dma_pl330_ch_ccr(ch_dat);
	offset += dma_pl330_gen_mov(dma_exec_addr + offset, CCR, ccr);

	dma_pl330_get_counter(ch_dat, &srcbytewidth, &dstbytewidth,
			      &loop_counter, &residue);

	if (loop_counter >= PL330_LOOP_COUNTER0_MAX) {
		loop_counter0 = PL330_LOOP_COUNTER0_MAX - 1U;
		loop_counter1 = (loop_counter / PL330_LOOP_COUNTER0_MAX) - 1U;
		dma_pl330_gen_op(OP_DMA_LOOP_COUNT1, dma_exec_addr + offset,
				 loop_counter1 & 0xffU);
		offset += 2U;
		lp1_start = offset;
		dma_pl330_gen_op(OP_DMA_LOOP, dma_exec_addr + offset,
				 loop_counter0 & 0xffU);
		offset += 2U;
		lp0_start = offset;
		sys_write8(OP_DMA_LD, dma_exec_addr + offset);
		sys_write8(OP_DMA_ST, dma_exec_addr + offset + 1U);
		offset += 2U;
		dma_pl330_gen_op(OP_DMA_LP_BK_JMP1, dma_exec_addr + offset,
				 (offset - lp0_start) & 0xffU);
		offset += 2U;
		dma_pl330_gen_op(OP_DMA_LP_BK_JMP2, dma_exec_addr + offset,
				 (offset - lp1_start) & 0xffU);
		offset += 2U;
	}

	if ((loop_counter % PL330_LOOP_COUNTER0_MAX) != 0U) {
		loop_counter0 = (loop_counter % PL330_LOOP_COUNTER0_MAX) - 1U;
		dma_pl330_gen_op(OP_DMA_LOOP, dma_exec_addr + offset,
				 loop_counter0 & 0xffU);
		offset += 2U;
		lp0_start = offset;
		sys_write8(OP_DMA_LD, dma_exec_addr + offset);
		sys_write8(OP_DMA_ST, dma_exec_addr + offset + 1U);
		offset += 2U;
		dma_pl330_gen_op(OP_DMA_LP_BK_JMP1, dma_exec_addr + offset,
				 (offset - lp0_start) & 0xffU);
		offset += 2U;
	}

	if (residue != 0U) {
		ccr = (((uint32_t)ch_dat->nonsec_mode) << CC_DSTNS_SHIFT) |
		      (ch_dat->dst_inc << CC_DSTINC_SHIFT) |
		      (secure << CC_SRCPRI_SHIFT) |
		      ch_dat->src_inc;
		offset += dma_pl330_gen_mov(dma_exec_addr + offset, CCR, ccr);
		dma_pl330_gen_op(OP_DMA_LOOP, dma_exec_addr + offset,
				 (residue - 1U) & 0xffU);
		offset += 2U;
		lp0_start = offset;
		sys_write8(OP_DMA_LD, dma_exec_addr + offset);
		sys_write8(OP_DMA_ST, dma_exec_addr + offset + 1U);
		offset += 2U;
		dma_pl330_gen_op(OP_DMA_LP_BK_JMP1, dma_exec_addr + offset,
				 (offset - lp0_start) & 0xffU);
		offset += 2U;
	}

	if (dev_cfg->use_irq) {
		dma_pl330_gen_op(OP_DMA_SEV, dma_exec_addr + offset,
				 (ch << 3) & 0xffU);
		offset += 2U;
	}

	sys_write8(OP_DMA_END, dma_exec_addr + offset);
	sys_write8(OP_DMA_END, dma_exec_addr + offset + 1U);
	sys_write8(OP_DMA_END, dma_exec_addr + offset + 2U);
	sys_write8(OP_DMA_END, dma_exec_addr + offset + 3U);
	offset += 4U;

	if (mcode_len != NULL) {
		*mcode_len = offset;
	}

	return 0;
}

static int dma_pl330_wait_dbg_idle(mem_addr_t reg_base)
{
	uint32_t count = 0U;

	while ((sys_read32(reg_base + DMAC_PL330_DBGSTATUS) & DATA_MASK) != 0U) {
		if (++count > DMA_TIMEOUT_US) {
			return -ETIMEDOUT;
		}
		k_busy_wait(1);
	}
	return 0;
}

static int dma_pl330_start_dma_ch(const struct device *dev,
				  mem_addr_t reg_base, uint32_t ch, int secure)
{
	struct dma_pl330_dev_data *const dev_data = dev->data;
	struct dma_pl330_ch_config *channel_cfg = &dev_data->channels[ch];
	int ret;

	ret = dma_pl330_wait_dbg_idle(reg_base);
	if (ret != 0) {
		return ret;
	}

	sys_write32((ch << DMA_INTSR1_SHIFT) |
		    (DMA_INTSR0 << DMA_INTSR0_SHIFT) |
		    (((uint32_t)secure) << DMA_SECURE_SHIFT),
		    reg_base + DMAC_PL330_DBGINST0);

	sys_write32(channel_cfg->dma_exec_phys,
		    reg_base + DMAC_PL330_DBGINST1);

	sys_write32(0x0U, reg_base + DMAC_PL330_DBGCMD);

	return dma_pl330_wait_dbg_idle(reg_base);
}

static int dma_pl330_wait(mem_addr_t reg_base, uint32_t ch)
{
	uint32_t count = 0U;
	mem_addr_t cs_reg = reg_base + DMAC_PL330_CS0 + (ch * 8U);

	while ((sys_read32(cs_reg) & CH_STATUS_MASK) != 0U) {
		if (++count > DMA_TIMEOUT_US) {
			return -ETIMEDOUT;
		}
		k_busy_wait(1);
	}

	return 0;
}

static int dma_pl330_kill_ch(mem_addr_t reg_base, uint32_t ch)
{
	int ret;

	ret = dma_pl330_wait_dbg_idle(reg_base);
	if (ret != 0) {
		return ret;
	}

	sys_write32((OP_DMA_KILL << DMA_INTSR0_SHIFT) |
		    (ch << DMA_CH_SHIFT) | 1U,
		    reg_base + DMAC_PL330_DBGINST0);
	sys_write32(0x0U, reg_base + DMAC_PL330_DBGINST1);
	sys_write32(0x0U, reg_base + DMAC_PL330_DBGCMD);

	ret = dma_pl330_wait_dbg_idle(reg_base);
	if (ret != 0) {
		return ret;
	}

	return dma_pl330_wait(reg_base, ch);
}

static uint32_t dma_pl330_chunk_size(const struct device *dev,
				     struct dma_pl330_ch_config *channel_cfg,
				     uint64_t dst, uint64_t src, uint32_t size)
{
	struct dma_pl330_dev_data *const dev_data = dev->data;
	struct dma_pl330_ch_internal *ch_handle = &channel_cfg->internal;
	uint32_t max_size;

#ifdef CONFIG_DMA_64BIT
	const struct dma_pl330_config *const dev_cfg = dev->config;

	if (dev_cfg->has_control_regs) {
		uint32_t dst_low = (uint32_t)dst;
		uint32_t src_low = (uint32_t)src;

		if (channel_cfg->dst_addr_adj == DMA_ADDR_ADJ_INCREMENT &&
		    size > (PL330_MAX_OFFSET - dst_low)) {
			size = (uint32_t)(PL330_MAX_OFFSET - dst_low);
		}
		if (channel_cfg->src_addr_adj == DMA_ADDR_ADJ_INCREMENT &&
		    size > (PL330_MAX_OFFSET - src_low)) {
			size = (uint32_t)(PL330_MAX_OFFSET - src_low);
		}
	}
#endif

	dma_pl330_calc_burstsz_len(dev_data, ch_handle, dst, src, size);
	max_size = GET_MAX_DMA_SIZE(BYTE_WIDTH(ch_handle->src_burst_sz),
				    ch_handle->src_burst_len);
	if (size > max_size) {
		size = max_size;
	}

	return size;
}

static int dma_pl330_launch_chunk(const struct device *dev, uint32_t ch,
				  uint64_t dst, uint64_t src, uint32_t size,
				  uint32_t *actual_size)
{
	const struct dma_pl330_config *const dev_cfg = dev->config;
	struct dma_pl330_dev_data *const dev_data = dev->data;
	struct dma_pl330_ch_config *channel_cfg = &dev_data->channels[ch];
	struct dma_pl330_ch_internal *ch_handle = &channel_cfg->internal;
	mem_addr_t reg_base = DEVICE_MMIO_NAMED_GET(dev, reg_base);
	uint32_t xfer_size;
	uint32_t src_cache_len;
	uint32_t dst_cache_len;
	uint32_t mcode_len = 0U;
	int ret;

	xfer_size = dma_pl330_chunk_size(dev, channel_cfg, dst, src, size);
	dma_pl330_config_channel(dev_data, channel_cfg, dst, src, xfer_size);

#ifdef CONFIG_DMA_64BIT
	if (dev_cfg->has_control_regs) {
		dma_pl330_cfg_dmac_add_control(dev_data->control_reg_base,
					       dst, src, ch);
	}
#endif

	ret = dma_pl330_setup_ch(dev, ch_handle, ch, &mcode_len);
	if (ret != 0) {
		return ret;
	}

	src_cache_len = (channel_cfg->src_addr_adj == DMA_ADDR_ADJ_INCREMENT) ?
			xfer_size : BYTE_WIDTH(ch_handle->src_burst_sz);
	dst_cache_len = (channel_cfg->dst_addr_adj == DMA_ADDR_ADJ_INCREMENT) ?
			xfer_size : BYTE_WIDTH(ch_handle->dst_burst_sz);

	dma_pl330_cache_prepare(src, src_cache_len, dst, dst_cache_len,
				channel_cfg->dma_exec_addr, mcode_len);

	if (dev_cfg->use_irq) {
		uint32_t inten = sys_read32(reg_base + DMAC_PL330_INTEN);

		sys_write32(BIT(ch), reg_base + DMAC_PL330_INTCLR);
		sys_write32(inten | BIT(ch), reg_base + DMAC_PL330_INTEN);
	}

	channel_cfg->cur_src = src;
	channel_cfg->cur_dst = dst;
	channel_cfg->cur_xfer_size = xfer_size;
	channel_cfg->cur_dst_cache_len = dst_cache_len;

	ret = dma_pl330_start_dma_ch(dev, reg_base, ch, ch_handle->nonsec_mode);
	if (ret != 0) {
		if (dev_cfg->use_irq) {
			uint32_t inten = sys_read32(reg_base + DMAC_PL330_INTEN);

			sys_write32(inten & ~BIT(ch),
				    reg_base + DMAC_PL330_INTEN);
		}
		return ret;
	}

	if (actual_size != NULL) {
		*actual_size = xfer_size;
	}
	return 0;
}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(interrupts)
static void dma_pl330_event_isr(const struct device *dev)
{
	const struct dma_pl330_config *const dev_cfg = dev->config;
	struct dma_pl330_dev_data *const dev_data = dev->data;
	mem_addr_t reg_base = DEVICE_MMIO_NAMED_GET(dev, reg_base);

	if (sys_read32(reg_base + DMAC_PL330_INTMIS) == 0U) {
		return;
	}

	for (uint32_t ch = 0U; ch < dev_cfg->num_channels; ch++) {
		dma_callback_t cb = NULL;
		void *ud = NULL;
		int cb_status = DMA_STATUS_COMPLETE;
		bool invoke_cb = false;
		bool error_cb_dis = false;
		k_spinlock_key_t key;

		key = k_spin_lock(&dev_data->lock);
		if ((sys_read32(reg_base + DMAC_PL330_INTMIS) & BIT(ch)) == 0U) {
			k_spin_unlock(&dev_data->lock, key);
			continue;
		}
		sys_write32(BIT(ch), reg_base + DMAC_PL330_INTCLR);

		struct dma_pl330_ch_config *channel_cfg = &dev_data->channels[ch];

		if (!channel_cfg->running) {
			k_spin_unlock(&dev_data->lock, key);
			continue;
		}

		dma_pl330_cache_finish(channel_cfg->cur_dst,
				       channel_cfg->cur_dst_cache_len);

		if (channel_cfg->remaining_size > channel_cfg->cur_xfer_size) {
			uint32_t next_size = channel_cfg->remaining_size -
					     channel_cfg->cur_xfer_size;
			uint64_t next_src = channel_cfg->cur_src;
			uint64_t next_dst = channel_cfg->cur_dst;
			int ret;

			if (channel_cfg->src_addr_adj == DMA_ADDR_ADJ_INCREMENT) {
				next_src += channel_cfg->cur_xfer_size;
			}
			if (channel_cfg->dst_addr_adj == DMA_ADDR_ADJ_INCREMENT) {
				next_dst += channel_cfg->cur_xfer_size;
			}

			channel_cfg->remaining_size = next_size;
			ret = dma_pl330_launch_chunk(dev, ch, next_dst, next_src,
						     next_size, NULL);
			if (ret != 0) {
				channel_cfg->running = false;
				channel_cfg->remaining_size = 0U;
				channel_cfg->xfer_seq++;
				cb = channel_cfg->dma_callback;
				ud = channel_cfg->user_data;
				error_cb_dis = channel_cfg->error_callback_dis;
				cb_status = ret;
				invoke_cb = true;
			}
		} else {
			channel_cfg->running = false;
			channel_cfg->remaining_size = 0U;
			cb = channel_cfg->dma_callback;
			ud = channel_cfg->user_data;
			invoke_cb = true;
		}
		k_spin_unlock(&dev_data->lock, key);

		if (invoke_cb && cb != NULL &&
		    (cb_status >= 0 || !error_cb_dis)) {
			cb(dev, ud, ch, cb_status);
		}
	}
}

static void dma_pl330_abort_isr(const struct device *dev)
{
	const struct dma_pl330_config *const dev_cfg = dev->config;
	struct dma_pl330_dev_data *const dev_data = dev->data;
	mem_addr_t reg_base = DEVICE_MMIO_NAMED_GET(dev, reg_base);

	if (sys_read32(reg_base + DMAC_PL330_FSRC) == 0U) {
		return;
	}

	for (uint32_t ch = 0U; ch < dev_cfg->num_channels; ch++) {
		dma_callback_t cb = NULL;
		void *ud = NULL;
		bool error_cb_dis = false;
		bool was_running = false;
		uint32_t ftr;
		int kill_ret;
		k_spinlock_key_t key;

		key = k_spin_lock(&dev_data->lock);
		if ((sys_read32(reg_base + DMAC_PL330_FSRC) & BIT(ch)) == 0U) {
			k_spin_unlock(&dev_data->lock, key);
			continue;
		}

		ftr = sys_read32(reg_base + DMAC_PL330_FTR(ch));
		kill_ret = dma_pl330_kill_ch(reg_base, ch);
		if (dev_cfg->use_irq) {
			uint32_t inten = sys_read32(reg_base + DMAC_PL330_INTEN);

			sys_write32(BIT(ch), reg_base + DMAC_PL330_INTCLR);
			sys_write32(inten & ~BIT(ch),
				    reg_base + DMAC_PL330_INTEN);
		}
		was_running = dev_data->channels[ch].running;
		dev_data->channels[ch].xfer_seq++;
		if (kill_ret == 0) {
			dev_data->channels[ch].running = false;
			dev_data->channels[ch].remaining_size = 0U;
		}
		cb = dev_data->channels[ch].dma_callback;
		ud = dev_data->channels[ch].user_data;
		error_cb_dis = dev_data->channels[ch].error_callback_dis;
		k_spin_unlock(&dev_data->lock, key);

		LOG_ERR("%s: channel %u faulted (FTR=0x%08x, kill=%d)",
			dev->name, ch, ftr, kill_ret);

		if (was_running && cb != NULL && !error_cb_dis) {
			cb(dev, ud, ch, -EIO);
		}
	}
}

static void dma_pl330_isr(const struct device *dev)
{
	const struct dma_pl330_config *const dev_cfg = dev->config;

	dma_pl330_abort_isr(dev);
	if (dev_cfg->use_irq) {
		dma_pl330_event_isr(dev);
	}
}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(interrupts) */

static int dma_pl330_configure(const struct device *dev, uint32_t channel,
			       struct dma_config *cfg)
{
	const struct dma_pl330_config *const dev_cfg = dev->config;
	struct dma_pl330_dev_data *const dev_data = dev->data;
	struct dma_pl330_ch_config *channel_cfg;
	k_spinlock_key_t key;
	uint64_t src, dst;
	uint32_t size;

	if (cfg == NULL || cfg->head_block == NULL ||
	    channel >= dev_cfg->num_channels) {
		return -EINVAL;
	}

	if (cfg->channel_direction != MEMORY_TO_MEMORY) {
		return -ENOTSUP;
	}

	if ((cfg->head_block->source_addr_adj != DMA_ADDR_ADJ_INCREMENT &&
	     cfg->head_block->source_addr_adj != DMA_ADDR_ADJ_NO_CHANGE) ||
	    (cfg->head_block->dest_addr_adj != DMA_ADDR_ADJ_INCREMENT &&
	     cfg->head_block->dest_addr_adj != DMA_ADDR_ADJ_NO_CHANGE)) {
		return -ENOTSUP;
	}

	src = cfg->head_block->source_address;
	dst = cfg->head_block->dest_address;
	size = cfg->head_block->block_size;

	if (size == 0U) {
		return -EINVAL;
	}

#ifdef CONFIG_DMA_64BIT
	if (!dev_cfg->has_control_regs) {
		uint64_t src_span = (cfg->head_block->source_addr_adj ==
				     DMA_ADDR_ADJ_INCREMENT) ? size : 1U;
		uint64_t dst_span = (cfg->head_block->dest_addr_adj ==
				     DMA_ADDR_ADJ_INCREMENT) ? size : 1U;

		if (src >= PL330_MAX_OFFSET || dst >= PL330_MAX_OFFSET ||
		    (PL330_MAX_OFFSET - src) < src_span ||
		    (PL330_MAX_OFFSET - dst) < dst_span) {
			LOG_ERR("%s: PL330 32-bit address range exceeded", dev->name);
			return -EINVAL;
		}
	}
#endif

	key = k_spin_lock(&dev_data->lock);
	channel_cfg = &dev_data->channels[channel];
	if (channel_cfg->running) {
		k_spin_unlock(&dev_data->lock, key);
		return -EBUSY;
	}

	channel_cfg->configured = true;
	channel_cfg->running = false;
	memset(&channel_cfg->internal, 0, sizeof(channel_cfg->internal));

	channel_cfg->direction = cfg->channel_direction;
	channel_cfg->src_addr_adj = cfg->head_block->source_addr_adj;
	channel_cfg->dst_addr_adj = cfg->head_block->dest_addr_adj;
	channel_cfg->src_addr = src;
	channel_cfg->dst_addr = dst;
	channel_cfg->trans_size = size;
	channel_cfg->remaining_size = size;
	channel_cfg->dma_callback = cfg->dma_callback;
	channel_cfg->user_data = cfg->user_data;
	channel_cfg->error_callback_dis = cfg->error_callback_dis;
	k_spin_unlock(&dev_data->lock, key);

	return 0;
}

static int dma_pl330_transfer_start(const struct device *dev, uint32_t channel)
{
	const struct dma_pl330_config *const dev_cfg = dev->config;
	struct dma_pl330_dev_data *const dev_data = dev->data;
	struct dma_pl330_ch_config *channel_cfg;
	mem_addr_t reg_base = DEVICE_MMIO_NAMED_GET(dev, reg_base);
	uint64_t src, dst;
	uint32_t size, seq;
	enum dma_addr_adj src_adj, dst_adj;
	dma_callback_t cb;
	void *ud;
	bool error_cb_dis;
	bool canceled = false;
	bool still_running = false;
	k_spinlock_key_t key;
	int ret = 0;

	if (channel >= dev_cfg->num_channels) {
		return -EINVAL;
	}

	key = k_spin_lock(&dev_data->lock);
	channel_cfg = &dev_data->channels[channel];
	if (!channel_cfg->configured) {
		k_spin_unlock(&dev_data->lock, key);
		return -EINVAL;
	}
	if (channel_cfg->running) {
		k_spin_unlock(&dev_data->lock, key);
		return 0;
	}

	channel_cfg->running = true;
	channel_cfg->remaining_size = channel_cfg->trans_size;
	channel_cfg->xfer_seq++;

	if (dev_cfg->use_irq) {
		ret = dma_pl330_launch_chunk(dev, channel, channel_cfg->dst_addr,
					     channel_cfg->src_addr,
					     channel_cfg->trans_size, NULL);
		if (ret != 0) {
			channel_cfg->running = false;
			channel_cfg->remaining_size = 0U;
		}
		k_spin_unlock(&dev_data->lock, key);
		return ret;
	}

	/* Polling fallback when no event interrupt is wired in devicetree */
	src = channel_cfg->src_addr;
	dst = channel_cfg->dst_addr;
	size = channel_cfg->trans_size;
	src_adj = channel_cfg->src_addr_adj;
	dst_adj = channel_cfg->dst_addr_adj;
	cb = channel_cfg->dma_callback;
	ud = channel_cfg->user_data;
	error_cb_dis = channel_cfg->error_callback_dis;
	seq = channel_cfg->xfer_seq;
	k_spin_unlock(&dev_data->lock, key);

	while (size > 0U) {
		uint32_t xfer_size = 0U;
		uint32_t dst_cache_len = 0U;

		key = k_spin_lock(&dev_data->lock);
		if (!channel_cfg->running || channel_cfg->xfer_seq != seq) {
			canceled = true;
			k_spin_unlock(&dev_data->lock, key);
			break;
		}

		channel_cfg->remaining_size = size;
		ret = dma_pl330_launch_chunk(dev, channel, dst, src, size,
					     &xfer_size);
		if (ret == 0) {
			dst_cache_len = channel_cfg->cur_dst_cache_len;
		}
		k_spin_unlock(&dev_data->lock, key);

		if (ret != 0) {
			break;
		}

		ret = dma_pl330_wait(reg_base, channel);

		key = k_spin_lock(&dev_data->lock);
		if (!channel_cfg->running || channel_cfg->xfer_seq != seq) {
			canceled = true;
			k_spin_unlock(&dev_data->lock, key);
			break;
		}

		if (ret != 0) {
			if (dma_pl330_kill_ch(reg_base, channel) != 0) {
				still_running = true;
			}
			k_spin_unlock(&dev_data->lock, key);
			break;
		}

		dma_pl330_cache_finish(dst, dst_cache_len);
		k_spin_unlock(&dev_data->lock, key);

		if (xfer_size > size) {
			ret = -EFAULT;
			break;
		}
		size -= xfer_size;
		if (dst_adj == DMA_ADDR_ADJ_INCREMENT) {
			dst += xfer_size;
		}
		if (src_adj == DMA_ADDR_ADJ_INCREMENT) {
			src += xfer_size;
		}
	}

	if (canceled) {
		return -ECANCELED;
	}

	key = k_spin_lock(&dev_data->lock);
	if (!channel_cfg->running || channel_cfg->xfer_seq != seq) {
		k_spin_unlock(&dev_data->lock, key);
		return -ECANCELED;
	}
	if (!still_running) {
		channel_cfg->running = false;
		channel_cfg->remaining_size = 0U;
	}
	k_spin_unlock(&dev_data->lock, key);

	if (cb != NULL && (ret == 0 || !error_cb_dis)) {
		cb(dev, ud, channel, ret == 0 ? DMA_STATUS_COMPLETE : ret);
	}

	return ret;
}

static int dma_pl330_transfer_stop(const struct device *dev, uint32_t channel)
{
	const struct dma_pl330_config *const dev_cfg = dev->config;
	struct dma_pl330_dev_data *const dev_data = dev->data;
	mem_addr_t reg_base = DEVICE_MMIO_NAMED_GET(dev, reg_base);
	k_spinlock_key_t key;
	int ret = 0;

	if (channel >= dev_cfg->num_channels) {
		return -EINVAL;
	}

	key = k_spin_lock(&dev_data->lock);
	if (dev_data->channels[channel].running) {
		ret = dma_pl330_kill_ch(reg_base, channel);
		if (ret != 0) {
			k_spin_unlock(&dev_data->lock, key);
			return ret;
		}
	}
	if (dev_cfg->use_irq) {
		uint32_t inten = sys_read32(reg_base + DMAC_PL330_INTEN);

		sys_write32(BIT(channel), reg_base + DMAC_PL330_INTCLR);
		sys_write32(inten & ~BIT(channel), reg_base + DMAC_PL330_INTEN);
	}
	dev_data->channels[channel].xfer_seq++;
	dev_data->channels[channel].running = false;
	dev_data->channels[channel].remaining_size = 0U;
	k_spin_unlock(&dev_data->lock, key);

	return 0;
}

static int dma_pl330_get_status(const struct device *dev, uint32_t channel,
				struct dma_status *stat)
{
	const struct dma_pl330_config *const dev_cfg = dev->config;
	struct dma_pl330_dev_data *const dev_data = dev->data;
	k_spinlock_key_t key;

	if (stat == NULL || channel >= dev_cfg->num_channels) {
		return -EINVAL;
	}

	key = k_spin_lock(&dev_data->lock);
	stat->busy = dev_data->channels[channel].running;
	stat->dir = dev_data->channels[channel].direction;
	stat->pending_length = dev_data->channels[channel].remaining_size;
	k_spin_unlock(&dev_data->lock, key);

	return 0;
}

static int dma_pl330_initialize(const struct device *dev)
{
	const struct dma_pl330_config *const dev_cfg = dev->config;
	struct dma_pl330_dev_data *const dev_data = dev->data;
	mem_addr_t reg_base;
	uint32_t crd, data_width_enc;

	DEVICE_MMIO_NAMED_MAP(dev, reg_base, K_MEM_CACHE_NONE);
	reg_base = DEVICE_MMIO_NAMED_GET(dev, reg_base);

#ifdef CONFIG_DMA_64BIT
	if (dev_cfg->has_control_regs) {
		device_map(&dev_data->control_reg_base,
			   dev_cfg->control_reg_phys,
			   dev_cfg->control_reg_size, K_MEM_CACHE_NONE);
	}
#endif

	crd = sys_read32(reg_base + DMAC_PL330_CRD);
	data_width_enc = crd & CRD_DATA_WIDTH_MASK;
	if (data_width_enc >= 2U && data_width_enc <= MAX_BURST_SIZE_LOG2) {
		dev_data->max_burst_sz = data_width_enc;
	} else {
		dev_data->max_burst_sz = 2U;
	}

	dev_data->force_nonsec =
		(sys_read32(reg_base + DMAC_PL330_DSR) & DSR_DNS_BIT) != 0U;

	for (uint32_t ch = 0U; ch < dev_cfg->num_channels; ch++) {
		struct dma_pl330_ch_config *channel_cfg = &dev_data->channels[ch];
		uintptr_t phys;

		if (dev_cfg->mcode_buf != NULL) {
			uint8_t *slot = dev_cfg->mcode_buf +
					(ch * MICROCODE_SIZE_MAX);

			channel_cfg->dma_exec_addr = (mem_addr_t)slot;
			phys = dma_pl330_virt_to_phys(slot);
		} else {
			channel_cfg->dma_exec_addr = dev_cfg->mcode_base +
						     (ch * MICROCODE_SIZE_MAX);
			phys = (uintptr_t)channel_cfg->dma_exec_addr;
		}

		if (phys >= PL330_MAX_OFFSET) {
			LOG_ERR("%s: microcode physical address 0x%" PRIxPTR
				" exceeds 32-bit PL330 PC range",
				dev->name, phys);
			return -EINVAL;
		}
		channel_cfg->dma_exec_phys = (uint32_t)phys;
	}

	if (dev_cfg->irq_config_func != NULL) {
		dev_cfg->irq_config_func(dev);
	}

	LOG_INF("Device %s initialized (%u ch, max burst_sz=%u, irq=%s)",
		dev->name, dev_cfg->num_channels, dev_data->max_burst_sz,
		dev_cfg->use_irq ? "on" : "off");
	return 0;
}

static DEVICE_API(dma, pl330_driver_api) = {
	.config = dma_pl330_configure,
	.start = dma_pl330_transfer_start,
	.stop = dma_pl330_transfer_stop,
	.get_status = dma_pl330_get_status,
};

#define DMA_PL330_IRQ_CONNECT(inst)						\
	static void dma_pl330_irq_config_##inst(const struct device *dev)	\
	{									\
		IF_ENABLED(DT_INST_IRQ_HAS_IDX(inst, 0), (			\
			IRQ_CONNECT(DT_INST_IRQN_BY_IDX(inst, 0),		\
				    DT_INST_IRQ_BY_IDX(inst, 0, priority),	\
				    dma_pl330_isr,				\
				    DEVICE_DT_INST_GET(inst),			\
				    DT_INST_IRQ_BY_IDX(inst, 0, flags));	\
			irq_enable(DT_INST_IRQN_BY_IDX(inst, 0));		\
		))								\
		IF_ENABLED(DT_INST_IRQ_HAS_IDX(inst, 1), (			\
			IRQ_CONNECT(DT_INST_IRQN_BY_IDX(inst, 1),		\
				    DT_INST_IRQ_BY_IDX(inst, 1, priority),	\
				    dma_pl330_isr,				\
				    DEVICE_DT_INST_GET(inst),			\
				    DT_INST_IRQ_BY_IDX(inst, 1, flags));	\
			irq_enable(DT_INST_IRQN_BY_IDX(inst, 1));		\
		))								\
	}

#define DMA_PL330_HAS_EVENT_IRQ(inst)						\
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, interrupt_names),		\
		    (DT_INST_IRQ_HAS_NAME(inst, event)),			\
		    (DT_INST_IRQ_HAS_IDX(inst, 0)))

#define DMA_PL330_INIT(inst)							\
	COND_CODE_1(DT_INST_IRQ_HAS_IDX(inst, 0),				\
		    (DMA_PL330_IRQ_CONNECT(inst)), ())				\
										\
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, microcode), (), (		\
		static uint8_t __aligned(64)					\
			dma_pl330_mcode_##inst[DT_INST_PROP_OR(inst, dma_channels, 8) * \
					       MICROCODE_SIZE_MAX];		\
	))									\
										\
	static struct dma_pl330_ch_config					\
		dma_pl330_channels_##inst[DT_INST_PROP_OR(inst, dma_channels, 8)]; \
	ATOMIC_DEFINE(dma_pl330_atomic_##inst,					\
		      DT_INST_PROP_OR(inst, dma_channels, 8));			\
										\
	static const struct dma_pl330_config dma_pl330_cfg_##inst = {		\
		DEVICE_MMIO_NAMED_ROM_INIT(reg_base, DT_DRV_INST(inst)),	\
		.mcode_base = COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, microcode), \
					  (DT_INST_PROP_BY_IDX(inst, microcode, 0)), \
					  (0U)),				\
		.mcode_buf = COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, microcode), \
					 (NULL), (dma_pl330_mcode_##inst)),	\
		.num_channels = DT_INST_PROP_OR(inst, dma_channels, 8),		\
		.irq_config_func = COND_CODE_1(DT_INST_IRQ_HAS_IDX(inst, 0),	\
					       (dma_pl330_irq_config_##inst),	\
					       (NULL)),				\
		.use_irq = DMA_PL330_HAS_EVENT_IRQ(inst),			\
		IF_ENABLED(CONFIG_DMA_64BIT, (					\
			.has_control_regs = DT_INST_REG_HAS_NAME(inst, control_regs), \
			.control_reg_phys = COND_CODE_1(			\
				DT_INST_REG_HAS_NAME(inst, control_regs),	\
				(DT_INST_REG_ADDR_BY_NAME(inst, control_regs)), \
				(0U)),						\
			.control_reg_size = COND_CODE_1(			\
				DT_INST_REG_HAS_NAME(inst, control_regs),	\
				(DT_INST_REG_SIZE_BY_NAME(inst, control_regs)), \
				(0U)),						\
		))								\
	};									\
										\
	static struct dma_pl330_dev_data dma_pl330_data_##inst = {		\
		.ctx = {							\
			.magic = DMA_MAGIC,					\
			.atomic = dma_pl330_atomic_##inst,			\
			.dma_channels = DT_INST_PROP_OR(inst, dma_channels, 8),	\
		},								\
		.channels = dma_pl330_channels_##inst,				\
	};									\
										\
	DEVICE_DT_INST_DEFINE(inst, dma_pl330_initialize, NULL,			\
			      &dma_pl330_data_##inst, &dma_pl330_cfg_##inst,	\
			      POST_KERNEL, CONFIG_DMA_INIT_PRIORITY,		\
			      &pl330_driver_api);

DT_INST_FOREACH_STATUS_OKAY(DMA_PL330_INIT)
