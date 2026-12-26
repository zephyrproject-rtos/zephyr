/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared Synopsys DWC3 + xHCI host private definitions.
 */

#ifndef ZEPHYR_USB_XHCI_DWC3_PRIV_H
#define ZEPHYR_USB_XHCI_DWC3_PRIV_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <zephyr/sys/device_mmio.h>

#include "dwc3_xilinx.h"
#include "xhci_plat.h"
#include "xhci_hw.h"
#include "xhci_ring.h"
#include "xhci_bulk.h"

/* Required by DEVICE_MMIO_NAMED_* macros */
#define DEV_CFG(_dev)  ((const struct uhc_dwc3_config *)(_dev)->config)
#define DEV_DATA(_dev) ((struct uhc_dwc3_data *)((struct uhc_data *)(_dev)->data)->priv)

#define XHCI_CMD_RING_SIZE   64
#define XHCI_EVT_RING_SIZE   256
#define XHCI_EP0_RING_SIZE   64
#define XHCI_BULK_RING_SIZE  32
#define XHCI_MAX_DEVSLOTS    8
#define XHCI_MAX_SCRATCHPADS 8
/** Maximum root hub ports tracked (index 1 … N). */
#define XHCI_MAX_ROOT_PORTS  8

/** Per root hub port: connect event bookkeeping and USB2 companion mapping. */
struct xhci_root_port {
	struct usb_device *udev;
	bool connect_submitted;
	/** xHCI PORTSC index used for PR (0 = same as logical port). */
	uint8_t phys_port;
	/** Last PORTSC speed field for this logical port (set on CSC connect). */
	uint8_t port_speed;
};

#define UHC_DWC3_BULK_XFER_TIMEOUT_MS 5000U

/*
 * Exclusive cache-line bounce when the UHC net_buf is not DMA cache-safe
 * (unaligned start or length not a multiple of the line). Sized for hub
 * interrupt status, BOT CBW/CSW, and other short transfers; larger unsafe
 * buffers still return -EINVAL (callers should supply line-safe buffers).
 */
#define XHCI_EP_DMA_BOUNCE_SIZE 64U

struct uhc_dwc3_bulk_urb {
	struct uhc_transfer *xfer;
	uint32_t req_len;
	uint32_t trb_dma_len;
	bool dir_in;
	/** DMA used slot->ep_dma_bounce[dci] instead of xfer->buf->data. */
	bool used_bounce;
	struct xhci_td td;
};

/** Per-xHCI-slot software state (indexed by slot ID 1 … max). */
struct xhci_dev_slot {
	struct usb_device *udev;
	bool active;
	/** Set after bulk -EIO (unplug); suppress recover and new bulk doorbells. */
	bool bulk_unplug_quiesce;
	uint8_t root_port;
	uint8_t port_speed;
	uint16_t ep0_max_packet;
	bool steady_after_configure_ep;
	uint8_t dev_ctx[XHCI_DEVICE_CONTEXT_BYTES] __aligned(64);
	uint8_t input_ctx[XHCI_INPUT_CONTEXT_BYTES_MAX] __aligned(64);
	struct xhci_trb ep0_trbs[XHCI_EP0_RING_SIZE] __aligned(64);
	struct xhci_ring ep0_ring;
	struct xhci_trb ep_bulk_trbs[32][XHCI_BULK_RING_SIZE] __aligned(64);
	struct xhci_ring ep_bulk_rings[32];
	struct k_sem xfer_sem;
	struct uhc_transfer *ep0_active_xfer;
	/** EP0 DATA stage DMA used ep_dma_bounce[XHCI_DCI_DEFAULT_CONTROL]. */
	bool ep0_used_bounce;
	struct xhci_td ep0_td;
	uint64_t ep0_expect_ioc_trb_phys;
	atomic_t ep0_recover_in_flight;
	atomic_t ep0_teardown_wait;
	int xfer_result;
	uint32_t xfer_length;
	uint32_t xfer_comp_code;
	struct uhc_transfer *bulk_active_xfer[32];
	int bulk_xfer_result[32];
	uint32_t bulk_xfer_length[32];
	uint32_t bulk_xfer_comp_code[32];
	uint64_t bulk_expect_ioc_trb_phys[32];
	uint8_t bulk_td_trb_count[32];
	struct uhc_dwc3_bulk_urb bulk_urb[32];
	uint8_t ep_dma_bounce[32][XHCI_EP_DMA_BOUNCE_SIZE] __aligned(64);
};

struct uhc_dwc3_config {
	DEVICE_MMIO_NAMED_ROM(core);
	DEVICE_MMIO_NAMED_ROM(usb2_wrapper);
	bool usb2_wrapper_present;
	uint8_t boot_probe_ports_min;
	uint8_t usb2_poll_port;
	struct dwc3_xilinx_config xilinx;
	struct xhci_plat_config xhci_plat;
	void (*irq_enable_func)(const struct device *dev);
	void (*irq_disable_func)(const struct device *dev);
};

struct uhc_dwc3_data {
	DEVICE_MMIO_NAMED_RAM(core);
	DEVICE_MMIO_NAMED_RAM(usb2_wrapper);
	/* xHCI register bases (computed at init) */
	mm_reg_t op_base;
	mm_reg_t rt_base;
	mm_reg_t db_base;
	uint32_t ctx_bytes;
	uint32_t max_slots;
	uint32_t max_ports;
	/** Maximum device link speed (from GHWPARAMS3 + zephyr,maximum-speed). */
	enum usb_device_speed max_link_speed;

	/* DCBAA: device context base address array */
	uint64_t dcbaa[XHCI_MAX_DEVSLOTS + 1] __aligned(64);

	/* Per-xHCI-slot device state (index = slot ID). */
	struct xhci_dev_slot slots[XHCI_MAX_DEVSLOTS + 1];

	/* Root-tier udev bound before bus_reset (legacy single-root lookup). */
	struct usb_device *connect_udev;
	struct xhci_root_port root_ports[XHCI_MAX_ROOT_PORTS + 1];

	/* Command ring */
	struct xhci_trb cmd_trbs[XHCI_CMD_RING_SIZE] __aligned(64);
	struct xhci_ring cmd_ring;

	/* Event ring (interrupter 0) */
	struct xhci_trb evt_trbs[XHCI_EVT_RING_SIZE] __aligned(64);
	struct xhci_ring evt_ring;
	struct xhci_erst_entry erst[1] __aligned(64);

	uint8_t port_speed;
	uint8_t root_port;

	struct k_sem cmd_sem;
	/** Physical address of the command TRB the active waiter expects (0 if none). */
	uint64_t cmd_wait_trb_phys;
	/**
	 * Set on command-wait timeout. Further commands fail with -EIO until
	 * xhci_reset()+xhci_setup() (HCRST path). Avoids enqueueing behind a
	 * potentially stuck command without CRCR Abort (§4.6.1.2).
	 */
	bool cmd_ring_fault;
	/** Depth of xhci_handle_event() (command waiter must drain evt ring). */
	uint8_t event_dispatch_depth;
	/** Non-zero during xhci_teardown_slot() (suppress cmd_ring_fault latch). */
	uint8_t slot_teardown_in_flight;
	uint32_t cmd_comp_code;
	uint32_t cmd_slot_id;

	struct k_mutex evt_mutex;
	struct k_work event_work;
	/** Deferred root disconnect after CSC (hub downstream unplug glitches). */
	struct k_work_delayable root_disconnect_work;
	uint8_t root_disconnect_port;
	/** PORTSC watches while a root slot stays enabled (phantom link dropouts). */
	uint16_t root_disconnect_watch_iters;
	const struct device *dev;

	uint32_t max_scratchpad;
	uint64_t scratchpad_table[XHCI_MAX_SCRATCHPADS] __aligned(64);
	uint8_t scratchpad_bufs[XHCI_MAX_SCRATCHPADS][4096] __aligned(4096);
};

static inline mm_reg_t uhc_dwc3_core_mmio(const struct device *dev)
{
	return DEVICE_MMIO_NAMED_GET(dev, core);
}

static inline mm_reg_t uhc_dwc3_usb2_wrapper_mmio(const struct device *dev)
{
	const struct uhc_dwc3_config *cfg = dev->config;

	if (cfg == NULL || !cfg->usb2_wrapper_present) {
		return 0U;
	}

	return DEVICE_MMIO_NAMED_GET(dev, usb2_wrapper);
}

#endif /* ZEPHYR_USB_XHCI_DWC3_PRIV_H */
