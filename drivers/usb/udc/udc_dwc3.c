/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Synopsys DesignWare Cores SuperSpeed USB 3.x device controller driver.
 *
 * The original port followed Linux DWC3. Endpoint commands are serialized
 * by the UDC lock. The worker and the control state machine share the same
 * transfer ownership rules as the synchronous UDC operations.
 */

#define DT_DRV_COMPAT snps_dwc3

#include "udc_common.h"
#include "udc_dwc3.h"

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

enum dwc3_drv_event_type {
	/* The interrupt handler masked the event buffer interrupt */
	DWC3_DRV_EVT_IRQ,
	/* New buffers are queued on physical endpoints in xfer_new */
	DWC3_DRV_EVT_XFER,
};

/* Size of the bounce buffer, the largest endpoint packet */
#define DWC3_BOUNCE_SIZE       1024
/* Time to wait for a control transfer to finish before a disconnect, in ms */
#define DWC3_PULL_UP_TIMEOUT   500
/* Maximum number of 1 us waits for a synchronous endpoint command. */
#define DWC3_EP_CMD_TIMEOUT    5000
/* The controller run state is sampled once per millisecond. */
#define DWC3_RUN_STOP_TIMEOUT  2000
#define DWC3_EVENT_BUFFER_SIZE CONFIG_UDC_DWC3_EVENT_BUFFER_SIZE

BUILD_ASSERT(DWC3_EVENT_BUFFER_SIZE % sizeof(uint32_t) == 0,
	     "DWC3 event buffer must hold whole event words");

static bool dwc3_before(const struct udc_dwc3_data *priv, uint16_t release)
{
	return priv->ip == DWC3_IP && priv->revision < DWC3_RELEASE(release);
}

static inline mm_reg_t dwc3_base(const struct device *dev)
{
	return DEVICE_MMIO_NAMED_GET(dev, base);
}

static inline uint32_t dwc3_readl(const struct device *dev, uint32_t offset)
{
	return sys_read32(dwc3_base(dev) + offset);
}

static inline void dwc3_writel(const struct device *dev, uint32_t offset, uint32_t value)
{
	sys_write32(value, dwc3_base(dev) + offset);
}

/*
 * TRBs, the event buffer and the SETUP buffer are in non-cacheable memory when
 * the system has it, and are kept coherent by hand otherwise.
 */
#define DWC3_DESC_CACHED (IS_ENABLED(CONFIG_DCACHE) && !IS_ENABLED(CONFIG_NOCACHE_MEMORY))

static inline void dwc3_desc_flush(void *addr, size_t size)
{
	if (DWC3_DESC_CACHED) {
		sys_cache_data_flush_range(addr, size);
	}
}

static inline void dwc3_desc_invd(void *addr, size_t size)
{
	if (DWC3_DESC_CACHED) {
		sys_cache_data_invd_range(addr, size);
	}
}

/* Memory is identity mapped for DMA */
static inline uint64_t dwc3_dma_addr(const void *addr)
{
	return (uint64_t)(uintptr_t)addr;
}

static inline uint8_t dwc3_ep_number(const uint8_t ep)
{
	return (USB_EP_GET_IDX(ep) << 1) | (USB_EP_DIR_IS_IN(ep) ? 1 : 0);
}

static inline struct dwc3_ep *dwc3_get_ep(const struct device *dev, const uint8_t ep)
{
	return &DEV_CFG(dev)->eps[dwc3_ep_number(ep)];
}

/* Firmware may have enabled a shared clock before Zephyr was started. */
static int dwc3_clock_acquire(const struct dwc3_clk *clk, bool *owned)
{
	enum clock_control_status previous;
	int err;

	if (!device_is_ready(clk->dev)) {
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
	return (priv->ip == DWC3_IP && priv->revision >= DWC3_RELEASE(0x300a)) ||
	       (priv->ip == DWC31_IP && priv->revision >= DWC31_RELEASE_120A) ||
	       priv->ip == DWC32_IP;
}

static uint32_t dwc3_mdwidth(const struct udc_dwc3_data *priv)
{
	uint32_t mdwidth = FIELD_GET(DWC3_HW_BUS_WIDTH, priv->hwparams[0]);

	if (priv->ip == DWC32_IP) {
		mdwidth += (priv->hwparams[6] & DWC32_HW_BUS_WIDTH_HIGH);
	}

	return mdwidth;
}

/* ------------------------------------------------------------------------- */
/* Device and endpoint commands                                              */
/* ------------------------------------------------------------------------- */

static void dwc3_gadget_dctl_write_safe(const struct device *dev, uint32_t value)
{
	/* A read-modify-write of DCTL must not request a link state change */
	value &= ~DWC3_DCTL_LINK_REQUEST;
	dwc3_writel(dev, DWC3_DCTL, value);
}

static int dwc3_gadget_set_link_state(const struct device *dev, uint8_t state)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	int retries = 10000;
	uint32_t reg;

	/* Wait until the device controller is ready, 1.94a and later */
	if (!dwc3_before(priv, 0x194a)) {
		while (--retries) {
			reg = dwc3_readl(dev, DWC3_DSTS);
			if (!(reg & DWC3_DSTS_NOT_READY)) {
				break;
			}

			k_busy_wait(5);
		}

		if (retries <= 0) {
			return -ETIMEDOUT;
		}
	}

	reg = dwc3_readl(dev, DWC3_DCTL);
	reg &= ~DWC3_DCTL_LINK_REQUEST;

	/* No action first, then the requested state */
	dwc3_writel(dev, DWC3_DCTL, reg);
	reg |= FIELD_PREP(DWC3_DCTL_LINK_REQUEST, state);
	dwc3_writel(dev, DWC3_DCTL, reg);

	if (!dwc3_before(priv, 0x194a)) {
		return 0;
	}

	retries = 10000;
	while (--retries) {
		reg = dwc3_readl(dev, DWC3_DSTS);
		if (FIELD_GET(DWC3_DSTS_LINK, reg) == state) {
			return 0;
		}

		k_busy_wait(5);
	}

	return -ETIMEDOUT;
}

static void dwc3_gadget_enable_linksts_evts(const struct device *dev, bool set)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;

	/* Before 2.50a link state change events are always enabled */
	if (dwc3_before(priv, 0x250a)) {
		return;
	}

	reg = dwc3_readl(dev, DWC3_DEVTEN);
	if (set) {
		reg |= BIT(DWC3_BUS_LINK_CHANGE);
	} else {
		reg &= ~BIT(DWC3_BUS_LINK_CHANGE);
	}

	dwc3_writel(dev, DWC3_DEVTEN, reg);
	priv->linksts_evts = set;
}

struct dwc3_ep_cmd_params {
	uint32_t param0;
	uint32_t param1;
	uint32_t param2;
};

/* The caller holds the UDC mutex across the PHY override and command. */
static int wait_ep_result(const struct device *dev, struct dwc3_ep *dep, uint32_t op)
{
	uint32_t port = DWC3_DEPCMD(dep->number);

	for (unsigned int us = 0; us < DWC3_EP_CMD_TIMEOUT; us++) {
		uint32_t sample = dwc3_readl(dev, port);
		uint32_t status;

		if (sample & DWC3_CMD_ACTIVE) {
			k_busy_wait(1);
			continue;
		}

		status = FIELD_GET(DWC3_CMD_RESULT, sample);
		if (status != 0U) {
			LOG_DBG("EP %u command %u returned %u", dep->number, op, status);
			return status == DWC3_CMD_EXPIRED ? -EAGAIN : -EINVAL;
		}

		/* Only the successful START response grants a transfer resource. */
		if (op == DWC3_CMD_START) {
			dep->resource_index = FIELD_GET(DWC3_CMD_RESOURCE, sample);
			dep->flags |= DWC3_EP_TRANSFER_STARTED;
		}
		return 0;
	}

	return -ETIMEDOUT;
}

static int submit_ep_command(const struct device *dev, struct dwc3_ep *dep, uint32_t word,
			     const struct dwc3_ep_cmd_params *args)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t op = FIELD_GET(DWC3_CMD_OP, word);
	uint8_t ep = dep->number;

	if (op == DWC3_CMD_UPDATE) {
		/* Bulk and interrupt rings need only a doorbell after publishing TRBs. */
		if (dep->cfg == NULL || dep->cfg->attributes != USB_EP_TYPE_ISO) {
			barrier_dmem_fence_full();
			dwc3_writel(dev, DWC3_DEPCMD(ep),
				    word & ~(DWC3_CMD_ACTIVE | DWC3_CMD_IRQ));
			return 0;
		}
	} else {
		dwc3_writel(dev, DWC3_DEPCMDPAR0(ep), args->param0);
		dwc3_writel(dev, DWC3_DEPCMDPAR1(ep), args->param1);
		dwc3_writel(dev, DWC3_DEPCMDPAR2(ep), args->param2);
	}

	barrier_dmem_fence_full();
	dwc3_writel(dev, DWC3_DEPCMD(ep), word | DWC3_CMD_ACTIVE);

	/* Without RST_ACTBITLATER, END can clear ACTIVE before DMA drains. */
	if (op == DWC3_CMD_END && !(word & DWC3_CMD_IRQ) &&
	    (priv->ip != DWC3_IP || dwc3_before(priv, 0x310a))) {
		k_busy_wait(1000);
		return 0;
	}

	return wait_ep_result(dev, dep, op);
}

static int run_ep_command(const struct device *dev, struct dwc3_ep *dep, uint32_t word,
			  const struct dwc3_ep_cmd_params *args)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	const uint32_t sleep = DWC3_USB2_SLEEP | DWC3_USB2_SUSPEND;
	uint32_t phy;
	int err;

	if (priv->speed > DWC3_SPEED_HIGH && FIELD_GET(DWC3_CMD_OP, word) != DWC3_CMD_END) {
		return submit_ep_command(dev, dep, word, args);
	}

	phy = dwc3_readl(dev, DWC3_GUSB2PHYCFG);
	if ((phy & sleep) == 0U) {
		return submit_ep_command(dev, dep, word, args);
	}

	dwc3_writel(dev, DWC3_GUSB2PHYCFG, phy & ~sleep);
	err = submit_ep_command(dev, dep, word, args);
	dwc3_writel(dev, DWC3_GUSB2PHYCFG, dwc3_readl(dev, DWC3_GUSB2PHYCFG) | (phy & sleep));

	return err;
}

static int dwc3_send_clear_stall_ep_cmd(const struct device *dev, struct dwc3_ep *dep)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_ep_cmd_params params = {0};
	uint32_t cmd = DWC3_CMD_UNHALT;

	/* Since 2.60a, ClearPendIN goes with Clear Stall on SuperSpeed IN */
	if ((dep->number & 1) && !dwc3_before(priv, 0x260a) && priv->speed >= DWC3_SPEED_SUPER) {
		cmd |= DWC3_CMD_CLEAR_IN;
	}

	return run_ep_command(dev, dep, cmd, &params);
}

static int dwc3_gadget_start_config(const struct device *dev, unsigned int resource_index)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_ep_cmd_params params = {0};
	uint32_t cmd;
	int ret;

	if (resource_index != 0 && resource_index != 2) {
		return -EINVAL;
	}

	cmd = DWC3_CMD_BEGIN_CONFIG | FIELD_PREP(DWC3_CMD_ARGUMENT, resource_index);
	ret = run_ep_command(dev, &config->eps[0], cmd, &params);
	if (ret != 0) {
		return ret;
	}

	for (unsigned int i = resource_index; i < MIN(priv->num_eps, 2 * config->num_of_eps); i++) {
		config->eps[i].flags &= ~DWC3_EP_RESOURCE_ALLOCATED;
	}

	return 0;
}

static int program_endpoint(const struct device *dev, struct dwc3_ep *dep, uint32_t action)
{
	struct udc_ep_config *cfg = dep->cfg;
	uint8_t transfer = cfg->attributes & USB_EP_TRANSFER_TYPE_MASK;
	uint32_t fifo = (dep->number & 1U) ? dep->number / 2U : 0U;
	uint32_t interval = cfg->interval ? MIN(cfg->interval - 1U, 13U) : 0U;
	uint32_t events = transfer == USB_EP_TYPE_CONTROL ? DWC3_CFG_COMPLETE : DWC3_CFG_PROGRESS;

	if (dep->number < 2U || transfer == USB_EP_TYPE_ISO) {
		events |= DWC3_CFG_NOT_READY;
	}

	/* A single packet per burst. The default event buffer serves every endpoint. */
	const struct dwc3_ep_cmd_params cfg_words = {
		.param0 = action | FIELD_PREP(DWC3_CFG_TYPE, transfer) |
			  FIELD_PREP(DWC3_CFG_MPS, udc_mps_ep_size(cfg)) |
			  FIELD_PREP(DWC3_CFG_FIFO, fifo),
		.param1 = events | FIELD_PREP(DWC3_CFG_INTERVAL, interval) |
			  FIELD_PREP(DWC3_CFG_PHYSICAL_EP, dep->number),
	};

	return run_ep_command(dev, dep, DWC3_CMD_CONFIGURE, &cfg_words);
}

static int dwc3_gadget_set_xfer_resource(const struct device *dev, struct dwc3_ep *dep)
{
	struct dwc3_ep_cmd_params params = {0};
	int ret;

	if (dep->flags & DWC3_EP_RESOURCE_ALLOCATED) {
		return 0;
	}

	params.param0 = 1U;
	ret = run_ep_command(dev, dep, DWC3_CMD_RESOURCES, &params);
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

#define DWC3_RING_CAPACITY (DWC3_TRB_NUM - 1)

static uint16_t ring_slot(const struct dwc3_ring *ring, uint16_t offset)
{
	uint16_t slot = ring->head + offset;

	return slot >= DWC3_RING_CAPACITY ? slot - DWC3_RING_CAPACITY : slot;
}

/* Publish the ownership bit only after the address, count and flags are visible. */
static void trb_publish(struct usb_dwc3_trb *trb, uint64_t address, uint32_t bytes,
			enum dwc3_trb_kind kind, uint32_t flags)
{
	uint32_t control = FIELD_PREP(DWC3_TRB_KIND, kind) | flags;

	trb->addr_lo = (uint32_t)address;
	trb->addr_hi = (uint32_t)(address >> 32);
	trb->count = FIELD_PREP(DWC3_TRB_BYTES, bytes);
	trb->control = control;
	barrier_dmem_fence_full();
	trb->control = control | DWC3_TRB_OWNED;
	dwc3_desc_flush(trb, sizeof(*trb));
}

static void ring_reset(struct dwc3_ring *ring)
{
	size_t bytes = DWC3_TRB_NUM * sizeof(*ring->entries);

	ring->head = 0;
	ring->used = 0;
	memset(ring->owner, 0, DWC3_TRB_NUM * sizeof(*ring->owner));
	memset(ring->entries, 0, bytes);
	trb_publish(&ring->entries[DWC3_RING_CAPACITY], dwc3_dma_addr(ring->entries), 0,
		    DWC3_TRB_LINK, 0);
	dwc3_desc_flush(ring->entries, bytes);
}

static uint16_t ring_request_slots(const struct dwc3_ring *ring)
{
	return ring->used > 1 && ring->owner[ring_slot(ring, 1)] == NULL ? 2 : 1;
}

static struct net_buf *ring_pop(struct dwc3_ring *ring)
{
	struct net_buf *buf = ring->owner[ring->head];
	uint16_t slots = ring_request_slots(ring);

	ring->owner[ring->head] = NULL;
	ring->head = ring_slot(ring, slots);
	ring->used -= slots;
	return buf;
}

/* The stop command must finish before the stack can reuse these buffers. */
static void dwc3_ep_giveback_ring(const struct device *dev, struct dwc3_ep *dep, int err)
{
	while (dep->ring.used != 0) {
		struct net_buf *buf = ring_pop(&dep->ring);

		if (!(dep->number & 1U) && net_buf_tailroom(buf) != 0) {
			sys_cache_data_invd_range(net_buf_tail(buf), net_buf_tailroom(buf));
		}
		udc_submit_ep_event(dev, buf, err);
	}

	ring_reset(&dep->ring);
	dep->flags &= ~DWC3_EP_PENDING_CANCEL;

	if (dep->cfg != NULL) {
		udc_ep_set_busy(dep->cfg, false);
	}
}

static int __dwc3_gadget_ep_enable(const struct device *dev, struct dwc3_ep *dep, uint32_t action)
{
	uint8_t type = dep->cfg->attributes & USB_EP_TRANSFER_TYPE_MASK;
	int ret;

	ret = program_endpoint(dev, dep, action);
	if (ret != 0) {
		return ret;
	}

	ret = dwc3_gadget_set_xfer_resource(dev, dep);
	if (ret != 0) {
		return ret;
	}

	if (!(dep->flags & DWC3_EP_ENABLED)) {
		uint32_t reg;

		dep->flags |= DWC3_EP_ENABLED;

		reg = dwc3_readl(dev, DWC3_DALEPENA);
		reg |= BIT(dep->number);
		dwc3_writel(dev, DWC3_DALEPENA, reg);

		if (type == USB_EP_TYPE_CONTROL) {
			return 0;
		}

		ring_reset(&dep->ring);
	}

	/*
	 * Start a transfer on a TRB without HWO, so that new TRBs are always
	 * given to the controller with a No Response Update Transfer.
	 */
	if (type == USB_EP_TYPE_BULK || type == USB_EP_TYPE_INTERRUPT) {
		struct dwc3_ep_cmd_params params = {0};
		uint64_t trb_dma = dwc3_dma_addr(dep->ring.entries);

		params.param0 = (uint32_t)(trb_dma >> 32);
		params.param1 = (uint32_t)trb_dma;

		ret = run_ep_command(dev, dep, DWC3_CMD_START, &params);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/* Only the UDC lock holder changes ownership. A failed command leaves the
 * ring intact until a controller halt or reset proves that DMA has stopped.
 */
static int stop_data_ep(const struct device *dev, struct dwc3_ep *dep, int status, bool defer)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_ep_cmd_params params = {0};
	uint32_t cmd;
	int err;

	if (!(dep->flags & DWC3_EP_PENDING_CANCEL)) {
		dep->cancel_status = status;
	}
	dep->flags |= DWC3_EP_PENDING_CANCEL;
	if (dep->flags & DWC3_EP_DMA_UNCERTAIN) {
		return -EIO;
	}

	if (dep->flags & DWC3_EP_TRANSFER_STARTED) {
		/* A pending SETUP needs its own TRB before END can finish. */
		if (defer && priv->control.phase != EP0_SETUP_PHASE) {
			dep->flags |= DWC3_EP_DELAY_STOP;
			return 0;
		}

		cmd = DWC3_CMD_END | DWC3_CMD_FORCE_REMOVE |
		      FIELD_PREP(DWC3_CMD_ARGUMENT, dep->resource_index);
		err = run_ep_command(dev, dep, cmd, &params);
		if (err != 0) {
			dep->flags |= DWC3_EP_DMA_UNCERTAIN;
			udc_submit_event(dev, UDC_EVT_ERROR, err);
			return err;
		}

		/* The event FIFO may still contain completions from this resource. */
		dep->stop_pos = priv->consumed;
		dep->stale_bytes = dwc3_readl(dev, DWC3_GEVNTCOUNT) & DWC3_EVENT_BYTES;
	}

	dep->resource_index = 0;
	dep->flags &= ~(DWC3_EP_TRANSFER_STARTED | DWC3_EP_DELAY_STOP);
	dwc3_ep_giveback_ring(dev, dep, dep->cancel_status);
	return 0;
}

static void stop_data_eps(const struct device *dev, bool halted)
{
	const struct udc_dwc3_config *config = dev->config;

	for (unsigned int i = 2; i < 2 * config->num_of_eps; i++) {
		struct dwc3_ep *dep = &config->eps[i];

		if (dep->cfg == NULL) {
			continue;
		}

		if (halted) {
			dep->flags = 0;
			dep->resource_index = 0;
			dep->stale_bytes = 0;
			dwc3_ep_giveback_ring(dev, dep, -ECONNABORTED);
		} else if (dep->flags & (DWC3_EP_ENABLED | DWC3_EP_DELAY_STOP)) {
			(void)stop_data_ep(dev, dep, -ECONNABORTED, true);
		}
	}
}

static void dwc3_clear_stall_all_ep(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;

	for (unsigned int i = 1; i < 2 * config->num_of_eps; i++) {
		struct dwc3_ep *dep = &config->eps[i];
		int ret;

		if (!(dep->flags & DWC3_EP_STALL)) {
			continue;
		}

		dep->flags &= ~DWC3_EP_STALL;
		if (dep->cfg != NULL) {
			dep->cfg->stat.halted = false;
		}

		ret = dwc3_send_clear_stall_ep_cmd(dev, dep);
		if (ret != 0) {
			LOG_ERR("Failed to clear stall on physical endpoint %u", i);
		}
	}
}

static void dwc3_ep_delayed_stop(const struct device *dev, struct dwc3_ep *dep);

/* ------------------------------------------------------------------------- */
/* Control endpoint                                                          */
/* ------------------------------------------------------------------------- */

static void control_trb(const struct device *dev, uint8_t slot, const void *data, uint32_t length,
			enum dwc3_trb_kind kind, bool chain)
{
	uint32_t flags = chain ? DWC3_TRB_CHAIN : (DWC3_TRB_IRQ | DWC3_TRB_LAST);

	trb_publish(&DEV_CFG(dev)->ep0_trb[slot], dwc3_dma_addr(data), length, kind,
		    flags | DWC3_TRB_IRQ_SHORT);
}

/* Both directions share the two control TRBs. Only the current phase may
 * publish them. START marks the corresponding physical endpoint as active.
 */
static int control_start(const struct device *dev, struct dwc3_ep *dep)
{
	uint64_t dma = dwc3_dma_addr(DEV_CFG(dev)->ep0_trb);
	const struct dwc3_ep_cmd_params params = {
		.param0 = (uint32_t)(dma >> 32),
		.param1 = (uint32_t)dma,
	};

	return run_ep_command(dev, dep, DWC3_CMD_START, &params);
}

static int dwc3_ep0_out_start(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	size_t bytes = sizeof(struct usb_setup_packet);
	int err;

	if ((config->eps[0].flags | config->eps[1].flags) & DWC3_EP_TRANSFER_STARTED) {
		return -EBUSY;
	}

	dwc3_desc_invd(config->setup_buf, bytes);
	control_trb(dev, 0, config->setup_buf, bytes, DWC3_TRB_SETUP, false);
	err = control_start(dev, &config->eps[0]);
	if (err != 0) {
		priv->control.phase = EP0_IDLE;
		return err;
	}

	priv->control = (struct dwc3_control){.phase = EP0_SETUP_PHASE};
	/* A waiting SETUP can now drain, so deferred END commands can run. */
	for (unsigned int i = 2; i < 2 * config->num_of_eps; i++) {
		if (config->eps[i].flags & DWC3_EP_DELAY_STOP) {
			dwc3_ep_delayed_stop(dev, &config->eps[i]);
		}
	}

	return 0;
}

static uint8_t control_direction(const struct dwc3_control *ctrl)
{
	if (ctrl->phase == EP0_DATA_PHASE) {
		return ctrl->data_in;
	}

	/* Two-stage requests always finish with IN, including wLength == 0. */
	return ctrl->phase == EP0_STATUS_PHASE && !ctrl->data_in;
}

static int control_rearm(const struct device *dev, bool stall)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_ep_cmd_params params = {0};
	int err;

	if (stall) {
		err = run_ep_command(dev, &config->eps[0], DWC3_CMD_HALT, &params);
		if (err != 0) {
			goto failed;
		}
	}

	err = dwc3_ep0_out_start(dev);
	if (err == 0) {
		return 0;
	}

failed:
	priv->control.phase = EP0_IDLE;
	udc_submit_event(dev, UDC_EVT_ERROR, err);
	return err;
}

/* Preserve queued SETUP buffers. udc_setup_received() cancels obsolete
 * stages when the next packet arrives.
 */
static int dwc3_ep0_reset_state(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_ep *dep = &DEV_CFG(dev)->eps[control_direction(&priv->control)];

	if (priv->control.phase == EP0_SETUP_PHASE) {
		return 0;
	}
	if (priv->control.phase == EP0_IDLE) {
		return -EIO;
	}

	if (dep->flags & DWC3_EP_TRANSFER_STARTED) {
		const struct dwc3_ep_cmd_params params = {0};
		uint32_t cmd = DWC3_CMD_END | DWC3_CMD_IRQ |
			       FIELD_PREP(DWC3_CMD_ARGUMENT, dep->resource_index);
		int err = run_ep_command(dev, dep, cmd, &params);

		if (err != 0) {
			udc_submit_event(dev, UDC_EVT_ERROR, err);
			return err;
		}

		dep->flags &= ~DWC3_EP_TRANSFER_STARTED;
		dep->resource_index = 0;
		udc_ep_set_busy(dep->cfg, false);
	}

	return control_rearm(dev, true);
}

static int control_data(const struct device *dev, struct dwc3_ep *dep, struct net_buf *buf)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_control *ctrl = &priv->control;
	uint32_t mps = udc_mps_ep_size(dep->cfg);
	uint32_t bytes = ctrl->length;
	void *payload;
	uint32_t tail;
	bool chain;

	if (mps == 0) {
		return -EINVAL;
	}

	if (ctrl->data_in) {
		bytes = MIN(buf->len, bytes);
		payload = bytes ? buf->data : DEV_CFG(dev)->bounce;
		if (bytes != 0) {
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
	chain = ctrl->data_in ? (bytes != 0 && bytes < ctrl->length && tail == 0 &&
				 udc_ep_buf_has_zlp(buf)) : tail != 0;
	if (chain) {
		/* The second TRB absorbs OUT padding or terminates a short IN. */
		control_trb(dev, 1, DEV_CFG(dev)->bounce, ctrl->data_in ? 0 : mps - tail,
			    DWC3_TRB_DATA, false);
	}

	ctrl->requested = bytes;
	control_trb(dev, 0, payload, bytes, DWC3_TRB_DATA, chain);
	return control_start(dev, dep);
}

/* Queue arrivals and STATUS NotReady may occur in either order. */
static void dwc3_ep0_kick(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_control *ctrl = &priv->control;
	struct dwc3_ep *dep;
	struct net_buf *buf;
	int err;

	if (ctrl->phase != EP0_DATA_PHASE && ctrl->phase != EP0_STATUS_PHASE) {
		return;
	}

	dep = &DEV_CFG(dev)->eps[control_direction(ctrl)];
	buf = udc_buf_peek(dep->cfg);
	if (buf == NULL || (dep->flags & DWC3_EP_TRANSFER_STARTED)) {
		return;
	}

	if (ctrl->phase == EP0_DATA_PHASE) {
		if (!udc_get_buf_info(buf)->data) {
			return;
		}

		err = control_data(dev, dep, buf);
	} else {
		enum dwc3_trb_kind kind = ctrl->length ? DWC3_TRB_STATUS_AFTER_DATA
						       : DWC3_TRB_STATUS_NO_DATA;

		if (!udc_get_buf_info(buf)->status) {
			return;
		}

		control_trb(dev, 0, DEV_CFG(dev)->bounce, 0, kind, false);
		err = control_start(dev, dep);
	}

	if (err == 0) {
		udc_ep_set_busy(dep->cfg, true);
	} else if (err == -ETIMEDOUT) {
		/* START may still own the buffer. Do not publish another TRB. */
		ctrl->phase = EP0_IDLE;
		udc_submit_event(dev, UDC_EVT_ERROR, err);
	} else {
		udc_submit_ep_event(dev, udc_buf_get(dep->cfg), err);
		(void)control_rearm(dev, true);
	}
}

static void control_setup(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct usb_setup_packet setup;
	uint16_t length;

	if (!priv->connected) {
		(void)control_rearm(dev, true);
		return;
	}

	dwc3_desc_invd(DEV_CFG(dev)->setup_buf, sizeof(setup));
	memcpy(&setup, DEV_CFG(dev)->setup_buf, sizeof(setup));
	length = sys_le16_to_cpu(setup.wLength);
	priv->control = (struct dwc3_control){
		.phase = length ? EP0_DATA_PHASE : EP0_WAIT_STATUS,
		.length = length,
		.data_in = length && (setup.bmRequestType & USB_EP_DIR_IN),
	};
	udc_setup_received(dev, &setup);
}

static void control_done(const struct device *dev, struct dwc3_ep *dep, uint32_t status)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_control *ctrl = &priv->control;
	struct usb_dwc3_trb *trb = DEV_CFG(dev)->ep0_trb;
	struct net_buf *buf;
	uint32_t left;
	int err = 0;

	if (!(dep->flags & DWC3_EP_TRANSFER_STARTED) || dep->number != control_direction(ctrl)) {
		return;
	}

	dwc3_desc_invd(trb, sizeof(*trb));
	if (trb->control & DWC3_TRB_OWNED) {
		return;
	}

	dep->flags &= ~DWC3_EP_TRANSFER_STARTED;
	dep->resource_index = 0;
	if (status & DWC3_XFER_BUS_ERROR) {
		err = -EIO;
	}

	if (ctrl->phase == EP0_SETUP_PHASE) {
		if (err != 0) {
			(void)control_rearm(dev, true);
		} else {
			control_setup(dev);
		}
		return;
	}

	udc_ep_set_busy(dep->cfg, false);
	buf = udc_buf_peek(dep->cfg);
	if (buf == NULL || (ctrl->phase == EP0_DATA_PHASE ? !udc_get_buf_info(buf)->data
							  : !udc_get_buf_info(buf)->status)) {
		(void)control_rearm(dev, true);
		return;
	}

	/* Check the result before notifying the stack. Successful IN status
	 * can trigger post-status actions in the Chapter 9 handler.
	 */
	ctrl->new_setup = FIELD_GET(DWC3_TRB_RESULT, trb->count) == DWC3_TRB_NEW_SETUP;
	left = FIELD_GET(DWC3_TRB_BYTES, trb->count);
	if (ctrl->new_setup) {
		err = -ECONNRESET;
	} else if (ctrl->phase == EP0_DATA_PHASE && !err) {
		if (left > ctrl->requested || (ctrl->data_in && left != 0)) {
			err = -EIO;
		} else if (!ctrl->data_in) {
			sys_cache_data_invd_range(net_buf_tail(buf), ctrl->requested);
			net_buf_add(buf, ctrl->requested - left);
		}
	}

	udc_submit_ep_event(dev, udc_buf_get(dep->cfg), err);
	if (ctrl->phase == EP0_STATUS_PHASE || (err != 0 && !ctrl->new_setup)) {
		(void)control_rearm(dev, err != 0 && !ctrl->new_setup);
	} else {
		ctrl->phase = EP0_WAIT_STATUS;
	}
}

static void dwc3_ep0_interrupt(const struct device *dev, uint32_t event)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_control *ctrl = &priv->control;
	uint8_t ep = FIELD_GET(DWC3_EVT_EP, event);
	uint8_t code = FIELD_GET(DWC3_EVT_EP_CODE, event);
	uint8_t status = FIELD_GET(DWC3_EVT_EP_STATUS, event);

	if (code == DWC3_EP_DONE) {
		control_done(dev, &DEV_CFG(dev)->eps[ep], status);
	} else if (code == DWC3_EP_NOT_READY) {
		if (status == DWC3_NRDY_STATUS && ctrl->phase == EP0_WAIT_STATUS) {
			if (ctrl->new_setup || ep == ctrl->data_in) {
				(void)control_rearm(dev, true);
				return;
			}

			ctrl->phase = EP0_STATUS_PHASE;
			dwc3_ep0_kick(dev);
		} else if (status == DWC3_NRDY_DATA && ctrl->phase == EP0_DATA_PHASE &&
			   ep != ctrl->data_in) {
			(void)dwc3_ep0_reset_state(dev);
		}
	}
}

/* ------------------------------------------------------------------------- */
/* Non-control endpoints                                                     */
/* ------------------------------------------------------------------------- */

static uint32_t dwc3_buf_length(const struct dwc3_ep *dep, struct net_buf *buf)
{
	return (dep->number & 1U) ? buf->len : net_buf_tailroom(buf);
}

/* A request has one payload TRB and optionally an OUT pad or an IN ZLP.
 * Keep the whole request in the software queue until both slots fit.
 */
static int dwc3_prepare_trbs(const struct device *dev, struct dwc3_ep *dep)
{
	struct dwc3_ring *ring = &dep->ring;
	uint32_t mps = udc_mps_ep_size(dep->cfg);
	bool in = dep->number & 1U;
	uint16_t before = ring->used;
	struct net_buf *buf;

	while (ring->used < DWC3_RING_CAPACITY && (buf = udc_buf_peek(dep->cfg)) != NULL) {
		uint32_t bytes = dwc3_buf_length(dep, buf);
		uint32_t flags = in ? 0 : DWC3_TRB_CONTINUE_SHORT;
		uint32_t tail = bytes % mps;
		bool pair = in ? (bytes != 0 && tail == 0 && udc_ep_buf_has_zlp(buf)) : tail != 0;
		uint16_t index = ring_slot(ring, ring->used);
		void *payload = DEV_CFG(dev)->bounce;

		if (pair && ring->used + 2 > DWC3_RING_CAPACITY) {
			break;
		}

		buf = udc_buf_get(dep->cfg);
		if (bytes != 0) {
			if (in) {
				payload = buf->data;
				sys_cache_data_flush_range(payload, bytes);
			} else {
				payload = net_buf_tail(buf);
				sys_cache_data_flush_and_invd_range(payload, bytes);
			}
		}

		/* An active resource can fetch the head as soon as HWO is visible. */
		if (pair) {
			uint16_t next = ring_slot(ring, ring->used + 1);

			ring->owner[next] = NULL;
			trb_publish(&ring->entries[next], dwc3_dma_addr(DEV_CFG(dev)->bounce),
				    in ? 0 : mps - tail, DWC3_TRB_NORMAL, flags | DWC3_TRB_IRQ);
		}

		ring->owner[index] = buf;
		ring->used += pair ? 2 : 1;
		trb_publish(&ring->entries[index], dwc3_dma_addr(payload),
			    !in && bytes == 0 ? mps : bytes, DWC3_TRB_NORMAL,
			    flags | (pair ? DWC3_TRB_CHAIN : DWC3_TRB_IRQ));
	}

	return ring->used - before;
}

static void feed_data_ep(const struct device *dev, struct dwc3_ep *dep)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	struct dwc3_ep_cmd_params params = {0};
	struct dwc3_ring *ring = &dep->ring;
	uint32_t cmd;
	int added;
	int err;

	if (dep->cfg == NULL || !(dep->flags & DWC3_EP_ENABLED) || !priv->connected) {
		return;
	}

	if (dep->flags & (DWC3_EP_DMA_UNCERTAIN | DWC3_EP_DELAY_STOP | DWC3_EP_STALL)) {
		dep->flags |= DWC3_EP_DELAY_START;
		return;
	}

	dep->flags &= ~DWC3_EP_DELAY_START;
	added = dwc3_prepare_trbs(dev, dep);
	if (ring->used == 0) {
		return;
	}

	if (dep->flags & DWC3_EP_TRANSFER_STARTED) {
		if (added == 0) {
			return;
		}

		cmd = DWC3_CMD_UPDATE | FIELD_PREP(DWC3_CMD_ARGUMENT, dep->resource_index);
	} else {
		uint64_t dma = dwc3_dma_addr(&ring->entries[ring->head]);

		params.param0 = (uint32_t)(dma >> 32);
		params.param1 = (uint32_t)dma;
		cmd = DWC3_CMD_START;
	}

	udc_ep_set_busy(dep->cfg, true);
	err = run_ep_command(dev, dep, cmd, &params);
	if (err == -ETIMEDOUT) {
		/* Without a resource index only a confirmed halt can release DMA. */
		dep->flags |= DWC3_EP_DMA_UNCERTAIN;
		udc_submit_event(dev, UDC_EVT_ERROR, err);
	} else if (err != 0) {
		/* No completion will wake a rejected START. Return the requests. */
		(void)stop_data_ep(dev, dep, err, true);
	}
}

/* A request is retired atomically with respect to ring accounting. A late
 * event must not consume the data slot while its padding slot is still busy.
 */
static bool ring_complete(const struct device *dev, struct dwc3_ep *dep, uint32_t event, int status)
{
	struct dwc3_ring *ring = &dep->ring;
	struct usb_dwc3_trb *first;
	struct usb_dwc3_trb *last;
	struct net_buf *buf;
	uint32_t length;
	uint32_t remaining;
	bool short_packet = FIELD_GET(DWC3_EVT_EP_STATUS, event) & DWC3_XFER_SHORT;

	if (ring->used == 0) {
		return false;
	}

	first = &ring->entries[ring->head];
	last = &ring->entries[ring_slot(ring, ring_request_slots(ring) - 1)];
	dwc3_desc_invd(first, sizeof(*first));
	if (first->control & DWC3_TRB_OWNED) {
		return false;
	}

	if (first != last) {
		dwc3_desc_invd(last, sizeof(*last));
		/* A short OUT can skip padding, never the payload or an IN ZLP. */
		if ((last->control & DWC3_TRB_OWNED) && (!short_packet || (dep->number & 1U))) {
			return false;
		}
	}

	remaining = FIELD_GET(DWC3_TRB_BYTES, first->count);
	buf = ring_pop(ring);
	length = dwc3_buf_length(dep, buf);
	if (dep->number & 1U) {
		if (remaining != 0 && status == 0) {
			status = -EIO;
		}
	} else {
		uint32_t mps = udc_mps_ep_size(dep->cfg);
		bool overflow = length == 0 && remaining < mps;

		if (first != last && !(last->control & DWC3_TRB_OWNED)) {
			uint32_t padding = mps - length % mps;

			overflow = FIELD_GET(DWC3_TRB_BYTES, last->count) < padding;
		}

		if (length != 0) {
			sys_cache_data_invd_range(net_buf_tail(buf), length);
			net_buf_add(buf, length - MIN(length, remaining));
		}

		if (status == 0 && overflow) {
			status = -EOVERFLOW;
		}
	}

	last->control &= ~DWC3_TRB_OWNED;
	udc_submit_ep_event(dev, buf, status);
	return true;
}

static void complete_data_ep(const struct device *dev, struct dwc3_ep *dep, uint32_t event)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t flags = FIELD_GET(DWC3_EVT_EP_STATUS, event);
	int status = (flags & DWC3_XFER_BUS_ERROR) ? -ECONNRESET : 0;

	if (!(dep->flags & DWC3_EP_TRANSFER_STARTED) ||
	    (dep->flags & (DWC3_EP_PENDING_CANCEL | DWC3_EP_DMA_UNCERTAIN))) {
		return;
	}

	/* consumed includes this event. Unsigned subtraction tolerates wrap. */
	if (dep->stale_bytes != 0 && priv->consumed - dep->stop_pos <= dep->stale_bytes) {
		return;
	}
	dep->stale_bytes = 0;

	if (!ring_complete(dev, dep, event, status)) {
		return;
	}

	if (FIELD_GET(DWC3_EVT_EP_CODE, event) == DWC3_EP_DONE) {
		dep->flags &= ~DWC3_EP_TRANSFER_STARTED;
		dep->resource_index = 0;
	}

	udc_ep_set_busy(dep->cfg, dep->ring.used != 0);
	feed_data_ep(dev, dep);
}

static int set_endpoint_halt(const struct device *dev, struct dwc3_ep *dep, bool value)
{
	const struct dwc3_ep_cmd_params params = {0};
	int ret;

	if (value) {
		ret = run_ep_command(dev, dep, DWC3_CMD_HALT, &params);
		if (ret != 0) {
			LOG_ERR("Failed to set stall on physical endpoint %u", dep->number);
		} else {
			dep->flags |= DWC3_EP_STALL;
		}

		return ret;
	}

	/* The controller clears the control endpoint stall on SETUP */
	if (dep->number <= 1) {
		dep->flags &= ~DWC3_EP_STALL;
		return 0;
	}

	ret = stop_data_ep(dev, dep, -ECONNABORTED, true);
	if (ret != 0) {
		return ret;
	}

	if (dep->flags & DWC3_EP_DELAY_STOP) {
		dep->flags |= DWC3_EP_PENDING_CLEAR_STALL;
		return 0;
	}

	ret = dwc3_send_clear_stall_ep_cmd(dev, dep);
	if (ret != 0) {
		LOG_ERR("Failed to clear stall on physical endpoint %u", dep->number);
		return ret;
	}

	dep->flags &= ~DWC3_EP_STALL;

	return 0;
}

static void dwc3_ep_delayed_stop(const struct device *dev, struct dwc3_ep *dep)
{
	if (stop_data_ep(dev, dep, dep->cancel_status, false) != 0) {
		return;
	}

	if (dep->flags & DWC3_EP_PENDING_CLEAR_STALL) {
		dep->flags &= ~DWC3_EP_PENDING_CLEAR_STALL;
		if (dwc3_send_clear_stall_ep_cmd(dev, dep) != 0) {
			LOG_ERR("Failed to clear stall on physical endpoint %u", dep->number);
			return;
		}

		dep->flags &= ~DWC3_EP_STALL;
		if (dep->cfg != NULL) {
			dep->cfg->stat.halted = false;
		}
	}

	if (dep->flags & DWC3_EP_DELAY_START) {
		feed_data_ep(dev, dep);
	}
}

static void dwc3_endpoint_interrupt(const struct device *dev, uint32_t event)
{
	uint8_t code = FIELD_GET(DWC3_EVT_EP_CODE, event);
	const struct udc_dwc3_config *config = dev->config;
	uint8_t epnum = FIELD_GET(DWC3_EVT_EP, event);
	struct dwc3_ep *dep;

	if (epnum >= 2 * config->num_of_eps || config->eps[epnum].cfg == NULL) {
		LOG_WRN("Spurious event, physical endpoint %u is not allocated", epnum);
		return;
	}

	dep = &config->eps[epnum];
	if (epnum <= 1) {
		dwc3_ep0_interrupt(dev, event);
	} else if ((dep->flags & DWC3_EP_ENABLED) &&
		   (code == DWC3_EP_PROGRESS || code == DWC3_EP_DONE)) {
		complete_data_ep(dev, dep, event);
	}
}

/* ------------------------------------------------------------------------- */
/* Device events                                                             */
/* ------------------------------------------------------------------------- */

static void dwc3_gadget_disconnect_interrupt(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;

	priv->suspended = false;

	dwc3_gadget_set_link_state(dev, DWC3_LINK_RX_DET);

	reg = dwc3_readl(dev, DWC3_DCTL);
	reg &= ~(DWC3_DCTL_INITU1ENA | DWC3_DCTL_INITU2ENA);
	dwc3_gadget_dctl_write_safe(dev, reg);

	priv->connected = false;
	priv->speed = DWC3_SPEED_UNKNOWN;
	priv->control.new_setup = false;
	dwc3_gadget_enable_linksts_evts(dev, false);

	dwc3_ep0_reset_state(dev);
	stop_data_eps(dev, false);

	/*
	 * Without VBUS detection the stack is not told: the next bus reset
	 * brings it back to the default state.
	 */
	LOG_INF("Disconnected");
}

static void dwc3_gadget_reset_interrupt(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;

	if (priv->suspended) {
		priv->suspended = false;
		udc_set_suspended(dev, false);
	}

	/* No new transfers until the transfers in progress are ended */
	priv->connected = false;

	/*
	 * Before 1.88a no Disconnect event comes when a SETUP packet is
	 * pending in the FIFO, handle the disconnect here then.
	 */
	if (dwc3_before(priv, 0x188a) && priv->control.new_setup) {
		dwc3_gadget_disconnect_interrupt(dev);
	}

	/* A bus reset finds the control endpoint in the SETUP phase */
	dwc3_ep0_reset_state(dev);

	/* Active transfers end on a bus reset, databook table 4-2 */
	stop_data_eps(dev, false);
	priv->connected = true;

	reg = dwc3_readl(dev, DWC3_DCTL);
	reg &= ~DWC3_DCTL_TEST;
	dwc3_gadget_dctl_write_safe(dev, reg);
	dwc3_gadget_enable_linksts_evts(dev, false);
	dwc3_clear_stall_all_ep(dev);

	reg = dwc3_readl(dev, DWC3_DCFG);
	reg &= ~DWC3_DCFG_ADDRESS;
	dwc3_writel(dev, DWC3_DCFG, reg);

	/* The stack learns about the reset with the speed, on Connect Done */
}

static void apply_lpm(const struct device *dev)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_props *p = DEV_CFG(dev)->props;
	bool supported = priv->ip != DWC3_IP || priv->revision > DWC3_RELEASE(0x194a);
	bool enable = supported && priv->speed < DWC3_SPEED_SUPER && !p->usb2_gadget_lpm_disable;
	uint32_t policy;

	/* Leave the capability bit untouched on revisions without USB 2.0 LPM. */
	if (enable || p->usb2_gadget_lpm_disable) {
		uint32_t cfg = dwc3_readl(dev, DWC3_DCFG) & ~DWC3_DCFG_LPM;

		dwc3_writel(dev, DWC3_DCFG, cfg | (enable ? DWC3_DCFG_LPM : 0U));
	}

	policy = dwc3_readl(dev, DWC3_DCTL) & ~DWC3_DCTL_HIRD;
	if (enable) {
		uint32_t resume = p->hird_threshold | (p->is_utmi_l1_suspend ? BIT(4) : 0U);

		policy &= ~DWC3_DCTL_L1_HIBER_EN;
		policy |= FIELD_PREP(DWC3_DCTL_HIRD, resume);
		if (!dwc3_before(priv, 0x240a) && p->has_lpm_erratum) {
			policy &= ~DWC3_DCTL_NYET;
			policy |= FIELD_PREP(DWC3_DCTL_NYET, p->lpm_nyet_threshold);
		}
	}
	dwc3_gadget_dctl_write_safe(dev, policy);
}

static void dwc3_gadget_conndone_interrupt(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint16_t mps0 = 64;
	uint32_t reg;
	uint8_t speed;
	int ret;

	reg = dwc3_readl(dev, DWC3_DSTS);
	speed = reg & DWC3_SPEED_CODE;

	switch (speed) {
	case DWC3_CODE_SSP:
		priv->speed = DWC3_SPEED_SUPER_PLUS;
		mps0 = 512;
		break;
	case DWC3_CODE_SS:
		/* Before 1.90a the USB3 reset event can be missing */
		if (dwc3_before(priv, 0x190a)) {
			dwc3_gadget_reset_interrupt(dev);
		}

		priv->speed = DWC3_SPEED_SUPER;
		mps0 = 512;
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

	apply_lpm(dev);

	/* Control endpoint packet size of the connection speed */
	config->eps[0].cfg->mps = mps0;
	config->eps[1].cfg->mps = mps0;

	ret = __dwc3_gadget_ep_enable(dev, &config->eps[0], DWC3_CFG_MODIFY);
	if (ret == 0) {
		ret = __dwc3_gadget_ep_enable(dev, &config->eps[1], DWC3_CFG_MODIFY);
	}

	if (ret != 0) {
		LOG_ERR("Failed to reconfigure the control endpoint: %d", ret);
		udc_submit_event(dev, UDC_EVT_ERROR, ret);
		return;
	}

	udc_submit_event(dev, UDC_EVT_RESET, 0);
}

static void dwc3_gadget_wakeup_interrupt(const struct device *dev, uint32_t evtinfo)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);

	priv->link_state = evtinfo & DWC3_LINK_MASK;

	if (priv->suspended) {
		priv->suspended = false;
		udc_set_suspended(dev, false);
		udc_submit_event(dev, UDC_EVT_RESUME, 0);
	}
}

static void dwc3_gadget_suspend_gadget(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);

	if (!priv->suspended) {
		priv->suspended = true;
		udc_set_suspended(dev, true);
		udc_submit_event(dev, UDC_EVT_SUSPEND, 0);
	}
}

static void dwc3_gadget_linksts_change_interrupt(const struct device *dev, uint32_t evtinfo)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint8_t next = evtinfo & DWC3_LINK_MASK;
	uint32_t pwropt = FIELD_GET(DWC3_HW_POWER, priv->hwparams[1]);

	/* Before 2.50a without hibernation, U3 to Resume is spurious */
	if (dwc3_before(priv, 0x250a) && pwropt != DWC3_POWER_HIBERNATE &&
	    priv->link_state == DWC3_LINK_U3 && next == DWC3_LINK_RESUME) {
		return;
	}

	switch (next) {
	case DWC3_LINK_U0:
		/* Remote wakeup done */
		if (priv->linksts_evts) {
			dwc3_gadget_enable_linksts_evts(dev, false);
		}

		dwc3_gadget_wakeup_interrupt(dev, evtinfo);
		break;
	case DWC3_LINK_U1:
		if (priv->speed == DWC3_SPEED_SUPER) {
			dwc3_gadget_suspend_gadget(dev);
		}
		break;
	case DWC3_LINK_U2:
	case DWC3_LINK_U3:
		dwc3_gadget_suspend_gadget(dev);
		break;
	case DWC3_LINK_RESUME:
		dwc3_gadget_wakeup_interrupt(dev, evtinfo);
		break;
	default:
		break;
	}

	priv->link_state = next;
}

static void dwc3_gadget_suspend_interrupt(const struct device *dev, uint32_t evtinfo)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint8_t next = evtinfo & DWC3_LINK_MASK;

	if (next == DWC3_LINK_U3) {
		dwc3_gadget_suspend_gadget(dev);
	}

	priv->link_state = next;
}

static void dwc3_gadget_interrupt(const struct device *dev, uint32_t event)
{
	uint8_t code = FIELD_GET(DWC3_EVT_DEVICE_CODE, event);
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t evtinfo = FIELD_GET(DWC3_EVT_DEVICE_INFO, event);

	switch (code) {
	case DWC3_BUS_DISCONNECT:
		dwc3_gadget_disconnect_interrupt(dev);
		break;
	case DWC3_BUS_RESET:
		LOG_DBG("Bus reset");
		dwc3_gadget_reset_interrupt(dev);
		break;
	case DWC3_BUS_CONNECTED:
		dwc3_gadget_conndone_interrupt(dev);
		break;
	case DWC3_BUS_WAKE:
		dwc3_gadget_wakeup_interrupt(dev, evtinfo);
		break;
	case DWC3_BUS_LINK_CHANGE:
		dwc3_gadget_linksts_change_interrupt(dev, evtinfo);
		break;
	case DWC3_BUS_SUSPEND:
		/* An U3/L2-L1 suspend event since 2.30a */
		if (!dwc3_before(priv, 0x230a)) {
			dwc3_gadget_suspend_interrupt(dev, evtinfo);
		}
		break;
	case DWC3_BUS_SOF:
		udc_submit_sof_event(dev);
		break;
	case DWC3_BUS_ERROR:
		LOG_WRN("Erratic error");
		break;
	case DWC3_EVENT_OVERFLOW:
		udc_submit_event(dev, UDC_EVT_ERROR, -EOVERFLOW);
		break;
	case DWC3_DEVICE_CMD_DONE:
		break;
	default:
		LOG_WRN("Unknown device event %u", code);
	}
}

static void dwc3_process_event_entry(const struct device *dev, uint32_t event)
{
	if (!(event & DWC3_EVT_OTHER)) {
		dwc3_endpoint_interrupt(dev, event);
	} else if ((event & DWC3_EVT_SOURCE) == 0) {
		dwc3_gadget_interrupt(dev, event);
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
		udc_submit_event(dev, UDC_EVT_ERROR, -EOVERFLOW);
		return;
	}

	while (pending != 0) {
		uint32_t *slot = &config->evt_buf[priv->lpos / sizeof(*slot)];
		uint32_t event;

		dwc3_desc_invd(slot, sizeof(*slot));
		event = *slot;
		barrier_dmem_fence_full();
		priv->lpos = (priv->lpos + sizeof(event)) % DWC3_EVENT_BUFFER_SIZE;
		priv->consumed += sizeof(event);
		pending -= sizeof(event);
		dwc3_writel(dev, DWC3_GEVNTCOUNT, sizeof(event));
		dwc3_process_event_entry(dev, event);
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

	if (dwc3_readl(dev, DWC3_GEVNTCOUNT) & DWC3_EVENT_BYTES) {
		dwc3_writel(dev, DWC3_GEVNTSIZ, DWC3_EVENT_MASK_IRQ | DWC3_EVENT_BUFFER_SIZE);
		k_event_post(&priv->drv_evt, BIT(DWC3_DRV_EVT_IRQ));
	}
}

/* ------------------------------------------------------------------------- */
/* Core initialization                                                       */
/* ------------------------------------------------------------------------- */

static void dwc3_enable_susphy(const struct device *dev, bool enable)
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

static void dwc3_set_prtcap(const struct device *dev, uint32_t mode)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg;

	reg = dwc3_readl(dev, DWC3_GCTL);

	/* A dual-role controller suspends no PHY while it changes its role */
	if (FIELD_GET(DWC3_HW_ROLE, priv->hwparams[0]) == DWC3_HW_DUAL &&
	    FIELD_GET(DWC3_GCTL_ROLE, reg) != mode) {
		dwc3_enable_susphy(dev, false);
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
	unsigned int polls = wait_clocks ? 10U : 1000U;
	uint32_t ctrl = dwc3_readl(dev, DWC3_DCTL);

	dwc3_gadget_dctl_write_safe(dev, (ctrl & ~DWC3_DCTL_RUN_STOP) | DWC3_DCTL_CSFTRST);
	for (unsigned int i = 0; i < polls; i++) {
		if ((dwc3_readl(dev, DWC3_DCTL) & DWC3_DCTL_CSFTRST) == 0) {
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

static uint32_t pipe_settings(const struct dwc3_props *p, uint32_t initial)
{
	uint32_t mask = DWC3_PIPE_SUSPHY | DWC3_PIPE_UX_EXIT_PX;
	uint32_t options = (p->rx_detect_poll_quirk ? DWC3_PIPE_RX_DETOPOLL : 0U) |
			   (p->lfps_filter_quirk ? DWC3_PIPE_LFPSFILT : 0U) |
			   (p->del_p1p2p3_quirk ? DWC3_PIPE_DEP1P2P3_EN : 0U) |
			   (p->req_p1p2p3_quirk ? DWC3_PIPE_REQP1P2P3 : 0U) |
			   (p->dis_rxdet_inp3_quirk ? DWC3_PIPE_DISRXDETINP3 : 0U) |
			   (p->u2ss_inp3_quirk ? DWC3_PIPE_U2SSINP3OK : 0U);

	/* An explicit disable wins even if firmware enabled the delay. */
	if (p->dis_del_phy_power_chg_quirk) {
		mask |= DWC3_PIPE_DEPOCHANGE;
	} else if (p->del_phy_power_chg_quirk) {
		options |= DWC3_PIPE_DEPOCHANGE;
	}

	if (p->tx_de_emphasis_quirk) {
		mask |= DWC3_PIPE_DEEMPHASIS;
		options |= FIELD_PREP(DWC3_PIPE_DEEMPHASIS, p->tx_de_emphasis);
	}

	return (initial & ~mask) | options;
}

static void dwc3_phy_setup(const struct device *dev)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	const struct dwc3_props *p = DEV_CFG(dev)->props;
	uint32_t pipe = dwc3_readl(dev, DWC3_GUSB3PIPECTL);
	uint32_t clear = DWC3_USB2_SUSPEND | DWC3_USB2_SLEEP;
	uint32_t set = p->dis_enblslpm_quirk ? 0U : DWC3_USB2_SLEEP;
	uint32_t usb2;

	dwc3_writel(dev, DWC3_GUSB3PIPECTL, pipe_settings(p, pipe));
	usb2 = dwc3_readl(dev, DWC3_GUSB2PHYCFG);

	if (p->ulpi_ext_vbus_drv) {
		set |= DWC3_USB2_EXT_VBUS;
	}
	if (p->gfladj_refclk_lpm_sel || p->dis_u2_freeclk_exists_quirk) {
		clear |= DWC3_USB2_FREE_CLOCK;
	}

	if (p->hsphy_mode == DWC3_HSPHY_MODE_UTMI || p->hsphy_mode == DWC3_HSPHY_MODE_UTMIW) {
		bool wide = p->hsphy_mode == DWC3_HSPHY_MODE_UTMIW;

		clear |= DWC3_USB2_WIDE | DWC3_USB2_TURNAROUND;
		set |= FIELD_PREP(DWC3_USB2_TURNAROUND, wide ? 5U : 9U);
		set |= wide ? DWC3_USB2_WIDE : 0U;
	}

	if (FIELD_GET(DWC3_HW_HS, priv->hwparams[3]) == DWC3_HS_SELECTABLE) {
		switch (p->hsphy_interface) {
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
	const struct dwc3_props *p = DEV_CFG(dev)->props;
	uint32_t power = FIELD_GET(DWC3_HW_POWER, priv->hwparams[1]);
	bool dedicated = FIELD_GET(DWC3_HW_ROLE, priv->hwparams[0]) == DWC3_HW_DEVICE;
	bool force_clock = priv->ip == DWC31_IP && priv->revision == DWC31_RELEASE_200A &&
			   !dedicated && power != DWC3_POWER_NONE;
	uint32_t control = dwc3_readl(dev, DWC3_GCTL);

	control &= ~(DWC3_GCTL_SCALEDOWN | DWC3_GCTL_DISSCRAMBLE);
	if (dwc3_before(priv, 0x190a)) {
		control |= DWC3_GCTL_U2RSTECN;
	}
	if (p->u2exit_lfps_quirk) {
		control |= DWC3_GCTL_U2EXIT_LFPS;
	}
	if ((priv->hwparams[6] & DWC3_HW_FPGA) && p->disable_scramble_quirk) {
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
	uint32_t rate = 0;

	if (!IS_ENABLED(CONFIG_CLOCK_CONTROL) || clk->dev == NULL) {
		return 0;
	}

	if (clock_control_get_rate(clk->dev, clk->subsys, &rate) != 0) {
		return 0;
	}

	return rate;
}

static void configure_timing(const struct device *dev)
{
	const struct udc_dwc3_config *cfg = DEV_CFG(dev);
	const struct dwc3_props *p = cfg->props;
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t suspend_hz = dwc3_clk_rate(&cfg->susp_clk);
	uint32_t hz = dwc3_clk_rate(&cfg->ref_clk);
	uint32_t ns = hz ? NSEC_PER_SEC / hz : p->ref_clk_per;
	uint32_t frame;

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

	if (ns > FIELD_GET(DWC3_GUCTL_REFCLKPER, DWC3_GUCTL_REFCLKPER)) {
		LOG_WRN("Reference period %u ns does not fit", ns);
		ns = 0U;
	}
	if (ns != 0U) {
		uint32_t timing = dwc3_readl(dev, DWC3_GUCTL) & ~DWC3_GUCTL_REFCLKPER;

		dwc3_writel(dev, DWC3_GUCTL, timing | FIELD_PREP(DWC3_GUCTL_REFCLKPER, ns));
	}

	if (dwc3_before(priv, 0x250a) || (ns == 0U && p->fladj == 0U)) {
		return;
	}

	frame = dwc3_readl(dev, DWC3_GFLADJ);
	if (p->fladj && FIELD_GET(DWC3_GFLADJ_30MHZ, frame) != p->fladj) {
		frame &= ~DWC3_GFLADJ_30MHZ;
		frame |= FIELD_PREP(DWC3_GFLADJ_30MHZ, p->fladj) | DWC3_GFLADJ_30MHZ_SDBND_SEL;
	}

	if (ns != 0U) {
		/* Count the nanoseconds lost per second by truncating the period.
		 * Scale the deficit to one 125 us microframe. An explicit integer
		 * period has no fractional remainder.
		 */
		uint32_t accounted = hz ? hz * ns : NSEC_PER_SEC;
		uint64_t lost = NSEC_PER_SEC - accounted;
		uint32_t correction = lost * 125000U / accounted;
		uint32_t half_ticks = 480000000U / (hz ? hz : NSEC_PER_SEC / ns);

		frame &= ~(DWC3_GFLADJ_240MHZDECR_PLS1 | DWC3_GFLADJ_240MHZDECR |
			   DWC3_GFLADJ_REFCLK);
		frame |= FIELD_PREP(DWC3_GFLADJ_240MHZDECR, half_ticks / 2U) |
			 FIELD_PREP(DWC3_GFLADJ_240MHZDECR_PLS1, half_ticks % 2U) |
			 FIELD_PREP(DWC3_GFLADJ_REFCLK, correction);
		if (p->gfladj_refclk_lpm_sel) {
			frame |= DWC3_GFLADJ_REFCLK_LPM_SEL;
		}
	}
	dwc3_writel(dev, DWC3_GFLADJ, frame);
}

static void dwc3_set_incr_burst_type(const struct device *dev)
{
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	uint32_t incrx_size;
	bool undef_length;
	uint32_t cfg;

	if (props->incr_burst_len == 0) {
		return;
	}

	/* One value selects INCRx bursts, more allow undefined length ones */
	undef_length = props->incr_burst_len > 1;
	incrx_size = props->incr_burst[0];
	for (unsigned int i = 1; i < props->incr_burst_len; i++) {
		incrx_size = MAX(incrx_size, props->incr_burst[i]);
	}

	cfg = dwc3_readl(dev, DWC3_GSBUSCFG0);
	cfg &= ~DWC3_BURST_TYPES;
	if (undef_length) {
		cfg |= DWC3_BURST_INCR;
	}

	/* The fixed burst bits encode log2(beats) - 1 for INCR4 through INCR256. */
	if (incrx_size >= 4 && incrx_size <= 256 && is_power_of_two(incrx_size)) {
		cfg |= BIT(LOG2(incrx_size) - 1);
	} else if (incrx_size != 1) {
		LOG_ERR("Invalid snps,incr-burst-type-adjustment %u", incrx_size);
	}

	dwc3_writel(dev, DWC3_GSBUSCFG0, cfg);
}

static void dwc3_event_buffers_setup(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint64_t dma = dwc3_dma_addr(config->evt_buf);
	uint32_t reg;

	priv->lpos = 0;
	dwc3_desc_invd(config->evt_buf, DWC3_EVENT_BUFFER_SIZE);
	dwc3_writel(dev, DWC3_GEVNTADRLO, (uint32_t)dma);
	dwc3_writel(dev, DWC3_GEVNTADRHI, (uint32_t)(dma >> 32));
	dwc3_writel(dev, DWC3_GEVNTSIZ, FIELD_PREP(DWC3_EVENT_SIZE, DWC3_EVENT_BUFFER_SIZE));

	/* Clear stale events */
	reg = dwc3_readl(dev, DWC3_GEVNTCOUNT);
	dwc3_writel(dev, DWC3_GEVNTCOUNT, reg);
}

static void set_fifo_threshold(const struct device *dev, uint32_t offset, uint32_t packets,
			       uint32_t burst)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t count_mask = DWC31_THRESHOLD_COUNT;
	uint32_t burst_mask = DWC31_THRESHOLD_BURST;
	uint32_t enable = DWC31_THRESHOLD_ENABLE;
	uint32_t value;

	if (packets == 0 || burst == 0) {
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

	if (dwc3_before(priv, 0x250a)) {
		return;
	}

	if (priv->ip == DWC3_IP && priv->revision >= DWC3_RELEASE(0x310a)) {
		value = dwc3_readl(dev, DWC3_GUCTL2) | DWC3_GUCTL2_RST_ACTBITLATER;
		dwc3_writel(dev, DWC3_GUCTL2, value);
		if (priv->revision == DWC3_RELEASE(0x320a)) {
			/* STAR 9001285599: omit the PM timer ECN on 3.20a. */
			value = dwc3_readl(dev, DWC3_GUCTL2);
			dwc3_writel(dev, DWC3_GUCTL2, value & ~DWC3_GUCTL2_LC_TIMER);
		}
	}

	value = dwc3_readl(dev, DWC3_GUCTL1);
	if (!dwc3_before(priv, 0x290a)) {
		value |= DWC3_GUCTL1_DEV_L1_EXIT_BY_HW;
		if (priv->ip == DWC3_IP) {
			value &= ~DWC3_GUCTL1_DEV_FORCE_20_CLK_FOR_30_CLK;
			if (priv->maximum_speed == DWC3_SPEED_FULL ||
			    priv->maximum_speed == DWC3_SPEED_HIGH) {
				value |= DWC3_GUCTL1_DEV_FORCE_20_CLK_FOR_30_CLK;
			}
		}
	}

	if (!dwc3_before(priv, 0x300a)) {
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
	configure_timing(dev);
	dwc3_set_incr_burst_type(dev);

	if (ops != NULL && ops->phy_power_on != NULL) {
		err = ops->phy_power_on(dev);
		if (err != 0) {
			goto exit_phy;
		}
	}

	dwc3_event_buffers_setup(dev);
	dwc3_configure_device(dev);
	set_fifo_threshold(dev, DWC3_GRXTHRCFG, props->rx_thr_num_pkt, props->rx_max_burst);
	set_fifo_threshold(dev, DWC3_GTXTHRCFG, props->tx_thr_num_pkt, props->tx_max_burst);
	return 0;

exit_phy:
	(void)dwc3_phy_exit(dev);
	return err;
}

static void dwc3_check_params(const struct device *dev)
{
	const struct dwc3_props *props = DEV_CFG(dev)->props;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t hwparam_gen = FIELD_GET(DWC3_HW_SS, priv->hwparams[3]);

	/* IMOD works around STAR 9000961433 of DWC_usb3 3.00a, and is harmless */
	if (dwc3_has_imod(priv)) {
		priv->imod_interval = 1;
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

	/* The device stack has no SuperSpeed support */
	if (priv->maximum_speed > DWC3_SPEED_HIGH) {
		LOG_INF("USB device stack runs at high speed at most");
		priv->maximum_speed = DWC3_SPEED_HIGH;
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
	if (dwc3_before(priv, 0x220a) && !props->dis_metastability_quirk) {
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

static int dwc3_gadget_run_stop(const struct device *dev, bool is_on)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t saved = dwc3_readl(dev, DWC3_GUSB2PHYCFG);
	uint32_t hold = DWC3_USB2_SUSPEND | DWC3_USB2_SLEEP;
	uint32_t reg;
	int err = -ETIMEDOUT;

	if (saved & hold) {
		dwc3_writel(dev, DWC3_GUSB2PHYCFG, saved & ~hold);
	}

	reg = dwc3_readl(dev, DWC3_DCTL);
	if (is_on) {
		if (priv->ip == DWC3_IP && priv->revision <= DWC3_RELEASE(0x187a)) {
			reg &= ~DWC3_DCTL_TARGET;
			reg |= FIELD_PREP(DWC3_DCTL_TARGET, DWC3_LINK_RX_DET);
		}

		if (!dwc3_before(priv, 0x194a)) {
			reg &= ~DWC3_DCTL_KEEP_CONNECT;
		}

		reg |= DWC3_DCTL_RUN_STOP;
		dwc3_set_device_speed(dev);
	} else {
		reg &= ~DWC3_DCTL_RUN_STOP;
	}

	dwc3_gadget_dctl_write_safe(dev, reg);

	/* Halt cannot complete until pending events have been acknowledged. */
	for (unsigned int i = 0; i < DWC3_RUN_STOP_TIMEOUT; i++) {
		k_msleep(1);
		if (!is_on) {
			dwc3_process_event_buf(dev);
		}

		bool halted = (dwc3_readl(dev, DWC3_DSTS) & DWC3_DSTS_HALTED) != 0;

		if (halted != is_on) {
			err = 0;
			break;
		}
	}

	if (saved & hold) {
		reg = dwc3_readl(dev, DWC3_GUSB2PHYCFG);
		dwc3_writel(dev, DWC3_GUSB2PHYCFG, reg | (saved & hold));
	}

	return err;
}

static uint32_t device_event_mask(const struct udc_dwc3_data *priv, bool sof)
{
	const uint32_t connection = BIT(DWC3_BUS_RESET) | BIT(DWC3_BUS_CONNECTED) |
				    BIT(DWC3_BUS_DISCONNECT);
	const uint32_t service = BIT(DWC3_DEVICE_CMD_DONE) | BIT(DWC3_EVENT_OVERFLOW) |
				 BIT(DWC3_BUS_ERROR);
	uint32_t power = BIT(DWC3_BUS_WAKE);

	/* Both link changes and suspend events are needed on 2.30a to 2.49a. */
	if (!dwc3_before(priv, 0x230a)) {
		power |= BIT(DWC3_BUS_SUSPEND);
	}
	if (dwc3_before(priv, 0x250a)) {
		power |= BIT(DWC3_BUS_LINK_CHANGE);
	}

	return connection | service | power | (sof ? BIT(DWC3_BUS_SOF) : 0U);
}

static void dwc3_gadget_enable_irq(const struct device *dev)
{
	uint32_t mask = device_event_mask(udc_get_private(dev), IS_ENABLED(CONFIG_UDC_ENABLE_SOF));

	dwc3_writel(dev, DWC3_DEVTEN, mask);
}

static void dwc3_gadget_setup_nump(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t ram2_depth = FIELD_GET(DWC3_HW_RAM2_WORDS, priv->hwparams[7]);
	uint32_t mdwidth = dwc3_mdwidth(priv);
	uint32_t nump;
	uint32_t reg;

	/* RxFIFO size less 3 SETUP packets and 16 bytes of clock crossing */
	nump = ((ram2_depth * mdwidth / 8) - 24 - 16) / 1024;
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

	if (priv->imod_interval) {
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
	dwc3_gadget_setup_nump(dev);

	/* A single stream at a time */
	reg = dwc3_readl(dev, DWC3_DCFG);
	reg |= DWC3_DCFG_IGNORE_STREAM;
	dwc3_writel(dev, DWC3_DCFG, reg);

	if (priv->hwparams[9] & DWC32_HW_MASTER) {
		reg = dwc3_readl(dev, DWC3_DCFG1);
		reg &= ~DWC3_DCFG1_DIS_MST_ENH;
		dwc3_writel(dev, DWC3_DCFG1, reg);
	}

	ret = dwc3_gadget_start_config(dev, 0);
	if (ret != 0) {
		LOG_ERR("Failed to configure the endpoints");
		return ret;
	}

	/* SuperSpeed default, Connect Done sets the speed's packet size */
	config->eps[0].cfg->mps = 512;
	config->eps[1].cfg->mps = 512;

	for (unsigned int i = 0; i < 2; i++) {
		config->eps[i].flags = 0;
		ret = __dwc3_gadget_ep_enable(dev, &config->eps[i], DWC3_CFG_INITIAL);
		if (ret != 0) {
			LOG_ERR("Failed to enable physical endpoint %u", i);
			return ret;
		}
	}

	/* Begin to receive SETUP packets */
	priv->control = (struct dwc3_control){0};
	priv->link_state = DWC3_LINK_SS_DIS;
	priv->num_active_eps = 0;
	ret = dwc3_ep0_out_start(dev);
	if (ret != 0) {
		return ret;
	}

	dwc3_gadget_enable_irq(dev);
	dwc3_enable_susphy(dev, true);

	return 0;
}

static void dwc3_stop_endpoints(const struct device *dev)
{
	const struct udc_dwc3_config *config = dev->config;
	uint32_t reg;

	dwc3_writel(dev, DWC3_DEVTEN, 0);

	for (unsigned int i = 0; i < 2; i++) {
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

	if (USB_EP_GET_IDX(cfg->addr) != 0 && udc_mps_ep_size(cfg) == 0) {
		return -EINVAL;
	}

	LOG_DBG("%p enqueue %p", dev, buf);
	udc_buf_put(cfg, buf);

	if (!cfg->stat.halted) {
		atomic_set_bit(&priv->xfer_new, dwc3_ep_number(cfg->addr));
		k_event_post(&priv->drv_evt, BIT(DWC3_DRV_EVT_XFER));
	}

	return 0;
}

static int udc_dwc3_ep_dequeue(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct dwc3_ep *dep = dwc3_get_ep(dev, cfg->addr);
	int err = 0;

	if (dep->number > 1) {
		err = stop_data_ep(dev, dep, -ECONNABORTED, true);
	} else {
		struct udc_dwc3_data *priv = udc_get_private(dev);

		if (priv->state == DWC3_RUNNING &&
		    (priv->control.phase == EP0_IDLE ||
		     (priv->control.phase != EP0_SETUP_PHASE &&
		      (dep->flags & DWC3_EP_TRANSFER_STARTED)))) {
			err = dwc3_ep0_reset_state(dev);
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
	if (USB_EP_GET_IDX(cfg->addr) == 0) {
		return 0;
	}

	if (priv->state != DWC3_RUNNING) {
		return -EPERM;
	}

	/* Drain the previous configuration before assigning new resources. */
	if (dep->flags & (DWC3_EP_DELAY_STOP | DWC3_EP_DMA_UNCERTAIN)) {
		ret = stop_data_ep(dev, dep, -ECONNABORTED, false);
		if (ret != 0) {
			return ret;
		}
	}

	if (priv->num_active_eps == 0) {
		ret = dwc3_gadget_start_config(dev, 2);
		if (ret != 0) {
			return ret;
		}
	}

	dep->flags &= DWC3_EP_RESOURCE_ALLOCATED;

	ret = __dwc3_gadget_ep_enable(dev, dep, DWC3_CFG_INITIAL);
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
	uint32_t reg;
	uint32_t mask;
	int err;

	LOG_DBG("Disable ep 0x%02x", cfg->addr);

	if (USB_EP_GET_IDX(cfg->addr) == 0) {
		return 0;
	}

	if (!(dep->flags & DWC3_EP_ENABLED)) {
		return 0;
	}

	if (dep->flags & DWC3_EP_STALL) {
		set_endpoint_halt(dev, dep, false);
	}

	reg = dwc3_readl(dev, DWC3_DALEPENA);
	reg &= ~BIT(dep->number);
	dwc3_writel(dev, DWC3_DALEPENA, reg);

	err = stop_data_ep(dev, dep, -ECONNABORTED, true);

	/* A delayed End Transfer is retried in the next SETUP phase */
	mask = DWC3_EP_RESOURCE_ALLOCATED | DWC3_EP_DMA_UNCERTAIN;
	if (dep->flags & DWC3_EP_DELAY_STOP) {
		mask |= DWC3_EP_DELAY_STOP | DWC3_EP_TRANSFER_STARTED | DWC3_EP_PENDING_CANCEL;
	}

	dep->flags &= mask;
	priv->num_active_eps--;

	return err;
}

static int udc_dwc3_ep_set_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct dwc3_ep *dep = dwc3_get_ep(dev, cfg->addr);
	int ret;

	LOG_DBG("Set halt ep 0x%02x", cfg->addr);

	if (USB_EP_GET_IDX(cfg->addr) == 0) {
		/* Protocol stall, cleared by the next SETUP packet */
		return dwc3_ep0_reset_state(dev);
	}

	ret = set_endpoint_halt(dev, dep, true);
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

	ret = set_endpoint_halt(dev, dep, false);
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
	reg |= mode << 1;
	dwc3_gadget_dctl_write_safe(dev, reg);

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
	dwc3_gadget_enable_linksts_evts(dev, true);

	ret = dwc3_gadget_set_link_state(dev, DWC3_LINK_RECOV);
	if (ret < 0) {
		LOG_ERR("Failed to put the link in recovery");
		dwc3_gadget_enable_linksts_evts(dev, false);
		return ret;
	}

	/* Recent versions write the zeroes to the link change request */
	if (dwc3_before(priv, 0x194a)) {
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

static void controller_quiesce(const struct device *dev)
{
	struct udc_dwc3_data *priv = udc_get_private(dev);

	DEV_CFG(dev)->irq_disable_func(dev);
	dwc3_stop_endpoints(dev);
	dwc3_writel(dev, DWC3_GEVNTSIZ, DWC3_EVENT_MASK_IRQ | DWC3_EVENT_BUFFER_SIZE);
	priv->connected = false;
	priv->suspended = false;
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

		stop_data_eps(dev, true);
		dwc3_event_buffers_setup(dev);
	}

	err = dwc3_start_endpoints(dev);
	if (err != 0) {
		controller_quiesce(dev);
		return err;
	}

	DEV_CFG(dev)->irq_enable_func(dev);
	err = dwc3_gadget_run_stop(dev, true);
	if (err != 0) {
		if (dwc3_gadget_run_stop(dev, false) != 0) {
			LOG_ERR("Failed to halt after startup timeout");
		}

		controller_quiesce(dev);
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
	int err;

	if (priv->state != DWC3_RUNNING) {
		return 0;
	}

	priv->connected = false;
	stop_data_eps(dev, false);

	/* The caller holds the UDC lock. Drain events here until EP0 is idle. */
	deadline = k_uptime_get() + DWC3_PULL_UP_TIMEOUT;
	while (priv->control.phase != EP0_SETUP_PHASE && k_uptime_get() < deadline) {
		k_msleep(1);
		dwc3_process_event_buf(dev);
	}

	if (priv->control.phase != EP0_SETUP_PHASE) {
		dwc3_ep0_reset_state(dev);
	}

	err = dwc3_gadget_run_stop(dev, false);
	if (err == 0) {
		stop_data_eps(dev, true);
	}
	controller_quiesce(dev);
	return err;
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

	dwc3_set_prtcap(dev, DWC3_ROLE_DEVICE);
	err = udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT, USB_EP_TYPE_CONTROL, 64, 0);
	if (err == 0) {
		err = udc_ep_enable_internal(dev, USB_CONTROL_EP_IN, USB_EP_TYPE_CONTROL, 64, 0);
		if (err == 0) {
			priv->state = DWC3_READY;
			return 0;
		}

		(void)udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT);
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

static bool dwc3_ep_is_reserved(const struct dwc3_props *props, unsigned int number)
{
	for (unsigned int i = 0; i < props->reserved_eps_len; i++) {
		if (props->reserved_eps[i] == number) {
			return true;
		}
	}

	return false;
}

static uint32_t fifo_bytes(const struct udc_dwc3_data *priv, uint32_t reg)
{
	uint32_t depth = reg & (priv->ip == DWC3_IP ? DWC3_FIFO_WORDS : DWC31_FIFO_WORDS);

	return depth * (dwc3_mdwidth(priv) / 8U);
}

static uint16_t fifo_packet_limit(uint32_t capacity, uint32_t reserved)
{
	return capacity > reserved ? MIN(capacity - reserved, 1024U) : 0;
}

static uint16_t dwc3_in_ep_mps(const struct device *dev, unsigned int number)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg = dwc3_readl(dev, DWC3_GTXFIFOSIZ(number / 2U));
	uint32_t overhead = dwc3_before(priv, 0x290a) ? 1U : 3U;

	return fifo_packet_limit(fifo_bytes(priv, reg), overhead * (dwc3_mdwidth(priv) / 8U));
}

static uint16_t dwc3_out_ep_mps(const struct device *dev)
{
	const struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t reg = dwc3_readl(dev, DWC3_GRXFIFOSIZ);

	/* Allow three SETUP packets and 16 bytes for clock domain crossing. */
	return fifo_packet_limit(fifo_bytes(priv, reg), 3U * sizeof(struct usb_setup_packet) + 16U);
}

static int dwc3_core_is_valid(const struct device *dev)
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

	for (unsigned int i = 0; i < config->num_of_eps; i++) {
		struct udc_ep_config *out = &config->ep_cfg_out[i];
		struct udc_ep_config *in = &config->ep_cfg_in[i];
		unsigned int out_num = 2 * i;
		unsigned int in_num = 2 * i + 1;

		if (out_num < priv->num_eps && !dwc3_ep_is_reserved(config->props, out_num)) {
			out->caps.out = 1;
			if (i == 0) {
				out->caps.control = 1;
				out->caps.mps = 512;
			} else {
				out->caps.bulk = 1;
				out->caps.interrupt = 1;
				out->caps.mps = out_mps;
			}

			out->addr = USB_EP_DIR_OUT | i;
			err = udc_register_ep(dev, out);
			if (err != 0) {
				return err;
			}

			config->eps[out_num].cfg = out;
		}

		if (in_num < priv->num_eps && !dwc3_ep_is_reserved(config->props, in_num)) {
			in->caps.in = 1;
			if (i == 0) {
				in->caps.control = 1;
				in->caps.mps = 512;
			} else {
				in->caps.bulk = 1;
				in->caps.interrupt = 1;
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

		if (i != 0) {
			for (unsigned int n = out_num; n <= in_num; n++) {
				config->eps[n].ring = (struct dwc3_ring){
					.entries = &config->trb_pools[n * DWC3_TRB_NUM],
					.owner = &config->trb_bufs[n * DWC3_TRB_NUM],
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

	err = dwc3_core_is_valid(dev);
	if (err != 0) {
		LOG_ERR("Not a DesignWare USB3 DRD core");
		return err;
	}

	for (unsigned int i = 0; i < 9; i++) {
		priv->hwparams[i] =
			dwc3_readl(dev, i == 8 ? DWC3_GHWPARAMS8 : DWC3_GHWPARAMS0 + 4 * i);
	}

	if (priv->ip == DWC32_IP) {
		priv->hwparams[9] = dwc3_readl(dev, DWC3_GHWPARAMS9);
	}

	if (FIELD_GET(DWC3_HW_ROLE, priv->hwparams[0]) == DWC3_HW_HOST) {
		LOG_ERR("Host-only controller");
		return -ENODEV;
	}

	priv->num_eps = FIELD_GET(DWC3_HW_ENDPOINTS, priv->hwparams[3]);
	dwc3_check_params(dev);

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
		priv->num_eps, priv->maximum_speed >= DWC3_SPEED_HIGH ? "high" : "full");

	return 0;
}

/* Probe resources live for the lifetime of a successfully registered device.
 * On error, restore only lines and gates with a known initial state.
 */
static int dwc3_driver_preinit(const struct device *dev, bool *undo)
{
	const struct udc_dwc3_config *cfg = dev->config;
	uint8_t resets = 0;
	uint8_t clocks = 0;
	int err;

	while (resets < cfg->num_resets) {
		const struct reset_dt_spec *line = &cfg->resets[resets];
		uint8_t asserted;

		if (!device_is_ready(line->dev)) {
			err = -ENODEV;
			goto rollback;
		}

		undo[resets] = reset_status_dt(line, &asserted) == 0 && asserted != 0;
		err = reset_line_deassert_dt(line);
		if (err != 0) {
			goto rollback;
		}
		resets++;
	}

	while (clocks < cfg->num_clks) {
		err = dwc3_clock_acquire(&cfg->clks[clocks], &undo[resets + clocks]);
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
	while (clocks > 0) {
		clocks--;
		(void)dwc3_clock_release(&cfg->clks[clocks], &undo[resets + clocks]);
	}

	while (resets > 0) {
		resets--;
		if (undo[resets] && reset_line_assert_dt(&cfg->resets[resets]) != 0) {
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

	if (number <= 1) {
		dwc3_ep0_kick(dev);
	} else if (number < 2 * config->num_of_eps && !config->eps[number].cfg->stat.halted) {
		feed_data_ep(dev, &config->eps[number]);
	}
}

static ALWAYS_INLINE void dwc3_thread_handler(void *const arg)
{
	const struct device *dev = (const struct device *)arg;
	struct udc_dwc3_data *priv = udc_get_private(dev);
	uint32_t work;
	uint32_t eps;

	/* Take only this wakeup. Posts arriving while waiting for the lock
	 * must remain visible to the next iteration.
	 */
	work = k_event_wait_safe(&priv->drv_evt, BIT(DWC3_DRV_EVT_IRQ) | BIT(DWC3_DRV_EVT_XFER),
				 false, K_FOREVER);
	udc_lock_internal(dev, K_FOREVER);
	if (priv->state == DWC3_RUNNING && (work & BIT(DWC3_DRV_EVT_IRQ))) {
		dwc3_process_event_buf(dev);
	}

	if (priv->state == DWC3_RUNNING && (work & BIT(DWC3_DRV_EVT_XFER))) {
		eps = atomic_clear(&priv->xfer_new);
		while (eps != 0) {
			uint8_t number = find_lsb_set(eps) - 1;

			eps &= ~BIT(number);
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

#define DWC3_DT_PROPS_DEFINE(n)                                                                    \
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

#define UDC_DWC3_DEVICE_DEFINE(n)                                                                  \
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
		bool undo[MAX(1, DT_INST_PROP_LEN_OR(n, resets, 0) +                               \
					 DT_INST_PROP_LEN_OR(n, clocks, 0))];                      \
                                                                                                   \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), udc_dwc3_isr_handler,       \
			    DEVICE_DT_INST_GET(n), DWC3_IRQ_FLAGS(n));                             \
                                                                                                   \
		return dwc3_driver_preinit(dev, undo);                                             \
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
		.num_of_eps = DT_INST_PROP(n, num_bidir_endpoints),                                \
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

DT_INST_FOREACH_STATUS_OKAY(UDC_DWC3_DEVICE_DEFINE)
