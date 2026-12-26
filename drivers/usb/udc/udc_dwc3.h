/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_USB_UDC_DWC3_H
#define ZEPHYR_DRIVERS_USB_UDC_DWC3_H

#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <usb_dwc3_hw.h>

/* Required by DEVICE_MMIO_NAMED_* macros */
#define DEV_CFG(_dev)  ((const struct udc_dwc3_config *)(_dev)->config)
#define DEV_DATA(_dev) ((struct udc_dwc3_data *)(udc_get_private(_dev)))

/* Zero denotes a missing maximum-speed property. DT indices start at one here. */
enum dwc3_speed {
	DWC3_SPEED_UNKNOWN,
	DWC3_SPEED_LOW,
	DWC3_SPEED_FULL,
	DWC3_SPEED_HIGH,
	DWC3_SPEED_SUPER,
	DWC3_SPEED_SUPER_PLUS,
};

/* USB 2.0 PHY interface, from the phy_type property, in its enum order */
enum dwc3_hsphy_mode {
	DWC3_HSPHY_MODE_UNKNOWN,
	DWC3_HSPHY_MODE_UTMI,
	DWC3_HSPHY_MODE_UTMIW,
	DWC3_HSPHY_MODE_ULPI,
	DWC3_HSPHY_MODE_SERIAL,
	DWC3_HSPHY_MODE_HSIC,
};

/* The snps,hsphy_interface property, in its enum order */
enum dwc3_hsphy_interface {
	DWC3_HSPHY_INTERFACE_UNSET,
	DWC3_HSPHY_INTERFACE_UTMI,
	DWC3_HSPHY_INTERFACE_ULPI,
};

/* Immutable settings derived from the controller binding. */
struct dwc3_props {
	/* Controller limits and bus policy */
	const uint8_t *reserved_eps;
	const uint32_t *incr_burst;
	enum dwc3_speed maximum_speed;
	uint8_t reserved_eps_len;
	uint8_t incr_burst_len;
	uint8_t rx_thr_num_pkt;
	uint8_t rx_max_burst;
	uint8_t tx_thr_num_pkt;
	uint8_t tx_max_burst;
	unsigned int parkmode_disable_hs_quirk: 1;
	unsigned int parkmode_disable_ss_quirk: 1;
	unsigned int dis_metastability_quirk: 1;
	unsigned int disable_scramble_quirk: 1;
	unsigned int dis_tx_ipgap_linecheck_quirk: 1;

	/* Frame timer and reference clock */
	uint32_t ref_clk_per;
	uint32_t fladj;
	unsigned int gfladj_refclk_lpm_sel: 1;

	/* USB 2.0 interface and low power negotiation */
	enum dwc3_hsphy_interface hsphy_interface;
	enum dwc3_hsphy_mode hsphy_mode;
	uint8_t hird_threshold;
	uint8_t lpm_nyet_threshold;
	unsigned int ulpi_ext_vbus_drv: 1;
	unsigned int dis_enblslpm_quirk: 1;
	unsigned int dis_u2_freeclk_exists_quirk: 1;
	unsigned int dis_u2_susphy_quirk: 1;
	unsigned int is_utmi_l1_suspend: 1;
	unsigned int usb2_gadget_lpm_disable: 1;
	unsigned int has_lpm_erratum: 1;
	unsigned int resume_hs_terminations: 1;

	/* PIPE signalling and link power transitions */
	uint8_t tx_de_emphasis;
	unsigned int tx_de_emphasis_quirk: 1;
	unsigned int lfps_filter_quirk: 1;
	unsigned int rx_detect_poll_quirk: 1;
	unsigned int dis_rxdet_inp3_quirk: 1;
	unsigned int u2ss_inp3_quirk: 1;
	unsigned int u2exit_lfps_quirk: 1;
	unsigned int dis_u1_entry_quirk: 1;
	unsigned int dis_u2_entry_quirk: 1;
	unsigned int dis_u3_susphy_quirk: 1;
	unsigned int req_p1p2p3_quirk: 1;
	unsigned int del_p1p2p3_quirk: 1;
	unsigned int del_phy_power_chg_quirk: 1;
	unsigned int dis_del_phy_power_chg_quirk: 1;
};

/*
 * Each hook is optional. Failed init and power-on hooks unwind their own
 * partial work. After initialization, exit runs even if power-on fails.
 */
struct dwc3_vendor_quirks {
	int (*phy_init)(const struct device *dev);
	int (*phy_power_on)(const struct device *dev);
	int (*phy_power_off)(const struct device *dev);
	int (*phy_exit)(const struct device *dev);
};

struct dwc3_clk {
	const struct device *dev;
	clock_control_subsys_t subsys;
};

/* Endpoint state is protected by the UDC lock. */
#define DWC3_EP_ENABLED             BIT(0)
#define DWC3_EP_STALL               BIT(1)
#define DWC3_EP_TRANSFER_STARTED    BIT(2)
#define DWC3_EP_DMA_UNCERTAIN       BIT(3)
#define DWC3_EP_DELAY_START         BIT(4)
#define DWC3_EP_RESOURCE_ALLOCATED  BIT(5)
#define DWC3_EP_DELAY_STOP          BIT(6)
#define DWC3_EP_PENDING_CLEAR_STALL BIT(7)
/* The TRB ring buffers go back to the stack once the delayed stop is done */
#define DWC3_EP_PENDING_CANCEL      BIT(8)

/* The link occupies the last slot. A request owns one or two data slots.
 * Only the first slot holds the net_buf pointer, including across wraparound.
 */
struct dwc3_ring {
	struct usb_dwc3_trb *trbs;
	struct net_buf **bufs;
	uint16_t head;
	uint16_t used;
};

struct dwc3_ep {
	struct udc_ep_config *cfg;
	struct dwc3_ring ring;
	uint32_t flags;
	uint8_t number;
	uint8_t resource_index;
	int cancel_status;
	/* Already posted events preceding the next transfer. */
	uint32_t stop_pos;
	uint16_t stale_bytes;
};

/* Both physical directions of EP0 serve the same control request. */
struct dwc3_control {
	enum {
		EP0_IDLE,
		EP0_SETUP_PHASE,
		EP0_DATA_PHASE,
		EP0_WAIT_STATUS,
		EP0_STATUS_PHASE,
	} phase;
	uint16_t setup_len;
	uint16_t xfer_len;
	bool data_in;
	bool new_setup;
};

enum dwc3_controller_state {
	DWC3_OFFLINE,
	DWC3_READY,
	DWC3_RUNNING,
	DWC3_RESTART, /* A core reset is required before the next enable. */
};

/* Driver private data per instance */
struct udc_dwc3_data {
	DEVICE_MMIO_NAMED_RAM(base);
	struct k_thread thread_data;
	/* Events the driver thread waits for */
	struct k_event drv_evt;
	/* Physical endpoints with new buffers to start */
	atomic_t xfer_new;
	/* Cached GHWPARAMS0 to GHWPARAMS9 */
	uint32_t hwparams[10];
	/* GSNPSID[31:16], and the revision of that IP */
	uint32_t ip;
	uint32_t revision;
	uint32_t version_type;
	/* Read position in the event buffer, in bytes */
	uint32_t event_pos;
	uint32_t consumed_bytes;
	uint16_t imod_interval;
	struct dwc3_control control;
	/* Physical endpoints of the controller */
	uint8_t num_phys_eps;
	/* Enabled non-control endpoints */
	uint8_t num_active_eps;
	/* Fastest speed in use, after dwc3_init_device_params() */
	enum dwc3_speed maximum_speed;
	/* Connection speed from DSTS.CONNECTSPD after Connect Done */
	enum dwc3_speed speed;
	uint8_t link_state;
	enum dwc3_controller_state state;
	unsigned int connected: 1;
	unsigned int reset_pending: 1;
	unsigned int link_events: 1;
};

/* Driver configuration per instance */
struct udc_dwc3_config {
	DEVICE_MMIO_NAMED_ROM(base);
	size_t num_bidir_eps;
	struct udc_ep_config *ep_cfg_in;
	struct udc_ep_config *ep_cfg_out;
	/* Physical endpoints, two per endpoint number */
	struct dwc3_ep *eps;
	/* TRB rings and their buffer slots, CONFIG_UDC_DWC3_TRB_NUM per endpoint */
	struct usb_dwc3_trb *trb_pools;
	struct net_buf **trb_bufs;
	/* Event buffer, in non-cacheable memory */
	uint32_t *evt_buf;
	/* Control endpoint TRBs, SETUP buffer and bounce buffer */
	struct usb_dwc3_trb *ep0_trb;
	uint8_t *setup_buf;
	uint8_t *bounce;
	const struct dwc3_props *props;
	const struct dwc3_clk *clks;
	const struct dwc3_clk ref_clk;
	const struct dwc3_clk susp_clk;
	const struct reset_dt_spec *resets;
	uint8_t num_clks;
	uint8_t num_resets;
	/* Pointer to vendor quirks or NULL, and to their per-instance data */
	const struct dwc3_vendor_quirks *quirks;
	const void *quirk_data;
	void (*make_thread)(const struct device *dev);
	void (*irq_enable_func)(const struct device *dev);
	void (*irq_disable_func)(const struct device *dev);
};

#define DWC3_IF_DEVICE(n, fn)   COND_CODE_0(DT_INST_ENUM_HAS_VALUE(n, dr_mode, host), (fn(n)), ())
#define DWC3_FOREACH_DEVICE(fn) DT_INST_FOREACH_STATUS_OKAY_VARGS(DWC3_IF_DEVICE, fn)

static int dwc3_clock_acquire(const struct dwc3_clk *clk, bool *owned);
static int dwc3_clock_release(const struct dwc3_clk *clk, bool *owned);

#if DT_HAS_COMPAT_STATUS_OKAY(rockchip_rk3588_dwc3)
#include "udc_dwc3_rk3588.h"
#endif

#define UDC_DWC3_VENDOR_QUIRK_GET(n)                                                               \
	COND_CODE_1(DT_NODE_HAS_COMPAT(DT_DRV_INST(n), rockchip_rk3588_dwc3),                      \
		    (&dwc3_rk3588_quirks), (NULL))

#define UDC_DWC3_VENDOR_QUIRK_DATA_GET(n)                                                          \
	COND_CODE_1(DT_NODE_HAS_COMPAT(DT_DRV_INST(n), rockchip_rk3588_dwc3),                      \
		    (&dwc3_rk3588_u2phy_##n), (NULL))

#endif /* ZEPHYR_DRIVERS_USB_UDC_DWC3_H */
