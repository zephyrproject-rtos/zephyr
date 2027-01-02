/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT snps_dwc3

#include "udc_common.h"

#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(udc_dwc3, CONFIG_UDC_DRIVER_LOG_LEVEL);

#include "udc_dwc3.h"

enum dwc3_drv_event_type {
	/* The interrupt handler masked the event buffer interrupt */
	DWC3_DRV_EVT_IRQ,
	/* New buffers are queued on physical endpoints in xfer_new */
	DWC3_DRV_EVT_XFER,
};

/* DWC_usb3 databook, Table 8-1: initial DEPCFG for physical endpoints 0 and 1. */
#define DWC3_EP0_INITIAL_MPS   512U
/* Size of the bounce buffer, the largest endpoint packet */
#define DWC3_BOUNCE_SIZE       1024U
/* Time to wait for a control transfer to finish before a disconnect, in ms */
#define DWC3_PULL_UP_TIMEOUT   500U
/* Maximum number of 1 us waits for a synchronous endpoint command. */
#define DWC3_EP_CMD_TIMEOUT    5000U
/* The controller run state is sampled once per millisecond. */
#define DWC3_RUN_STOP_TIMEOUT  2000U
#define DWC3_EVENT_BUFFER_SIZE CONFIG_UDC_DWC3_EVENT_BUFFER_SIZE

BUILD_ASSERT(DWC3_EVENT_BUFFER_SIZE % sizeof(uint32_t) == 0,
	     "DWC3 event buffer must hold whole event words");

static bool dwc3_revision_before(const struct udc_dwc3_data *priv, uint16_t release)
{
	return priv->ip == DWC3_IP && priv->revision < DWC3_RELEASE(release);
}

static inline mm_reg_t dwc3_get_base(const struct device *dev)
{
	return DEVICE_MMIO_NAMED_GET(dev, base);
}

static inline uint32_t dwc3_readl(const struct device *dev, uint32_t offset)
{
	return sys_read32(dwc3_get_base(dev) + offset);
}

static inline void dwc3_writel(const struct device *dev, uint32_t offset, uint32_t value)
{
	sys_write32(value, dwc3_get_base(dev) + offset);
}

/* Memory is identity mapped for DMA */
static inline uint64_t dwc3_dma_addr(const void *addr)
{
	return (uint64_t)(uintptr_t)addr;
}

static inline uint8_t dwc3_physical_ep_number(const uint8_t ep)
{
	return (USB_EP_GET_IDX(ep) << 1U) | (USB_EP_DIR_IS_IN(ep) ? 1U : 0U);
}

static inline bool dwc3_ep_is_in(const struct dwc3_ep *dep)
{
	return (dep->number & 1U) != 0U;
}

static inline struct dwc3_ep *dwc3_get_ep(const struct device *dev, const uint8_t ep)
{
	return &DEV_CFG(dev)->eps[dwc3_physical_ep_number(ep)];
}

/* Firmware may have enabled a shared clock before Zephyr was started. */
static void dwc3_submit_event(const struct device *dev, enum udc_event_type type, int status)
{
	int err = udc_submit_event(dev, type, status);

	if (err != 0) {
		LOG_ERR("Failed to submit UDC event %u: %d", type, err);
	}
}

static void dwc3_submit_ep_event(const struct device *dev, struct net_buf *buf, int status)
{
	int err = udc_submit_ep_event(dev, buf, status);

	/* The callback may already have queued the buffer, even on error. */
	if (err != 0) {
		LOG_ERR("Failed to submit endpoint completion: %d", err);
	}
}

static int dwc3_clock_acquire(const struct dwc3_clk *clk, bool *owned)
{
	enum clock_control_status previous;
	int err;

	if (!device_is_ready(clk->dev)) {
		LOG_ERR_DEVICE_NOT_READY(clk->dev);
		return -ENODEV;
	}

	previous = clock_control_get_status(clk->dev, clk->subsys);
	err = clock_control_on(clk->dev, clk->subsys);
	*owned = err == 0 && previous == CLOCK_CONTROL_STATUS_OFF;
	return err == -EALREADY ? 0 : err;
}

static int dwc3_clock_release(const struct dwc3_clk *clk, bool *owned)
{
	int err;

	if (!*owned) {
		return 0;
	}

	err = clock_control_off(clk->dev, clk->subsys);
	if (err == 0 || err == -EALREADY) {
		*owned = false;
		return 0;
	}

	LOG_WRN("Clock release failed: %d", err);
	return err;
}

static int dwc3_phy_exit(const struct device *dev)
{
	const struct dwc3_vendor_quirks *ops = DEV_CFG(dev)->quirks;
	int err = 0;

	if (ops != NULL && ops->phy_exit != NULL) {
		err = ops->phy_exit(dev);
		if (err != 0) {
			LOG_ERR("PHY exit failed: %d", err);
		}
	}

	return err;
}

static int dwc3_phy_release(const struct device *dev)
{
	const struct dwc3_vendor_quirks *ops = DEV_CFG(dev)->quirks;
	int power_err = 0;
	int exit_err;

	if (ops != NULL && ops->phy_power_off != NULL) {
		power_err = ops->phy_power_off(dev);
		if (power_err != 0) {
			LOG_ERR("PHY power off failed: %d", power_err);
		}
	}

	exit_err = dwc3_phy_exit(dev);
	return power_err != 0 ? power_err : exit_err;
}

static bool dwc3_has_imod(const struct udc_dwc3_data *priv)
{
	return (priv->ip == DWC3_IP && priv->revision >= DWC3_RELEASE(0x300aU)) ||
	       (priv->ip == DWC31_IP && priv->revision >= DWC31_RELEASE_120A) ||
	       priv->ip == DWC32_IP;
}

static uint32_t dwc3_get_bus_width_bits(const struct udc_dwc3_data *priv)
{
	uint32_t bus_width = FIELD_GET(DWC3_HW_BUS_WIDTH, priv->hwparams[0]);

	if (priv->ip == DWC32_IP) {
		bus_width += (priv->hwparams[6] & DWC32_HW_BUS_WIDTH_HIGH);
	}

	return bus_width;
}

/* ------------------------------------------------------------------------- */
/* Device and endpoint commands                                              */
/* ------------------------------------------------------------------------- */

static void dwc3_write_dctl_safe(const struct device *dev, uint32_t value)
{
	/* A read-modify-write of DCTL must not request a link state change */
	value &= ~DWC3_DCTL_LINK_REQUEST;
	dwc3_writel(dev, DWC3_DCTL, value);
}

static int dwc3_set_link_state(const struct device *dev, uint8_t state)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t retries = 10000U;
	uint32_t reg;

	/* Wait until the device controller is ready, 1.94a and later */
	if (!dwc3_revision_before(priv, 0x194aU)) {
		while (--retries > 0U) {
			reg = dwc3_readl(dev, DWC3_DSTS);
			if ((reg & DWC3_DSTS_NOT_READY) == 0U) {
				break;
			}

			k_busy_wait(5);
		}

		if (retries == 0U) {
			return -ETIMEDOUT;
		}
	}

	reg = dwc3_readl(dev, DWC3_DCTL);
	reg &= ~DWC3_DCTL_LINK_REQUEST;

	/* No action first, then the requested state */
	dwc3_writel(dev, DWC3_DCTL, reg);
	reg |= FIELD_PREP(DWC3_DCTL_LINK_REQUEST, state);
	dwc3_writel(dev, DWC3_DCTL, reg);

	if (!dwc3_revision_before(priv, 0x194aU)) {
		return 0;
	}

	retries = 10000U;
	while (--retries > 0U) {
		reg = dwc3_readl(dev, DWC3_DSTS);
		if (FIELD_GET(DWC3_DSTS_LINK, reg) == state) {
			return 0;
		}

		k_busy_wait(5);
	}

	return -ETIMEDOUT;
}

static void dwc3_set_link_state_events(const struct device *dev, bool enable)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;

	/* Before 2.50a link state change events are always enabled */
	if (dwc3_revision_before(priv, 0x250aU)) {
		return;
	}

	reg = dwc3_readl(dev, DWC3_DEVTEN);
	if (enable) {
		reg |= BIT(DWC3_BUS_LINK_CHANGE);
	} else {
		reg &= ~BIT(DWC3_BUS_LINK_CHANGE);
	}

	dwc3_writel(dev, DWC3_DEVTEN, reg);
	priv->link_events = enable;
}

struct dwc3_ep_cmd_params {
	uint32_t param0;
	uint32_t param1;
	uint32_t param2;
};

/* The caller holds the UDC mutex across the PHY override and command. */
static int dwc3_ep_wait_cmd_done(const struct device *dev, struct dwc3_ep *dep, uint32_t opcode)
{
	uint32_t cmd_reg = DWC3_DEPCMD(dep->number);

	for (uint32_t us = 0U; us < DWC3_EP_CMD_TIMEOUT; us++) {
		uint32_t reg = dwc3_readl(dev, cmd_reg);
		uint32_t status;

		if ((reg & DWC3_CMD_ACTIVE) != 0U) {
			k_busy_wait(1);
			continue;
		}

		status = FIELD_GET(DWC3_CMD_RESULT, reg);
		if (status != 0U) {
			LOG_DBG("EP %u command %u returned %u", dep->number, opcode, status);
			return status == DWC3_CMD_EXPIRED ? -EAGAIN : -EINVAL;
		}

		/* Only the successful START response grants a transfer resource. */
		if (opcode == DWC3_CMD_START) {
			dep->resource_index = FIELD_GET(DWC3_CMD_RESOURCE, reg);
			dep->flags |= DWC3_EP_TRANSFER_STARTED;
		}
		return 0;
	}

	return -ETIMEDOUT;
}

static int dwc3_ep_submit_cmd(const struct device *dev, struct dwc3_ep *dep, uint32_t cmd,
			      const struct dwc3_ep_cmd_params *args)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t opcode = FIELD_GET(DWC3_CMD_OP, cmd);
	uint8_t ep = dep->number;

	if (opcode == DWC3_CMD_UPDATE) {
		/* Bulk and interrupt rings need only a doorbell after publishing TRBs. */
		if (dep->cfg == NULL || dep->cfg->attributes != USB_EP_TYPE_ISO) {
			barrier_dmem_fence_full();
			dwc3_writel(dev, DWC3_DEPCMD(ep), cmd & ~(DWC3_CMD_ACTIVE | DWC3_CMD_IRQ));
			return 0;
		}
	} else {
		dwc3_writel(dev, DWC3_DEPCMDPAR0(ep), args->param0);
		dwc3_writel(dev, DWC3_DEPCMDPAR1(ep), args->param1);
		dwc3_writel(dev, DWC3_DEPCMDPAR2(ep), args->param2);
	}

	barrier_dmem_fence_full();
	dwc3_writel(dev, DWC3_DEPCMD(ep), cmd | DWC3_CMD_ACTIVE);

	/* Without RST_ACTBITLATER, END can clear ACTIVE before DMA drains. */
	if (opcode == DWC3_CMD_END && (cmd & DWC3_CMD_IRQ) == 0U &&
	    (priv->ip != DWC3_IP || dwc3_revision_before(priv, 0x310aU))) {
		k_busy_wait(1000);
		return 0;
	}

	return dwc3_ep_wait_cmd_done(dev, dep, opcode);
}

static int dwc3_ep_exec_cmd(const struct device *dev, struct dwc3_ep *dep, uint32_t cmd,
			    const struct dwc3_ep_cmd_params *args)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	const uint32_t sleep = DWC3_USB2_SLEEP | DWC3_USB2_SUSPEND;
	uint32_t phy;
	int err;

	if (priv->speed > DWC3_SPEED_HIGH && FIELD_GET(DWC3_CMD_OP, cmd) != DWC3_CMD_END) {
		return dwc3_ep_submit_cmd(dev, dep, cmd, args);
	}

	phy = dwc3_readl(dev, DWC3_GUSB2PHYCFG);
	if ((phy & sleep) == 0U) {
		return dwc3_ep_submit_cmd(dev, dep, cmd, args);
	}

	dwc3_writel(dev, DWC3_GUSB2PHYCFG, phy & ~sleep);
	err = dwc3_ep_submit_cmd(dev, dep, cmd, args);
	dwc3_writel(dev, DWC3_GUSB2PHYCFG, dwc3_readl(dev, DWC3_GUSB2PHYCFG) | (phy & sleep));

	return err;
}

static int dwc3_ep_send_clear_stall(const struct device *dev, struct dwc3_ep *dep)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_ep_cmd_params params = {0};
	uint32_t cmd = DWC3_CMD_UNHALT;
	int err;

	/* Since 2.60a, ClearPendIN goes with Clear Stall on SuperSpeed IN */
	if (dwc3_ep_is_in(dep) && !dwc3_revision_before(priv, 0x260aU) &&
	    priv->speed >= DWC3_SPEED_SUPER) {
		cmd |= DWC3_CMD_CLEAR_IN;
	}

	err = dwc3_ep_exec_cmd(dev, dep, cmd, &params);

	if (err == 0) {
		dep->flags &= ~(DWC3_EP_STALL | DWC3_EP_PENDING_CLEAR_STALL);
		dep->cfg->stat.halted = false;
	}

	return err;
}

static int dwc3_start_ep_config(const struct device *dev, uint32_t resource_index)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_ep_cmd_params params = {0};
	uint32_t cmd;
	int ret;

	if (resource_index != 0U && resource_index != 2U) {
		return -EINVAL;
	}

	cmd = DWC3_CMD_BEGIN_CONFIG | FIELD_PREP(DWC3_CMD_ARGUMENT, resource_index);
	ret = dwc3_ep_exec_cmd(dev, &config->eps[0], cmd, &params);
	if (ret != 0) {
		return ret;
	}

	for (uint32_t i = resource_index;
	     i < MIN(priv->num_phys_eps, 2U * config->num_bidir_eps); i++) {
		config->eps[i].flags &= ~DWC3_EP_RESOURCE_ALLOCATED;
	}

	return 0;
}

static int dwc3_ep_configure(const struct device *dev, struct dwc3_ep *dep, uint32_t action)
{
	struct udc_ep_config *cfg = dep->cfg;
	uint8_t transfer = cfg->attributes & USB_EP_TRANSFER_TYPE_MASK;
	uint32_t fifo = dwc3_ep_is_in(dep) ? dep->number / 2U : 0U;
	uint32_t interval = cfg->interval != 0U ? MIN(cfg->interval - 1U, 13U) : 0U;
	uint32_t events = transfer == USB_EP_TYPE_CONTROL ? DWC3_CFG_COMPLETE : DWC3_CFG_PROGRESS;
	uint32_t mps = udc_mps_ep_size(cfg);

	/* Only the initial hardware command needs the SuperSpeed packet size. */
	if (dep->number < 2U && action == DWC3_CFG_INITIAL) {
		mps = DWC3_EP0_INITIAL_MPS;
	}

	if (dep->number < 2U || transfer == USB_EP_TYPE_ISO) {
		events |= DWC3_CFG_NOT_READY;
	}

	/* A single packet per burst. The default event buffer serves every endpoint. */
	const struct dwc3_ep_cmd_params params = {
		.param0 = action | FIELD_PREP(DWC3_CFG_TYPE, transfer) |
			  FIELD_PREP(DWC3_CFG_MPS, mps) |
			  FIELD_PREP(DWC3_CFG_FIFO, fifo),
		.param1 = events | FIELD_PREP(DWC3_CFG_INTERVAL, interval) |
			  FIELD_PREP(DWC3_CFG_PHYSICAL_EP, dep->number),
	};

	return dwc3_ep_exec_cmd(dev, dep, DWC3_CMD_CONFIGURE, &params);
}

static int dwc3_ep_alloc_xfer_resource(const struct device *dev, struct dwc3_ep *dep)
{
	struct dwc3_ep_cmd_params params = {0};
	int ret;

	if ((dep->flags & DWC3_EP_RESOURCE_ALLOCATED) != 0U) {
		return 0;
	}

	params.param0 = 1U;
	ret = dwc3_ep_exec_cmd(dev, dep, DWC3_CMD_RESOURCES, &params);
	if (ret != 0) {
		return ret;
	}

	dep->flags |= DWC3_EP_RESOURCE_ALLOCATED;

	return 0;
}

/* ------------------------------------------------------------------------- */
/* TRB ring of a non-control endpoint                                        */
/* ------------------------------------------------------------------------- */

#define DWC3_TRB_NUM CONFIG_UDC_DWC3_TRB_NUM

#define DWC3_RING_CAPACITY (DWC3_TRB_NUM - 1U)

static uint16_t dwc3_ring_slot_index(const struct dwc3_ring *ring, uint16_t offset)
{
	uint16_t slot = ring->head + offset;

	return slot >= DWC3_RING_CAPACITY ? slot - DWC3_RING_CAPACITY : slot;
}

/* Publish the ownership bit only after the address, count and flags are visible. */
static void dwc3_trb_publish(struct usb_dwc3_trb *trb, uint64_t address, uint32_t bytes,
			     enum dwc3_trb_kind kind, uint32_t flags)
{
	uint32_t control = FIELD_PREP(DWC3_TRB_KIND, kind) | flags;

	trb->addr_lo = (uint32_t)address;
	trb->addr_hi = (uint32_t)(address >> 32U);
	trb->count = FIELD_PREP(DWC3_TRB_BYTES, bytes);
	trb->control = control;
	barrier_dmem_fence_full();
	trb->control = control | DWC3_TRB_OWNED;
}

static void dwc3_ring_reset(struct dwc3_ring *ring)
{
	size_t bytes = DWC3_TRB_NUM * sizeof(*ring->trbs);

	ring->head = 0U;
	ring->used = 0U;
	memset(ring->bufs, 0, DWC3_TRB_NUM * sizeof(*ring->bufs));
	memset(ring->trbs, 0, bytes);
	dwc3_trb_publish(&ring->trbs[DWC3_RING_CAPACITY], dwc3_dma_addr(ring->trbs), 0,
			 DWC3_TRB_LINK, 0);
}

static uint16_t dwc3_ring_head_slot_count(const struct dwc3_ring *ring)
{
	return ring->used > 1U && ring->bufs[dwc3_ring_slot_index(ring, 1)] == NULL ? 2U : 1U;
}

static struct net_buf *dwc3_ring_pop_request(struct dwc3_ring *ring)
{
	struct net_buf *buf = ring->bufs[ring->head];
	uint16_t slots = dwc3_ring_head_slot_count(ring);

	ring->bufs[ring->head] = NULL;
	ring->head = dwc3_ring_slot_index(ring, slots);
	ring->used -= slots;
	return buf;
}

/* The stop command must finish before the stack can reuse these buffers. */
static void dwc3_ring_return_requests(const struct device *dev, struct dwc3_ep *dep, int err)
{
	while (dep->ring.used != 0U) {
		struct net_buf *buf = dwc3_ring_pop_request(&dep->ring);

		if (!dwc3_ep_is_in(dep) && net_buf_tailroom(buf) != 0U) {
			sys_cache_data_invd_range(net_buf_tail(buf), net_buf_tailroom(buf));
		}
		dwc3_submit_ep_event(dev, buf, err);
	}

	dwc3_ring_reset(&dep->ring);
	dep->flags &= ~DWC3_EP_PENDING_CANCEL;

	if (dep->cfg != NULL) {
		udc_ep_set_busy(dep->cfg, false);
	}
}

static void dwc3_ep_deactivate(const struct device *dev, struct dwc3_ep *dep)
{
	uint32_t reg = dwc3_readl(dev, DWC3_DALEPENA);

	dwc3_writel(dev, DWC3_DALEPENA, reg & ~BIT(dep->number));
	dep->flags &= ~(DWC3_EP_ENABLED | DWC3_EP_DELAY_START);
}

static int dwc3_ep_enable(const struct device *dev, struct dwc3_ep *dep, uint32_t action)
{
	uint8_t type = dep->cfg->attributes & USB_EP_TRANSFER_TYPE_MASK;
	int ret;

	ret = dwc3_ep_configure(dev, dep, action);
	if (ret != 0) {
		return ret;
	}

	ret = dwc3_ep_alloc_xfer_resource(dev, dep);
	if (ret != 0) {
		return ret;
	}

	if ((dep->flags & DWC3_EP_ENABLED) == 0U) {
		uint32_t reg;

		dep->flags |= DWC3_EP_ENABLED;

		reg = dwc3_readl(dev, DWC3_DALEPENA);
		reg |= BIT(dep->number);
		dwc3_writel(dev, DWC3_DALEPENA, reg);

		if (type == USB_EP_TYPE_CONTROL) {
			return 0;
		}

		dwc3_ring_reset(&dep->ring);
	}

	/*
	 * Start a transfer on a TRB without HWO, so that new TRBs are always
	 * given to the controller with a No Response Update Transfer.
	 */
	if (type == USB_EP_TYPE_BULK || type == USB_EP_TYPE_INTERRUPT) {
		struct dwc3_ep_cmd_params params = {0};
		uint64_t trb_dma = dwc3_dma_addr(dep->ring.trbs);

		params.param0 = (uint32_t)(trb_dma >> 32U);
		params.param1 = (uint32_t)trb_dma;

		ret = dwc3_ep_exec_cmd(dev, dep, DWC3_CMD_START, &params);
		if (ret != 0) {
			dwc3_ep_deactivate(dev, dep);
			if (ret == -ETIMEDOUT) {
				/* START may still own the ring without a resource index. */
				dep->flags |= DWC3_EP_DMA_UNCERTAIN;
				dwc3_submit_event(dev, UDC_EVT_ERROR, ret);
			}
			return ret;
		}
	}

	return 0;
}

/* Only the UDC lock holder changes ownership. A failed command leaves the
 * ring intact until a controller halt or reset proves that DMA has stopped.
 */
static int dwc3_ep_stop_xfer(const struct device *dev, struct dwc3_ep *dep, int status,
			     bool allow_defer)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_ep_cmd_params params = {0};
	uint32_t cmd;
	int err;

	if ((dep->flags & DWC3_EP_PENDING_CANCEL) == 0U) {
		dep->cancel_status = status;
	}
	dep->flags |= DWC3_EP_PENDING_CANCEL;
	if ((dep->flags & DWC3_EP_DMA_UNCERTAIN) != 0U) {
		return -EIO;
	}

	if ((dep->flags & DWC3_EP_TRANSFER_STARTED) != 0U) {
		/* A pending SETUP needs its own TRB before END can finish. */
		if (allow_defer && priv->control.phase != EP0_SETUP_PHASE) {
			dep->flags |= DWC3_EP_DELAY_STOP;
			return 0;
		}

		cmd = DWC3_CMD_END | DWC3_CMD_FORCE_REMOVE |
		      FIELD_PREP(DWC3_CMD_ARGUMENT, dep->resource_index);
		err = dwc3_ep_exec_cmd(dev, dep, cmd, &params);
		if (err != 0) {
			dep->flags |= DWC3_EP_DMA_UNCERTAIN;
			dwc3_submit_event(dev, UDC_EVT_ERROR, err);
			return err;
		}

		/* The event FIFO may still contain completions from this resource. */
		dep->stop_pos = priv->consumed_bytes;
		dep->stale_bytes = dwc3_readl(dev, DWC3_GEVNTCOUNT) & DWC3_EVENT_BYTES;
	}

	dep->resource_index = 0U;
	dep->flags &= ~(DWC3_EP_TRANSFER_STARTED | DWC3_EP_DELAY_STOP);
	dwc3_ring_return_requests(dev, dep, dep->cancel_status);
	return 0;
}

enum dwc3_stop_mode {
	DWC3_STOP_ACTIVE,
	DWC3_STOP_HALTED,
};

static void dwc3_stop_all_data_eps(const struct device *dev, enum dwc3_stop_mode mode)
{
	const struct udc_dwc3_config *config = dev->config;

	if (mode == DWC3_STOP_HALTED) {
		struct udc_dwc3_data *priv = udc_get_private(dev);

		priv->num_active_eps = 0U;
	}

	for (uint32_t i = 2U; i < 2U * config->num_bidir_eps; i++) {
		struct dwc3_ep *dep = &config->eps[i];
		bool active;

		if (dep->cfg == NULL) {
			continue;
		}

		active = (dep->flags & (DWC3_EP_ENABLED | DWC3_EP_DELAY_STOP)) != 0U;
		if (mode == DWC3_STOP_HALTED) {
			dep->cfg->stat.enabled = false;
			dep->cfg->stat.halted = false;
			dep->flags = 0U;
			dep->resource_index = 0U;
			dep->stale_bytes = 0U;
			dwc3_ring_return_requests(dev, dep, -ECONNABORTED);
		} else if (mode == DWC3_STOP_ACTIVE && active) {
			int err = dwc3_ep_stop_xfer(dev, dep, -ECONNABORTED, true);

			if (err != 0) {
				LOG_ERR("Failed to stop physical endpoint %u: %d", i, err);
			}
		}
	}
}

static void dwc3_clear_all_stalls(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;

	for (uint32_t i = 1U; i < 2U * config->num_bidir_eps; i++) {
		struct dwc3_ep *dep = &config->eps[i];
		int ret;

		if ((dep->flags & DWC3_EP_STALL) == 0U ||
		    (dep->flags & DWC3_EP_DMA_UNCERTAIN) != 0U) {
			continue;
		}

		if ((dep->flags & DWC3_EP_DELAY_STOP) != 0U) {
			dep->flags |= DWC3_EP_PENDING_CLEAR_STALL;
			continue;
		}

		ret = dwc3_ep_send_clear_stall(dev, dep);
		if (ret != 0) {
			LOG_ERR("Failed to clear stall on physical endpoint %u", i);
		}
	}
}

static int dwc3_ep_finish_delayed_stop(const struct device *dev, struct dwc3_ep *dep);

/* ------------------------------------------------------------------------- */
/* Control endpoint                                                          */
/* ------------------------------------------------------------------------- */

static void dwc3_ep0_prepare_trb(const struct device *dev, uint8_t slot, const void *data,
				 uint32_t length, enum dwc3_trb_kind kind, bool chain)
{
	uint32_t flags = chain ? DWC3_TRB_CHAIN : (DWC3_TRB_IRQ | DWC3_TRB_LAST);

	dwc3_trb_publish(&DEV_CFG(dev)->ep0_trb[slot], dwc3_dma_addr(data), length, kind,
			 flags | DWC3_TRB_IRQ_SHORT);
}

/* Both directions share the two control TRBs. Only the current phase may
 * publish them. START marks the corresponding physical endpoint as active.
 */
static int dwc3_ep0_start_xfer(const struct device *dev, struct dwc3_ep *dep)
{
	uint64_t dma = dwc3_dma_addr(DEV_CFG(dev)->ep0_trb);
	const struct dwc3_ep_cmd_params params = {
		.param0 = (uint32_t)(dma >> 32U),
		.param1 = (uint32_t)dma,
	};

	return dwc3_ep_exec_cmd(dev, dep, DWC3_CMD_START, &params);
}

static int dwc3_ep0_start_setup(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	size_t bytes = sizeof(struct usb_setup_packet);
	int err;

	if (((config->eps[0].flags | config->eps[1].flags) & DWC3_EP_TRANSFER_STARTED) != 0U) {
		return -EBUSY;
	}

	dwc3_ep0_prepare_trb(dev, 0, config->setup_buf, bytes, DWC3_TRB_SETUP, false);
	err = dwc3_ep0_start_xfer(dev, &config->eps[0]);
	if (err != 0) {
		priv->control.phase = EP0_IDLE;
		return err;
	}

	priv->control = (struct dwc3_control){.phase = EP0_SETUP_PHASE};
	/* A waiting SETUP can now drain, so deferred END commands can run. */
	for (uint32_t i = 2U; i < 2U * config->num_bidir_eps; i++) {
		if ((config->eps[i].flags & DWC3_EP_DELAY_STOP) != 0U) {
			err = dwc3_ep_finish_delayed_stop(dev, &config->eps[i]);
			if (err != 0) {
				LOG_ERR("Deferred stop failed on physical endpoint %u: %d", i, err);
			}
		}
	}

	return 0;
}

static uint8_t dwc3_ep0_get_phys_ep_num(const struct dwc3_control *ctrl)
{
	if (ctrl->phase == EP0_DATA_PHASE) {
		return ctrl->data_in;
	}

	/* Two-stage requests always finish with IN, including wLength == 0. */
	return ctrl->phase == EP0_STATUS_PHASE && !ctrl->data_in;
}

static int dwc3_ep0_rearm_setup(const struct device *dev, bool stall)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_ep_cmd_params params = {0};
	int err;

	if (stall) {
		err = dwc3_ep_exec_cmd(dev, &config->eps[0], DWC3_CMD_HALT, &params);
		if (err != 0) {
			goto failed;
		}
	}

	err = dwc3_ep0_start_setup(dev);
	if (err == 0) {
		return 0;
	}

failed:
	priv->control.phase = EP0_IDLE;
	dwc3_submit_event(dev, UDC_EVT_ERROR, err);
	return err;
}

/* Preserve queued SETUP buffers. udc_setup_received() cancels obsolete
 * stages when the next packet arrives.
 */
static int dwc3_ep0_abort_xfer(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_ep *dep = &DEV_CFG(dev)->eps[dwc3_ep0_get_phys_ep_num(&priv->control)];

	if (priv->control.phase == EP0_SETUP_PHASE) {
		return 0;
	}
	if (priv->control.phase == EP0_IDLE) {
		return -EIO;
	}

	if ((dep->flags & DWC3_EP_TRANSFER_STARTED) != 0U) {
		const struct dwc3_ep_cmd_params params = {0};
		uint32_t cmd = DWC3_CMD_END | DWC3_CMD_IRQ |
			       FIELD_PREP(DWC3_CMD_ARGUMENT, dep->resource_index);
		int err = dwc3_ep_exec_cmd(dev, dep, cmd, &params);

		if (err != 0) {
			dwc3_submit_event(dev, UDC_EVT_ERROR, err);
			return err;
		}

		dep->flags &= ~DWC3_EP_TRANSFER_STARTED;
		dep->resource_index = 0U;
		udc_ep_set_busy(dep->cfg, false);
	}

	return dwc3_ep0_rearm_setup(dev, true);
}

static int dwc3_ep0_start_data_stage(const struct device *dev, struct dwc3_ep *dep,
				     struct net_buf *buf)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_control *ctrl = &priv->control;
	uint32_t mps = udc_mps_ep_size(dep->cfg);
	uint32_t bytes = ctrl->setup_len;
	void *payload;
	uint32_t tail;
	bool chain;

	if (mps == 0U) {
		return -EINVAL;
	}

	if (ctrl->data_in) {
		bytes = MIN(buf->len, bytes);
		payload = bytes != 0U ? buf->data : DEV_CFG(dev)->bounce;
		if (bytes != 0U) {
			sys_cache_data_flush_range(payload, bytes);
		}
	} else {
		if (net_buf_tailroom(buf) < bytes) {
			return -EMSGSIZE;
		}

		payload = net_buf_tail(buf);
		/* Preserve earlier bytes sharing the first cache line with the tail. */
		sys_cache_data_flush_and_invd_range(payload, bytes);
	}

	tail = bytes % mps;
	chain = ctrl->data_in ? (bytes != 0U && bytes < ctrl->setup_len && tail == 0U &&
				 udc_ep_buf_has_zlp(buf))
			      : tail != 0U;
	if (chain) {
		/* The second TRB absorbs OUT padding or terminates a short IN. */
		dwc3_ep0_prepare_trb(dev, 1, DEV_CFG(dev)->bounce, ctrl->data_in ? 0U : mps - tail,
				     DWC3_TRB_DATA, false);
	}

	ctrl->xfer_len = bytes;
	dwc3_ep0_prepare_trb(dev, 0, payload, bytes, DWC3_TRB_DATA, chain);
	return dwc3_ep0_start_xfer(dev, dep);
}

/* Queue arrivals and STATUS NotReady may occur in either order. */
static void dwc3_ep0_try_start_xfer(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_control *ctrl = &priv->control;
	struct dwc3_ep *dep;
	struct net_buf *buf;
	int err;

	if (ctrl->phase != EP0_DATA_PHASE && ctrl->phase != EP0_STATUS_PHASE) {
		return;
	}

	dep = &DEV_CFG(dev)->eps[dwc3_ep0_get_phys_ep_num(ctrl)];
	buf = udc_buf_peek(dep->cfg);
	if (buf == NULL || (dep->flags & DWC3_EP_TRANSFER_STARTED) != 0U) {
		return;
	}

	if (ctrl->phase == EP0_DATA_PHASE) {
		if (!udc_get_buf_info(buf)->data) {
			return;
		}

		err = dwc3_ep0_start_data_stage(dev, dep, buf);
	} else {
		enum dwc3_trb_kind kind = ctrl->setup_len != 0U ? DWC3_TRB_STATUS_AFTER_DATA
								: DWC3_TRB_STATUS_NO_DATA;

		if (!udc_get_buf_info(buf)->status) {
			return;
		}

		dwc3_ep0_prepare_trb(dev, 0, DEV_CFG(dev)->bounce, 0, kind, false);
		err = dwc3_ep0_start_xfer(dev, dep);
	}

	if (err == 0) {
		udc_ep_set_busy(dep->cfg, true);
	} else if (err == -ETIMEDOUT) {
		/* START may still own the buffer. Do not publish another TRB. */
		ctrl->phase = EP0_IDLE;
		dwc3_submit_event(dev, UDC_EVT_ERROR, err);
	} else {
		dwc3_submit_ep_event(dev, udc_buf_get(dep->cfg), err);
		(void)dwc3_ep0_rearm_setup(dev, true);
	}
}

static void dwc3_ep0_handle_setup(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct usb_setup_packet setup;
	uint16_t length;

	if (!priv->connected) {
		(void)dwc3_ep0_rearm_setup(dev, true);
		return;
	}

	memcpy(&setup, DEV_CFG(dev)->setup_buf, sizeof(setup));
	length = sys_le16_to_cpu(setup.wLength);
	priv->control = (struct dwc3_control){
		.phase = length != 0U ? EP0_DATA_PHASE : EP0_WAIT_STATUS,
		.setup_len = length,
		.data_in = length != 0U && (setup.bmRequestType & USB_EP_DIR_IN) != 0U,
	};
	udc_setup_received(dev, &setup);
}

static void dwc3_ep0_handle_xfer_done(const struct device *dev, struct dwc3_ep *dep,
				      uint32_t status)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_control *ctrl = &priv->control;
	struct usb_dwc3_trb *trb = DEV_CFG(dev)->ep0_trb;
	struct net_buf *buf;
	uint32_t remaining;
	int err = 0;

	if ((dep->flags & DWC3_EP_TRANSFER_STARTED) == 0U ||
	    dep->number != dwc3_ep0_get_phys_ep_num(ctrl)) {
		return;
	}

	if ((trb->control & DWC3_TRB_OWNED) != 0U) {
		return;
	}

	dep->flags &= ~DWC3_EP_TRANSFER_STARTED;
	dep->resource_index = 0U;
	if ((status & DWC3_XFER_BUS_ERROR) != 0U) {
		err = -EIO;
	}

	if (ctrl->phase == EP0_SETUP_PHASE) {
		if (err != 0) {
			(void)dwc3_ep0_rearm_setup(dev, true);
		} else {
			dwc3_ep0_handle_setup(dev);
		}
		return;
	}

	udc_ep_set_busy(dep->cfg, false);
	buf = udc_buf_peek(dep->cfg);
	if (buf == NULL || (ctrl->phase == EP0_DATA_PHASE ? !udc_get_buf_info(buf)->data
							  : !udc_get_buf_info(buf)->status)) {
		(void)dwc3_ep0_rearm_setup(dev, true);
		return;
	}

	/* Check the result before notifying the stack. Successful IN status
	 * can trigger post-status actions in the Chapter 9 handler.
	 */
	ctrl->new_setup = FIELD_GET(DWC3_TRB_RESULT, trb->count) == DWC3_TRB_NEW_SETUP;
	remaining = FIELD_GET(DWC3_TRB_BYTES, trb->count);
	if (ctrl->new_setup) {
		err = -ECONNRESET;
	} else if (ctrl->phase == EP0_DATA_PHASE && err == 0) {
		if (remaining > ctrl->xfer_len || (ctrl->data_in && remaining != 0U)) {
			err = -EIO;
		} else if (!ctrl->data_in) {
			sys_cache_data_invd_range(net_buf_tail(buf), ctrl->xfer_len);
			net_buf_add(buf, ctrl->xfer_len - remaining);
		}
	}

	dwc3_submit_ep_event(dev, udc_buf_get(dep->cfg), err);
	if (ctrl->phase == EP0_STATUS_PHASE || (err != 0 && !ctrl->new_setup)) {
		(void)dwc3_ep0_rearm_setup(dev, err != 0 && !ctrl->new_setup);
	} else {
		ctrl->phase = EP0_WAIT_STATUS;
	}
}

static void dwc3_ep0_handle_event(const struct device *dev, uint32_t event)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_control *ctrl = &priv->control;
	uint8_t ep = FIELD_GET(DWC3_EVT_EP, event);
	uint8_t code = FIELD_GET(DWC3_EVT_EP_CODE, event);
	uint8_t status = FIELD_GET(DWC3_EVT_EP_STATUS, event);

	if (code == DWC3_EP_DONE) {
		dwc3_ep0_handle_xfer_done(dev, &DEV_CFG(dev)->eps[ep], status);
	} else if (code == DWC3_EP_NOT_READY) {
		if (status == DWC3_NRDY_STATUS && ctrl->phase == EP0_WAIT_STATUS) {
			if (ctrl->new_setup || ep == ctrl->data_in) {
				(void)dwc3_ep0_rearm_setup(dev, true);
				return;
			}

			ctrl->phase = EP0_STATUS_PHASE;
			dwc3_ep0_try_start_xfer(dev);
		} else if (status == DWC3_NRDY_DATA && ctrl->phase == EP0_DATA_PHASE &&
			   ep != ctrl->data_in) {
			if (dwc3_ep0_abort_xfer(dev) != 0) {
				LOG_ERR("Failed to abort unexpected EP0 data stage");
			}
		}
	}
}

/* ------------------------------------------------------------------------- */
/* Non-control endpoints                                                     */
/* ------------------------------------------------------------------------- */

static uint32_t dwc3_get_xfer_size(const struct dwc3_ep *dep, struct net_buf *buf)
{
	return dwc3_ep_is_in(dep) ? buf->len : net_buf_tailroom(buf);
}

/* A request has one payload TRB and optionally an OUT pad or an IN ZLP.
 * Keep the whole request in the software queue until both slots fit.
 */
static uint16_t dwc3_ring_prepare_trbs(const struct device *dev, struct dwc3_ep *dep)
{
	struct dwc3_ring *ring = &dep->ring;
	uint32_t mps = udc_mps_ep_size(dep->cfg);
	bool in = dwc3_ep_is_in(dep);
	uint16_t used_before = ring->used;
	struct net_buf *buf;

	while (ring->used < DWC3_RING_CAPACITY && (buf = udc_buf_peek(dep->cfg)) != NULL) {
		uint32_t bytes = dwc3_get_xfer_size(dep, buf);
		uint32_t flags = in ? 0U : DWC3_TRB_CONTINUE_SHORT;
		uint32_t tail = bytes % mps;
		bool chain =
			in ? (bytes != 0U && tail == 0U && udc_ep_buf_has_zlp(buf)) : tail != 0U;
		uint16_t index = dwc3_ring_slot_index(ring, ring->used);
		void *payload = DEV_CFG(dev)->bounce;

		if (chain && ring->used + 2U > DWC3_RING_CAPACITY) {
			break;
		}

		buf = udc_buf_get(dep->cfg);
		if (bytes != 0U) {
			if (in) {
				payload = buf->data;
				sys_cache_data_flush_range(payload, bytes);
			} else {
				payload = net_buf_tail(buf);
				sys_cache_data_flush_and_invd_range(payload, bytes);
			}
		}

		/* An active resource can fetch the head as soon as HWO is visible. */
		if (chain) {
			uint16_t next = dwc3_ring_slot_index(ring, ring->used + 1U);

			ring->bufs[next] = NULL;
			dwc3_trb_publish(&ring->trbs[next], dwc3_dma_addr(DEV_CFG(dev)->bounce),
					 in ? 0U : mps - tail, DWC3_TRB_NORMAL,
					 flags | DWC3_TRB_IRQ);
		}

		ring->bufs[index] = buf;
		ring->used += chain ? 2U : 1U;
		dwc3_trb_publish(&ring->trbs[index], dwc3_dma_addr(payload),
				 !in && bytes == 0U ? mps : bytes, DWC3_TRB_NORMAL,
				 flags | (chain ? DWC3_TRB_CHAIN : DWC3_TRB_IRQ));
	}

	return ring->used - used_before;
}

static void dwc3_ep_start_or_update_xfer(const struct device *dev, struct dwc3_ep *dep)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_ep_cmd_params params = {0};
	struct dwc3_ring *ring = &dep->ring;
	uint32_t cmd;
	uint16_t new_trbs;
	int err;

	if (dep->cfg == NULL || (dep->flags & DWC3_EP_ENABLED) == 0U || !priv->connected) {
		return;
	}

	if ((dep->flags & (DWC3_EP_DMA_UNCERTAIN | DWC3_EP_DELAY_STOP | DWC3_EP_STALL)) != 0U) {
		dep->flags |= DWC3_EP_DELAY_START;
		return;
	}

	dep->flags &= ~DWC3_EP_DELAY_START;
	new_trbs = dwc3_ring_prepare_trbs(dev, dep);
	if (ring->used == 0U) {
		return;
	}

	if ((dep->flags & DWC3_EP_TRANSFER_STARTED) != 0U) {
		if (new_trbs == 0U) {
			return;
		}

		cmd = DWC3_CMD_UPDATE | FIELD_PREP(DWC3_CMD_ARGUMENT, dep->resource_index);
	} else {
		uint64_t dma = dwc3_dma_addr(&ring->trbs[ring->head]);

		params.param0 = (uint32_t)(dma >> 32U);
		params.param1 = (uint32_t)dma;
		cmd = DWC3_CMD_START;
	}

	udc_ep_set_busy(dep->cfg, true);
	err = dwc3_ep_exec_cmd(dev, dep, cmd, &params);
	if (err == -ETIMEDOUT) {
		/* Without a resource index only a confirmed halt can release DMA. */
		dep->flags |= DWC3_EP_DMA_UNCERTAIN;
		dwc3_submit_event(dev, UDC_EVT_ERROR, err);
	} else if (err != 0) {
		/* No completion will wake a rejected START. Return the requests. */
		if (dwc3_ep_stop_xfer(dev, dep, err, true) != 0) {
			LOG_ERR("Failed to cancel transfer on physical endpoint %u", dep->number);
		}
	}
}

/* A request is retired atomically with respect to ring accounting. A late
 * event must not consume the data slot while its padding slot is still busy.
 */
static bool dwc3_ring_complete_request(const struct device *dev, struct dwc3_ep *dep,
				       uint32_t event, int status)
{
	struct dwc3_ring *ring = &dep->ring;
	struct usb_dwc3_trb *first;
	struct usb_dwc3_trb *last;
	struct net_buf *buf;
	uint32_t length;
	uint32_t remaining;
	bool short_packet = (FIELD_GET(DWC3_EVT_EP_STATUS, event) & DWC3_XFER_SHORT) != 0U;

	if (ring->used == 0U) {
		return false;
	}

	first = &ring->trbs[ring->head];
	last = &ring->trbs[dwc3_ring_slot_index(ring, dwc3_ring_head_slot_count(ring) - 1)];
	if ((first->control & DWC3_TRB_OWNED) != 0U) {
		return false;
	}

	if (first != last) {
		/* A short OUT can skip padding, never the payload or an IN ZLP. */
		if ((last->control & DWC3_TRB_OWNED) != 0U &&
		    (!short_packet || dwc3_ep_is_in(dep))) {
			return false;
		}
	}

	remaining = FIELD_GET(DWC3_TRB_BYTES, first->count);
	buf = dwc3_ring_pop_request(ring);
	length = dwc3_get_xfer_size(dep, buf);
	if (dwc3_ep_is_in(dep)) {
		if (remaining != 0U && status == 0) {
			status = -EIO;
		}
	} else {
		uint32_t mps = udc_mps_ep_size(dep->cfg);
		bool overflow = length == 0U && remaining < mps;

		if (first != last && (last->control & DWC3_TRB_OWNED) == 0U) {
			uint32_t padding = mps - length % mps;

			overflow = FIELD_GET(DWC3_TRB_BYTES, last->count) < padding;
		}

		if (length != 0U) {
			sys_cache_data_invd_range(net_buf_tail(buf), length);
			net_buf_add(buf, length - MIN(length, remaining));
		}

		if (status == 0 && overflow) {
			status = -EOVERFLOW;
		}
	}

	last->control &= ~DWC3_TRB_OWNED;
	dwc3_submit_ep_event(dev, buf, status);
	return true;
}

static void dwc3_ep_handle_xfer_event(const struct device *dev, struct dwc3_ep *dep, uint32_t event)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t flags = FIELD_GET(DWC3_EVT_EP_STATUS, event);
	int status = (flags & DWC3_XFER_BUS_ERROR) != 0U ? -ECONNRESET : 0;

	if ((dep->flags & DWC3_EP_TRANSFER_STARTED) == 0U ||
	    (dep->flags & (DWC3_EP_PENDING_CANCEL | DWC3_EP_DMA_UNCERTAIN)) != 0U) {
		return;
	}

	/* consumed_bytes includes this event. Unsigned subtraction tolerates wrap. */
	if (dep->stale_bytes != 0U && priv->consumed_bytes - dep->stop_pos <= dep->stale_bytes) {
		return;
	}
	dep->stale_bytes = 0U;

	if (!dwc3_ring_complete_request(dev, dep, event, status)) {
		return;
	}

	if (FIELD_GET(DWC3_EVT_EP_CODE, event) == DWC3_EP_DONE) {
		dep->flags &= ~DWC3_EP_TRANSFER_STARTED;
		dep->resource_index = 0U;
	}

	udc_ep_set_busy(dep->cfg, dep->ring.used != 0U);
	dwc3_ep_start_or_update_xfer(dev, dep);
}

static int dwc3_ep_set_stall(const struct device *dev, struct dwc3_ep *dep, bool stall)
{
	const struct dwc3_ep_cmd_params params = {0};
	int ret;

	if ((dep->flags & DWC3_EP_DMA_UNCERTAIN) != 0U) {
		return -EIO;
	}

	if (stall) {
		ret = dwc3_ep_exec_cmd(dev, dep, DWC3_CMD_HALT, &params);
		if (ret != 0) {
			LOG_ERR("Failed to set stall on physical endpoint %u", dep->number);
		} else {
			dep->flags |= DWC3_EP_STALL;
			dep->flags &= ~DWC3_EP_PENDING_CLEAR_STALL;
		}

		return ret;
	}

	/* The controller clears the control endpoint stall on SETUP */
	if (dep->number <= 1U) {
		dep->flags &= ~DWC3_EP_STALL;
		return 0;
	}

	ret = dwc3_ep_stop_xfer(dev, dep, -ECONNABORTED, true);
	if (ret != 0) {
		return ret;
	}

	if ((dep->flags & DWC3_EP_DELAY_STOP) != 0U) {
		dep->flags |= DWC3_EP_PENDING_CLEAR_STALL;
		return 0;
	}

	return dwc3_ep_send_clear_stall(dev, dep);
}

static int dwc3_ep_finish_delayed_stop(const struct device *dev, struct dwc3_ep *dep)
{
	int err;

	if ((dep->flags & DWC3_EP_DMA_UNCERTAIN) != 0U) {
		return -EIO;
	}

	if ((dep->flags & DWC3_EP_DELAY_STOP) != 0U) {
		err = dwc3_ep_stop_xfer(dev, dep, dep->cancel_status, false);
		if (err != 0) {
			return err;
		}
	}

	if ((dep->flags & DWC3_EP_PENDING_CLEAR_STALL) != 0U) {
		err = dwc3_ep_send_clear_stall(dev, dep);
		if (err != 0) {
			dep->cfg->stat.halted = true;
			dwc3_submit_event(dev, UDC_EVT_ERROR, err);
			return err;
		}
	}

	if ((dep->flags & DWC3_EP_DELAY_START) != 0U) {
		dwc3_ep_start_or_update_xfer(dev, dep);
	}

	return 0;
}

static void dwc3_ep_handle_event(const struct device *dev, uint32_t event)
{
	uint8_t code = FIELD_GET(DWC3_EVT_EP_CODE, event);
	const struct udc_dwc3_config *config = dev->config;
	uint8_t epnum = FIELD_GET(DWC3_EVT_EP, event);
	struct dwc3_ep *dep;

	if (epnum >= 2U * config->num_bidir_eps || config->eps[epnum].cfg == NULL) {
		LOG_WRN("Spurious event, physical endpoint %u is not allocated", epnum);
		return;
	}

	dep = &config->eps[epnum];
	if (epnum <= 1) {
		dwc3_ep0_handle_event(dev, event);
	} else if ((dep->flags & DWC3_EP_ENABLED) != 0U &&
		   (code == DWC3_EP_PROGRESS || code == DWC3_EP_DONE)) {
		dwc3_ep_handle_xfer_event(dev, dep, event);
	}
}

/* ------------------------------------------------------------------------- */
/* Device events                                                             */
/* ------------------------------------------------------------------------- */

static void dwc3_handle_disconnect(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;

	if (udc_is_suspended(dev)) {
		udc_set_suspended(dev, false);
	}

	if (dwc3_set_link_state(dev, DWC3_LINK_RX_DET) != 0) {
		LOG_WRN("Failed to enter Rx.Detect on disconnect");
	}

	reg = dwc3_readl(dev, DWC3_DCTL);
	reg &= ~(DWC3_DCTL_INITU1ENA | DWC3_DCTL_INITU2ENA);
	dwc3_write_dctl_safe(dev, reg);

	priv->reset_pending = false;
	priv->connected = false;
	priv->speed = DWC3_SPEED_UNKNOWN;
	priv->control.new_setup = false;
	dwc3_set_link_state_events(dev, false);

	if (dwc3_ep0_abort_xfer(dev) != 0) {
		LOG_WRN("Failed to abort EP0 on disconnect");
	}
	dwc3_stop_all_data_eps(dev, DWC3_STOP_ACTIVE);

	/*
	 * Without VBUS detection the stack is not told: the next bus reset
	 * brings it back to the default state.
	 */
	LOG_INF("Disconnected");
}

static void dwc3_handle_bus_reset(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;
	int err;

	if (udc_is_suspended(dev)) {
		udc_set_suspended(dev, false);
	}

	/* No new transfers until the transfers in progress are ended */
	priv->reset_pending = false;
	priv->connected = false;

	/*
	 * Before 1.88a no Disconnect event comes when a SETUP packet is
	 * pending in the FIFO, handle the disconnect here then.
	 */
	if (dwc3_revision_before(priv, 0x188aU) && priv->control.new_setup) {
		dwc3_handle_disconnect(dev);
	}

	/* A bus reset finds the control endpoint in the SETUP phase */
	err = dwc3_ep0_abort_xfer(dev);

	/* Active transfers end on a bus reset, databook table 4-2 */
	dwc3_stop_all_data_eps(dev, DWC3_STOP_ACTIVE);
	if (err != 0) {
		LOG_ERR("Failed to recover EP0 on bus reset: %d", err);
	} else {
		priv->connected = true;
	}

	reg = dwc3_readl(dev, DWC3_DCTL);
	reg &= ~DWC3_DCTL_TEST;
	dwc3_write_dctl_safe(dev, reg);
	dwc3_set_link_state_events(dev, false);
	dwc3_clear_all_stalls(dev);

	reg = dwc3_readl(dev, DWC3_DCFG);
	reg &= ~DWC3_DCFG_ADDRESS;
	dwc3_writel(dev, DWC3_DCFG, reg);

	/* The stack learns about the reset with the speed, on Connect Done */
}

static void dwc3_configure_lpm(const struct device *dev)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	bool supported = priv->ip != DWC3_IP || priv->revision > DWC3_RELEASE(0x194aU);
	bool enable =
		supported && priv->speed < DWC3_SPEED_SUPER && !props->usb2_gadget_lpm_disable;
	uint32_t dctl;

	/* Leave the capability bit untouched on revisions without USB 2.0 LPM. */
	if (enable || props->usb2_gadget_lpm_disable) {
		uint32_t dcfg = dwc3_readl(dev, DWC3_DCFG) & ~DWC3_DCFG_LPM;

		dwc3_writel(dev, DWC3_DCFG, dcfg | (enable ? DWC3_DCFG_LPM : 0U));
	}

	dctl = dwc3_readl(dev, DWC3_DCTL) & ~DWC3_DCTL_HIRD;
	if (enable) {
		uint32_t resume = props->hird_threshold | (props->is_utmi_l1_suspend ? BIT(4) : 0U);

		dctl &= ~DWC3_DCTL_L1_HIBER_EN;
		dctl |= FIELD_PREP(DWC3_DCTL_HIRD, resume);
		if (!dwc3_revision_before(priv, 0x240aU) && props->has_lpm_erratum) {
			dctl &= ~DWC3_DCTL_NYET;
			dctl |= FIELD_PREP(DWC3_DCTL_NYET, props->lpm_nyet_threshold);
		}
	}
	dwc3_write_dctl_safe(dev, dctl);
}

static void dwc3_notify_reset(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	int err = udc_submit_event(dev, UDC_EVT_RESET, 0);

	/* K_NO_WAIT returns -ENOMSG when the stack event queue is full. */
	priv->reset_pending = err == -ENOMSG || err == -EAGAIN;
	if (err != 0 && !priv->reset_pending) {
		LOG_ERR("Failed to submit USB reset: %d", err);
	}
}

static void dwc3_handle_connect_done(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint16_t mps0 = USB_CONTROL_EP_MPS;
	uint32_t reg;
	uint8_t speed;
	int ret;

	reg = dwc3_readl(dev, DWC3_DSTS);
	speed = reg & DWC3_SPEED_CODE;

	switch (speed) {
	case DWC3_CODE_SSP:
		priv->speed = DWC3_SPEED_SUPER_PLUS;
		mps0 = 512U;
		break;
	case DWC3_CODE_SS:
		/* Before 1.90a the USB3 reset event can be missing */
		if (dwc3_revision_before(priv, 0x190aU)) {
			dwc3_handle_bus_reset(dev);
		}

		priv->speed = DWC3_SPEED_SUPER;
		mps0 = 512U;
		break;
	case DWC3_CODE_HS:
		priv->speed = DWC3_SPEED_HIGH;
		break;
	case DWC3_CODE_FS:
	default:
		priv->speed = DWC3_SPEED_FULL;
		break;
	}

	LOG_INF("Connected at %s speed", priv->speed >= DWC3_SPEED_SUPER  ? "super"
					 : priv->speed == DWC3_SPEED_HIGH ? "high"
									  : "full");

	dwc3_configure_lpm(dev);

	/* Control endpoint packet size of the connection speed */
	config->eps[0].cfg->mps = mps0;
	config->eps[1].cfg->mps = mps0;

	ret = dwc3_ep_enable(dev, &config->eps[0], DWC3_CFG_MODIFY);
	if (ret == 0) {
		ret = dwc3_ep_enable(dev, &config->eps[1], DWC3_CFG_MODIFY);
	}

	if (ret != 0) {
		LOG_ERR("Failed to reconfigure the control endpoint: %d", ret);
		dwc3_submit_event(dev, UDC_EVT_ERROR, ret);
		return;
	}

	dwc3_notify_reset(dev);
}

static void dwc3_handle_wakeup(const struct device *dev, uint32_t event_info)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);

	priv->link_state = event_info & DWC3_LINK_MASK;

	if (udc_is_suspended(dev)) {
		udc_set_suspended(dev, false);
		dwc3_submit_event(dev, UDC_EVT_RESUME, 0);
	}
}

static void dwc3_notify_suspend(const struct device *dev)
{
	if (!udc_is_suspended(dev)) {
		udc_set_suspended(dev, true);
		dwc3_submit_event(dev, UDC_EVT_SUSPEND, 0);
	}
}

static void dwc3_handle_link_state_change(const struct device *dev, uint32_t event_info)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint8_t next = event_info & DWC3_LINK_MASK;
	uint32_t pwropt = FIELD_GET(DWC3_HW_POWER, priv->hwparams[1]);

	/* Before 2.50a without hibernation, U3 to Resume is spurious */
	if (dwc3_revision_before(priv, 0x250aU) && pwropt != DWC3_POWER_HIBERNATE &&
	    priv->link_state == DWC3_LINK_U3 && next == DWC3_LINK_RESUME) {
		return;
	}

	switch (next) {
	case DWC3_LINK_U0:
		/* Remote wakeup done */
		if (priv->link_events) {
			dwc3_set_link_state_events(dev, false);
		}

		dwc3_handle_wakeup(dev, event_info);
		break;
	case DWC3_LINK_U1:
		if (priv->speed == DWC3_SPEED_SUPER) {
			dwc3_notify_suspend(dev);
		}
		break;
	case DWC3_LINK_U2:
	case DWC3_LINK_U3:
		dwc3_notify_suspend(dev);
		break;
	case DWC3_LINK_RESUME:
		dwc3_handle_wakeup(dev, event_info);
		break;
	default:
		break;
	}

	priv->link_state = next;
}

static void dwc3_handle_suspend(const struct device *dev, uint32_t event_info)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint8_t next = event_info & DWC3_LINK_MASK;

	if (next == DWC3_LINK_U3) {
		dwc3_notify_suspend(dev);
	}

	priv->link_state = next;
}

static void dwc3_handle_device_event(const struct device *dev, uint32_t event)
{
	uint8_t code = FIELD_GET(DWC3_EVT_DEVICE_CODE, event);
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t event_info = FIELD_GET(DWC3_EVT_DEVICE_INFO, event);

	switch (code) {
	case DWC3_BUS_DISCONNECT:
		dwc3_handle_disconnect(dev);
		break;
	case DWC3_BUS_RESET:
		LOG_DBG("Bus reset");
		dwc3_handle_bus_reset(dev);
		break;
	case DWC3_BUS_CONNECTED:
		dwc3_handle_connect_done(dev);
		break;
	case DWC3_BUS_WAKE:
		dwc3_handle_wakeup(dev, event_info);
		break;
	case DWC3_BUS_LINK_CHANGE:
		dwc3_handle_link_state_change(dev, event_info);
		break;
	case DWC3_BUS_SUSPEND:
		/* An U3/L2-L1 suspend event since 2.30a */
		if (!dwc3_revision_before(priv, 0x230aU)) {
			dwc3_handle_suspend(dev, event_info);
		}
		break;
	case DWC3_BUS_SOF:
		udc_submit_sof_event(dev);
		break;
	case DWC3_BUS_ERROR:
		LOG_WRN("Erratic error");
		break;
	case DWC3_EVENT_OVERFLOW:
		dwc3_submit_event(dev, UDC_EVT_ERROR, -EOVERFLOW);
		break;
	case DWC3_DEVICE_CMD_DONE:
		break;
	default:
		LOG_WRN("Unknown device event %u", code);
	}
}

static void dwc3_dispatch_event(const struct device *dev, uint32_t event)
{
	if ((event & DWC3_EVT_OTHER) == 0U) {
		dwc3_ep_handle_event(dev, event);
	} else if ((event & DWC3_EVT_SOURCE) == 0U) {
		dwc3_handle_device_event(dev, event);
	} else {
		LOG_ERR("Unknown event 0x%08x", event);
	}
}

/* One snapshot per lock acquisition. Copy and acknowledge a word before
 * dispatch so a stop issued by its handler can measure the remaining FIFO.
 */
static void dwc3_process_event_buf(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t pending = dwc3_readl(dev, DWC3_GEVNTCOUNT) & DWC3_EVENT_BYTES;

	if (pending > DWC3_EVENT_BUFFER_SIZE) {
		/* Do not acknowledge memory that the controller did not reserve. */
		dwc3_writel(dev, DWC3_GEVNTSIZ, DWC3_EVENT_MASK_IRQ | DWC3_EVENT_BUFFER_SIZE);
		dwc3_submit_event(dev, UDC_EVT_ERROR, -EOVERFLOW);
		return;
	}

	while (pending != 0U) {
		uint32_t *slot = &config->evt_buf[priv->event_pos / sizeof(*slot)];
		uint32_t event;

		event = *slot;
		barrier_dmem_fence_full();
		priv->event_pos = (priv->event_pos + sizeof(event)) % DWC3_EVENT_BUFFER_SIZE;
		priv->consumed_bytes += sizeof(event);
		pending -= sizeof(event);
		dwc3_writel(dev, DWC3_GEVNTCOUNT, sizeof(event));
		dwc3_dispatch_event(dev, event);
		/* Leave subsequent SETUP events in the hardware FIFO with IRQ masked.
		 * During halt we must drain the FIFO even if the stack cannot run.
		 */
		if (priv->reset_pending && priv->connected) {
			return;
		}
	}

	if (priv->imod_interval != 0) {
		dwc3_writel(dev, DWC3_GEVNTCOUNT, DWC3_EVENT_BUSY);
		dwc3_writel(dev, DWC3_DEV_IMOD, priv->imod_interval);
	}

	/* A nonempty FIFO raises the level interrupt again on unmask. */
	dwc3_writel(dev, DWC3_GEVNTSIZ, DWC3_EVENT_BUFFER_SIZE);
}

static void udc_dwc3_isr_handler(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);

	if ((dwc3_readl(dev, DWC3_GEVNTCOUNT) & DWC3_EVENT_BYTES) != 0U) {
		dwc3_writel(dev, DWC3_GEVNTSIZ, DWC3_EVENT_MASK_IRQ | DWC3_EVENT_BUFFER_SIZE);
		k_event_post(&priv->drv_evt, BIT(DWC3_DRV_EVT_IRQ));
	}
}

/* ------------------------------------------------------------------------- */
/* Core initialization                                                       */
/* ------------------------------------------------------------------------- */

static void dwc3_set_phy_suspend(const struct device *dev, bool enable)
{
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	uint32_t reg;

	reg = dwc3_readl(dev, DWC3_GUSB3PIPECTL);
	if (enable && !props->dis_u3_susphy_quirk) {
		reg |= DWC3_PIPE_SUSPHY;
	} else {
		reg &= ~DWC3_PIPE_SUSPHY;
	}

	dwc3_writel(dev, DWC3_GUSB3PIPECTL, reg);

	reg = dwc3_readl(dev, DWC3_GUSB2PHYCFG);
	if (enable && !props->dis_u2_susphy_quirk) {
		reg |= DWC3_USB2_SUSPEND;
	} else {
		reg &= ~DWC3_USB2_SUSPEND;
	}

	dwc3_writel(dev, DWC3_GUSB2PHYCFG, reg);
}

static void dwc3_set_port_capability(const struct device *dev, uint32_t mode)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;

	reg = dwc3_readl(dev, DWC3_GCTL);

	/* A dual-role controller suspends no PHY while it changes its role */
	if (FIELD_GET(DWC3_HW_ROLE, priv->hwparams[0]) == DWC3_HW_DUAL &&
	    FIELD_GET(DWC3_GCTL_ROLE, reg) != mode) {
		dwc3_set_phy_suspend(dev, false);
	}

	reg &= ~DWC3_GCTL_ROLE;
	reg |= FIELD_PREP(DWC3_GCTL_ROLE, mode);
	dwc3_writel(dev, DWC3_GCTL, reg);
}

static int dwc3_core_soft_reset(const struct device *dev)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	bool wait_clocks = priv->ip == DWC32_IP ||
			   (priv->ip == DWC31_IP && priv->revision >= DWC31_RELEASE_190A);
	uint32_t polls = wait_clocks ? 10U : 1000U;
	uint32_t ctrl = dwc3_readl(dev, DWC3_DCTL);

	dwc3_write_dctl_safe(dev, (ctrl & ~DWC3_DCTL_RUN_STOP) | DWC3_DCTL_CSFTRST);
	for (uint32_t i = 0U; i < polls; i++) {
		if ((dwc3_readl(dev, DWC3_DCTL) & DWC3_DCTL_CSFTRST) == 0U) {
			/* Older USB 3.1 cores report completion before the PHY settles. */
			if (priv->ip == DWC31_IP && priv->revision <= DWC31_RELEASE_180A) {
				k_msleep(50);
			}
			return 0;
		}

		if (wait_clocks) {
			k_msleep(20);
		} else {
			k_busy_wait(1);
		}
	}

	return -ETIMEDOUT;
}

static uint32_t dwc3_build_pipe_config(const struct dwc3_props *props, uint32_t initial)
{
	uint32_t mask = DWC3_PIPE_SUSPHY | DWC3_PIPE_UX_EXIT_PX;
	uint32_t options = (props->rx_detect_poll_quirk ? DWC3_PIPE_RX_DETOPOLL : 0U) |
			   (props->lfps_filter_quirk ? DWC3_PIPE_LFPSFILT : 0U) |
			   (props->del_p1p2p3_quirk ? DWC3_PIPE_DEP1P2P3_EN : 0U) |
			   (props->req_p1p2p3_quirk ? DWC3_PIPE_REQP1P2P3 : 0U) |
			   (props->dis_rxdet_inp3_quirk ? DWC3_PIPE_DISRXDETINP3 : 0U) |
			   (props->u2ss_inp3_quirk ? DWC3_PIPE_U2SSINP3OK : 0U);

	/* An explicit disable wins even if firmware enabled the delay. */
	if (props->dis_del_phy_power_chg_quirk) {
		mask |= DWC3_PIPE_DEPOCHANGE;
	} else if (props->del_phy_power_chg_quirk) {
		options |= DWC3_PIPE_DEPOCHANGE;
	}

	if (props->tx_de_emphasis_quirk) {
		mask |= DWC3_PIPE_DEEMPHASIS;
		options |= FIELD_PREP(DWC3_PIPE_DEEMPHASIS, props->tx_de_emphasis);
	}

	return (initial & ~mask) | options;
}

static void dwc3_phy_setup(const struct device *dev)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	uint32_t pipe = dwc3_readl(dev, DWC3_GUSB3PIPECTL);
	uint32_t clear = DWC3_USB2_SUSPEND | DWC3_USB2_SLEEP;
	uint32_t set = props->dis_enblslpm_quirk ? 0U : DWC3_USB2_SLEEP;
	uint32_t usb2;

	dwc3_writel(dev, DWC3_GUSB3PIPECTL, dwc3_build_pipe_config(props, pipe));
	usb2 = dwc3_readl(dev, DWC3_GUSB2PHYCFG);

	if (props->ulpi_ext_vbus_drv) {
		set |= DWC3_USB2_EXT_VBUS;
	}
	if (props->gfladj_refclk_lpm_sel || props->dis_u2_freeclk_exists_quirk) {
		clear |= DWC3_USB2_FREE_CLOCK;
	}

	if (props->hsphy_mode == DWC3_HSPHY_MODE_UTMI ||
	    props->hsphy_mode == DWC3_HSPHY_MODE_UTMIW) {
		bool wide = props->hsphy_mode == DWC3_HSPHY_MODE_UTMIW;

		clear |= DWC3_USB2_WIDE | DWC3_USB2_TURNAROUND;
		set |= FIELD_PREP(DWC3_USB2_TURNAROUND, wide ? 5U : 9U);
		set |= wide ? DWC3_USB2_WIDE : 0U;
	}

	if (FIELD_GET(DWC3_HW_HS, priv->hwparams[3]) == DWC3_HS_SELECTABLE) {
		switch (props->hsphy_interface) {
		case DWC3_HSPHY_INTERFACE_ULPI:
			/* Latch the interface selection before changing port timing. */
			usb2 |= DWC3_USB2_ULPI;
			dwc3_writel(dev, DWC3_GUSB2PHYCFG, usb2);
			break;
		case DWC3_HSPHY_INTERFACE_UTMI:
			clear |= DWC3_USB2_ULPI;
			break;
		default:
			break;
		}
	}

	dwc3_writel(dev, DWC3_GUSB2PHYCFG, (usb2 & ~clear) | set);
}

static void dwc3_core_setup_global_control(const struct device *dev)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	uint32_t power = FIELD_GET(DWC3_HW_POWER, priv->hwparams[1]);
	bool dedicated = FIELD_GET(DWC3_HW_ROLE, priv->hwparams[0]) == DWC3_HW_DEVICE;
	bool force_clock = priv->ip == DWC31_IP && priv->revision == DWC31_RELEASE_200A &&
			   !dedicated && power != DWC3_POWER_NONE;
	uint32_t control = dwc3_readl(dev, DWC3_GCTL);

	control &= ~(DWC3_GCTL_SCALEDOWN | DWC3_GCTL_DISSCRAMBLE);
	if (dwc3_revision_before(priv, 0x190aU)) {
		control |= DWC3_GCTL_U2RSTECN;
	}
	if (props->u2exit_lfps_quirk) {
		control |= DWC3_GCTL_U2EXIT_LFPS;
	}
	if ((priv->hwparams[6] & DWC3_HW_FPGA) != 0U && props->disable_scramble_quirk) {
		control |= DWC3_GCTL_DISSCRAMBLE;
	}

	/* STAR 4846132 takes priority over automatic device clock gating. */
	if (force_clock) {
		control |= DWC3_GCTL_DSBLCLKGTNG;
	} else if (power == DWC3_POWER_CLOCK) {
		control &= ~DWC3_GCTL_DSBLCLKGTNG;
	}
	if (power == DWC3_POWER_HIBERNATE) {
		control |= DWC3_GCTL_GBLHIBERNATIONEN;
	}

	dwc3_writel(dev, DWC3_GCTL, control);
}

static uint32_t dwc3_clk_rate(const struct dwc3_clk *clk)
{
	uint32_t rate = 0U;

	if (!IS_ENABLED(CONFIG_CLOCK_CONTROL) || clk->dev == NULL) {
		return 0;
	}

	if (clock_control_get_rate(clk->dev, clk->subsys, &rate) != 0) {
		return 0;
	}

	return rate;
}

static void dwc3_configure_timing(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	const struct dwc3_props *props = config->props;
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t suspend_hz = dwc3_clk_rate(&config->susp_clk);
	uint32_t ref_hz = dwc3_clk_rate(&config->ref_clk);
	uint32_t ref_ns = ref_hz != 0U ? NSEC_PER_SEC / ref_hz : props->ref_clk_per;
	uint32_t gfladj;

	if (suspend_hz != 0U) {
		uint32_t gctl = dwc3_readl(dev, DWC3_GCTL);
		uint32_t current = FIELD_GET(DWC3_GCTL_POWER_SCALE, gctl);
		uint32_t minimum = DIV_ROUND_UP(suspend_hz, 16000U);

		if (current < minimum || current > 3U * minimum) {
			gctl &= ~DWC3_GCTL_POWER_SCALE;
			gctl |= FIELD_PREP(DWC3_GCTL_POWER_SCALE, minimum);
			dwc3_writel(dev, DWC3_GCTL, gctl);
		}
	}

	if (ref_ns > FIELD_GET(DWC3_GUCTL_REFCLKPER, DWC3_GUCTL_REFCLKPER)) {
		LOG_WRN("Reference period %u ns does not fit", ref_ns);
		ref_ns = 0U;
	}
	if (ref_ns != 0U) {
		uint32_t guctl = dwc3_readl(dev, DWC3_GUCTL) & ~DWC3_GUCTL_REFCLKPER;

		dwc3_writel(dev, DWC3_GUCTL, guctl | FIELD_PREP(DWC3_GUCTL_REFCLKPER, ref_ns));
	}

	if (dwc3_revision_before(priv, 0x250aU) || (ref_ns == 0U && props->fladj == 0U)) {
		return;
	}

	gfladj = dwc3_readl(dev, DWC3_GFLADJ);
	if (props->fladj != 0U && FIELD_GET(DWC3_GFLADJ_30MHZ, gfladj) != props->fladj) {
		gfladj &= ~DWC3_GFLADJ_30MHZ;
		gfladj |= FIELD_PREP(DWC3_GFLADJ_30MHZ, props->fladj) | DWC3_GFLADJ_30MHZ_SDBND_SEL;
	}

	if (ref_ns != 0U) {
		/* Count the nanoseconds lost per second by truncating the period.
		 * Scale the deficit to one 125 us microframe. An explicit integer
		 * period has no fractional remainder.
		 */
		uint32_t accounted = ref_hz != 0U ? ref_hz * ref_ns : NSEC_PER_SEC;
		uint64_t lost = NSEC_PER_SEC - accounted;
		uint32_t correction = lost * 125000U / accounted;
		uint32_t half_ticks = 480000000U / (ref_hz != 0U ? ref_hz : NSEC_PER_SEC / ref_ns);

		gfladj &= ~(DWC3_GFLADJ_240MHZDECR_PLS1 | DWC3_GFLADJ_240MHZDECR |
			    DWC3_GFLADJ_REFCLK);
		gfladj |= FIELD_PREP(DWC3_GFLADJ_240MHZDECR, half_ticks / 2U) |
			  FIELD_PREP(DWC3_GFLADJ_240MHZDECR_PLS1, half_ticks % 2U) |
			  FIELD_PREP(DWC3_GFLADJ_REFCLK, correction);
		if (props->gfladj_refclk_lpm_sel) {
			gfladj |= DWC3_GFLADJ_REFCLK_LPM_SEL;
		}
	}
	dwc3_writel(dev, DWC3_GFLADJ, gfladj);
}

static void dwc3_set_incr_burst_type(const struct device *dev)
{
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	uint32_t incrx_size;
	bool undef_length;
	uint32_t cfg;

	if (props->incr_burst_len == 0U) {
		return;
	}

	/* One value selects INCRx bursts, more allow undefined length ones */
	undef_length = props->incr_burst_len > 1U;
	incrx_size = props->incr_burst[0];
	for (uint32_t i = 1U; i < props->incr_burst_len; i++) {
		incrx_size = MAX(incrx_size, props->incr_burst[i]);
	}

	cfg = dwc3_readl(dev, DWC3_GSBUSCFG0);
	cfg &= ~DWC3_BURST_TYPES;
	if (undef_length) {
		cfg |= DWC3_BURST_INCR;
	}

	/* The fixed burst bits encode log2(beats) - 1 for INCR4 through INCR256. */
	if (incrx_size >= 4U && incrx_size <= 256U && is_power_of_two(incrx_size)) {
		cfg |= BIT(LOG2(incrx_size) - 1);
	} else if (incrx_size != 1U) {
		LOG_ERR("Invalid snps,incr-burst-type-adjustment %u", incrx_size);
	}

	dwc3_writel(dev, DWC3_GSBUSCFG0, cfg);
}

static void dwc3_setup_event_buffer(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint64_t dma = dwc3_dma_addr(config->evt_buf);
	uint32_t reg;

	priv->event_pos = 0U;
	dwc3_writel(dev, DWC3_GEVNTADRLO, (uint32_t)dma);
	dwc3_writel(dev, DWC3_GEVNTADRHI, (uint32_t)(dma >> 32U));
	dwc3_writel(dev, DWC3_GEVNTSIZ, FIELD_PREP(DWC3_EVENT_SIZE, DWC3_EVENT_BUFFER_SIZE));

	/* Clear stale events */
	reg = dwc3_readl(dev, DWC3_GEVNTCOUNT);
	dwc3_writel(dev, DWC3_GEVNTCOUNT, reg);
}

static void dwc3_set_fifo_threshold(const struct device *dev, uint32_t offset, uint32_t packets,
				    uint32_t burst)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t count_mask = DWC31_THRESHOLD_COUNT;
	uint32_t burst_mask = DWC31_THRESHOLD_BURST;
	uint32_t enable = DWC31_THRESHOLD_ENABLE;
	uint32_t value;

	if (packets == 0U || burst == 0U) {
		return;
	}

	if (priv->ip == DWC3_IP) {
		count_mask = DWC3_THRESHOLD_COUNT;
		burst_mask = offset == DWC3_GRXTHRCFG ? DWC3_RX_BURST : DWC3_TX_BURST;
		enable = DWC3_THRESHOLD_ENABLE;
	}

	value = dwc3_readl(dev, offset) & ~(count_mask | burst_mask);
	value |= enable | FIELD_PREP(count_mask, packets) | FIELD_PREP(burst_mask, burst);
	dwc3_writel(dev, offset, value);
}

static void dwc3_configure_device(const struct device *dev)
{
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t value;

	if (dwc3_revision_before(priv, 0x250aU)) {
		return;
	}

	if (priv->ip == DWC3_IP && priv->revision >= DWC3_RELEASE(0x310aU)) {
		value = dwc3_readl(dev, DWC3_GUCTL2) | DWC3_GUCTL2_RST_ACTBITLATER;
		dwc3_writel(dev, DWC3_GUCTL2, value);
		if (priv->revision == DWC3_RELEASE(0x320aU)) {
			/* STAR 9001285599: omit the PM timer ECN on 3.20a. */
			value = dwc3_readl(dev, DWC3_GUCTL2);
			dwc3_writel(dev, DWC3_GUCTL2, value & ~DWC3_GUCTL2_LC_TIMER);
		}
	}

	value = dwc3_readl(dev, DWC3_GUCTL1);
	if (!dwc3_revision_before(priv, 0x290aU)) {
		value |= DWC3_GUCTL1_DEV_L1_EXIT_BY_HW;
		if (priv->ip == DWC3_IP) {
			value &= ~DWC3_GUCTL1_DEV_FORCE_20_CLK_FOR_30_CLK;
			if (priv->maximum_speed == DWC3_SPEED_FULL ||
			    priv->maximum_speed == DWC3_SPEED_HIGH) {
				value |= DWC3_GUCTL1_DEV_FORCE_20_CLK_FOR_30_CLK;
			}
		}
	}

	if (!dwc3_revision_before(priv, 0x300aU)) {
		value |= DWC3_GUCTL1_DEV_DECOUPLE_L1L2_EVT;
	}

	if (props->dis_tx_ipgap_linecheck_quirk) {
		value |= DWC3_GUCTL1_TX_IPGAP_LINECHECK_DIS;
	}
	if (props->parkmode_disable_ss_quirk) {
		value |= DWC3_GUCTL1_PARKMODE_DISABLE_SS;
	}
	if (props->parkmode_disable_hs_quirk) {
		value |= DWC3_GUCTL1_PARKMODE_DISABLE_HS;
	}

	dwc3_writel(dev, DWC3_GUCTL1, value);
}

static int dwc3_core_init(const struct device *dev)
{
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	const struct dwc3_vendor_quirks *ops = DEV_CFG(dev)->quirks;
	int err;

	dwc3_phy_setup(dev);
	if (ops != NULL && ops->phy_init != NULL) {
		err = ops->phy_init(dev);
		if (err != 0) {
			return err;
		}
	}

	err = dwc3_core_soft_reset(dev);
	if (err != 0) {
		goto exit_phy;
	}

	dwc3_core_setup_global_control(dev);
	dwc3_configure_timing(dev);
	dwc3_set_incr_burst_type(dev);

	if (ops != NULL && ops->phy_power_on != NULL) {
		err = ops->phy_power_on(dev);
		if (err != 0) {
			goto exit_phy;
		}
	}

	dwc3_setup_event_buffer(dev);
	dwc3_configure_device(dev);
	dwc3_set_fifo_threshold(dev, DWC3_GRXTHRCFG, props->rx_thr_num_pkt, props->rx_max_burst);
	dwc3_set_fifo_threshold(dev, DWC3_GTXTHRCFG, props->tx_thr_num_pkt, props->tx_max_burst);
	return 0;

exit_phy:
	(void)dwc3_phy_exit(dev);
	return err;
}

static void dwc3_init_device_params(const struct device *dev)
{
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t hwparam_gen = FIELD_GET(DWC3_HW_SS, priv->hwparams[3]);

	/* IMOD works around STAR 9000961433 of DWC_usb3 3.00a, and is harmless */
	if (dwc3_has_imod(priv)) {
		priv->imod_interval = 1U;
	}

	priv->maximum_speed = props->maximum_speed;
	if (priv->maximum_speed == DWC3_SPEED_UNKNOWN) {
		switch (hwparam_gen) {
		case DWC3_SS_GEN2:
			priv->maximum_speed = DWC3_SPEED_SUPER_PLUS;
			break;
		case DWC3_SS_GEN1:
			priv->maximum_speed =
				priv->ip == DWC32_IP ? DWC3_SPEED_SUPER_PLUS : DWC3_SPEED_SUPER;
			break;
		case DWC3_SS_NONE:
			priv->maximum_speed = DWC3_SPEED_HIGH;
			break;
		default:
			priv->maximum_speed = DWC3_SPEED_SUPER;
			break;
		}
	}

	/* Keep the negotiated speed within the enabled descriptor set. */
	if (!IS_ENABLED(CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED)) {
		priv->maximum_speed = MIN(priv->maximum_speed, DWC3_SPEED_FULL);
	} else {
		priv->maximum_speed = MIN(priv->maximum_speed, DWC3_SPEED_HIGH);
	}
}

static void dwc3_set_device_speed(const struct device *dev)
{
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;

	reg = dwc3_readl(dev, DWC3_DCFG);
	reg &= ~DWC3_SPEED_CODE;

	/*
	 * Before 2.20a, forcing USB 2.0 mode makes Run/Stop metastable,
	 * STAR#9000525659, so the speed stays SuperSpeed.
	 */
	if (dwc3_revision_before(priv, 0x220aU) && !props->dis_metastability_quirk) {
		reg |= DWC3_CODE_SS;
	} else if (priv->maximum_speed == DWC3_SPEED_FULL ||
		   priv->maximum_speed == DWC3_SPEED_LOW) {
		reg |= DWC3_CODE_FS;
	} else {
		reg |= DWC3_CODE_HS;
	}

	if (priv->ip == DWC32_IP) {
		reg &= ~DWC3_DCFG_LANES;
	}

	dwc3_writel(dev, DWC3_DCFG, reg);
}

static int dwc3_set_run_stop(const struct device *dev, bool enable)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t saved = dwc3_readl(dev, DWC3_GUSB2PHYCFG);
	uint32_t hold = DWC3_USB2_SUSPEND | DWC3_USB2_SLEEP;
	uint32_t reg;
	int err = -ETIMEDOUT;

	if ((saved & hold) != 0U) {
		dwc3_writel(dev, DWC3_GUSB2PHYCFG, saved & ~hold);
	}

	reg = dwc3_readl(dev, DWC3_DCTL);
	if (enable) {
		if (priv->ip == DWC3_IP && priv->revision <= DWC3_RELEASE(0x187aU)) {
			reg &= ~DWC3_DCTL_TARGET;
			reg |= FIELD_PREP(DWC3_DCTL_TARGET, DWC3_LINK_RX_DET);
		}

		if (!dwc3_revision_before(priv, 0x194aU)) {
			reg &= ~DWC3_DCTL_KEEP_CONNECT;
		}

		reg |= DWC3_DCTL_RUN_STOP;
		dwc3_set_device_speed(dev);
	} else {
		reg &= ~DWC3_DCTL_RUN_STOP;
	}

	dwc3_write_dctl_safe(dev, reg);

	/* Halt cannot complete until pending events have been acknowledged. */
	for (uint32_t i = 0U; i < DWC3_RUN_STOP_TIMEOUT; i++) {
		k_msleep(1);
		if (!enable) {
			dwc3_process_event_buf(dev);
		}

		bool halted = (dwc3_readl(dev, DWC3_DSTS) & DWC3_DSTS_HALTED) != 0U;

		if (halted != enable) {
			err = 0;
			break;
		}
	}

	if ((saved & hold) != 0U) {
		reg = dwc3_readl(dev, DWC3_GUSB2PHYCFG);
		dwc3_writel(dev, DWC3_GUSB2PHYCFG, reg | (saved & hold));
	}

	return err;
}

static uint32_t dwc3_get_device_event_mask(const struct udc_dwc3_data *priv, bool sof)
{
	const uint32_t connection =
		BIT(DWC3_BUS_RESET) | BIT(DWC3_BUS_CONNECTED) | BIT(DWC3_BUS_DISCONNECT);
	const uint32_t service =
		BIT(DWC3_DEVICE_CMD_DONE) | BIT(DWC3_EVENT_OVERFLOW) | BIT(DWC3_BUS_ERROR);
	uint32_t power = BIT(DWC3_BUS_WAKE);

	/* Both link changes and suspend events are needed on 2.30a to 2.49a. */
	if (!dwc3_revision_before(priv, 0x230aU)) {
		power |= BIT(DWC3_BUS_SUSPEND);
	}
	if (dwc3_revision_before(priv, 0x250aU)) {
		power |= BIT(DWC3_BUS_LINK_CHANGE);
	}

	return connection | service | power | (sof ? BIT(DWC3_BUS_SOF) : 0U);
}

static void dwc3_enable_device_events(const struct device *dev)
{
	uint32_t mask =
		dwc3_get_device_event_mask(udc_get_private(dev), IS_ENABLED(CONFIG_UDC_ENABLE_SOF));

	dwc3_writel(dev, DWC3_DEVTEN, mask);
}

static void dwc3_set_nump(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t ram2_depth = FIELD_GET(DWC3_HW_RAM2_WORDS, priv->hwparams[7]);
	uint32_t bus_width = dwc3_get_bus_width_bits(priv);
	uint32_t nump;
	uint32_t reg;

	/* RxFIFO size less 3 SETUP packets and 16 bytes of clock crossing */
	nump = ((ram2_depth * bus_width / 8U) - 24 - 16) / 1024;
	nump = MIN(nump, 16);

	reg = dwc3_readl(dev, DWC3_DCFG);
	reg &= ~DWC3_DCFG_PACKETS;
	reg |= FIELD_PREP(DWC3_DCFG_PACKETS, nump);
	dwc3_writel(dev, DWC3_DCFG, reg);
}

static int dwc3_start_endpoints(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;
	int ret;

	if (priv->imod_interval != 0U) {
		dwc3_writel(dev, DWC3_DEV_IMOD, priv->imod_interval);
		dwc3_writel(dev, DWC3_GEVNTCOUNT, DWC3_EVENT_BUSY);
	} else if (dwc3_has_imod(priv)) {
		dwc3_writel(dev, DWC3_DEV_IMOD, 0);
	}

	/* DCFG.NUMP gives the NUMP of ACK TPs, rather than the controller */
	reg = dwc3_readl(dev, DWC3_GRXTHRCFG);
	if (priv->ip == DWC3_IP) {
		reg &= ~DWC3_THRESHOLD_ENABLE;
	} else {
		reg &= ~DWC31_THRESHOLD_ENABLE;
	}

	dwc3_writel(dev, DWC3_GRXTHRCFG, reg);
	dwc3_set_nump(dev);

	/* A single stream at a time */
	reg = dwc3_readl(dev, DWC3_DCFG);
	reg |= DWC3_DCFG_IGNORE_STREAM;
	dwc3_writel(dev, DWC3_DCFG, reg);

	if ((priv->hwparams[9] & DWC32_HW_MASTER) != 0U) {
		reg = dwc3_readl(dev, DWC3_DCFG1);
		reg &= ~DWC3_DCFG1_DIS_MST_ENH;
		dwc3_writel(dev, DWC3_DCFG1, reg);
	}

	ret = dwc3_start_ep_config(dev, 0);
	if (ret != 0) {
		LOG_ERR("Failed to configure the endpoints");
		return ret;
	}

	/* The stack may preallocate its SETUP buffer before Connect Done. */
	config->eps[0].cfg->mps = USB_CONTROL_EP_MPS;
	config->eps[1].cfg->mps = USB_CONTROL_EP_MPS;

	for (uint32_t i = 0U; i < 2U; i++) {
		config->eps[i].flags = 0U;
		ret = dwc3_ep_enable(dev, &config->eps[i], DWC3_CFG_INITIAL);
		if (ret != 0) {
			LOG_ERR("Failed to enable physical endpoint %u", i);
			return ret;
		}
	}

	/* Begin to receive SETUP packets */
	priv->control = (struct dwc3_control){0};
	priv->link_state = DWC3_LINK_SS_DIS;
	priv->num_active_eps = 0U;
	ret = dwc3_ep0_start_setup(dev);
	if (ret != 0) {
		return ret;
	}

	dwc3_enable_device_events(dev);
	dwc3_set_phy_suspend(dev, true);

	return 0;
}

static void dwc3_disable_ep0_and_events(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	uint32_t reg;

	dwc3_writel(dev, DWC3_DEVTEN, 0);

	for (uint32_t i = 0U; i < 2U; i++) {
		struct dwc3_ep *dep = &config->eps[i];

		reg = dwc3_readl(dev, DWC3_DALEPENA);
		reg &= ~BIT(dep->number);
		dwc3_writel(dev, DWC3_DALEPENA, reg);
		dep->flags &= DWC3_EP_RESOURCE_ALLOCATED;
	}
}

/* ------------------------------------------------------------------------- */
/* UDC API                                                                   */
/* ------------------------------------------------------------------------- */

static int udc_dwc3_ep_enqueue(const struct device *dev, struct udc_ep_config *const cfg,
			       struct net_buf *buf)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);

	if (USB_EP_GET_IDX(cfg->addr) != 0U && udc_mps_ep_size(cfg) == 0U) {
		return -EINVAL;
	}

	LOG_DBG("%p enqueue %p", dev, buf);
	udc_buf_put(cfg, buf);

	if (!cfg->stat.halted) {
		atomic_set_bit(&priv->xfer_new, dwc3_physical_ep_number(cfg->addr));
		k_event_post(&priv->drv_evt, BIT(DWC3_DRV_EVT_XFER));
	}

	return 0;
}

static int udc_dwc3_ep_dequeue(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct dwc3_ep *dep = dwc3_get_ep(dev, cfg->addr);
	int err = 0;

	if (dep->number > 1U) {
		err = dwc3_ep_stop_xfer(dev, dep, -ECONNABORTED, true);
	} else {
		struct udc_dwc3_data *priv = udc_get_private(dev);

		if (priv->state == DWC3_RUNNING &&
		    (priv->control.phase == EP0_IDLE ||
		     (priv->control.phase != EP0_SETUP_PHASE &&
		      (dep->flags & DWC3_EP_TRANSFER_STARTED) != 0U))) {
			err = dwc3_ep0_abort_xfer(dev);
			if (err != 0) {
				return err;
			}
		}

		udc_ep_set_busy(cfg, false);
	}

	/* The software queue never belongs to DMA, even if END failed. */
	udc_ep_cancel_queued(dev, cfg);
	return err;
}

static int udc_dwc3_ep_enable(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_ep *dep = dwc3_get_ep(dev, cfg->addr);
	int ret;

	LOG_DBG("Enable ep 0x%02x", cfg->addr);

	/* The control endpoint is enabled with the controller */
	if (USB_EP_GET_IDX(cfg->addr) == 0U) {
		return 0;
	}

	if (priv->state != DWC3_RUNNING) {
		return -EPERM;
	}

	if (priv->num_active_eps == 0U) {
		const struct udc_dwc3_config *config = dev->config;

		/* BEGIN_CONFIG reassigns resources for every data endpoint. */
		for (size_t i = 2U; i < 2U * config->num_bidir_eps; i++) {
			ret = dwc3_ep_finish_delayed_stop(dev, &config->eps[i]);
			if (ret != 0) {
				return ret;
			}
		}

		ret = dwc3_start_ep_config(dev, 2U);
	} else {
		ret = dwc3_ep_finish_delayed_stop(dev, dep);
	}
	if (ret != 0) {
		return ret;
	}

	dep->flags &= DWC3_EP_RESOURCE_ALLOCATED;

	ret = dwc3_ep_enable(dev, dep, DWC3_CFG_INITIAL);
	if (ret != 0) {
		LOG_ERR("Failed to enable ep 0x%02x: %d", cfg->addr, ret);
		return ret;
	}

	priv->num_active_eps++;

	return 0;
}

static int udc_dwc3_ep_disable(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_ep *dep = dwc3_get_ep(dev, cfg->addr);
	int err;

	LOG_DBG("Disable ep 0x%02x", cfg->addr);

	if (USB_EP_GET_IDX(cfg->addr) == 0U || (dep->flags & DWC3_EP_ENABLED) == 0U) {
		return 0;
	}

	/* Clearing a stall also stops the transfer, possibly at the next SETUP. */
	if ((dep->flags & DWC3_EP_STALL) != 0U) {
		err = dwc3_ep_set_stall(dev, dep, false);
	} else {
		err = dwc3_ep_stop_xfer(dev, dep, -ECONNABORTED, true);
	}
	if (err != 0) {
		return err;
	}

	/* Keep deferred END and CLEAR_STALL state until both commands finish. */
	dwc3_ep_deactivate(dev, dep);
	priv->num_active_eps--;
	return 0;
}

static int udc_dwc3_ep_set_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct dwc3_ep *dep = dwc3_get_ep(dev, cfg->addr);
	int ret;

	LOG_DBG("Set halt ep 0x%02x", cfg->addr);

	if (USB_EP_GET_IDX(cfg->addr) == 0U) {
		/* Protocol stall, cleared by the next SETUP packet */
		return dwc3_ep0_abort_xfer(dev);
	}

	ret = dwc3_ep_set_stall(dev, dep, true);
	if (ret == 0) {
		cfg->stat.halted = true;
	}

	return ret;
}

static int udc_dwc3_ep_clear_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_ep *dep = dwc3_get_ep(dev, cfg->addr);
	int ret;

	LOG_DBG("Clear halt ep 0x%02x", cfg->addr);

	ret = dwc3_ep_set_stall(dev, dep, false);
	if (ret != 0) {
		return ret;
	}

	cfg->stat.halted = false;

	/* Start the buffers queued while the endpoint was halted */
	atomic_set_bit(&priv->xfer_new, dep->number);
	k_event_post(&priv->drv_evt, BIT(DWC3_DRV_EVT_XFER));

	return 0;
}

static int udc_dwc3_set_address(const struct device *dev, const uint8_t addr)
{
	uint32_t reg;

	LOG_DBG("Set address %u", addr);

	reg = dwc3_readl(dev, DWC3_DCFG);
	reg &= ~DWC3_DCFG_ADDRESS;
	reg |= FIELD_PREP(DWC3_DCFG_ADDRESS, addr);
	dwc3_writel(dev, DWC3_DCFG, reg);

	return 0;
}

static int udc_dwc3_test_mode(const struct device *dev, const uint8_t mode, const bool dryrun)
{
	uint32_t reg;

	switch (mode) {
	case USB_SFS_TEST_MODE_J:
	case USB_SFS_TEST_MODE_K:
	case USB_SFS_TEST_MODE_SE0_NAK:
	case USB_SFS_TEST_MODE_PACKET:
	case USB_SFS_TEST_MODE_FORCE_ENABLE:
		break;
	default:
		return -EINVAL;
	}

	if (dryrun) {
		return 0;
	}

	reg = dwc3_readl(dev, DWC3_DCTL);
	reg &= ~DWC3_DCTL_TEST;
	reg |= mode << 1U;
	dwc3_write_dctl_safe(dev, reg);

	return 0;
}

static int udc_dwc3_host_wakeup(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;
	uint8_t link_state;
	int ret;

	/* Remote wakeup is only requested from early suspend or suspend */
	reg = dwc3_readl(dev, DWC3_DSTS);
	link_state = FIELD_GET(DWC3_DSTS_LINK, reg);

	switch (link_state) {
	case DWC3_LINK_RESET:
	case DWC3_LINK_RX_DET:
	case DWC3_LINK_U3:
	case DWC3_LINK_U2:
	case DWC3_LINK_U1:
	case DWC3_LINK_RESUME:
		break;
	default:
		return -EINVAL;
	}

	/* The link state change to U0 tells when the wakeup is done */
	dwc3_set_link_state_events(dev, true);

	ret = dwc3_set_link_state(dev, DWC3_LINK_RECOV);
	if (ret != 0) {
		LOG_ERR("Failed to put the link in recovery");
		dwc3_set_link_state_events(dev, false);
		return ret;
	}

	/* Recent versions write the zeroes to the link change request */
	if (dwc3_revision_before(priv, 0x194aU)) {
		reg = dwc3_readl(dev, DWC3_DCTL);
		reg &= ~DWC3_DCTL_LINK_REQUEST;
		dwc3_writel(dev, DWC3_DCTL, reg);
	}

	return 0;
}

static enum udc_bus_speed udc_dwc3_device_speed(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);

	switch (priv->speed) {
	case DWC3_SPEED_SUPER:
	case DWC3_SPEED_SUPER_PLUS:
		return UDC_BUS_SPEED_SS;
	case DWC3_SPEED_HIGH:
		return UDC_BUS_SPEED_HS;
	case DWC3_SPEED_FULL:
		return UDC_BUS_SPEED_FS;
	default:
		return UDC_BUS_UNKNOWN;
	}
}

static void dwc3_quiesce_controller(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);

	DEV_CFG(dev)->irq_disable_func(dev);
	dwc3_disable_ep0_and_events(dev);
	dwc3_writel(dev, DWC3_GEVNTSIZ, DWC3_EVENT_MASK_IRQ | DWC3_EVENT_BUFFER_SIZE);
	priv->reset_pending = false;
	priv->connected = false;
	if (udc_is_suspended(dev)) {
		udc_set_suspended(dev, false);
	}
	priv->speed = DWC3_SPEED_UNKNOWN;
	priv->state = DWC3_RESTART;
	atomic_clear(&priv->xfer_new);
	k_event_clear(&priv->drv_evt, BIT(DWC3_DRV_EVT_IRQ) | BIT(DWC3_DRV_EVT_XFER));
}

static int udc_dwc3_enable(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	int err;

	/* A disconnect or an incomplete start leaves endpoint resources stale. */
	if (priv->state == DWC3_RESTART) {
		err = dwc3_core_soft_reset(dev);
		if (err != 0) {
			return err;
		}

		dwc3_stop_all_data_eps(dev, DWC3_STOP_HALTED);
		dwc3_setup_event_buffer(dev);
	}

	err = dwc3_start_endpoints(dev);
	if (err != 0) {
		dwc3_quiesce_controller(dev);
		return err;
	}

	DEV_CFG(dev)->irq_enable_func(dev);
	err = dwc3_set_run_stop(dev, true);
	if (err != 0) {
		if (dwc3_set_run_stop(dev, false) != 0) {
			LOG_ERR("Failed to halt after startup timeout");
		}

		dwc3_quiesce_controller(dev);
		return err;
	}

	priv->state = DWC3_RUNNING;
	LOG_INF("Controller started");
	return 0;
}

static int udc_dwc3_disable(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	int64_t deadline;
	int abort_err = 0;
	int err;

	if (priv->state != DWC3_RUNNING) {
		return 0;
	}

	priv->reset_pending = false;
	priv->connected = false;
	dwc3_stop_all_data_eps(dev, DWC3_STOP_ACTIVE);

	/* The caller holds the UDC lock. Drain events here until EP0 is idle. */
	deadline = k_uptime_get() + DWC3_PULL_UP_TIMEOUT;
	while (priv->control.phase != EP0_SETUP_PHASE && k_uptime_get() < deadline) {
		k_msleep(1);
		dwc3_process_event_buf(dev);
	}

	if (priv->control.phase != EP0_SETUP_PHASE) {
		abort_err = dwc3_ep0_abort_xfer(dev);
	}

	err = dwc3_set_run_stop(dev, false);
	dwc3_quiesce_controller(dev);
	/* Only a confirmed halt or reset permits returning outstanding DMA buffers. */
	if (err == 0 || dwc3_core_soft_reset(dev) == 0) {
		dwc3_stop_all_data_eps(dev, DWC3_STOP_HALTED);
	} else {
		LOG_ERR("Controller failed to halt and reset");
	}

	return abort_err != 0 ? abort_err : err;
}

static int udc_dwc3_init(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	int err;

	err = dwc3_core_init(dev);
	if (err != 0) {
		LOG_ERR("Core initialization failed: %d", err);
		return err;
	}

	dwc3_set_port_capability(dev, DWC3_ROLE_DEVICE);
	err = udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT, USB_EP_TYPE_CONTROL, 64, 0);
	if (err == 0) {
		err = udc_ep_enable_internal(dev, USB_CONTROL_EP_IN, USB_EP_TYPE_CONTROL, 64, 0);
		if (err == 0) {
			priv->state = DWC3_READY;
			return 0;
		}

		if (udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT) != 0) {
			LOG_WRN("Failed to disable EP0 OUT during cleanup");
		}
	}

	(void)dwc3_phy_release(dev);
	return err;
}

static int udc_dwc3_shutdown(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	int out_err;
	int in_err;
	int phy_err;

	in_err = udc_ep_disable_internal(dev, USB_CONTROL_EP_IN);
	out_err = udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT);
	phy_err = dwc3_phy_release(dev);
	priv->state = DWC3_OFFLINE;
	if (in_err != 0) {
		return in_err;
	}

	return out_err != 0 ? out_err : phy_err;
}

static bool dwc3_ep_is_reserved(const struct dwc3_props *props, uint32_t number)
{
	for (uint32_t i = 0U; i < props->reserved_eps_len; i++) {
		if (props->reserved_eps[i] == number) {
			return true;
		}
	}

	return false;
}

static uint32_t dwc3_fifo_size_bytes(const struct udc_dwc3_data *priv, uint32_t reg)
{
	uint32_t depth = reg & (priv->ip == DWC3_IP ? DWC3_FIFO_WORDS : DWC31_FIFO_WORDS);

	return depth * (dwc3_get_bus_width_bits(priv) / 8U);
}

static uint16_t dwc3_fifo_max_packet_size(uint32_t capacity, uint32_t reserved)
{
	return capacity > reserved ? MIN(capacity - reserved, 1024U) : 0;
}

static uint16_t dwc3_in_ep_mps(const struct device *dev, uint32_t number)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg = dwc3_readl(dev, DWC3_GTXFIFOSIZ(number / 2U));
	uint32_t overhead = dwc3_revision_before(priv, 0x290aU) ? 1U : 3U;

	return dwc3_fifo_max_packet_size(dwc3_fifo_size_bytes(priv, reg),
					 overhead * (dwc3_get_bus_width_bits(priv) / 8U));
}

static uint16_t dwc3_out_ep_mps(const struct device *dev)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg = dwc3_readl(dev, DWC3_GRXFIFOSIZ);

	/* Allow three SETUP packets and 16 bytes for clock domain crossing. */
	return dwc3_fifo_max_packet_size(dwc3_fifo_size_bytes(priv, reg),
					 3U * sizeof(struct usb_setup_packet) + 16U);
}

static int dwc3_identify_core(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;

	reg = dwc3_readl(dev, DWC3_GSNPSID);
	priv->ip = FIELD_GET(DWC3_ID_FAMILY, reg);

	/* DWC_usb4 controllers carry a DWC_usb32 */
	if (priv->ip == DWC4_IP) {
		priv->ip = DWC32_IP;
	}

	if (priv->ip == DWC3_IP) {
		priv->revision = reg;
	} else if (priv->ip == DWC31_IP || priv->ip == DWC32_IP) {
		priv->revision = dwc3_readl(dev, DWC3_VER_NUMBER);
		priv->version_type = dwc3_readl(dev, DWC3_VER_TYPE);
	} else {
		return -ENODEV;
	}

	return 0;
}

static int dwc3_register_eps(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint16_t out_mps = dwc3_out_ep_mps(dev);
	int err;

	for (uint32_t i = 0U; i < config->num_bidir_eps; i++) {
		struct udc_ep_config *out = &config->ep_cfg_out[i];
		struct udc_ep_config *in = &config->ep_cfg_in[i];
		uint32_t out_num = 2U * i;
		uint32_t in_num = 2U * i + 1U;

		if (out_num < priv->num_phys_eps && !dwc3_ep_is_reserved(config->props, out_num)) {
			out->caps.out = 1U;
			if (i == 0U) {
				out->caps.control = 1U;
				out->caps.mps = 512U;
			} else {
				out->caps.bulk = 1U;
				out->caps.interrupt = 1U;
				out->caps.mps = out_mps;
			}

			out->addr = USB_EP_DIR_OUT | i;
			err = udc_register_ep(dev, out);
			if (err != 0) {
				return err;
			}

			config->eps[out_num].cfg = out;
		}

		if (in_num < priv->num_phys_eps && !dwc3_ep_is_reserved(config->props, in_num)) {
			in->caps.in = 1U;
			if (i == 0U) {
				in->caps.control = 1U;
				in->caps.mps = 512U;
			} else {
				in->caps.bulk = 1U;
				in->caps.interrupt = 1U;
				in->caps.mps = dwc3_in_ep_mps(dev, in_num);
			}

			in->addr = USB_EP_DIR_IN | i;
			err = udc_register_ep(dev, in);
			if (err != 0) {
				return err;
			}

			config->eps[in_num].cfg = in;
		}

		config->eps[out_num].number = out_num;
		config->eps[in_num].number = in_num;

		if (i != 0U) {
			for (uint32_t n = out_num; n <= in_num; n++) {
				config->eps[n].ring = (struct dwc3_ring){
					.trbs = &config->trb_pools[n * DWC3_TRB_NUM],
					.bufs = &config->trb_bufs[n * DWC3_TRB_NUM],
				};
			}
		}
	}

	return 0;
}

static int dwc3_probe(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct udc_data *data = dev->data;
	int err;

	DEVICE_MMIO_NAMED_MAP(dev, base, K_MEM_CACHE_NONE);
	k_event_init(&priv->drv_evt);
	atomic_clear(&priv->xfer_new);

	err = dwc3_identify_core(dev);
	if (err != 0) {
		LOG_ERR("Not a DesignWare USB3 DRD core");
		return err;
	}

	for (uint32_t i = 0U; i < 9U; i++) {
		priv->hwparams[i] =
			dwc3_readl(dev, i == 8U ? DWC3_GHWPARAMS8 : DWC3_GHWPARAMS0 + 4U * i);
	}

	if (priv->ip == DWC32_IP) {
		priv->hwparams[9] = dwc3_readl(dev, DWC3_GHWPARAMS9);
	}

	if (FIELD_GET(DWC3_HW_ROLE, priv->hwparams[0]) == DWC3_HW_HOST) {
		LOG_ERR("Host-only controller");
		return -ENODEV;
	}

	priv->num_phys_eps = FIELD_GET(DWC3_HW_ENDPOINTS, priv->hwparams[3]);
	dwc3_init_device_params(dev);

	data->caps.rwup = true;
	data->caps.addr_before_status = true;
	data->caps.mps0 = UDC_MPS0_64;
	data->caps.hs = priv->maximum_speed >= DWC3_SPEED_HIGH;

	err = dwc3_register_eps(dev);
	if (err != 0) {
		LOG_ERR("Failed to register endpoints");
		return err;
	}

	config->make_thread(dev);

	LOG_INF("DWC3 %04x revision %08x, %u endpoints, %s speed", priv->ip, priv->revision,
		priv->num_phys_eps, priv->maximum_speed >= DWC3_SPEED_HIGH ? "high" : "full");

	return 0;
}

/* Probe resources live for the lifetime of a successfully registered device.
 * On error, restore only lines and gates with a known initial state.
 */
static int dwc3_driver_preinit(const struct device *dev, bool *restore)
{
	const struct udc_dwc3_config *config = dev->config;
	uint8_t resets = 0U;
	uint8_t clocks = 0U;
	int err;

	while (resets < config->num_resets) {
		const struct reset_dt_spec *line = &config->resets[resets];
		uint8_t asserted;

		if (!device_is_ready(line->dev)) {
			LOG_ERR_DEVICE_NOT_READY(line->dev);
			err = -ENODEV;
			goto rollback;
		}

		restore[resets] = reset_status_dt(line, &asserted) == 0 && asserted != 0U;
		err = reset_line_deassert_dt(line);
		if (err != 0) {
			goto rollback;
		}
		resets++;
	}

	while (clocks < config->num_clks) {
		err = dwc3_clock_acquire(&config->clks[clocks], &restore[resets + clocks]);
		if (err != 0) {
			goto rollback;
		}
		clocks++;
	}

	err = dwc3_probe(dev);
	if (err == 0) {
		return 0;
	}

rollback:
	while (clocks > 0U) {
		clocks--;
		(void)dwc3_clock_release(&config->clks[clocks], &restore[resets + clocks]);
	}

	while (resets > 0U) {
		resets--;
		if (restore[resets] && reset_line_assert_dt(&config->resets[resets]) != 0) {
			LOG_WRN("Cannot restore reset %u", resets);
		}
	}

	return err;
}

static void udc_dwc3_lock(const struct device *dev)
{
	udc_lock_internal(dev, K_FOREVER);
}

static void udc_dwc3_unlock(const struct device *dev)
{
	udc_unlock_internal(dev);
}

static void dwc3_handle_xfer_next(const struct device *dev, uint8_t number)
{
	const struct udc_dwc3_config *config = dev->config;

	if (number <= 1U) {
		dwc3_ep0_try_start_xfer(dev);
	} else if (number < 2U * config->num_bidir_eps && !config->eps[number].cfg->stat.halted) {
		dwc3_ep_start_or_update_xfer(dev, &config->eps[number]);
	}
}

static ALWAYS_INLINE void dwc3_thread_handler(void *const arg)
{
	const struct device *dev = (const struct device *)arg;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t work;

	/* Take only this wakeup. Posts arriving while waiting for the lock
	 * must remain visible to the next iteration.
	 */
	work = k_event_wait_safe(&priv->drv_evt, BIT(DWC3_DRV_EVT_IRQ) | BIT(DWC3_DRV_EVT_XFER),
				 false, K_FOREVER);
	udc_lock_internal(dev, K_FOREVER);
	if (priv->state == DWC3_RUNNING && (work & BIT(DWC3_DRV_EVT_IRQ)) != 0U) {
		dwc3_process_event_buf(dev);
		while (priv->reset_pending) {
			/* Let the USB thread drain its queue and take the UDC lock. */
			udc_unlock_internal(dev);
			k_msleep(1);
			udc_lock_internal(dev, K_FOREVER);
			if (!priv->reset_pending || priv->state != DWC3_RUNNING) {
				break;
			}

			dwc3_notify_reset(dev);
			if (!priv->reset_pending) {
				dwc3_process_event_buf(dev);
			}
		}
	}

	if (priv->state == DWC3_RUNNING && (work & BIT(DWC3_DRV_EVT_XFER)) != 0U) {
		uint32_t ep_bitmap = atomic_clear(&priv->xfer_new);

		while (ep_bitmap != 0U) {
			uint8_t number = find_lsb_set(ep_bitmap) - 1U;

			ep_bitmap &= ~BIT(number);
			dwc3_handle_xfer_next(dev, number);
		}
	}

	udc_unlock_internal(dev);
}

static const struct udc_api udc_dwc3_api = {
	.lock = udc_dwc3_lock,
	.unlock = udc_dwc3_unlock,
	.device_speed = udc_dwc3_device_speed,
	.init = udc_dwc3_init,
	.enable = udc_dwc3_enable,
	.disable = udc_dwc3_disable,
	.shutdown = udc_dwc3_shutdown,
	.set_address = udc_dwc3_set_address,
	.test_mode = udc_dwc3_test_mode,
	.host_wakeup = udc_dwc3_host_wakeup,
	.ep_enable = udc_dwc3_ep_enable,
	.ep_disable = udc_dwc3_ep_disable,
	.ep_set_halt = udc_dwc3_ep_set_halt,
	.ep_clear_halt = udc_dwc3_ep_clear_halt,
	.ep_enqueue = udc_dwc3_ep_enqueue,
	.ep_dequeue = udc_dwc3_ep_dequeue,
};

/* ------------------------------------------------------------------------- */
/* Devicetree                                                                */
/* ------------------------------------------------------------------------- */

/* The binding encodes a single byte as a uint8-array. */
#define DWC3_DT_U8(n, prop, def)                                                                   \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, prop), (DT_INST_PROP_BY_IDX(n, prop, 0)), (def))

#define DWC3_DT_ARRAY_DEFINE(n, prop, type, name)                                                  \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, prop),                                                \
		    (static const type name##_##n[] = DT_INST_PROP(n, prop);), ())

#define DWC3_DT_ARRAY_GET(n, prop, name)                                                           \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, prop), (name##_##n), (NULL))

#define DWC3_CHECK_EP(node, prop, idx)                                                             \
	BUILD_ASSERT(IN_RANGE(DT_PROP_BY_IDX(node, prop, idx), 2, 31),                             \
		     "DWC3 reserved physical endpoints must be in the range 2 to 31");

#define DWC3_CHECK_RESERVED(n)                                                                     \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, snps_reserved_endpoints),                              \
		   (DT_INST_FOREACH_PROP_ELEM(n, snps_reserved_endpoints, DWC3_CHECK_EP)))

#define DWC3_DT_PROPS_DEFINE(n)                                                                    \
	DWC3_CHECK_RESERVED(n)                                                                     \
	DWC3_DT_ARRAY_DEFINE(n, snps_incr_burst_type_adjustment, uint32_t, dwc3_incr_burst)        \
	DWC3_DT_ARRAY_DEFINE(n, snps_reserved_endpoints, uint8_t, dwc3_reserved_eps)               \
                                                                                                   \
	static const struct dwc3_props dwc3_props_##n = {                                          \
		.incr_burst =                                                                      \
			DWC3_DT_ARRAY_GET(n, snps_incr_burst_type_adjustment, dwc3_incr_burst),    \
		.incr_burst_len = DT_INST_PROP_LEN_OR(n, snps_incr_burst_type_adjustment, 0),      \
		.reserved_eps = DWC3_DT_ARRAY_GET(n, snps_reserved_endpoints, dwc3_reserved_eps),  \
		.reserved_eps_len = DT_INST_PROP_LEN_OR(n, snps_reserved_endpoints, 0),            \
		.fladj = DT_INST_PROP_OR(n, snps_quirk_frame_length_adjustment, 0),                \
		.ref_clk_per = DT_INST_PROP_OR(n, snps_ref_clock_period_ns, 0),                    \
		.maximum_speed = DT_INST_ENUM_IDX_OR(n, maximum_speed, -1) + 1,                    \
		.hsphy_mode = DT_INST_ENUM_IDX_OR(n, phy_type, -1) + 1,                            \
		.hsphy_interface = DT_INST_ENUM_IDX_OR(n, snps_hsphy_interface, -1) + 1,           \
		.lpm_nyet_threshold = DWC3_DT_U8(n, snps_lpm_nyet_threshold, 0xf),                 \
		.hird_threshold = DWC3_DT_U8(n, snps_hird_threshold, 12),                          \
		.tx_de_emphasis = DWC3_DT_U8(n, snps_tx_de_emphasis, 1),                           \
		.rx_thr_num_pkt = DWC3_DT_U8(n, snps_rx_thr_num_pkt, 0),                           \
		.rx_max_burst = DWC3_DT_U8(n, snps_rx_max_burst, 0),                               \
		.tx_thr_num_pkt = DWC3_DT_U8(n, snps_tx_thr_num_pkt, 0),                           \
		.tx_max_burst = DWC3_DT_U8(n, snps_tx_max_burst, 0),                               \
		.has_lpm_erratum = DT_INST_PROP(n, snps_has_lpm_erratum),                          \
		.is_utmi_l1_suspend = DT_INST_PROP(n, snps_is_utmi_l1_suspend),                    \
		.usb2_gadget_lpm_disable = DT_INST_PROP(n, snps_usb2_gadget_lpm_disable),          \
		.disable_scramble_quirk = DT_INST_PROP(n, snps_disable_scramble_quirk),            \
		.u2exit_lfps_quirk = DT_INST_PROP(n, snps_u2exit_lfps_quirk),                      \
		.u2ss_inp3_quirk = DT_INST_PROP(n, snps_u2ss_inp3_quirk),                          \
		.req_p1p2p3_quirk = DT_INST_PROP(n, snps_req_p1p2p3_quirk),                        \
		.del_p1p2p3_quirk = DT_INST_PROP(n, snps_del_p1p2p3_quirk),                        \
		.del_phy_power_chg_quirk = DT_INST_PROP(n, snps_del_phy_power_chg_quirk),          \
		.lfps_filter_quirk = DT_INST_PROP(n, snps_lfps_filter_quirk),                      \
		.rx_detect_poll_quirk = DT_INST_PROP(n, snps_rx_detect_poll_quirk),                \
		.dis_u3_susphy_quirk = DT_INST_PROP(n, snps_dis_u3_susphy_quirk),                  \
		.dis_u2_susphy_quirk = DT_INST_PROP(n, snps_dis_u2_susphy_quirk),                  \
		.dis_enblslpm_quirk = DT_INST_PROP(n, snps_dis_enblslpm_quirk),                    \
		.dis_u1_entry_quirk = DT_INST_PROP(n, snps_dis_u1_entry_quirk),                    \
		.dis_u2_entry_quirk = DT_INST_PROP(n, snps_dis_u2_entry_quirk),                    \
		.dis_rxdet_inp3_quirk = DT_INST_PROP(n, snps_dis_rxdet_inp3_quirk),                \
		.dis_u2_freeclk_exists_quirk = DT_INST_PROP(n, snps_dis_u2_freeclk_exists_quirk),  \
		.dis_del_phy_power_chg_quirk = DT_INST_PROP(n, snps_dis_del_phy_power_chg_quirk),  \
		.dis_tx_ipgap_linecheck_quirk =                                                    \
			DT_INST_PROP(n, snps_dis_tx_ipgap_linecheck_quirk),                        \
		.resume_hs_terminations = DT_INST_PROP(n, snps_resume_hs_terminations),            \
		.ulpi_ext_vbus_drv = DT_INST_PROP(n, snps_ulpi_ext_vbus_drv),                      \
		.parkmode_disable_ss_quirk = DT_INST_PROP(n, snps_parkmode_disable_ss_quirk),      \
		.parkmode_disable_hs_quirk = DT_INST_PROP(n, snps_parkmode_disable_hs_quirk),      \
		.gfladj_refclk_lpm_sel = DT_INST_PROP(n, snps_gfladj_refclk_lpm_sel_quirk),        \
		.tx_de_emphasis_quirk = DT_INST_PROP(n, snps_tx_de_emphasis_quirk),                \
		.dis_metastability_quirk = DT_INST_PROP(n, snps_dis_metastability_quirk),          \
	};

#define DWC3_CLK_BY_IDX(idx, n)                                                                    \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_IDX(n, idx)),                          \
		.subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_IDX(n, idx, clkid),       \
	}

#define DWC3_CLK_BY_NAME(n, name)                                                                  \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(n, name)),                        \
		.subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL_BY_NAME(n, name, clkid),     \
	}

/* Accept either clock name in the binding. */
#define DWC3_CLK_NAMED(n, name, legacy)                                                            \
	COND_CODE_1(DT_INST_CLOCKS_HAS_NAME(n, name), (DWC3_CLK_BY_NAME(n, name)),                 \
		    (COND_CODE_1(DT_INST_CLOCKS_HAS_NAME(n, legacy),                               \
				 (DWC3_CLK_BY_NAME(n, legacy)), ({0}))))

#define DWC3_CLKS_DEFINE(n)                                                                        \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, clocks),                                              \
		    (static const struct dwc3_clk dwc3_clks_##n[] = {                             \
			     LISTIFY(DT_INST_NUM_CLOCKS(n), DWC3_CLK_BY_IDX, (,), n)};),           \
		    ())

#define DWC3_RESET_BY_IDX(idx, n) RESET_DT_SPEC_INST_GET_BY_IDX(n, idx)

#define DWC3_RESETS_DEFINE(n)                                                                      \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, resets),                                              \
		    (static const struct reset_dt_spec dwc3_resets_##n[] = {                      \
			     LISTIFY(DT_INST_PROP_LEN(n, resets), DWC3_RESET_BY_IDX, (,), n)};),   \
		    ())

#define DWC3_CLKS_GET(n) COND_CODE_1(DT_INST_NODE_HAS_PROP(n, clocks), (dwc3_clks_##n), (NULL))

#define DWC3_RESETS_GET(n) COND_CODE_1(DT_INST_NODE_HAS_PROP(n, resets), (dwc3_resets_##n), (NULL))

#define DWC3_IRQ_FLAGS(n) COND_CODE_1(DT_INST_IRQ_HAS_CELL(n, flags), (DT_INST_IRQ(n, flags)), (0))

/* Adjacent TRBs can share a cache line while owned by different agents.
 * Cleaning one descriptor can overwrite a completion written by the controller.
 */
#define UDC_DWC3_DEVICE_DEFINE(n)                                                                  \
	BUILD_ASSERT(!IS_ENABLED(CONFIG_DCACHE) || IS_ENABLED(CONFIG_NOCACHE_MEMORY) ||            \
		     DT_INST_PROP(n, dma_coherent),                                                \
		     "DWC3 needs uncached descriptors or coherent DMA");                           \
                                                                                                   \
	K_THREAD_STACK_DEFINE(udc_dwc3_stack_##n, CONFIG_UDC_DWC3_STACK_SIZE);                     \
                                                                                                   \
	static void udc_dwc3_thread_##n(void *dev, void *arg1, void *arg2)                         \
	{                                                                                          \
		while (true) {                                                                     \
			dwc3_thread_handler(dev);                                                  \
		}                                                                                  \
	}                                                                                          \
                                                                                                   \
	static void udc_dwc3_make_thread_##n(const struct device *dev)                             \
	{                                                                                          \
		struct udc_dwc3_data *priv = udc_get_private(dev);                                 \
                                                                                                   \
		k_thread_create(&priv->thread_data, udc_dwc3_stack_##n,                            \
				K_THREAD_STACK_SIZEOF(udc_dwc3_stack_##n), udc_dwc3_thread_##n,    \
				(void *)dev, NULL, NULL,                                           \
				K_PRIO_COOP(CONFIG_UDC_DWC3_THREAD_PRIORITY), K_ESSENTIAL,         \
				K_NO_WAIT);                                                        \
		k_thread_name_set(&priv->thread_data, dev->name);                                  \
	}                                                                                          \
                                                                                                   \
	static void udc_dwc3_irq_enable_func_##n(const struct device *dev)                         \
	{                                                                                          \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static void udc_dwc3_irq_disable_func_##n(const struct device *dev)                        \
	{                                                                                          \
		irq_disable(DT_INST_IRQN(n));                                                      \
	}                                                                                          \
                                                                                                   \
	static int dwc3_driver_preinit_##n(const struct device *dev)                               \
	{                                                                                          \
		bool restore[MAX(1, DT_INST_PROP_LEN_OR(n, resets, 0) +                            \
					    DT_INST_PROP_LEN_OR(n, clocks, 0))];                   \
                                                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), udc_dwc3_isr_handler,       \
			    DEVICE_DT_INST_GET(n), DWC3_IRQ_FLAGS(n));                             \
                                                                                                   \
		return dwc3_driver_preinit(dev, restore);                                          \
	}                                                                                          \
                                                                                                   \
	DWC3_DT_PROPS_DEFINE(n)                                                                    \
	DWC3_CLKS_DEFINE(n)                                                                        \
	DWC3_RESETS_DEFINE(n)                                                                      \
                                                                                                   \
	static struct udc_ep_config ep_cfg_out_##n[DT_INST_PROP(n, num_bidir_endpoints)];          \
	static struct udc_ep_config ep_cfg_in_##n[DT_INST_PROP(n, num_bidir_endpoints)];           \
	static struct dwc3_ep dwc3_eps_##n[2 * DT_INST_PROP(n, num_bidir_endpoints)];              \
                                                                                                   \
	static __nocache uint32_t dwc3_evt_buf_##n[DWC3_EVENT_BUFFER_SIZE / 4] __aligned(64);      \
	static __nocache struct usb_dwc3_trb dwc3_ep0_trb_##n[2] __aligned(64);                    \
	static __nocache struct usb_dwc3_trb                                                       \
		dwc3_trbs_##n[2 * DT_INST_PROP(n, num_bidir_endpoints) * DWC3_TRB_NUM]             \
		__aligned(64);                                                                     \
	static struct net_buf                                                                      \
		*dwc3_trb_bufs_##n[2 * DT_INST_PROP(n, num_bidir_endpoints) * DWC3_TRB_NUM];       \
	static __nocache uint8_t dwc3_setup_buf_##n[8] __aligned(64);                              \
	static __nocache uint8_t dwc3_bounce_##n[DWC3_BOUNCE_SIZE] __aligned(64);                  \
                                                                                                   \
	static const struct udc_dwc3_config udc_dwc3_config_##n = {                                \
		DEVICE_MMIO_NAMED_ROM_INIT(base, DT_DRV_INST(n)),                                  \
		.num_bidir_eps = DT_INST_PROP(n, num_bidir_endpoints),                             \
		.ep_cfg_in = ep_cfg_in_##n,                                                        \
		.ep_cfg_out = ep_cfg_out_##n,                                                      \
		.eps = dwc3_eps_##n,                                                               \
		.trb_pools = dwc3_trbs_##n,                                                        \
		.trb_bufs = dwc3_trb_bufs_##n,                                                     \
		.evt_buf = dwc3_evt_buf_##n,                                                       \
		.ep0_trb = dwc3_ep0_trb_##n,                                                       \
		.setup_buf = dwc3_setup_buf_##n,                                                   \
		.bounce = dwc3_bounce_##n,                                                         \
		.props = &dwc3_props_##n,                                                          \
		.clks = DWC3_CLKS_GET(n),                                                          \
		.num_clks = DT_INST_PROP_LEN_OR(n, clocks, 0),                                     \
		.ref_clk = DWC3_CLK_NAMED(n, ref, ref_clk),                                        \
		.susp_clk = DWC3_CLK_NAMED(n, suspend, suspend_clk),                               \
		.resets = DWC3_RESETS_GET(n),                                                      \
		.num_resets = DT_INST_PROP_LEN_OR(n, resets, 0),                                   \
		.quirks = UDC_DWC3_VENDOR_QUIRK_GET(n),                                            \
		.quirk_data = UDC_DWC3_VENDOR_QUIRK_DATA_GET(n),                                   \
		.make_thread = udc_dwc3_make_thread_##n,                                           \
		.irq_enable_func = udc_dwc3_irq_enable_func_##n,                                   \
		.irq_disable_func = udc_dwc3_irq_disable_func_##n,                                 \
	};                                                                                         \
                                                                                                   \
	static struct udc_dwc3_data udc_priv_##n = {};                                             \
                                                                                                   \
	static struct udc_data udc_data_##n = {                                                    \
		.mutex = Z_MUTEX_INITIALIZER(udc_data_##n.mutex),                                  \
		.priv = &udc_priv_##n,                                                             \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, dwc3_driver_preinit_##n, NULL, &udc_data_##n,                     \
			      &udc_dwc3_config_##n, POST_KERNEL,                                   \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &udc_dwc3_api);

DWC3_FOREACH_DEVICE(UDC_DWC3_DEVICE_DEFINE)
