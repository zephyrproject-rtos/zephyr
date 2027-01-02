/*
 * Copyright (c) 2026 Realtek Semiconductor, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define DT_DRV_COMPAT realtek_rts5817_usbd

#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "udc_common.h"
#include "udc_rts5817.h"
#include "dlink_sys_reg.h"

LOG_MODULE_REGISTER(udc_rts5817, CONFIG_UDC_DRIVER_LOG_LEVEL);

/* Indexes in the usb-controller.yaml maximum-speed enum */
#define UDC_RTS_SPEED_IDX_FS 1
#define UDC_RTS_SPEED_IDX_HS 2

/* Hardware endpoints: bulk OUT EPA/EPE, bulk IN EPB/EPF */
#define UDC_RTS_NUM_BULKOUT_EPS 2

/* 4 OUT endpoints (EP0, EPA, EPE, EPG), 5 IN endpoints (EP0, EPB, EPC, EPD, EPF) */
#define UDC_RTS_NUM_OUT_EPS 4
#define UDC_RTS_NUM_IN_EPS  5

/* Worst measured bulk DMA slice: 16 us (26 us with two endpoints) IN, 43 us OUT */
#define RTS_BULKIN_DMA_SLICE_US 40U
#define RTS_BULKOUT_DMA_WAIT_US 100U

/* Bulk OUT DMA needs a 32-byte aligned SRAM address (RM 3.9.3.3) */
#define RTS_BULKOUT_DMA_ALIGN 32U

/* USB_BUF_ALIGN follows the cache line size, so require at least a 32-byte cache line */
#if defined(CONFIG_UDC_BUF_FORCE_NOCACHE)
BUILD_ASSERT(0, "RTS5817 UDC needs 32-byte aligned USB buffers, "
		"UDC_BUF_FORCE_NOCACHE must be disabled");
#endif
#if defined(CONFIG_DCACHE_LINE_SIZE)
BUILD_ASSERT(CONFIG_DCACHE_LINE_SIZE >= RTS_BULKOUT_DMA_ALIGN,
	     "RTS5817 UDC needs 32-byte aligned USB buffers");
#endif

enum rts_ep_nums {
	EP0,
	EPA,
	EPB,
	EPC,
	EPD,
	EPE,
	EPF,
	EPG,
	MAX_NUM_EP
};

enum event_type {
	EVT_SETUP,
	EVT_XFER_NEW,
	EVT_XFER_FINISHED,
};

struct udc_rts_config {
	struct udc_ep_config *ep_cfg_in;
	struct udc_ep_config *ep_cfg_out;
	k_thread_stack_t *thread_stack;
	size_t thread_stack_size;
	int speed_idx;
	const struct device *syscon_sys;
	mem_addr_t u2sie_sys_base;
	mem_addr_t u2sie_ep_base;
	mem_addr_t u2mc_ep_base;
	mem_addr_t usb2_ana_base;
	void (*irq_enable_func)(const struct device *dev);
	void (*irq_disable_func)(const struct device *dev);
};

struct udc_rts_bulkout_param {
	bool last_short_pkt;
	/* Unread bytes of the first packet in the FIFO, 0 at a packet boundary */
	uint16_t pkt_rem;
};

struct udc_rts_data {
	struct k_thread thread_data;
	struct usb_setup_packet setup_pkt;
	struct udc_rts_bulkout_param bulkout[UDC_RTS_NUM_BULKOUT_EPS];
	struct k_event events;
	atomic_t xfer_new;
	atomic_t xfer_finished;
	/* Length of the running bulk DMA, 0 when idle */
	uint16_t dma_len[MAX_NUM_EP];
	bool reset_pending;
	bool setup_received_pending;
};

static const uint8_t ep_dir_table[MAX_NUM_EP] = {
	[EP0] = 0,           [EPA] = USB_EPA_DIR, [EPB] = USB_EPB_DIR, [EPC] = USB_EPC_DIR,
	[EPD] = USB_EPD_DIR, [EPE] = USB_EPE_DIR, [EPF] = USB_EPF_DIR, [EPG] = USB_EPG_DIR,
};
/* EPG has no MC block, its registers are all in the SIE block */
static const uint32_t u2mc_reg_offset[MAX_NUM_EP] = {
	[EP0] = U2MC_EP0_REG_OFFSET, [EPA] = U2MC_EPA_REG_OFFSET,
	[EPB] = U2MC_EPB_REG_OFFSET, [EPC] = U2MC_EPC_REG_OFFSET,
	[EPD] = U2MC_EPD_REG_OFFSET, [EPE] = U2MC_EPE_REG_OFFSET,
	[EPF] = U2MC_EPF_REG_OFFSET, [EPG] = 0,
};
static const uint32_t ep_int_field_mask[MAX_NUM_EP] = {
	[EP0] = USB_EP0_INT_MASK, [EPA] = USB_EPA_INT_MASK, [EPB] = USB_EPB_INT_MASK,
	[EPC] = USB_EPC_INT_MASK, [EPD] = USB_EPD_INT_MASK, [EPE] = USB_EPE_INT_MASK,
	[EPF] = USB_EPF_INT_MASK, [EPG] = USB_EPG_INT_MASK,
};
/* Only the bulk endpoints have MC interrupts */
static const uint32_t u2mc_field_mask[MAX_NUM_EP] = {
	[EP0] = 0, [EPA] = USB_EPA_MC_INT_MASK, [EPB] = USB_EPB_MC_INT_MASK, [EPC] = 0,
	[EPD] = 0, [EPE] = USB_EPE_MC_INT_MASK, [EPF] = USB_EPF_MC_INT_MASK, [EPG] = 0,
};

static inline void rts_write32_mask(uint32_t val, uint32_t mask, mem_addr_t reg)
{
	uint32_t v = sys_read32(reg) & ~mask;

	sys_write32(v | (val & mask), reg);
}

/* IN endpoints occupy bits 16..31 of the endpoint bitmap, OUT endpoints bits 0..15 */
#define EP_BITMAP_IN_OFFSET 16U

static inline int ep2bitmap(const uint8_t ep)
{
	if (USB_EP_DIR_IS_IN(ep)) {
		return EP_BITMAP_IN_OFFSET + USB_EP_GET_IDX(ep);
	}
	return USB_EP_GET_IDX(ep);
}

static inline uint8_t bitmap2ep(uint32_t *const bitmap)
{
	unsigned int bit;

	__ASSERT_NO_MSG(bitmap && *bitmap);

	bit = find_lsb_set(*bitmap) - 1;
	*bitmap &= ~BIT(bit);

	if (bit >= EP_BITMAP_IN_OFFSET) {
		return USB_EP_DIR_IN | (bit - EP_BITMAP_IN_OFFSET);
	}
	return USB_EP_DIR_OUT | bit;
}

static inline uint8_t rts_bulkout_idx(uint8_t ep_idx)
{
	__ASSERT_NO_MSG(ep_idx == EPA || ep_idx == EPE);

	return (ep_idx == EPA) ? 0U : 1U;
}

static inline bool rts_ep_is_bulk(uint8_t ep_idx)
{
	return (ep_idx == EPA) || (ep_idx == EPB) || (ep_idx == EPE) || (ep_idx == EPF);
}

static uint8_t rts_ep_idx(uint8_t ep)
{
	uint8_t ep_idx = USB_EP_GET_IDX(ep);

	__ASSERT(ep_idx == EP0 ||
			 (ep_idx < MAX_NUM_EP && ep_dir_table[ep_idx] == USB_EP_GET_DIR(ep)),
		 "Endpoint 0x%02x is not supported", ep);

	return ep_idx;
}

static void rts_ep_fifo_flush(const struct device *dev, uint8_t ep_idx)
{
	const struct udc_rts_config *cfg = dev->config;
	mem_addr_t ep_regs = cfg->u2mc_ep_base;

	/* Another endpoint has no FIFO, the offset would point at an unrelated register */
	__ASSERT(rts_ep_is_bulk(ep_idx), "Endpoint %u has no bulk FIFO", ep_idx);

	sys_set_bits(ep_regs + u2mc_reg_offset[ep_idx] + R_EP_U2MC_BULK_FIFO_CTL, EP_FIFO_FLUSH);
}

static mem_addr_t rts_ep_int_en_reg(const struct device *dev, uint8_t ep_idx)
{
	const struct udc_rts_config *cfg = dev->config;

	if (ep_idx == EP0) {
		return cfg->u2sie_ep_base + R_U2SIE_EP0_IRQ_EN;
	}

	return cfg->u2sie_ep_base + U2SIE_EP_REG_INTERVAL * ep_idx + R_EP_U2SIE_IRQ_EN;
}

static mem_addr_t rts_ep_int_sts_reg(const struct device *dev, uint8_t ep_idx)
{
	const struct udc_rts_config *cfg = dev->config;

	if (ep_idx == EP0) {
		return cfg->u2sie_ep_base + R_U2SIE_EP0_IRQ_STATUS;
	}

	if (ep_idx == EPG) {
		return cfg->u2sie_ep_base + U2SIE_EP_REG_INTERVAL * ep_idx + R_EPG_U2SIE_IRQ_STATUS;
	}

	return cfg->u2sie_ep_base + U2SIE_EP_REG_INTERVAL * ep_idx + R_EP_U2SIE_IRQ_STATUS;
}

static void rts_ep_set_int_en(const struct device *dev, uint8_t ep_idx, uint32_t field, bool enable)
{
	uint32_t int_mask = field & ep_int_field_mask[ep_idx];

	rts_write32_mask(enable ? int_mask : 0U, int_mask, rts_ep_int_en_reg(dev, ep_idx));
}

static bool rts_ep_get_int_en(const struct device *dev, uint8_t ep_idx, uint32_t field)
{
	uint32_t int_mask = field & ep_int_field_mask[ep_idx];

	return (sys_read32(rts_ep_int_en_reg(dev, ep_idx)) & int_mask) != 0U;
}

static bool rts_ep_get_int_sts(const struct device *dev, uint8_t ep_idx, uint32_t field)
{
	uint32_t int_mask = field & ep_int_field_mask[ep_idx];

	return (sys_read32(rts_ep_int_sts_reg(dev, ep_idx)) & int_mask) != 0U;
}

static void rts_ep_clr_int_sts(const struct device *dev, uint8_t ep_idx, uint32_t field)
{
	sys_write32(field & ep_int_field_mask[ep_idx], rts_ep_int_sts_reg(dev, ep_idx));
}

static mem_addr_t rts_mc_ep_base(const struct device *dev, uint8_t ep_idx)
{
	const struct udc_rts_config *cfg = dev->config;

	/* Only the bulk endpoints have MC registers, another index would hit unrelated ones */
	__ASSERT(rts_ep_is_bulk(ep_idx), "Endpoint %u has no MC block", ep_idx);

	return cfg->u2mc_ep_base + u2mc_reg_offset[ep_idx];
}

static void rts_mc_set_int_en(const struct device *dev, uint8_t ep_idx, uint32_t field, bool enable)
{
	uint32_t int_mask = field & u2mc_field_mask[ep_idx];
	mem_addr_t ep_mc_regs = rts_mc_ep_base(dev, ep_idx);

	rts_write32_mask(enable ? int_mask : 0U, int_mask, ep_mc_regs + R_EP_U2MC_BULK_EN);
}

static bool rts_mc_get_int_en(const struct device *dev, uint8_t ep_idx, uint32_t field)
{
	uint32_t int_mask = field & u2mc_field_mask[ep_idx];

	return (sys_read32(rts_mc_ep_base(dev, ep_idx) + R_EP_U2MC_BULK_EN) & int_mask) != 0U;
}

static bool rts_mc_get_int_sts(const struct device *dev, uint8_t ep_idx, uint32_t field)
{
	uint32_t int_mask = field & u2mc_field_mask[ep_idx];

	return (sys_read32(rts_mc_ep_base(dev, ep_idx) + R_EP_U2MC_BULK_IRQ) & int_mask) != 0U;
}

static void rts_mc_clr_int_sts(const struct device *dev, uint8_t ep_idx, uint32_t field)
{
	sys_write32(field & u2mc_field_mask[ep_idx],
		    rts_mc_ep_base(dev, ep_idx) + R_EP_U2MC_BULK_IRQ);
}

static void rts_ep0_get_setup_pkt(const struct device *dev, struct usb_setup_packet *setup_pkt)
{
	const struct udc_rts_config *cfg = dev->config;
	uint8_t *setup_buf = (uint8_t *)setup_pkt;

	sys_put_le32(sys_read32(cfg->u2sie_ep_base + R_U2SIE_EP0_SETUP_DATA0), setup_buf);
	sys_put_le32(sys_read32(cfg->u2sie_ep_base + R_U2SIE_EP0_SETUP_DATA1),
		     setup_buf + sizeof(uint32_t));
}

static void rts_ls_set_int_en(const struct device *dev, uint32_t int_field, bool enable)
{
	const struct udc_rts_config *cfg = dev->config;
	mem_addr_t usb_regs = cfg->u2sie_sys_base;
	uint32_t int_mask = int_field & USB_LS_INT_MASK;

	usb_regs += R_U2SIE_SYS_IRQ_EN;

	rts_write32_mask(enable ? int_mask : 0U, int_mask, usb_regs);
}

static void rts_ls_clr_int_sts(const struct device *dev, uint32_t int_field)
{
	const struct udc_rts_config *cfg = dev->config;
	mem_addr_t usb_regs = cfg->u2sie_sys_base;
	uint32_t int_mask = int_field & USB_LS_INT_MASK;

	sys_write32(int_mask, usb_regs + R_U2SIE_SYS_IRQ_STATUS);
}

static uint16_t rts_ep0_rx_bc(const struct device *dev)
{
	const struct udc_rts_config *cfg = dev->config;

	return FIELD_GET(U2MC_EP0_RX_BC_MASK, sys_read32(cfg->u2mc_ep_base + R_U2MC_EP0_BC));
}

/* Mask the interrupt before clearing status, then stop the EP0 data stage */
static void rts_ep0_stop_stage(const struct device *dev, uint32_t int_bit, uint32_t ctl_bit)
{
	const struct udc_rts_config *cfg = dev->config;

	rts_ep_set_int_en(dev, EP0, int_bit, false);
	sys_clear_bits(cfg->u2mc_ep_base + R_U2MC_EP0_CTL, ctl_bit);
	rts_ep_clr_int_sts(dev, EP0, int_bit);
}

/* The receiver does not take another packet, the host gets a NAK instead of an ACK */
static void rts_ep0_stop_rx(const struct device *dev)
{
	rts_ep0_stop_stage(dev, USB_EP0_DATAPKT_RECV_INT, U_BUF0_EP0_RX_EN);
}

/* The transmitter drops the packet that it holds, the host gets a NAK instead */
static void rts_ep0_stop_tx(const struct device *dev)
{
	rts_ep0_stop_stage(dev, USB_EP0_DATAPKT_TRANS_INT, U_BUF0_EP0_TX_EN);
}

/* The number of bytes that a bulk OUT endpoint FIFO holds */
static uint16_t rts_bulkout_rx_bc(const struct device *dev, uint8_t ep_idx)
{
	const struct udc_rts_config *cfg = dev->config;

	__ASSERT_NO_MSG(ep_idx == EPA || ep_idx == EPE);
	BUILD_ASSERT(USB_EPA_FIFO_DEPTH == USB_EPE_FIFO_DEPTH);

	return USB_EPA_FIFO_DEPTH -
	       sys_read16(cfg->u2mc_ep_base + u2mc_reg_offset[ep_idx] + R_EP_U2MC_BULK_FIFO_BC);
}

/*
 * Return the FIFO byte count and whether the first packet is short. If SHORTPKT latched after
 * the first count read, read the final count again.
 */
static uint16_t rts_bulkout_fifo_status(const struct device *dev, uint8_t ep_idx, bool *short_pkt)
{
	uint16_t bytecnt = rts_bulkout_rx_bc(dev, ep_idx);

	*short_pkt = rts_ep_get_int_sts(dev, ep_idx, USB_BULKOUT_SHORTPKT_RECV_INT);
	if (*short_pkt) {
		bytecnt = rts_bulkout_rx_bc(dev, ep_idx);
	}

	return bytecnt;
}

/* Length of the packet held by the interrupt OUT endpoint (bits [7:0]) */
static uint16_t rts_intout_rx_bc(const struct device *dev)
{
	const struct udc_rts_config *cfg = dev->config;

	return FIELD_GET(EPG_INTOUT_LEN_MASK, sys_read16(cfg->u2sie_ep_base + U2SIE_EPG_REG_OFFSET +
							 R_EPG_U2SIE_INTOUT_LEN));
}

static void rts_usb_handle_rst(const struct device *dev)
{
	struct udc_rts_data *const priv = udc_get_private(dev);

	/* A SOF that was latched before the reset is dropped, the reset ends on the next one */
	rts_ls_clr_int_sts(dev, USB_LS_PORT_RST_INT | USB_LS_SOF_INT);

	/* A host may reset a suspended device without driving resume first */
	if (udc_is_suspended(dev)) {
		udc_set_suspended(dev, false);
	}

	atomic_clear(&priv->xfer_new);
	atomic_clear(&priv->xfer_finished);

	priv->reset_pending = true;
	priv->setup_received_pending = false;
	k_event_clear(&priv->events, BIT(EVT_SETUP));

	/* The data and status stages of the transfer that the reset ended must not go on */
	rts_ep0_stop_rx(dev);
	rts_ep0_stop_tx(dev);
	rts_ep_set_int_en(dev, EP0, USB_EP0_CTRL_STATUS_INT, false);
	rts_ep_clr_int_sts(dev, EP0, USB_EP0_CTRL_STATUS_INT);

	if (!IS_ENABLED(CONFIG_UDC_ENABLE_SOF)) {
		rts_ls_set_int_en(dev, USB_LS_SOF_INT, true);
	}
}

static void rts_bulk_start_dma(const struct device *dev, uint8_t ep_idx, uint8_t *data,
			       uint16_t len)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	mem_addr_t ep_mc_regs = rts_mc_ep_base(dev, ep_idx);
	bool bulk_in = ep_dir_table[ep_idx] == USB_EP_DIR_IN;

	if (bulk_in) {
		sys_cache_data_flush_range(data, len);
	} else {
		__ASSERT(IS_ALIGNED(data, RTS_BULKOUT_DMA_ALIGN),
			 "Bulk OUT DMA address %p is not aligned", (void *)data);
		sys_cache_data_flush_and_invd_range(data, len);
	}

	sys_write32(POINTER_TO_UINT(data), ep_mc_regs + R_EP_U2MC_BULK_DMA_ADDR);
	rts_write32_mask(FIELD_PREP(EP_U_PE_TRANS_LEN_MASK, len), EP_U_PE_TRANS_LEN_MASK,
			 ep_mc_regs + R_EP_U2MC_BULK_DMA_LENGTH);

	/* Drop stale status before the DMA starts, or a new completion could be lost */
	rts_mc_clr_int_sts(dev, ep_idx,
			   bulk_in ? (EP_MC_INT_DMA_DONE | EP_MC_INT_SIE_DONE)
				   : EP_MC_INT_DMA_DONE);
	rts_write32_mask(
		FIELD_PREP(EP_U_PE_TRANS_DIR, bulk_in ? EP_DMA_DIR_BULK_IN : EP_DMA_DIR_BULK_OUT),
		EP_U_PE_TRANS_DIR, ep_mc_regs + R_EP_U2MC_BULK_DMA_CTRL);
	/* Publish dma_len before the DMA can complete and clear it */
	priv->dma_len[ep_idx] = len;
	compiler_barrier();
	sys_set_bits(ep_mc_regs + R_EP_U2MC_BULK_DMA_CTRL, EP_U_PE_TRANS_EN);
	rts_mc_set_int_en(dev, ep_idx, EP_MC_INT_DMA_DONE, true);
}

/* EP_U_PE_TRANS_EN is write-1-to-set; only the bulk IN FIFO commit can be taken back */
static void rts_bulkin_disarm(const struct device *dev, uint8_t ep_idx)
{
	const struct udc_rts_config *cfg = dev->config;
	mem_addr_t ep_mc_regs;

	__ASSERT(rts_ep_is_bulk(ep_idx) && ep_dir_table[ep_idx] == USB_EP_DIR_IN,
		 "Endpoint %u is not a bulk IN endpoint", ep_idx);

	ep_mc_regs = cfg->u2mc_ep_base + u2mc_reg_offset[ep_idx];
	sys_clear_bits(ep_mc_regs + R_EP_U2MC_BULK_FIFO_CTL,
		       EP_CFG_AUTO_FIFO_VALID | EP_FIFO_VALID);
}

/*
 * A started bulk DMA cannot be stopped, so wait for DMA_DONE before touching its buffer. A bulk
 * IN DMA waits one slice per 1024-byte FIFO load with a flush between slices; a bulk OUT DMA
 * moves one packet and is not flushed while running. The caller holds the driver lock and has
 * masked the endpoint interrupts, polling runs with interrupts enabled.
 */
static void rts_bulk_wait_dma(const struct device *dev, uint8_t ep_idx)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	bool bulk_in = ep_dir_table[ep_idx] == USB_EP_DIR_IN;
	uint32_t slices = bulk_in ? DIV_ROUND_UP(priv->dma_len[ep_idx], USB_EPB_FIFO_DEPTH) : 1U;
	uint32_t slice_cycles =
		k_us_to_cyc_ceil32(bulk_in ? RTS_BULKIN_DMA_SLICE_US : RTS_BULKOUT_DMA_WAIT_US);

	BUILD_ASSERT(USB_EPB_FIFO_DEPTH == USB_EPF_FIFO_DEPTH);

	for (uint32_t slice = 0U; slice < slices; slice++) {
		uint32_t start = k_cycle_get_32();

		/* The wait is bounded by time, a status read takes a different time every run */
		while (true) {
			bool timed_out = (k_cycle_get_32() - start) >= slice_cycles;

			/* The status is read after the last wait as well: the DMA can end in it */
			if (rts_mc_get_int_sts(dev, ep_idx, EP_MC_INT_DMA_DONE)) {
				priv->dma_len[ep_idx] = 0U;
				return;
			}
			if (timed_out) {
				break;
			}
			k_busy_wait(1);
		}
		if (slice + 1U < slices) {
			rts_ep_fifo_flush(dev, ep_idx);
		}
	}

	LOG_ERR("The DMA of endpoint %u did not end", ep_idx);
	priv->dma_len[ep_idx] = 0U;
}

/*
 * Disarm an endpoint and mask its interrupts. A started bulk DMA is waited for before the FIFO
 * is flushed. Mask before clearing status so a status latched in between cannot keep the line
 * asserted; the DMA wait runs with interrupts enabled because the endpoint is masked already.
 */
static void rts_ep_quiesce(const struct device *dev, uint8_t ep_idx)
{
	const struct udc_rts_config *cfg = dev->config;
	struct udc_rts_data *const priv = udc_get_private(dev);
	unsigned int lock_key;

	if (!rts_ep_is_bulk(ep_idx)) {
		uint32_t clr_mask = USB_EP_INT_ALL;
		bool release_intout = false;

		lock_key = irq_lock();
		if (ep_idx == EP0) {
			/* The endpoint is masked here and its status is cleared below */
			sys_clear_bits(cfg->u2mc_ep_base + R_U2MC_EP0_CTL,
				       U_BUF0_EP0_RX_EN | U_BUF0_EP0_TX_EN);
		} else if (ep_idx == EPC || ep_idx == EPD) {
			/* A packet armed but not sent must not go out after the request */
			sys_clear_bits(cfg->u2mc_ep_base + u2mc_reg_offset[ep_idx] +
					       R_EP_U2MC_INTIN_CTL,
				       EP_U_INT_BUF_EN);
		} else if (ep_idx == EPG) {
			/* Keep a received packet's status so the next request can release it */
			release_intout = rts_ep_get_int_sts(dev, EPG, USB_INTOUT_DATAPKT_RECV_INT);
			if (!release_intout) {
				clr_mask &= ~USB_INTOUT_DATAPKT_RECV_INT;
			}
		} else {
			/* No other non-bulk endpoint exists */
		}
		rts_ep_set_int_en(dev, ep_idx, USB_EP_INT_ALL, false);
		rts_ep_clr_int_sts(dev, ep_idx, clr_mask);

		if (release_intout) {
			/* Release the buffered packet last so a later packet keeps its status */
			sys_write32(EPG_EP_OUT_DATA_DONE, cfg->u2sie_ep_base +
								  U2SIE_EPG_REG_OFFSET +
								  R_EPG_U2SIE_INTOUT_MC);
		}
		irq_unlock(lock_key);
		return;
	}

	lock_key = irq_lock();
	rts_mc_set_int_en(dev, ep_idx, u2mc_field_mask[ep_idx], false);
	rts_ep_set_int_en(dev, ep_idx, USB_EP_INT_ALL, false);
	irq_unlock(lock_key);

	if (priv->dma_len[ep_idx] != 0U) {
		rts_bulk_wait_dma(dev, ep_idx);
	}

	lock_key = irq_lock();
	if (ep_dir_table[ep_idx] == USB_EP_DIR_IN) {
		rts_bulkin_disarm(dev, ep_idx);
	}
	rts_ep_fifo_flush(dev, ep_idx);
	rts_mc_clr_int_sts(dev, ep_idx, u2mc_field_mask[ep_idx]);
	if (ep_dir_table[ep_idx] == USB_EP_DIR_OUT) {
		/* Flushed FIFO drops any packet left in it */
		priv->bulkout[rts_bulkout_idx(ep_idx)] = (struct udc_rts_bulkout_param){0};
	}
	rts_ep_clr_int_sts(dev, ep_idx, USB_EP_INT_ALL);
	irq_unlock(lock_key);
}

static void rts_bulkin(const struct device *dev, struct udc_ep_config *const ep_cfg,
		       struct net_buf *buf)
{
	const struct udc_rts_config *cfg = dev->config;
	uint8_t ep_idx = rts_ep_idx(ep_cfg->addr);
	mem_addr_t ep_mc_regs = cfg->u2mc_ep_base + u2mc_reg_offset[ep_idx];

	rts_ep_fifo_flush(dev, ep_idx);

	if (buf->len == 0U) {
		udc_ep_buf_clear_zlp(buf);
		rts_ep_clr_int_sts(dev, ep_idx, USB_BULKIN_TRANS_END_INT);
		sys_set_bits(ep_mc_regs + R_EP_U2MC_BULK_FIFO_CTL, EP_FIFO_VALID);
		rts_ep_set_int_en(dev, ep_idx, USB_BULKIN_TRANS_END_INT, true);
		return;
	}

	rts_write32_mask(FIELD_PREP(EP_MAXPKT_MASK, ep_cfg->mps) | EP_CFG_AUTO_FIFO_VALID,
			 EP_MAXPKT_MASK | EP_CFG_AUTO_FIFO_VALID,
			 ep_mc_regs + R_EP_U2MC_BULK_FIFO_CTL);

	rts_bulk_start_dma(dev, ep_idx, buf->data, buf->len);
}

static void rts_intin(const struct device *dev, struct udc_ep_config *const ep_cfg,
		      struct net_buf *buf)
{
	const struct udc_rts_config *cfg = dev->config;
	uint8_t ep_idx = rts_ep_idx(ep_cfg->addr);
	mem_addr_t ep_mc_regs = cfg->u2mc_ep_base + u2mc_reg_offset[ep_idx];
	uint16_t trans_len = MIN(buf->len, ep_cfg->mps);

	if (trans_len > 0U) {
		memcpy(UINT_TO_POINTER(ep_mc_regs + R_EP_U2MC_INTIN_BUF0),
		       net_buf_pull_mem(buf, trans_len), trans_len);
	} else {
		udc_ep_buf_clear_zlp(buf);
	}

	rts_write32_mask(FIELD_PREP(EP_U_INT_BUF_TX_BC_MASK, trans_len), EP_U_INT_BUF_TX_BC_MASK,
			 ep_mc_regs + R_EP_U2MC_INTIN_BC);

	rts_ep_clr_int_sts(dev, ep_idx, USB_INTIN_DATAPKT_TRANS_INT);

	sys_set_bits(ep_mc_regs + R_EP_U2MC_INTIN_CTL, EP_U_INT_BUF_EN);

	rts_ep_set_int_en(dev, ep_idx, USB_INTIN_DATAPKT_TRANS_INT, true);
}

static void rts_ep0_start_rx(const struct device *dev)
{
	const struct udc_rts_config *cfg = dev->config;
	mem_addr_t ep_mc_regs = cfg->u2mc_ep_base;

	rts_ep_clr_int_sts(dev, EP0, USB_EP0_DATAPKT_RECV_INT);
	sys_write32(U_BUF0_EP0_RX_EN, ep_mc_regs + R_U2MC_EP0_CTL);
	rts_ep_set_int_en(dev, EP0, USB_EP0_DATAPKT_RECV_INT, true);
}

static void rts_ep0_start_tx(const struct device *dev, struct udc_ep_config *const ep_cfg,
			     struct net_buf *buf)
{
	const struct udc_rts_config *cfg = dev->config;
	mem_addr_t ep_mc_regs = cfg->u2mc_ep_base;
	uint16_t trans_len = MIN(ep_cfg->mps, buf->len);

	if (trans_len > 0U) {
		memcpy(UINT_TO_POINTER(ep_mc_regs + R_U2MC_EP0_BUF_BASE),
		       net_buf_pull_mem(buf, trans_len), trans_len);
	} else {
		udc_ep_buf_clear_zlp(buf);
	}

	rts_ep_clr_int_sts(dev, EP0, USB_EP0_DATAPKT_TRANS_INT);
	rts_write32_mask(FIELD_PREP(U2MC_EP0_TX_BC_MASK, trans_len), U2MC_EP0_TX_BC_MASK,
			 ep_mc_regs + R_U2MC_EP0_BC);
	sys_write32(U_BUF0_EP0_TX_EN, ep_mc_regs + R_U2MC_EP0_CTL);
	rts_ep_set_int_en(dev, EP0, USB_EP0_DATAPKT_TRANS_INT, true);
}

static void rts_ep0_send_handshake(const struct device *dev)
{
	const struct udc_rts_config *cfg = dev->config;

	sys_write32(EP0_CSH, cfg->u2sie_ep_base + R_U2SIE_EP0_CTL1);
}

static void rts_usb_handle_suspend(const struct device *dev)
{
	rts_ls_clr_int_sts(dev, USB_LS_SUSPEND_INT);

	if (!udc_is_suspended(dev)) {
		udc_set_suspended(dev, true);
		udc_submit_event(dev, UDC_EVT_SUSPEND, 0);
	}
}

static void rts_usb_handle_resume(const struct device *dev)
{
	rts_ls_clr_int_sts(dev, USB_LS_RESUME_INT);

	if (udc_is_suspended(dev)) {
		udc_set_suspended(dev, false);
		udc_submit_event(dev, UDC_EVT_RESUME, 0);
	}
}

static void rts_usb_handle_sof(const struct device *dev)
{
	struct udc_rts_data *const priv = udc_get_private(dev);

	rts_ls_clr_int_sts(dev, USB_LS_SOF_INT);

	if (priv->reset_pending) {
		priv->reset_pending = false;

		if (!IS_ENABLED(CONFIG_UDC_ENABLE_SOF)) {
			rts_ls_set_int_en(dev, USB_LS_SOF_INT, false);
		}

		udc_submit_event(dev, UDC_EVT_RESET, 0);

		/* Forward cached SETUP if any */
		if (priv->setup_received_pending) {
			priv->setup_received_pending = false;
			k_event_post(&priv->events, BIT(EVT_SETUP));
		}
	}

	udc_submit_sof_event(dev);
}

/* A SETUP or reset after the request was taken has superseded the control transfer */
static bool rts_ctrl_xfer_superseded(const struct device *dev)
{
	struct udc_rts_data *const priv = udc_get_private(dev);

	return priv->reset_pending || k_event_test(&priv->events, BIT(EVT_SETUP)) != 0U;
}

static void rts_handle_ctrl_xfer(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct net_buf *buf;
	struct udc_buf_info *bi;
	unsigned int lock_key;

	buf = udc_buf_peek(cfg);
	if (buf == NULL) {
		return;
	}

	bi = udc_get_buf_info(buf);
	if (bi->setup) {
		/* Just wait for SETUP interrupt */
		return;
	}

	/* EP0 interrupt handlers update the same registers */
	lock_key = irq_lock();
	if (rts_ctrl_xfer_superseded(dev)) {
		irq_unlock(lock_key);
		return;
	}

	if (bi->status) {
		rts_ep_clr_int_sts(dev, EP0, USB_EP0_CTRL_STATUS_INT);
		rts_ep_set_int_en(dev, EP0, USB_EP0_CTRL_STATUS_INT, true);
	} else if (bi->data && USB_EP_DIR_IS_IN(cfg->addr)) {
		rts_ep0_start_tx(dev, cfg, buf);
	} else if (bi->data) {
		rts_ep0_start_rx(dev);
	} else {
		/* Nothing to arm */
	}
	irq_unlock(lock_key);
}

/*
 * Receive the next chunk of a bulk OUT packet, clamped to tailroom and to the current packet in
 * the FIFO so a following short packet is not taken with it.
 */
static void rts_bulkout_receive(const struct device *dev, uint8_t ep_idx, struct net_buf *buf,
				uint16_t bytecnt, uint16_t mps, bool short_pkt)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	uint8_t idx = rts_bulkout_idx(ep_idx);
	/* The first packet ends at a boundary, a split one before it */
	uint16_t pkt_cap = (priv->bulkout[idx].pkt_rem > 0U) ? priv->bulkout[idx].pkt_rem : mps;
	uint16_t recv_len = MIN(MIN(bytecnt, pkt_cap), net_buf_tailroom(buf));

	/* Keep the packet boundary while only part of the packet is read */
	if (bytecnt >= pkt_cap && recv_len > 0U) {
		priv->bulkout[idx].pkt_rem = pkt_cap - recv_len;
	}

	/* Keep status while the FIFO still holds data for the next request */
	if (!short_pkt && recv_len == bytecnt) {
		rts_ep_clr_int_sts(dev, ep_idx, USB_BULKOUT_DATAPKT_RECV_INT);
	}
	/* A fully read short packet ends the transfer */
	if (bytecnt < pkt_cap && recv_len == bytecnt && short_pkt) {
		priv->bulkout[idx].last_short_pkt = true;
	}

	if (recv_len > 0U) {
		/* recv_len is used by the DMA completion */
		rts_bulk_start_dma(dev, ep_idx, net_buf_tail(buf), recv_len);
	} else {
		atomic_set_bit(&priv->xfer_finished, ep2bitmap(USB_EP_DIR_OUT | ep_idx));
		k_event_post(&priv->events, BIT(EVT_XFER_FINISHED));
	}
}

static void rts_prepare_tx(const struct device *dev, struct udc_ep_config *const cfg,
			   struct net_buf *buf)
{
	if ((cfg->attributes & USB_EP_TRANSFER_TYPE_MASK) == USB_EP_TYPE_BULK) {
		rts_bulkin(dev, cfg, buf);
	} else {
		rts_intin(dev, cfg, buf);
	}
}

static void rts_prepare_rx(const struct device *dev, struct udc_ep_config *const cfg,
			   struct net_buf *buf)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	uint8_t ep_idx = rts_ep_idx(cfg->addr);
	uint8_t idx;
	uint16_t mps = cfg->mps;
	uint16_t bytecnt;
	bool short_pkt;

	if (!rts_ep_is_bulk(ep_idx)) {
		rts_ep_set_int_en(dev, ep_idx, USB_INTOUT_DATAPKT_RECV_INT, true);
		return;
	}

	idx = rts_bulkout_idx(ep_idx);
	if (priv->bulkout[idx].last_short_pkt) {
		rts_ep_fifo_flush(dev, ep_idx);
		rts_ep_clr_int_sts(dev, ep_idx,
				   USB_BULKOUT_SHORTPKT_RECV_INT | USB_BULKOUT_DATAPKT_RECV_INT);
		/* The flush drops what the FIFO held, also the rest of a split packet */
		priv->bulkout[idx] = (struct udc_rts_bulkout_param){0};
	}

	/* Clearing SHORTPKT lets the host send the next packet */
	bytecnt = rts_bulkout_fifo_status(dev, ep_idx, &short_pkt);

	/* Wait for an RX interrupt unless unread FIFO data or a short packet can be read now */
	if (!short_pkt && priv->bulkout[idx].pkt_rem == 0U && bytecnt < mps) {
		rts_ep_set_int_en(dev, ep_idx, USB_BULKOUT_DATAPKT_RECV_INT, true);
		return;
	}

	rts_bulkout_receive(dev, ep_idx, buf, bytecnt, mps, short_pkt);
}

static int rts_handle_evt_done(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct net_buf *buf;

	udc_ep_set_busy(cfg, false);

	buf = udc_buf_get(cfg);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	return udc_submit_ep_event(dev, buf, 0);
}

static void rts_handle_xfer_next(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct net_buf *buf;

	if (USB_EP_GET_IDX(cfg->addr) == EP0 || udc_ep_is_busy(cfg) || cfg->stat.halted) {
		return;
	}

	buf = udc_buf_peek(cfg);
	if (buf == NULL) {
		return;
	}

	udc_ep_set_busy(cfg, true);

	if (USB_EP_DIR_IS_OUT(cfg->addr)) {
		rts_prepare_rx(dev, cfg, buf);
	} else {
		rts_prepare_tx(dev, cfg, buf);
	}
}

static ALWAYS_INLINE void rts_thread_handler(const struct device *const dev)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	struct udc_ep_config *ep_cfg;
	uint32_t evt;
	uint32_t eps;
	uint8_t ep;
	int err;

	evt = k_event_wait(&priv->events, UINT32_MAX, false, K_FOREVER);

	udc_lock_internal(dev, K_FOREVER);

	if ((evt & BIT(EVT_XFER_FINISHED)) != 0U) {
		k_event_clear(&priv->events, BIT(EVT_XFER_FINISHED));

		eps = atomic_clear(&priv->xfer_finished);

		while (eps != 0U) {
			ep = bitmap2ep(&eps);
			ep_cfg = udc_get_ep_cfg(dev, ep);

			err = rts_handle_evt_done(dev, ep_cfg);
			if (err != 0) {
				udc_submit_event(dev, UDC_EVT_ERROR, err);
			}

			rts_handle_xfer_next(dev, ep_cfg);
		}
	}

	if ((evt & BIT(EVT_XFER_NEW)) != 0U) {
		k_event_clear(&priv->events, BIT(EVT_XFER_NEW));

		eps = atomic_clear(&priv->xfer_new);

		/* A control read queues data IN and status OUT together; arm data IN first */
		if ((eps & BIT(ep2bitmap(USB_CONTROL_EP_IN))) != 0U) {
			eps &= ~BIT(ep2bitmap(USB_CONTROL_EP_IN));
			rts_handle_ctrl_xfer(dev, udc_get_ep_cfg(dev, USB_CONTROL_EP_IN));
		}

		while (eps != 0U) {
			ep = bitmap2ep(&eps);
			ep_cfg = udc_get_ep_cfg(dev, ep);

			if (USB_EP_GET_IDX(ep) == EP0) {
				rts_handle_ctrl_xfer(dev, ep_cfg);
			} else {
				rts_handle_xfer_next(dev, ep_cfg);
			}
		}
	}

	if ((evt & BIT(EVT_SETUP)) != 0U) {
		struct usb_setup_packet setup;
		bool has_setup;
		unsigned int lock_key = irq_lock();

		/* A reset or disable since the wake-up cancels the SETUP, an ISR may replace it */
		setup = priv->setup_pkt;
		has_setup = (k_event_clear(&priv->events, BIT(EVT_SETUP)) & BIT(EVT_SETUP)) != 0U;
		irq_unlock(lock_key);

		if (has_setup) {
			udc_setup_received(dev, &setup);
		}
	}

	udc_unlock_internal(dev);
}

static void rts_ctrl_handle_setup(const struct device *dev)
{
	const struct udc_rts_config *cfg = dev->config;
	struct udc_rts_data *const priv = udc_get_private(dev);

	/* A new SETUP ends a stall and the previous control transfer */
	sys_clear_bits(cfg->u2sie_ep_base + R_U2SIE_EP0_CTL0, EP0_STALL);
	sys_write32(0U, cfg->u2mc_ep_base + R_U2MC_EP0_CTL);
	/* Mask first so a status latched before the mask cannot keep the interrupt asserted */
	rts_ep_set_int_en(dev, EP0,
			  USB_EP0_DATAPKT_TRANS_INT | USB_EP0_DATAPKT_RECV_INT |
				  USB_EP0_CTRL_STATUS_INT,
			  false);
	rts_ep_clr_int_sts(dev, EP0,
			   USB_EP0_SETUP_PACKET_INT | USB_EP0_DATAPKT_TRANS_INT |
				   USB_EP0_DATAPKT_RECV_INT | USB_EP0_CTRL_STATUS_INT);
	atomic_clear_bit(&priv->xfer_new, ep2bitmap(USB_CONTROL_EP_OUT));
	atomic_clear_bit(&priv->xfer_new, ep2bitmap(USB_CONTROL_EP_IN));
	atomic_clear_bit(&priv->xfer_finished, ep2bitmap(USB_CONTROL_EP_OUT));
	atomic_clear_bit(&priv->xfer_finished, ep2bitmap(USB_CONTROL_EP_IN));

	/* Keep the latest SETUP packet */
	rts_ep0_get_setup_pkt(dev, &priv->setup_pkt);

	if (priv->reset_pending) {
		/* Report SETUP after the pending RESET */
		priv->setup_received_pending = true;
		return;
	}

	k_event_post(&priv->events, BIT(EVT_SETUP));
}

static void rts_ctrl_handle_trans(const struct device *dev)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	struct udc_ep_config *ep_cfg = udc_get_ep_cfg(dev, USB_CONTROL_EP_IN);
	struct net_buf *buf;

	rts_ep_clr_int_sts(dev, EP0, USB_EP0_DATAPKT_TRANS_INT);

	buf = udc_buf_peek(ep_cfg);
	if (buf == NULL || !udc_get_buf_info(buf)->data) {
		/* Nothing to send, a level status left set would raise the interrupt again */
		rts_ep_set_int_en(dev, EP0, USB_EP0_DATAPKT_TRANS_INT, false);
		return;
	}

	/* The first packet was sent by rts_handle_ctrl_xfer() */
	if (buf->len > 0U || udc_ep_buf_has_zlp(buf)) {
		rts_ep0_start_tx(dev, ep_cfg, buf);
		return;
	}

	rts_ep_set_int_en(dev, EP0, USB_EP0_DATAPKT_TRANS_INT, false);
	atomic_set_bit(&priv->xfer_finished, ep2bitmap(USB_CONTROL_EP_IN));
	k_event_post(&priv->events, BIT(EVT_XFER_FINISHED));
}

static void rts_ctrl_handle_recv(const struct device *dev)
{
	const struct udc_rts_config *cfg = dev->config;
	struct udc_rts_data *const priv = udc_get_private(dev);
	struct udc_ep_config *ep_cfg = udc_get_ep_cfg(dev, USB_CONTROL_EP_OUT);
	mem_addr_t ep_mc_regs = cfg->u2mc_ep_base;
	uint16_t transfer_length;
	uint16_t received;
	struct net_buf *buf;

	rts_ep_clr_int_sts(dev, EP0, USB_EP0_DATAPKT_RECV_INT);

	buf = udc_buf_peek(ep_cfg);
	if (buf == NULL || !udc_get_buf_info(buf)->data) {
		/* Nothing takes the packet, mask the interrupt so that it does not fire again */
		rts_ep_set_int_en(dev, EP0, USB_EP0_DATAPKT_RECV_INT, false);
		return;
	}

	/* The byte count is volatile and the buffer holds one packet */
	received = rts_ep0_rx_bc(dev);
	transfer_length = MIN(MIN(received, ep_cfg->mps), net_buf_tailroom(buf));

	if (transfer_length > 0U) {
		net_buf_add_mem(buf, UINT_TO_POINTER(ep_mc_regs + R_U2MC_EP0_BUF_BASE),
				transfer_length);
	}

	if (transfer_length < ep_cfg->mps || net_buf_tailroom(buf) == 0) {
		rts_ep_set_int_en(dev, EP0, USB_EP0_DATAPKT_RECV_INT, false);
		atomic_set_bit(&priv->xfer_finished, ep2bitmap(USB_CONTROL_EP_OUT));
		k_event_post(&priv->events, BIT(EVT_XFER_FINISHED));
	} else {
		rts_ep0_start_rx(dev);
	}
}

static void rts_ctrl_handle_status(const struct device *dev)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	struct net_buf *out_buf = udc_buf_peek(udc_get_ep_cfg(dev, USB_CONTROL_EP_OUT));
	struct net_buf *in_buf = udc_buf_peek(udc_get_ep_cfg(dev, USB_CONTROL_EP_IN));
	uint8_t ep;

	if (out_buf != NULL && udc_get_buf_info(out_buf)->status) {
		ep = USB_CONTROL_EP_OUT;
		/* Host ended a control read early: stop sending the remaining data */
		if (in_buf != NULL && udc_get_buf_info(in_buf)->data &&
		    rts_ep_get_int_en(dev, EP0, USB_EP0_DATAPKT_TRANS_INT)) {
			rts_ep0_stop_tx(dev);
			atomic_set_bit(&priv->xfer_finished, ep2bitmap(USB_CONTROL_EP_IN));
		}
	} else if (in_buf != NULL && udc_get_buf_info(in_buf)->status) {
		ep = USB_CONTROL_EP_IN;
	} else {
		/* No status stage is waiting for the handshake */
		rts_ep_set_int_en(dev, EP0, USB_EP0_CTRL_STATUS_INT, false);
		rts_ep_clr_int_sts(dev, EP0, USB_EP0_CTRL_STATUS_INT);
		return;
	}

	/* Stop the transmitter before the handshake */
	rts_ep0_send_handshake(dev);
	rts_ep_set_int_en(dev, EP0, USB_EP0_CTRL_STATUS_INT, false);
	rts_ep_clr_int_sts(dev, EP0, USB_EP0_CTRL_STATUS_INT);
	atomic_set_bit(&priv->xfer_finished, ep2bitmap(ep));
	k_event_post(&priv->events, BIT(EVT_XFER_FINISHED));
}

static void rts_bulk_handle_recv(const struct device *dev, uint8_t ep_idx)
{
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, USB_EP_DIR_OUT | ep_idx);
	struct net_buf *buf;
	uint16_t mps = cfg->mps;
	uint16_t bytecnt;
	bool short_pkt;

	/* Leave status set; rts_prepare_rx() reads the packet for the next request */
	rts_ep_set_int_en(dev, ep_idx, USB_BULKOUT_DATAPKT_RECV_INT, false);

	buf = udc_buf_peek(cfg);
	if (buf == NULL) {
		return;
	}

	bytecnt = rts_bulkout_fifo_status(dev, ep_idx, &short_pkt);

	rts_bulkout_receive(dev, ep_idx, buf, bytecnt, mps, short_pkt);
}

static void rts_bulkout_handle_done(const struct device *dev, uint8_t ep_idx)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, USB_EP_DIR_OUT | ep_idx);
	struct net_buf *buf;
	uint16_t recv_len = priv->dma_len[ep_idx];

	priv->dma_len[ep_idx] = 0U;
	rts_mc_clr_int_sts(dev, ep_idx, EP_MC_INT_DMA_DONE);
	rts_mc_set_int_en(dev, ep_idx, EP_MC_INT_DMA_DONE, false);

	buf = udc_buf_peek(cfg);
	if (buf == NULL) {
		/* The request was taken away, the completion has nothing to finish */
		return;
	}

	sys_cache_data_invd_range(net_buf_tail(buf), recv_len);
	net_buf_add(buf, recv_len);

	/* Continue if there is room, no short packet ended it and the next address is aligned */
	if (net_buf_tailroom(buf) > 0U && !priv->bulkout[rts_bulkout_idx(ep_idx)].last_short_pkt &&
	    IS_ALIGNED(net_buf_tail(buf), RTS_BULKOUT_DMA_ALIGN)) {
		rts_prepare_rx(dev, cfg, buf);
	} else {
		atomic_set_bit(&priv->xfer_finished, ep2bitmap(USB_EP_DIR_OUT | ep_idx));
		k_event_post(&priv->events, BIT(EVT_XFER_FINISHED));
	}
}

static void rts_bulk_handle_transzlp(const struct device *dev, uint8_t ep_idx)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, USB_EP_DIR_IN | ep_idx);

	rts_ep_clr_int_sts(dev, ep_idx, USB_BULKIN_TRANS_END_INT);
	rts_ep_set_int_en(dev, ep_idx, USB_BULKIN_TRANS_END_INT, false);

	if (udc_buf_peek(cfg) == NULL) {
		/* The request was taken away; do not complete the next one */
		return;
	}

	atomic_set_bit(&priv->xfer_finished, ep2bitmap(USB_EP_DIR_IN | ep_idx));
	k_event_post(&priv->events, BIT(EVT_XFER_FINISHED));
}

static void rts_bulkin_handle_dmadone(const struct device *dev, uint8_t ep_idx)
{
	struct udc_rts_data *const priv = udc_get_private(dev);

	priv->dma_len[ep_idx] = 0U;
	rts_mc_clr_int_sts(dev, ep_idx, EP_MC_INT_DMA_DONE);
	rts_mc_set_int_en(dev, ep_idx, EP_MC_INT_DMA_DONE, false);
	rts_mc_set_int_en(dev, ep_idx, EP_MC_INT_SIE_DONE, true);
}

static void rts_bulkin_handle_siedone(const struct device *dev, uint8_t ep_idx)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, USB_EP_DIR_IN | ep_idx);
	struct net_buf *buf = udc_buf_peek(cfg);

	rts_mc_clr_int_sts(dev, ep_idx, EP_MC_INT_SIE_DONE);

	rts_bulkin_disarm(dev, ep_idx);

	rts_mc_set_int_en(dev, ep_idx, EP_MC_INT_SIE_DONE, false);

	if (buf == NULL) {
		/* The request was taken away; do not complete the next one */
		return;
	}

	/* The payload went out through DMA */
	net_buf_pull(buf, buf->len);
	if (udc_ep_buf_has_zlp(buf)) {
		/* Terminate the transfer with a ZLP */
		rts_bulkin(dev, cfg, buf);
		return;
	}

	atomic_set_bit(&priv->xfer_finished, ep2bitmap(USB_EP_DIR_IN | ep_idx));
	k_event_post(&priv->events, BIT(EVT_XFER_FINISHED));
}

static void rts_int_handle_trans(const struct device *dev, uint8_t ep_idx)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, USB_EP_DIR_IN | ep_idx);
	struct net_buf *buf = udc_buf_peek(cfg);

	rts_ep_clr_int_sts(dev, ep_idx, USB_INTIN_DATAPKT_TRANS_INT);
	rts_ep_set_int_en(dev, ep_idx, USB_INTIN_DATAPKT_TRANS_INT, false);

	if (buf == NULL) {
		return;
	}

	/* The first packet was sent by rts_prepare_tx() */
	if (buf->len > 0U || udc_ep_buf_has_zlp(buf)) {
		rts_intin(dev, cfg, buf);
		return;
	}

	atomic_set_bit(&priv->xfer_finished, ep2bitmap(USB_EP_DIR_IN | ep_idx));
	k_event_post(&priv->events, BIT(EVT_XFER_FINISHED));
}

/* EPG is the only interrupt OUT endpoint */
static void rts_int_handle_recv(const struct device *dev)
{
	const struct udc_rts_config *cfg = dev->config;
	mem_addr_t epg_regs = cfg->u2sie_ep_base + U2SIE_EPG_REG_OFFSET;
	struct udc_ep_config *ep_cfg = udc_get_ep_cfg(dev, USB_EP_DIR_OUT | EPG);
	struct net_buf *buf = udc_buf_peek(ep_cfg);
	uint16_t recv_len;
	uint16_t received;

	if (buf == NULL) {
		/* Keep the packet until a buffer is queued, rts_prepare_rx() enables this again */
		rts_ep_set_int_en(dev, EPG, USB_INTOUT_DATAPKT_RECV_INT, false);
		return;
	}

	/* The byte count is volatile, read it once */
	received = rts_intout_rx_bc(dev);
	recv_len = MIN(MIN(received, ep_cfg->mps), net_buf_tailroom(buf));
	if (received > recv_len) {
		LOG_WRN("Interrupt OUT packet of %u bytes does not fit, %u bytes taken", received,
			recv_len);
	}

	if (recv_len > 0U) {
		net_buf_add_mem(buf, UINT_TO_POINTER(epg_regs + R_EPG_U2SIE_INTOUT_BUF0), recv_len);
	}

	rts_ep_clr_int_sts(dev, EPG, USB_INTOUT_DATAPKT_RECV_INT);

	sys_write32(EPG_EP_OUT_DATA_DONE, epg_regs + R_EPG_U2SIE_INTOUT_MC);

	/* A short packet or full buffer ends the transfer */
	if (recv_len < ep_cfg->mps || net_buf_tailroom(buf) == 0) {
		struct udc_rts_data *const priv = udc_get_private(dev);

		rts_ep_set_int_en(dev, EPG, USB_INTOUT_DATAPKT_RECV_INT, false);
		atomic_set_bit(&priv->xfer_finished, ep2bitmap(USB_EP_DIR_OUT | EPG));
		k_event_post(&priv->events, BIT(EVT_XFER_FINISHED));
	}
}

static void rts_handle_ep0_irqs(const struct device *dev)
{
	if (rts_ep_get_int_en(dev, EP0, USB_EP0_SETUP_PACKET_INT) &&
	    rts_ep_get_int_sts(dev, EP0, USB_EP0_SETUP_PACKET_INT)) {
		rts_ctrl_handle_setup(dev);
	}

	if (rts_ep_get_int_en(dev, EP0, USB_EP0_DATAPKT_TRANS_INT) &&
	    rts_ep_get_int_sts(dev, EP0, USB_EP0_DATAPKT_TRANS_INT)) {
		rts_ctrl_handle_trans(dev);
	}

	if (rts_ep_get_int_en(dev, EP0, USB_EP0_DATAPKT_RECV_INT) &&
	    rts_ep_get_int_sts(dev, EP0, USB_EP0_DATAPKT_RECV_INT)) {
		rts_ctrl_handle_recv(dev);
	}

	if (rts_ep_get_int_en(dev, EP0, USB_EP0_CTRL_STATUS_INT) &&
	    rts_ep_get_int_sts(dev, EP0, USB_EP0_CTRL_STATUS_INT)) {
		rts_ctrl_handle_status(dev);
	}
}

static void rts_handle_epx_irqs(const struct device *dev)
{
	if (rts_ep_get_int_en(dev, EPA, USB_BULKOUT_DATAPKT_RECV_INT) &&
	    rts_ep_get_int_sts(dev, EPA, USB_BULKOUT_DATAPKT_RECV_INT)) {
		rts_bulk_handle_recv(dev, EPA);
	}

	if (rts_ep_get_int_en(dev, EPB, USB_BULKIN_TRANS_END_INT) &&
	    rts_ep_get_int_sts(dev, EPB, USB_BULKIN_TRANS_END_INT)) {
		rts_bulk_handle_transzlp(dev, EPB);
	}

	if (rts_ep_get_int_en(dev, EPE, USB_BULKOUT_DATAPKT_RECV_INT) &&
	    rts_ep_get_int_sts(dev, EPE, USB_BULKOUT_DATAPKT_RECV_INT)) {
		rts_bulk_handle_recv(dev, EPE);
	}

	if (rts_ep_get_int_en(dev, EPF, USB_BULKIN_TRANS_END_INT) &&
	    rts_ep_get_int_sts(dev, EPF, USB_BULKIN_TRANS_END_INT)) {
		rts_bulk_handle_transzlp(dev, EPF);
	}

	if (rts_ep_get_int_en(dev, EPC, USB_INTIN_DATAPKT_TRANS_INT) &&
	    rts_ep_get_int_sts(dev, EPC, USB_INTIN_DATAPKT_TRANS_INT)) {
		rts_int_handle_trans(dev, EPC);
	}

	if (rts_ep_get_int_en(dev, EPD, USB_INTIN_DATAPKT_TRANS_INT) &&
	    rts_ep_get_int_sts(dev, EPD, USB_INTIN_DATAPKT_TRANS_INT)) {
		rts_int_handle_trans(dev, EPD);
	}

	if (rts_ep_get_int_en(dev, EPG, USB_INTOUT_DATAPKT_RECV_INT) &&
	    rts_ep_get_int_sts(dev, EPG, USB_INTOUT_DATAPKT_RECV_INT)) {
		rts_int_handle_recv(dev);
	}
}

static void rts_handle_ls_irqs(const struct device *dev)
{
	const struct udc_rts_config *cfg = dev->config;
	mem_addr_t usb_regs = cfg->u2sie_sys_base;
	/* Evaluated once, so an interrupt armed by a handler waits for the next pass */
	uint32_t pending = sys_read32(usb_regs + R_U2SIE_SYS_IRQ_EN) &
			   sys_read32(usb_regs + R_U2SIE_SYS_IRQ_STATUS) & USB_LS_INT_MASK;

	/*
	 * Handle suspend/resume first so a reset in the same pass has the last word on the
	 * suspended state; the reset is reported on the first SOF after it.
	 */
	if ((pending & USB_LS_SUSPEND_INT) != 0U) {
		rts_usb_handle_suspend(dev);
	}

	if ((pending & USB_LS_RESUME_INT) != 0U) {
		rts_usb_handle_resume(dev);
	}

	if ((pending & USB_LS_PORT_RST_INT) != 0U) {
		rts_usb_handle_rst(dev);
	} else if ((pending & USB_LS_SOF_INT) != 0U) {
		rts_usb_handle_sof(dev);
	} else {
		/* Suspend and resume were handled above, no other link event applies */
	}
}

static void rts_usb_dc_isr(const struct device *dev)
{
	rts_handle_ls_irqs(dev);
	rts_handle_ep0_irqs(dev);
	rts_handle_epx_irqs(dev);
}

static void rts_usb_dc_isr_mc(const struct device *dev)
{
	if (rts_mc_get_int_en(dev, EPA, EP_MC_INT_DMA_DONE) &&
	    rts_mc_get_int_sts(dev, EPA, EP_MC_INT_DMA_DONE)) {
		rts_bulkout_handle_done(dev, EPA);
	}

	if (rts_mc_get_int_en(dev, EPE, EP_MC_INT_DMA_DONE) &&
	    rts_mc_get_int_sts(dev, EPE, EP_MC_INT_DMA_DONE)) {
		rts_bulkout_handle_done(dev, EPE);
	}

	if (rts_mc_get_int_en(dev, EPB, EP_MC_INT_DMA_DONE) &&
	    rts_mc_get_int_sts(dev, EPB, EP_MC_INT_DMA_DONE)) {
		rts_bulkin_handle_dmadone(dev, EPB);
	}

	if (rts_mc_get_int_en(dev, EPF, EP_MC_INT_DMA_DONE) &&
	    rts_mc_get_int_sts(dev, EPF, EP_MC_INT_DMA_DONE)) {
		rts_bulkin_handle_dmadone(dev, EPF);
	}

	if (rts_mc_get_int_en(dev, EPB, EP_MC_INT_SIE_DONE) &&
	    rts_mc_get_int_sts(dev, EPB, EP_MC_INT_SIE_DONE)) {
		rts_bulkin_handle_siedone(dev, EPB);
	}

	if (rts_mc_get_int_en(dev, EPF, EP_MC_INT_SIE_DONE) &&
	    rts_mc_get_int_sts(dev, EPF, EP_MC_INT_SIE_DONE)) {
		rts_bulkin_handle_siedone(dev, EPF);
	}
}

static void rts_sched_xfer_new(const struct device *dev, uint8_t ep)
{
	struct udc_rts_data *const priv = udc_get_private(dev);

	atomic_set_bit(&priv->xfer_new, ep2bitmap(ep));
	k_event_post(&priv->events, BIT(EVT_XFER_NEW));
}

static int udc_rts_ep_enqueue(const struct device *dev, struct udc_ep_config *const cfg,
			      struct net_buf *const buf)
{
	struct udc_buf_info *bi = udc_get_buf_info(buf);

	LOG_DBG("Enqueue ep 0x%02x, buf %p", cfg->addr, buf);

	/* Bulk OUT DMA needs a 32-byte aligned start address (RM 3.9.3.3) */
	if (USB_EP_DIR_IS_OUT(cfg->addr) && rts_ep_is_bulk(USB_EP_GET_IDX(cfg->addr)) &&
	    !IS_ALIGNED(net_buf_tail(buf), RTS_BULKOUT_DMA_ALIGN)) {
		return -EINVAL;
	}

	udc_buf_put(cfg, buf);

	if (USB_EP_GET_IDX(cfg->addr) == EP0 && bi->setup) {
		return 0;
	}

	if (!cfg->stat.halted) {
		rts_sched_xfer_new(dev, cfg->addr);
	}

	return 0;
}

static int udc_rts_ep_dequeue(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	uint8_t ep_idx = rts_ep_idx(cfg->addr);
	int bit = ep2bitmap(cfg->addr);

	LOG_DBG("Dequeue ep 0x%02x", cfg->addr);

	/* Mask the interrupts of the endpoint and drop what it holds before the requests go */
	if (ep_idx != EP0) {
		rts_ep_quiesce(dev, ep_idx);
	} else {
		struct net_buf *buf = udc_buf_peek(cfg);
		unsigned int lock_key = irq_lock();

		/* The SETUP interrupt stays enabled, only the stage that is cancelled is stopped */
		if (buf != NULL && udc_get_buf_info(buf)->status) {
			rts_ep_set_int_en(dev, EP0, USB_EP0_CTRL_STATUS_INT, false);
			rts_ep_clr_int_sts(dev, EP0, USB_EP0_CTRL_STATUS_INT);
		}
		if (USB_EP_DIR_IS_OUT(cfg->addr)) {
			rts_ep0_stop_rx(dev);
		} else {
			rts_ep0_stop_tx(dev);
		}
		irq_unlock(lock_key);
	}

	atomic_clear_bit(&priv->xfer_new, bit);
	atomic_clear_bit(&priv->xfer_finished, bit);
	udc_ep_set_busy(cfg, false);

	/* The callback runs with interrupts enabled while the driver lock is held */
	udc_ep_cancel_queued(dev, cfg);

	return 0;
}

static int udc_rts_ep_enable(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	const struct udc_rts_config *udc_cfg = dev->config;
	uint8_t ep_idx = rts_ep_idx(cfg->addr);
	mem_addr_t ep_regs = udc_cfg->u2sie_ep_base;
	mem_addr_t ep_mc_regs = udc_cfg->u2mc_ep_base;
	uint32_t ctl_val = 0U;

	LOG_DBG("Enable ep 0x%02x", cfg->addr);

	switch (cfg->attributes & USB_EP_TRANSFER_TYPE_MASK) {
	case USB_EP_TYPE_CONTROL:
		/* Clear a stall left over from before the endpoint was disabled. */
		rts_write32_mask(EP0_RESET, EP0_RESET | EP0_STALL, ep_regs + R_U2SIE_EP0_CTL0);
		rts_write32_mask(FIELD_PREP(EP0_MAXPKT_MASK, USB_EP0_MPS), EP0_MAXPKT_MASK,
				 ep_regs + R_U2SIE_EP0_MAXPKT);
		/*
		 * Clear the reset value 1: it NAKs OUT packets while EP0 SHORTPKT status is set,
		 * which the OUT stage does not need.
		 */
		sys_clear_bits(ep_regs + R_U2SIE_EP0_CFG, EP0_NAKOUT_MODE);
		rts_ep_clr_int_sts(dev, EP0, USB_EP0_INT_MASK);
		rts_write32_mask(USB_EP0_SETUP_PACKET_INT, USB_EP0_INT_MASK,
				 ep_regs + R_U2SIE_EP0_IRQ_EN);
		break;
	case USB_EP_TYPE_BULK:
		rts_ep_fifo_flush(dev, ep_idx);
		sys_set_bits(ep_mc_regs + u2mc_reg_offset[ep_idx] + R_EP_U2MC_BULK_FIFO_MODE,
			     EP_FIFO_EN);
		if (ep_dir_table[ep_idx] == USB_EP_DIR_OUT) {
			priv->bulkout[rts_bulkout_idx(ep_idx)] = (struct udc_rts_bulkout_param){0};
		}
		__fallthrough;
	case USB_EP_TYPE_INTERRUPT:
		ep_regs += U2SIE_EP_REG_INTERVAL * ep_idx + R_EP_U2SIE_CTL;
		if (ep_dir_table[ep_idx] == USB_EP_DIR_OUT) {
			/* OUT endpoints (bulk OUT and EPG) keep EP_NAKOUT_MODE set */
			ctl_val |= EP_NAKOUT_MODE;
		}
		ctl_val |= FIELD_PREP(EP_EPNUM_MASK, ep_idx) |
			   FIELD_PREP(EP_MAXPKT_MASK, udc_mps_ep_size(cfg)) |
			   FIELD_PREP(EP_FORCE_TOGGLE, USB_EP_DATA_ID_DATA0) | EP_EN;
		rts_ep_clr_int_sts(dev, ep_idx, USB_EP_INT_ALL);
		rts_write32_mask(ctl_val,
				 EP_EPNUM_MASK | EP_MAXPKT_MASK | EP_NAKOUT_MODE | EP_FORCE_TOGGLE |
					 EP_STALL | EP_EN,
				 ep_regs);
		sys_set_bits(ep_regs, EP_RESET);
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int udc_rts_ep_disable(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_rts_data *const priv = udc_get_private(dev);
	const struct udc_rts_config *udc_cfg = dev->config;
	mem_addr_t ep_regs = udc_cfg->u2sie_ep_base;
	uint8_t ep_idx = rts_ep_idx(cfg->addr);
	int ep_bit = ep2bitmap(cfg->addr);
	unsigned int lock_key;

	LOG_DBG("Disable ep 0x%02x", cfg->addr);

	/* A started DMA is waited for and the FIFO is flushed before the endpoint goes down */
	rts_ep_quiesce(dev, ep_idx);

	lock_key = irq_lock();

	/* The thread must not arm an endpoint that is being taken down */
	atomic_clear_bit(&priv->xfer_new, ep_bit);
	atomic_clear_bit(&priv->xfer_finished, ep_bit);

	/* EP0 has no EP_EN bit, offset 0 of its block is the EP0 interrupt enable register */
	if (ep_idx != EP0) {
		sys_clear_bits(ep_regs + ep_idx * U2SIE_EP_REG_INTERVAL + R_EP_U2SIE_CTL, EP_EN);
	}

	/*
	 * Mirror the FIFO enable from ep_enable; rts_ep_quiesce() leaves it alone because it
	 * also runs for endpoints that stay enabled.
	 */
	if (rts_ep_is_bulk(ep_idx)) {
		sys_clear_bits(udc_cfg->u2mc_ep_base + u2mc_reg_offset[ep_idx] +
				       R_EP_U2MC_BULK_FIFO_MODE,
			       EP_FIFO_EN);
	}

	irq_unlock(lock_key);

	udc_ep_set_busy(cfg, false);

	return 0;
}

static int udc_rts_ep_set_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	uint8_t ep_idx = rts_ep_idx(cfg->addr);
	const struct udc_rts_config *udc_cfg = dev->config;
	mem_addr_t ep_regs = udc_cfg->u2sie_ep_base;

	LOG_DBG("Set halt ep 0x%02x", cfg->addr);

	if (ep_idx == EP0) {
		sys_set_bits(ep_regs + R_U2SIE_EP0_CTL0, EP0_STALL);
	} else {
		sys_set_bits(ep_regs + U2SIE_EP_REG_INTERVAL * ep_idx + R_EP_U2SIE_CTL, EP_STALL);
		cfg->stat.halted = true;
	}

	return 0;
}

static int udc_rts_ep_clear_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	uint8_t ep_idx = rts_ep_idx(cfg->addr);
	const struct udc_rts_config *udc_cfg = dev->config;
	mem_addr_t ep_regs = udc_cfg->u2sie_ep_base;

	LOG_DBG("Clear halt ep 0x%02x", cfg->addr);

	if (ep_idx == EP0) {
		/* Only clear the stall; each EP0 stage clears its own status before arming */
		sys_clear_bits(ep_regs + R_U2SIE_EP0_CTL0, EP0_STALL);
	} else {
		/*
		 * Quiesce bulk endpoints and interrupt OUT to drop an in-flight transfer and its
		 * buffered packet. Interrupt IN is left alone: its packet is already in hardware
		 * and its completion status must stay.
		 */
		if (rts_ep_is_bulk(ep_idx) || ep_idx == EPG) {
			rts_ep_quiesce(dev, ep_idx);
			udc_ep_set_busy(cfg, false);
		}

		rts_write32_mask(FIELD_PREP(EP_FORCE_TOGGLE, USB_EP_DATA_ID_DATA0),
				 EP_FORCE_TOGGLE | EP_STALL,
				 ep_regs + U2SIE_EP_REG_INTERVAL * ep_idx + R_EP_U2SIE_CTL);
	}

	cfg->stat.halted = false;

	/* Resume queued transfers; a control stall ends with the next SETUP */
	if (ep_idx != EP0 && udc_buf_peek(cfg) != NULL) {
		rts_sched_xfer_new(dev, cfg->addr);
	}

	return 0;
}

static int udc_rts_set_address(const struct device *dev, const uint8_t addr)
{
	const struct udc_rts_config *config = dev->config;
	mem_addr_t addr_reg = config->u2sie_sys_base + R_U2SIE_SYS_ADDR;

	LOG_DBG("Set new address %u for %s", addr, dev->name);

	if (addr > DEVADDR_MAX) {
		return -EINVAL;
	}

	/* Hardware loads the address on the status stage ACK with FORCE clear */
	rts_write32_mask(addr, U2SIE_SYS_ADDR_SET_MASK, addr_reg);

	return 0;
}

/* How long CFG_FORCE_FW_REMOTE_WAKEUP stays set, see udc_rts_host_wakeup() */
#define REMOTE_WAKEUP_PULSE_US 2U

static int udc_rts_host_wakeup(const struct device *dev)
{
	const struct udc_rts_config *config = dev->config;
	mem_addr_t ctrl_reg = config->u2sie_sys_base + R_U2SIE_SYS_CTRL;

	LOG_DBG("Remote wakeup from %s", dev->name);

	/* The bit is a sampled level, not latched; hold it briefly before clearing */
	sys_set_bits(ctrl_reg, CFG_FORCE_FW_REMOTE_WAKEUP);
	k_busy_wait(REMOTE_WAKEUP_PULSE_US);
	sys_clear_bits(ctrl_reg, CFG_FORCE_FW_REMOTE_WAKEUP);
	return 0;
}

static enum udc_bus_speed udc_rts_device_speed(const struct device *dev)
{
	const struct udc_rts_config *config = dev->config;
	mem_addr_t sys_regs = config->u2sie_sys_base;

	return (sys_read32(sys_regs + R_U2SIE_SYS_CTRL) & MODE_HS) != 0U ? UDC_BUS_SPEED_HS
									 : UDC_BUS_SPEED_FS;
}

static int udc_rts_enable(const struct device *dev)
{
	const struct udc_rts_config *config = dev->config;
	mem_addr_t sys_regs = config->u2sie_sys_base;

	LOG_DBG("Enable device %s", dev->name);

	/* Drop link events latched before this connect */
	rts_ls_clr_int_sts(dev, USB_LS_INT_MASK);

	if (udc_caps(dev).hs) {
		sys_set_bits(sys_regs + R_U2SIE_SYS_CTRL, CONNECT_EN);
	} else {
		sys_set_bits(sys_regs + R_U2SIE_SYS_UTMI_CTRL, FORCE_FS);
		sys_set_bits(sys_regs + R_U2SIE_SYS_CTRL, CONNECT_EN | CFG_FORCE_FS_JMP_SPD_NEG_FS);
	}

	config->irq_enable_func(dev);

	return 0;
}

static int udc_rts_disable(const struct device *dev)
{
	const struct udc_rts_config *config = dev->config;
	struct udc_rts_data *const priv = udc_get_private(dev);
	mem_addr_t sys_regs = config->u2sie_sys_base;

	LOG_DBG("Disable device %s", dev->name);

	/* Mask interrupts so nothing latched by the disconnect reaches the stack */
	config->irq_disable_func(dev);

	sys_clear_bits(sys_regs + R_U2SIE_SYS_CTRL, CONNECT_EN | CFG_FORCE_FS_JMP_SPD_NEG_FS);
	sys_clear_bits(sys_regs + R_U2SIE_SYS_UTMI_CTRL, FORCE_FS);

	/* Clear state from the session that ended */
	priv->reset_pending = false;
	priv->setup_received_pending = false;
	atomic_clear(&priv->xfer_new);
	atomic_clear(&priv->xfer_finished);
	k_event_clear(&priv->events, BIT(EVT_XFER_NEW) | BIT(EVT_XFER_FINISHED) | BIT(EVT_SETUP));
	if (!IS_ENABLED(CONFIG_UDC_ENABLE_SOF)) {
		rts_ls_set_int_en(dev, USB_LS_SOF_INT, false);
	}
	rts_ls_clr_int_sts(dev, USB_LS_INT_MASK);
	/* EP0 stays enabled; stop a data stage from the old session */
	rts_ep0_stop_rx(dev);
	rts_ep0_stop_tx(dev);
	/* Do not complete the old status stage and drop a latched SETUP */
	rts_ep_set_int_en(dev, EP0, USB_EP0_CTRL_STATUS_INT, false);
	rts_ep_clr_int_sts(dev, EP0, USB_EP0_INT_MASK);

	/* Quiesce endpoints still enabled in case the caller skipped ep_disable */
	for (uint8_t idx = EPA; idx < MAX_NUM_EP; idx++) {
		struct udc_ep_config *ep_cfg = udc_get_ep_cfg(dev, ep_dir_table[idx] | idx);

		if (ep_cfg != NULL && ep_cfg->stat.enabled) {
			rts_ep_quiesce(dev, idx);
		}
	}
	memset(priv->dma_len, 0, sizeof(priv->dma_len));

	if (udc_is_suspended(dev)) {
		udc_set_suspended(dev, false);
	}

	return 0;
}

static int udc_rts_init(const struct device *dev)
{
	const struct udc_rts_config *config = dev->config;
	mem_addr_t ana_regs = config->usb2_ana_base;
	mem_addr_t sys_regs = config->u2sie_sys_base;
	int ret;

	(void)udc_rts_disable(dev);

	/* A new session starts without a device address */
	(void)udc_rts_set_address(dev, 0);

	ret = syscon_update_bits(config->syscon_sys, R_AL_PG_CNT0, PG_POW1_ON_T_MASK,
				 FIELD_PREP(PG_POW1_ON_T_MASK, PG_POW1_ON_T_VAL));
	if (ret != 0) {
		LOG_ERR("Failed to configure power gating counter");
		return ret;
	}
	rts_write32_mask(FIELD_PREP(REG_SEN_NORM_MASK, REG_SEN_NORM_VAL), REG_SEN_NORM_MASK,
			 ana_regs + R_USB2_CTL_CFG2);
	rts_write32_mask(FIELD_PREP(REG_SRC_0_MASK, REG_SRC_0_VAL), REG_SRC_0_MASK,
			 ana_regs + R_USB2_ANA_CFG7);
	rts_write32_mask(FIELD_PREP(REG_ADJR_MASK, REG_ADJR_VAL) |
				 FIELD_PREP(REG_AUTO_K, REG_AUTO_K_VAL),
			 REG_ADJR_MASK | REG_AUTO_K, ana_regs + R_USB2_ANA_CFG0);
	rts_write32_mask(FIELD_PREP(REG_SH_0_MASK, REG_SH_0_VAL), REG_SH_0_MASK,
			 ana_regs + R_USB2_ANA_CFG6);

	ret = udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT, USB_EP_TYPE_CONTROL, USB_EP0_MPS, 0);
	if (ret != 0) {
		LOG_ERR("Failed to enable control endpoint");
		return ret;
	}

	ret = udc_ep_enable_internal(dev, USB_CONTROL_EP_IN, USB_EP_TYPE_CONTROL, USB_EP0_MPS, 0);
	if (ret != 0) {
		LOG_ERR("Failed to enable control endpoint");
		if (udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT) != 0) {
			LOG_ERR("Failed to disable control endpoint");
		}
		return ret;
	}

	/* Program link interrupts only after nothing can fail */
	sys_write32(USB_LS_INT_MASK, sys_regs + R_U2SIE_SYS_IRQ_STATUS);

	rts_write32_mask(IF_ENABLED(CONFIG_UDC_ENABLE_SOF, (USB_LS_SOF_INT |)) USB_LS_SUSPEND_INT |
							   USB_LS_PORT_RST_INT | USB_LS_RESUME_INT,
				    USB_LS_INT_MASK, sys_regs + R_U2SIE_SYS_IRQ_EN);

	return 0;
}

static int udc_rts_shutdown(const struct device *dev)
{
	const struct udc_rts_config *config = dev->config;
	int ret = 0;
	int err;

	config->irq_disable_func(dev);

	rts_ls_set_int_en(dev, USB_LS_INT_MASK, false);
	rts_ls_clr_int_sts(dev, USB_LS_INT_MASK);

	/* Try both endpoints; udc_shutdown() clears initialized state anyway */
	err = udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT);
	if (err != 0) {
		LOG_ERR("Failed to disable control endpoint");
		ret = err;
	}

	err = udc_ep_disable_internal(dev, USB_CONTROL_EP_IN);
	if (err != 0) {
		LOG_ERR("Failed to disable control endpoint");
		ret = (ret != 0) ? ret : err;
	}

	return ret;
}

static int rts_init_ep_cfg_out(const struct device *dev)
{
	const struct udc_rts_config *config = dev->config;
	struct udc_data *data = dev->data;
	int err;

	for (int i = 0, n = 0; i < MAX_NUM_EP; i++) {
		if (i == EP0) {
			config->ep_cfg_out[n].caps.control = 1;
			config->ep_cfg_out[n].caps.mps = USB_EP0_MPS;
		} else if (ep_dir_table[i] != USB_EP_DIR_OUT) {
			continue;
		} else if (i == EPG) {
			config->ep_cfg_out[n].caps.interrupt = 1;
			config->ep_cfg_out[n].caps.mps =
				data->caps.hs ? USB_INT_EPG_MPS_HS : USB_INT_EPG_MPS_FS;
		} else {
			config->ep_cfg_out[n].caps.bulk = 1;
			config->ep_cfg_out[n].caps.mps =
				data->caps.hs ? USB_BULK_MPS_HS : USB_BULK_MPS_FS;
		}
		config->ep_cfg_out[n].caps.out = 1;
		config->ep_cfg_out[n].caps.in = 0;
		config->ep_cfg_out[n].addr = USB_EP_DIR_OUT | i;
		err = udc_register_ep(dev, &config->ep_cfg_out[n]);
		if (err != 0) {
			LOG_ERR("Failed to register endpoint");
			return err;
		}
		n += 1;
	}

	return 0;
}

static int rts_init_ep_cfg_in(const struct device *dev)
{
	const struct udc_rts_config *config = dev->config;
	struct udc_data *data = dev->data;
	int err;

	for (int i = 0, n = 0; i < MAX_NUM_EP; i++) {
		if (i == EP0) {
			config->ep_cfg_in[n].caps.control = 1;
			config->ep_cfg_in[n].caps.mps = USB_EP0_MPS;
		} else if (ep_dir_table[i] != USB_EP_DIR_IN) {
			continue;
		} else if ((i == EPC) || (i == EPD)) {
			config->ep_cfg_in[n].caps.interrupt = 1;
			config->ep_cfg_in[n].caps.mps =
				(i == EPD)
					? USB_INT_EPD_MPS
					: (data->caps.hs ? USB_INT_EPC_MPS_HS : USB_INT_EPC_MPS_FS);
		} else {
			config->ep_cfg_in[n].caps.bulk = 1;
			config->ep_cfg_in[n].caps.mps =
				data->caps.hs ? USB_BULK_MPS_HS : USB_BULK_MPS_FS;
		}
		config->ep_cfg_in[n].caps.out = 0;
		config->ep_cfg_in[n].caps.in = 1;
		config->ep_cfg_in[n].addr = USB_EP_DIR_IN | i;
		err = udc_register_ep(dev, &config->ep_cfg_in[n]);
		if (err != 0) {
			LOG_ERR("Failed to register endpoint");
			return err;
		}
		n += 1;
	}

	return 0;
}

static void udc_rts_thread(void *dev, void *arg1, void *arg2)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);

	while (true) {
		rts_thread_handler(dev);
	}
}

static int udc_rts_driver_preinit(const struct device *dev)
{
	const struct udc_rts_config *config = dev->config;
	struct udc_data *data = dev->data;
	struct udc_rts_data *const priv = udc_get_private(dev);
	int err;

	if (!device_is_ready(config->syscon_sys)) {
		LOG_ERR("Syscon device not ready");
		return -ENODEV;
	}

	k_mutex_init(&data->mutex);
	k_event_init(&priv->events);
	atomic_clear(&priv->xfer_new);
	atomic_clear(&priv->xfer_finished);

	data->caps.rwup = true;
	data->caps.addr_before_status = true;
	data->caps.out_ack = false;
	data->caps.mps0 = UDC_MPS0_64;
	if (IS_ENABLED(CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED) &&
	    config->speed_idx == UDC_RTS_SPEED_IDX_HS) {
		data->caps.hs = true;
	}

	err = rts_init_ep_cfg_out(dev);
	if (err != 0) {
		return err;
	}

	err = rts_init_ep_cfg_in(dev);
	if (err != 0) {
		return err;
	}

	k_thread_create(&priv->thread_data, config->thread_stack, config->thread_stack_size,
			udc_rts_thread, (void *)dev, NULL, NULL,
			K_PRIO_COOP(CONFIG_UDC_RTS5817_THREAD_PRIORITY), K_ESSENTIAL, K_NO_WAIT);
	k_thread_name_set(&priv->thread_data, dev->name);

	LOG_DBG("Device %s (max. speed %d)", dev->name, config->speed_idx);

	return 0;
}

static void udc_rts_lock(const struct device *dev)
{
	udc_lock_internal(dev, K_FOREVER);
}

static void udc_rts_unlock(const struct device *dev)
{
	udc_unlock_internal(dev);
}

static const struct udc_api udc_rts_api = {
	.lock = udc_rts_lock,
	.unlock = udc_rts_unlock,
	.device_speed = udc_rts_device_speed,
	.init = udc_rts_init,
	.enable = udc_rts_enable,
	.disable = udc_rts_disable,
	.shutdown = udc_rts_shutdown,
	.set_address = udc_rts_set_address,
	.host_wakeup = udc_rts_host_wakeup,
	.ep_enable = udc_rts_ep_enable,
	.ep_disable = udc_rts_ep_disable,
	.ep_set_halt = udc_rts_ep_set_halt,
	.ep_clear_halt = udc_rts_ep_clear_halt,
	.ep_enqueue = udc_rts_ep_enqueue,
	.ep_dequeue = udc_rts_ep_dequeue,
};

#define UDC_RTS5817_DEVICE_DEFINE(n)                                                               \
	BUILD_ASSERT(DT_INST_ENUM_HAS_VALUE(n, maximum_speed, full_speed) ||                       \
			     DT_INST_ENUM_HAS_VALUE(n, maximum_speed, high_speed),                 \
		     "RTS5817 UDC supports only full-speed and high-speed");                       \
	BUILD_ASSERT(DT_INST_PROP(n, num_out_endpoints) == UDC_RTS_NUM_OUT_EPS,                    \
		     "RTS5817 UDC requires 4 OUT endpoints (EP0, EPA, EPE, EPG)");                 \
	BUILD_ASSERT(DT_INST_PROP(n, num_in_endpoints) == UDC_RTS_NUM_IN_EPS,                      \
		     "RTS5817 UDC requires 5 IN endpoints (EP0, EPB, EPC, EPD, EPF)");             \
                                                                                                   \
	K_KERNEL_STACK_DEFINE(udc_rts_stack_##n, CONFIG_UDC_RTS5817_STACK_SIZE);                   \
                                                                                                   \
	static void udc_rts_irq_enable_func_##n(const struct device *dev)                          \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		IRQ_CONNECT(DT_INST_IRQN_BY_IDX(n, 0), DT_INST_IRQ_BY_IDX(n, 0, priority),         \
			    rts_usb_dc_isr, DEVICE_DT_INST_GET(n), 0);                             \
                                                                                                   \
		irq_enable(DT_INST_IRQN_BY_IDX(n, 0));                                             \
                                                                                                   \
		IRQ_CONNECT(DT_INST_IRQN_BY_IDX(n, 1), DT_INST_IRQ_BY_IDX(n, 1, priority),         \
			    rts_usb_dc_isr_mc, DEVICE_DT_INST_GET(n), 0);                          \
                                                                                                   \
		irq_enable(DT_INST_IRQN_BY_IDX(n, 1));                                             \
	}                                                                                          \
                                                                                                   \
	static void udc_rts_irq_disable_func_##n(const struct device *dev)                         \
	{                                                                                          \
		ARG_UNUSED(dev);                                                                   \
		irq_disable(DT_INST_IRQN_BY_IDX(n, 0));                                            \
		irq_disable(DT_INST_IRQN_BY_IDX(n, 1));                                            \
	}                                                                                          \
                                                                                                   \
	static struct udc_ep_config ep_cfg_out_##n[DT_INST_PROP(n, num_out_endpoints)];            \
	static struct udc_ep_config ep_cfg_in_##n[DT_INST_PROP(n, num_in_endpoints)];              \
                                                                                                   \
	static const struct udc_rts_config udc_rts_config_##n = {                                  \
		.ep_cfg_in = ep_cfg_in_##n,                                                        \
		.ep_cfg_out = ep_cfg_out_##n,                                                      \
		.thread_stack = udc_rts_stack_##n,                                                 \
		.thread_stack_size = K_KERNEL_STACK_SIZEOF(udc_rts_stack_##n),                     \
		.speed_idx = DT_ENUM_IDX(DT_DRV_INST(n), maximum_speed),                           \
		.irq_enable_func = udc_rts_irq_enable_func_##n,                                    \
		.irq_disable_func = udc_rts_irq_disable_func_##n,                                  \
		.syscon_sys = DEVICE_DT_GET(DT_INST_PHANDLE(n, syscon_sys)),                       \
		.u2sie_sys_base = DT_INST_REG_ADDR_BY_NAME(n, u2sie_sys),                          \
		.u2sie_ep_base = DT_INST_REG_ADDR_BY_NAME(n, u2sie_ep),                            \
		.u2mc_ep_base = DT_INST_REG_ADDR_BY_NAME(n, mc_ep),                                \
		.usb2_ana_base = DT_INST_REG_ADDR_BY_NAME(n, u2_ana),                              \
	};                                                                                         \
                                                                                                   \
	static struct udc_rts_data udc_priv_##n = {};                                              \
                                                                                                   \
	static struct udc_data udc_data_##n = {                                                    \
		.mutex = Z_MUTEX_INITIALIZER(udc_data_##n.mutex),                                  \
		.priv = &udc_priv_##n,                                                             \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, udc_rts_driver_preinit, NULL, &udc_data_##n, &udc_rts_config_##n, \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &udc_rts_api);

DT_INST_FOREACH_STATUS_OKAY(UDC_RTS5817_DEVICE_DEFINE)
