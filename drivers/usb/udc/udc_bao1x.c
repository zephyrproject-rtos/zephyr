/*
 * Copyright (c) 2026 Baochip contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * USB device controller of the Baochip-1x.
 *
 * The controller works like an xHCI: the driver puts transfer request blocks
 * (TRBs) on a ring per endpoint and rings a doorbell, and the controller
 * reports what it has done in an event ring. Its DMA reaches the IFRAM only,
 * so the rings, the endpoint contexts and one bounce buffer per endpoint are
 * there, and a request is moved through its bounce buffer in pieces.
 *
 * The controller numbers its endpoints by a physical endpoint index (PEI):
 * two times the endpoint number, plus one for the OUT direction. All events
 * of the control endpoint come with PEI 0.
 */

#define DT_DRV_COMPAT baochip_bao1x_udc

#include "udc_common.h"

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/minmax.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(udc_bao1x, CONFIG_UDC_DRIVER_LOG_LEVEL);

/* Registers of the device */
#define DEV_OFFSET  0x400U
#define DEVCONFIG   (DEV_OFFSET + 0x10U)
#define EVENTCONFIG (DEV_OFFSET + 0x14U)
#define USBCMD      (DEV_OFFSET + 0x20U)
#define USBSTS      (DEV_OFFSET + 0x24U)
#define DCBAPLO     (DEV_OFFSET + 0x28U)
#define DCBAPHI     (DEV_OFFSET + 0x2cU)
#define PORTSC      (DEV_OFFSET + 0x30U)
#define U3PORTPMSC  (DEV_OFFSET + 0x34U)
#define U2PORTPMSC  (DEV_OFFSET + 0x38U)
#define DOORBELL    (DEV_OFFSET + 0x40U)
#define EPENABLE    (DEV_OFFSET + 0x60U)
#define EPRUNNING   (DEV_OFFSET + 0x64U)
#define CMDPARA0    (DEV_OFFSET + 0x70U)
#define CMDPARA1    (DEV_OFFSET + 0x74U)
#define CMDCTRL     (DEV_OFFSET + 0x78U)

/* Registers of the interrupter */
#define IMAN     0x500U
#define IMOD     0x504U
#define ERSTSZ   0x508U
#define ERSTBALO 0x510U
#define ERSTBAHI 0x514U
#define ERDPLO   0x518U
#define ERDPHI   0x51cU

#define DEVCONFIG_MAX_SPEED_MASK GENMASK(3, 0)
#define DEVCONFIG_MAX_SPEED_FS   1U
#define DEVCONFIG_MAX_SPEED_HS   3U

#define EVENTCONFIG_CSC   BIT(0)
#define EVENTCONFIG_PEC   BIT(1)
#define EVENTCONFIG_PPC   BIT(3)
#define EVENTCONFIG_PRC   BIT(4)
#define EVENTCONFIG_PLC   BIT(5)
#define EVENTCONFIG_CEC   BIT(6)
#define EVENTCONFIG_SETUP BIT(16)

#define USBCMD_RUN_STOP        BIT(0)
#define USBCMD_SOFT_RESET      BIT(1)
#define USBCMD_INT_ENABLE      BIT(2)
#define USBCMD_SYS_ERR_ENABLE  BIT(3)
#define USBCMD_FORCE_TERMINATE BIT(11)

#define USBSTS_HALTED     BIT(0)
#define USBSTS_SYSTEM_ERR BIT(2)
#define USBSTS_EINT       BIT(3)

#define PORTSC_CCS        BIT(0)
#define PORTSC_PP         BIT(3)
#define PORTSC_PR         BIT(4)
#define PORTSC_PLS_MASK   GENMASK(8, 5)
#define PORTSC_PLS_U0     0U
#define PORTSC_PLS_U3     3U
#define PORTSC_SPEED_MASK GENMASK(13, 10)
#define PORTSC_SPEED_HS   3U
#define PORTSC_CSC        BIT(17)
#define PORTSC_PPC        BIT(20)
#define PORTSC_PRC        BIT(21)
#define PORTSC_PLC        BIT(22)

#define CMDCTRL_ACTIVE      BIT(0)
#define CMDCTRL_TYPE_MASK   GENMASK(7, 4)
#define CMDCTRL_STATUS_MASK GENMASK(19, 16)

#define CMD_INIT_EP0       0U
#define CMD_UPDATE_EP0     1U
#define CMD_SET_ADDR       2U
#define CMD_CONFIG_EP      4U
#define CMD_SET_HALT       5U
#define CMD_CLEAR_HALT     6U
#define CMD_RESET_SEQNUM   7U
#define CMD_STOP_EP        8U
#define CMD_SET_TR_DQPTR   9U
#define CMD_UPDATE_EP0_MPS GENMASK(31, 16)

#define IMAN_IP BIT(0)
#define IMAN_IE BIT(1)

#define ERDPLO_EHB BIT(3)

/* Word 2 of a transfer TRB */
#define TRB_LEN_MASK     GENMASK(17, 0)
#define TRB_TD_SIZE_MASK GENMASK(21, 18)

/* Word 3 of a TRB */
#define TRB_CYCLE         BIT(0)
#define TRB_TOGGLE_CYCLE  BIT(1)
#define TRB_ISP           BIT(2)
#define TRB_IOC           BIT(5)
#define TRB_AZP           BIT(7)
#define TRB_TYPE_MASK     GENMASK(15, 10)
#define TRB_DIR_OUT       BIT(16)
#define TRB_SETUP_TAG     GENMASK(18, 17)
#define TRB_STATUS_STALL  BIT(19)
#define TRB_STATUS_ADDR   BIT(20)
#define TRB_EVT_PEI       GENMASK(20, 16)
#define TRB_EVT_SETUP_TAG GENMASK(22, 21)

/* Word 2 of an event TRB */
#define TRB_EVT_RESIDUE GENMASK(16, 0)
#define TRB_EVT_CODE    GENMASK(31, 24)

#define TRB_TYPE_NORMAL       1U
#define TRB_TYPE_DATA_STAGE   3U
#define TRB_TYPE_STATUS_STAGE 4U
#define TRB_TYPE_LINK         6U
#define TRB_TYPE_EVT_TRANSFER 32U
#define TRB_TYPE_EVT_PORT     34U
#define TRB_TYPE_EVT_SETUP    40U

#define CODE_SUCCESS      1U
#define CODE_SHORT_PACKET 13U

/* Words of an endpoint context */
#define EPCX_EP_NUM    GENMASK(6, 3)
#define EPCX_INTERVAL  GENMASK(23, 16)
#define EPCX_TYPE      GENMASK(5, 3)
#define EPCX_MAX_BURST GENMASK(15, 8)
#define EPCX_MPS       GENMASK(31, 16)
#define EPCX_DCS       BIT(0)

#define EPCX_TYPE_BULK_IN 2U
#define EPCX_TYPE_INTR_IN 3U
#define EPCX_TYPE_OUT     4U

/* The controller sends nothing on an endpoint whose context has no burst size */
#define EPCX_MAX_BURST_DEFAULT 15U

#define NUM_EPS       5U
#define NUM_PEIS      (2U * NUM_EPS)
#define EVT_RING_LEN  32U
#define XFER_RING_LEN 16U
#define BOUNCE_SIZE   CONFIG_UDC_BAO1X_BOUNCE_BUF_SIZE

#define CMD_TIMEOUT_US   100000U
#define RESET_TIMEOUT_US 100000U
#define EP_TIMEOUT_US    50000U

/* How long the board keeps the bus disconnected before the controller starts */
#define SE0_HOLD_MS 200

BUILD_ASSERT((BOUNCE_SIZE % 64) == 0, "a bounce buffer holds whole packets");

struct udc_bao1x_trb {
	uint32_t dw0;
	uint32_t dw1;
	uint32_t dw2;
	uint32_t dw3;
};

struct udc_bao1x_erst {
	uint32_t addr_lo;
	uint32_t addr_hi;
	uint32_t size;
	uint32_t reserved;
};

/* What the controller reads and writes by itself. All of it must be in the IFRAM. */
struct udc_bao1x_dma {
	struct udc_bao1x_erst erst __aligned(64);
	struct udc_bao1x_trb evt_ring[EVT_RING_LEN] __aligned(64);
	/* The contexts start with the one of PEI 2: endpoint 0 has none */
	struct udc_bao1x_trb epcx[NUM_PEIS - 2U] __aligned(64);
	struct udc_bao1x_trb ep0_ring[XFER_RING_LEN] __aligned(64);
	struct udc_bao1x_trb ring[NUM_PEIS - 2U][XFER_RING_LEN] __aligned(64);
	uint8_t ep0_buf[BOUNCE_SIZE] __aligned(64);
	uint8_t buf[NUM_PEIS - 2U][BOUNCE_SIZE] __aligned(64);
};

/* A transfer ring, as the driver sees it */
struct udc_bao1x_ring {
	struct udc_bao1x_trb *base;
	struct udc_bao1x_trb *enq;
	uint8_t *buf;
	/* Addresses of the ring and of the buffer, as the controller sees them */
	uint32_t base_phys;
	uint32_t buf_phys;
	/* Address of the TRB that the controller is working on, 0 if none */
	uint32_t pending;
	/* Length of the piece of the request that the pending TRB moves */
	uint16_t chunk;
	uint8_t cycle;
};

struct udc_bao1x_config {
	uintptr_t reg_addr;
	size_t reg_size;
	/* Where the linker has put the memory of the controller in the IFRAM */
	struct udc_bao1x_dma *dma_phys;
	struct udc_ep_config *ep_cfg_in;
	struct udc_ep_config *ep_cfg_out;
	struct gpio_dt_spec se0_gpio;
	void (*irq_config)(void);
	k_thread_stack_t *stack;
	size_t stack_size;
	bool high_speed;
};

struct udc_bao1x_data {
	mm_reg_t base;
	struct udc_bao1x_dma *dma;
	struct k_thread thread;
	struct k_sem sem;
	/* Ring 0 is the one of endpoint 0; ring 1 is not used */
	struct udc_bao1x_ring ring[NUM_PEIS];
	struct udc_bao1x_trb *evt_deq;
	uint8_t evt_cycle;
	uint8_t setup[8];
	uint8_t setup_tag;
	/* Address of the endpoint 0 that the pending TRB of ring 0 belongs to */
	uint8_t ep0_addr;
	bool set_addr;
	bool enabled;
};

/*
 * Settings of the PHY, which the documentation of the controller leaves out.
 * The values are those that the bootloader of the SoC writes.
 */
static const struct {
	uint16_t offset;
	uint32_t value;
} udc_bao1x_phy_init[] = {
	{0x0fc, 0x00000001}, {0x084, 0x01401388}, {0x0f4, 0x0000f023}, {0x088, 0x3b066409},
	{0x08c, 0x0d020407}, {0x090, 0x04055050}, {0x094, 0x03030a07}, {0x098, 0x05131304},
	{0x09c, 0x3b4b0d15}, {0x0a0, 0x14168c6e}, {0x0a4, 0x18060408}, {0x0a8, 0x4b120c0f},
	{0x0ac, 0x03190d05}, {0x0b0, 0x08080d09}, {0x0b4, 0x20060b03}, {0x0b8, 0x040a8c0e},
	{0x0bc, 0x44087d5a}, {0x110, 0x00000000},
};

static inline uint32_t udc_bao1x_read(const struct device *dev, uint32_t reg)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);

	return sys_read32(priv->base + reg);
}

static inline void udc_bao1x_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);

	sys_write32(val, priv->base + reg);
}

/* The address that the controller needs for something in its memory */
static inline uint32_t udc_bao1x_phys(const struct device *dev, const void *ptr)
{
	const struct udc_bao1x_config *config = dev->config;
	struct udc_bao1x_data *priv = udc_get_private(dev);

	return (uint32_t)((uintptr_t)config->dma_phys + ((uintptr_t)ptr - (uintptr_t)priv->dma));
}

static inline uint8_t udc_bao1x_pei(const uint8_t ep)
{
	return (2U * USB_EP_GET_IDX(ep)) + (USB_EP_DIR_IS_OUT(ep) ? 1U : 0U);
}

/* Ring 0 serves both directions of endpoint 0 */
static inline struct udc_bao1x_ring *udc_bao1x_get_ring(const struct device *dev, const uint8_t ep)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);

	return &priv->ring[USB_EP_GET_IDX(ep) == 0U ? 0U : udc_bao1x_pei(ep)];
}

static int udc_bao1x_wait(const struct device *dev, uint32_t reg, uint32_t mask, uint32_t value,
			  uint32_t timeout_us)
{
	if (!WAIT_FOR((udc_bao1x_read(dev, reg) & mask) == value, timeout_us, k_busy_wait(10))) {
		return -ETIMEDOUT;
	}

	return 0;
}

static int udc_bao1x_command(const struct device *dev, uint32_t type, uint32_t param)
{
	int ret;

	ret = udc_bao1x_wait(dev, CMDCTRL, CMDCTRL_ACTIVE, 0U, CMD_TIMEOUT_US);
	if (ret != 0) {
		return ret;
	}

	udc_bao1x_write(dev, CMDPARA0, param);
	udc_bao1x_write(dev, CMDPARA1, 0U);
	udc_bao1x_write(dev, CMDCTRL, CMDCTRL_ACTIVE | FIELD_PREP(CMDCTRL_TYPE_MASK, type));

	ret = udc_bao1x_wait(dev, CMDCTRL, CMDCTRL_ACTIVE, 0U, CMD_TIMEOUT_US);
	if (ret != 0) {
		LOG_ERR("Command %u timed out", type);
		return ret;
	}

	if (FIELD_GET(CMDCTRL_STATUS_MASK, udc_bao1x_read(dev, CMDCTRL)) != 0U) {
		LOG_ERR("Command %u failed", type);
		return -EIO;
	}

	return 0;
}

/* Empty a ring and close it with a link TRB that leads back to its start */
static void udc_bao1x_ring_reset(struct udc_bao1x_ring *const ring)
{
	struct udc_bao1x_trb *link = &ring->base[XFER_RING_LEN - 1U];

	memset(ring->base, 0, XFER_RING_LEN * sizeof(struct udc_bao1x_trb));
	link->dw0 = ring->base_phys;
	link->dw3 = FIELD_PREP(TRB_TYPE_MASK, TRB_TYPE_LINK) | TRB_TOGGLE_CYCLE;

	ring->enq = ring->base;
	ring->pending = 0U;
	ring->chunk = 0U;
	ring->cycle = 1U;
}

/* Hand one TRB to the controller. The cycle bit is what makes the TRB valid. */
static void udc_bao1x_ring_put(struct udc_bao1x_ring *const ring, uint32_t addr, uint32_t dw2,
			       uint32_t dw3)
{
	struct udc_bao1x_trb *trb = ring->enq;
	struct udc_bao1x_trb *link = &ring->base[XFER_RING_LEN - 1U];

	trb->dw0 = addr;
	trb->dw1 = 0U;
	trb->dw2 = dw2;
	trb->dw3 = dw3 | (ring->cycle != 0U ? TRB_CYCLE : 0U);
	ring->pending = ring->base_phys + (uint32_t)((uintptr_t)trb - (uintptr_t)ring->base);

	ring->enq++;
	if (ring->enq == link) {
		link->dw3 = (link->dw3 & ~TRB_CYCLE) | (ring->cycle != 0U ? TRB_CYCLE : 0U);
		ring->cycle ^= 1U;
		ring->enq = ring->base;
	}

	barrier_dmem_fence_full();
}

static void udc_bao1x_ep0_status(const struct device *dev, const bool out, const bool stall)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	struct udc_bao1x_ring *ring = &priv->ring[0];
	uint32_t dw3 = FIELD_PREP(TRB_TYPE_MASK, TRB_TYPE_STATUS_STAGE) | TRB_IOC |
		       FIELD_PREP(TRB_SETUP_TAG, priv->setup_tag);

	if (out) {
		dw3 |= TRB_DIR_OUT;
	}

	if (stall) {
		dw3 |= TRB_STATUS_STALL;
	} else if (priv->set_addr) {
		dw3 |= TRB_STATUS_ADDR;
		priv->set_addr = false;
	}

	udc_bao1x_ring_put(ring, 0U, 0U, dw3);
	if (stall) {
		/* No request waits for this TRB */
		ring->pending = 0U;
	}

	udc_bao1x_write(dev, DOORBELL, 0U);
}

/* Start the next piece of the request at the head of the queue of an endpoint */
static void udc_bao1x_xfer_start(const struct device *dev, struct udc_ep_config *const cfg,
				 struct net_buf *const buf)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	struct udc_bao1x_ring *ring = udc_bao1x_get_ring(dev, cfg->addr);
	const bool ep0 = USB_EP_GET_IDX(cfg->addr) == 0U;
	struct udc_buf_info *bi = udc_get_buf_info(buf);
	uint32_t dw3 = TRB_IOC;
	size_t len;

	if (ep0 && bi->status) {
		ring->chunk = 0U;
		priv->ep0_addr = cfg->addr;
		udc_bao1x_ep0_status(dev, USB_EP_DIR_IS_OUT(cfg->addr), false);
		return;
	}

	if (USB_EP_DIR_IS_IN(cfg->addr)) {
		len = min((size_t)buf->len, (size_t)BOUNCE_SIZE);
		memcpy(ring->buf, buf->data, len);
		if (len == buf->len && len > 0U && udc_ep_buf_has_zlp(buf)) {
			dw3 |= TRB_AZP;
			udc_ep_buf_clear_zlp(buf);
		}
	} else {
		len = min(net_buf_tailroom(buf), (size_t)BOUNCE_SIZE);
	}

	ring->chunk = len;

	if (ep0) {
		priv->ep0_addr = cfg->addr;
		dw3 |= FIELD_PREP(TRB_TYPE_MASK, TRB_TYPE_DATA_STAGE) | TRB_ISP |
		       FIELD_PREP(TRB_SETUP_TAG, priv->setup_tag);
		if (USB_EP_DIR_IS_OUT(cfg->addr)) {
			dw3 |= TRB_DIR_OUT;
		}

		udc_bao1x_ring_put(ring, ring->buf_phys, FIELD_PREP(TRB_LEN_MASK, len), dw3);
		udc_bao1x_write(dev, DOORBELL, 0U);
		return;
	}

	dw3 |= FIELD_PREP(TRB_TYPE_MASK, TRB_TYPE_NORMAL);
	/* The controller does not move on from a TRB whose TD size is zero */
	udc_bao1x_ring_put(ring, ring->buf_phys,
			   FIELD_PREP(TRB_LEN_MASK, len) | FIELD_PREP(TRB_TD_SIZE_MASK, 1U), dw3);
	udc_bao1x_write(dev, DOORBELL, udc_bao1x_pei(cfg->addr));
}

static void udc_bao1x_xfer_next(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	struct net_buf *buf;

	if (!priv->enabled || udc_ep_is_busy(cfg) || cfg->stat.halted) {
		return;
	}

	buf = udc_buf_peek(cfg);
	if (buf == NULL) {
		return;
	}

	if (USB_EP_GET_IDX(cfg->addr) == 0U) {
		const uint8_t other = cfg->addr ^ USB_EP_DIR_IN;

		if (cfg->addr == USB_CONTROL_EP_OUT && udc_get_buf_info(buf)->setup) {
			/* The controller reports a SETUP packet without a TRB */
			return;
		}

		/* The stages of a control transfer share a ring and go one by one */
		if (udc_ep_is_busy(udc_get_ep_cfg(dev, other))) {
			return;
		}
	}

	udc_ep_set_busy(cfg, true);
	udc_bao1x_xfer_start(dev, cfg, buf);
}

/* The controller has finished the pending TRB of an endpoint */
static void udc_bao1x_xfer_done(const struct device *dev, struct udc_ep_config *const cfg,
				const uint32_t residue, const int err)
{
	struct udc_bao1x_ring *ring = udc_bao1x_get_ring(dev, cfg->addr);
	struct net_buf *buf = udc_buf_peek(cfg);
	size_t done = ring->chunk - min(residue, (uint32_t)ring->chunk);
	bool last = true;

	ring->pending = 0U;

	if (buf == NULL) {
		udc_ep_set_busy(cfg, false);
		return;
	}

	if (err == 0 && ring->chunk > 0U) {
		if (USB_EP_DIR_IS_IN(cfg->addr)) {
			net_buf_pull(buf, min(done, (size_t)buf->len));
			last = buf->len == 0U || done < ring->chunk;
		} else {
			net_buf_add_mem(buf, ring->buf, min(done, net_buf_tailroom(buf)));
			last = net_buf_tailroom(buf) == 0U || done < ring->chunk;
		}
	}

	if (!last) {
		udc_bao1x_xfer_start(dev, cfg, buf);
		return;
	}

	buf = udc_buf_get(cfg);
	udc_ep_set_busy(cfg, false);
	udc_submit_ep_event(dev, buf, err);
	udc_bao1x_xfer_next(dev, cfg);
	if (USB_EP_GET_IDX(cfg->addr) == 0U) {
		udc_bao1x_xfer_next(dev, udc_get_ep_cfg(dev, cfg->addr ^ USB_EP_DIR_IN));
	}
}

static void udc_bao1x_handle_transfer(const struct device *dev, const struct udc_bao1x_trb *evt)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	const uint32_t pei = FIELD_GET(TRB_EVT_PEI, evt->dw3);
	const uint32_t code = FIELD_GET(TRB_EVT_CODE, evt->dw2);
	const uint32_t residue = FIELD_GET(TRB_EVT_RESIDUE, evt->dw2);
	struct udc_bao1x_ring *ring;
	struct udc_ep_config *cfg;
	uint8_t ep;

	if (pei >= NUM_PEIS) {
		return;
	}

	if (pei <= 1U) {
		ring = &priv->ring[0];
		ep = priv->ep0_addr;
	} else {
		ring = &priv->ring[pei];
		ep = (pei / 2U) | ((pei & 1U) != 0U ? USB_EP_DIR_OUT : USB_EP_DIR_IN);
	}

	if (ring->pending == 0U || ring->pending != evt->dw0) {
		/* The request that the TRB belonged to is gone */
		LOG_DBG("Stale event, PEI %u code %u", pei, code);
		return;
	}

	cfg = udc_get_ep_cfg(dev, ep);

	if (code == CODE_SUCCESS || code == CODE_SHORT_PACKET) {
		udc_bao1x_xfer_done(dev, cfg, residue, 0);
		return;
	}

	LOG_DBG("ep 0x%02x code %u", ep, code);

	if (pei <= 1U) {
		/*
		 * A new SETUP packet or a stall has ended the control transfer.
		 * Its requests are cancelled when the next SETUP packet arrives.
		 */
		ring->pending = 0U;
		udc_ep_set_busy(cfg, false);
		return;
	}

	udc_bao1x_xfer_done(dev, cfg, residue, -EIO);
}

static void udc_bao1x_handle_setup(const struct device *dev, const struct udc_bao1x_trb *evt)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);

	sys_put_le32(evt->dw0, &priv->setup[0]);
	sys_put_le32(evt->dw1, &priv->setup[4]);
	priv->setup_tag = FIELD_GET(TRB_EVT_SETUP_TAG, evt->dw3);
	priv->set_addr = false;
	priv->ring[0].pending = 0U;

	udc_setup_received(dev, priv->setup);
}

static void udc_bao1x_handle_port(const struct device *dev)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	const uint32_t portsc = udc_bao1x_read(dev, PORTSC);
	const uint32_t pls = FIELD_GET(PORTSC_PLS_MASK, portsc);

	/* Writing the change bits back clears them */
	udc_bao1x_write(dev, PORTSC, portsc);

	LOG_DBG("PORTSC 0x%08x", portsc);

	if ((portsc & PORTSC_PRC) != 0U && (portsc & PORTSC_PR) == 0U) {
		/* The TRBs of the endpoints went with the reset */
		for (uint32_t pei = 0U; pei < NUM_PEIS; pei++) {
			priv->ring[pei].pending = 0U;
		}

		(void)udc_bao1x_command(dev, CMD_UPDATE_EP0, FIELD_PREP(CMD_UPDATE_EP0_MPS, 64U));
		if (udc_is_suspended(dev)) {
			udc_set_suspended(dev, false);
		}

		udc_submit_event(dev, UDC_EVT_RESET, 0);
	} else if ((portsc & PORTSC_CSC) != 0U && (portsc & PORTSC_CCS) != 0U) {
		(void)udc_bao1x_command(dev, CMD_UPDATE_EP0, FIELD_PREP(CMD_UPDATE_EP0_MPS, 64U));
	} else if ((portsc & PORTSC_PLC) != 0U) {
		if (pls == PORTSC_PLS_U3 && !udc_is_suspended(dev)) {
			udc_set_suspended(dev, true);
			udc_submit_event(dev, UDC_EVT_SUSPEND, 0);
		} else if (pls == PORTSC_PLS_U0 && udc_is_suspended(dev)) {
			udc_set_suspended(dev, false);
			udc_submit_event(dev, UDC_EVT_RESUME, 0);
		}
	}

	/* The controller stops reporting SETUP packets whenever the link goes down */
	udc_bao1x_write(dev, EVENTCONFIG, udc_bao1x_read(dev, EVENTCONFIG) | EVENTCONFIG_SETUP);
}

static void udc_bao1x_handle_events(const struct device *dev)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	struct udc_bao1x_trb *const first = priv->dma->evt_ring;
	struct udc_bao1x_trb evt;

	/*
	 * An event that the controller writes while the dequeue pointer is
	 * being updated raises no interrupt, so look once more after updating it.
	 */
	for (uint32_t pass = 0U; pass < 4U; pass++) {
		while ((priv->evt_deq->dw3 & TRB_CYCLE) == priv->evt_cycle) {
			evt = *priv->evt_deq;

			priv->evt_deq++;
			if (priv->evt_deq == &first[EVT_RING_LEN]) {
				priv->evt_deq = first;
				priv->evt_cycle ^= 1U;
			}

			switch (FIELD_GET(TRB_TYPE_MASK, evt.dw3)) {
			case TRB_TYPE_EVT_TRANSFER:
				udc_bao1x_handle_transfer(dev, &evt);
				break;
			case TRB_TYPE_EVT_SETUP:
				udc_bao1x_handle_setup(dev, &evt);
				break;
			case TRB_TYPE_EVT_PORT:
				udc_bao1x_handle_port(dev);
				break;
			default:
				break;
			}
		}

		udc_bao1x_write(dev, ERDPHI, 0U);
		udc_bao1x_write(dev, ERDPLO, udc_bao1x_phys(dev, priv->evt_deq) | ERDPLO_EHB);

		if ((priv->evt_deq->dw3 & TRB_CYCLE) != priv->evt_cycle) {
			break;
		}
	}
}

static void udc_bao1x_thread(void *arg1, void *arg2, void *arg3)
{
	const struct device *dev = arg1;
	struct udc_bao1x_data *priv = udc_get_private(dev);

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (true) {
		k_sem_take(&priv->sem, K_FOREVER);

		udc_lock_internal(dev, K_FOREVER);
		if (priv->enabled) {
			udc_bao1x_handle_events(dev);
		}
		udc_unlock_internal(dev);
	}
}

static void udc_bao1x_isr(const struct device *dev)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	const uint32_t status = udc_bao1x_read(dev, USBSTS);

	if ((status & USBSTS_SYSTEM_ERR) != 0U) {
		udc_bao1x_write(dev, USBSTS, USBSTS_SYSTEM_ERR);
		udc_submit_event(dev, UDC_EVT_ERROR, -EIO);
	}

	/* The event interrupt goes before the pending bit of the interrupter */
	udc_bao1x_write(dev, USBSTS, USBSTS_EINT);
	udc_bao1x_write(dev, IMAN, udc_bao1x_read(dev, IMAN) | IMAN_IP);

	k_sem_give(&priv->sem);
}

/* Take an endpoint away from the controller and empty its ring */
static int udc_bao1x_ep_stop(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	struct udc_bao1x_ring *ring = udc_bao1x_get_ring(dev, cfg->addr);
	const uint32_t pei = udc_bao1x_pei(cfg->addr);
	struct udc_bao1x_trb *epcx = &priv->dma->epcx[pei - 2U];
	int ret;

	if ((udc_bao1x_read(dev, EPRUNNING) & BIT(pei)) != 0U) {
		ret = udc_bao1x_command(dev, CMD_STOP_EP, BIT(pei));
		if (ret != 0) {
			return ret;
		}

		ret = udc_bao1x_wait(dev, EPRUNNING, BIT(pei), 0U, EP_TIMEOUT_US);
		if (ret != 0) {
			LOG_ERR("ep 0x%02x does not stop", cfg->addr);
			return ret;
		}
	}

	udc_bao1x_ring_reset(ring);
	epcx->dw2 = ring->base_phys | EPCX_DCS;
	barrier_dmem_fence_full();

	if ((udc_bao1x_read(dev, EPENABLE) & BIT(pei)) == 0U) {
		return 0;
	}

	return udc_bao1x_command(dev, CMD_SET_TR_DQPTR, BIT(pei));
}

static int udc_bao1x_ep_enqueue(const struct device *dev, struct udc_ep_config *const cfg,
				struct net_buf *buf)
{
	udc_buf_put(cfg, buf);
	udc_bao1x_xfer_next(dev, cfg);

	return 0;
}

static int udc_bao1x_ep_dequeue(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	int ret = 0;

	if (USB_EP_GET_IDX(cfg->addr) == 0U) {
		priv->ring[0].pending = 0U;
	} else if (priv->enabled && udc_ep_is_busy(cfg)) {
		ret = udc_bao1x_ep_stop(dev, cfg);
	}

	udc_ep_cancel_queued(dev, cfg);
	udc_ep_set_busy(cfg, false);

	return ret;
}

static int udc_bao1x_ep_enable(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	struct udc_bao1x_ring *ring = udc_bao1x_get_ring(dev, cfg->addr);
	const uint32_t pei = udc_bao1x_pei(cfg->addr);
	struct udc_bao1x_trb *epcx;
	uint32_t type;
	int ret;

	if (USB_EP_GET_IDX(cfg->addr) == 0U) {
		return 0;
	}

	switch (cfg->attributes & USB_EP_TRANSFER_TYPE_MASK) {
	case USB_EP_TYPE_BULK:
		type = EPCX_TYPE_BULK_IN;
		break;
	case USB_EP_TYPE_INTERRUPT:
		type = EPCX_TYPE_INTR_IN;
		break;
	default:
		return -ENOTSUP;
	}

	if (USB_EP_DIR_IS_OUT(cfg->addr)) {
		type += EPCX_TYPE_OUT;
	}

	udc_bao1x_ring_reset(ring);

	epcx = &priv->dma->epcx[pei - 2U];
	epcx->dw0 = FIELD_PREP(EPCX_EP_NUM, USB_EP_GET_IDX(cfg->addr)) |
		    FIELD_PREP(EPCX_INTERVAL, cfg->interval > 0U ? cfg->interval - 1U : 0U);
	epcx->dw1 = FIELD_PREP(EPCX_TYPE, type) |
		    FIELD_PREP(EPCX_MAX_BURST, EPCX_MAX_BURST_DEFAULT) |
		    FIELD_PREP(EPCX_MPS, udc_mps_ep_size(cfg));
	epcx->dw2 = ring->base_phys | EPCX_DCS;
	epcx->dw3 = 0U;
	barrier_dmem_fence_full();

	ret = udc_bao1x_command(dev, CMD_CONFIG_EP, BIT(pei));
	if (ret != 0) {
		return ret;
	}

	ret = udc_bao1x_wait(dev, EPENABLE, BIT(pei), BIT(pei), EP_TIMEOUT_US);
	if (ret != 0) {
		LOG_ERR("ep 0x%02x is not enabled", cfg->addr);
	}

	return ret;
}

static int udc_bao1x_ep_disable(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	const uint32_t pei = udc_bao1x_pei(cfg->addr);
	int ret;

	if (USB_EP_GET_IDX(cfg->addr) == 0U || !priv->enabled) {
		return 0;
	}

	ret = udc_bao1x_ep_stop(dev, cfg);

	memset(&priv->dma->epcx[pei - 2U], 0, sizeof(struct udc_bao1x_trb));
	barrier_dmem_fence_full();
	/* Writing one to the bit of an endpoint disables it */
	udc_bao1x_write(dev, EPENABLE, BIT(pei));

	return ret;
}

static int udc_bao1x_ep_set_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_bao1x_ring *ring = udc_bao1x_get_ring(dev, cfg->addr);

	if (USB_EP_GET_IDX(cfg->addr) == 0U) {
		/* The stall lasts until the next SETUP packet */
		udc_bao1x_ep0_status(dev, false, true);
		return 0;
	}

	cfg->stat.halted = true;
	ring->pending = 0U;
	udc_ep_set_busy(cfg, false);

	return udc_bao1x_command(dev, CMD_SET_HALT, BIT(udc_bao1x_pei(cfg->addr)));
}

static int udc_bao1x_ep_clear_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);
	struct udc_bao1x_ring *ring = udc_bao1x_get_ring(dev, cfg->addr);
	const uint32_t pei = udc_bao1x_pei(cfg->addr);
	int ret;

	if (USB_EP_GET_IDX(cfg->addr) == 0U) {
		return 0;
	}

	ret = udc_bao1x_command(dev, CMD_RESET_SEQNUM, BIT(pei));
	if (ret == 0) {
		ret = udc_bao1x_command(dev, CMD_CLEAR_HALT, BIT(pei));
	}

	if (ret == 0) {
		/* The endpoint starts again at the head of an empty ring */
		udc_bao1x_ring_reset(ring);
		priv->dma->epcx[pei - 2U].dw2 = ring->base_phys | EPCX_DCS;
		barrier_dmem_fence_full();
		ret = udc_bao1x_command(dev, CMD_SET_TR_DQPTR, BIT(pei));
	}

	if (ret != 0) {
		return ret;
	}

	cfg->stat.halted = false;
	udc_bao1x_xfer_next(dev, cfg);

	return 0;
}

static int udc_bao1x_set_address(const struct device *dev, const uint8_t addr)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);

	/* The controller takes the address when the status stage has gone well */
	priv->set_addr = true;

	return udc_bao1x_command(dev, CMD_SET_ADDR, addr);
}

static int udc_bao1x_host_wakeup(const struct device *dev)
{
	ARG_UNUSED(dev);

	return -ENOTSUP;
}

static enum udc_bus_speed udc_bao1x_device_speed(const struct device *dev)
{
	const uint32_t speed = FIELD_GET(PORTSC_SPEED_MASK, udc_bao1x_read(dev, PORTSC));

	return speed == PORTSC_SPEED_HS ? UDC_BUS_SPEED_HS : UDC_BUS_SPEED_FS;
}

static int udc_bao1x_soft_reset(const struct device *dev)
{
	udc_bao1x_write(dev, USBCMD, USBCMD_SOFT_RESET);

	return udc_bao1x_wait(dev, USBCMD, USBCMD_SOFT_RESET, 0U, RESET_TIMEOUT_US);
}

static void udc_bao1x_stop(const struct device *dev)
{
	uint32_t cmd = udc_bao1x_read(dev, USBCMD);

	cmd &= ~(USBCMD_RUN_STOP | USBCMD_INT_ENABLE | USBCMD_FORCE_TERMINATE);
	udc_bao1x_write(dev, USBCMD, cmd);
	(void)udc_bao1x_wait(dev, USBSTS, USBSTS_HALTED, USBSTS_HALTED, 10000U);

	udc_bao1x_write(dev, USBSTS, USBSTS_EINT);
	udc_bao1x_write(dev, IMAN, IMAN_IP);
}

/* Keep both data lines low, which a host takes for a disconnect */
static int udc_bao1x_se0(const struct device *dev, const bool active)
{
	const struct udc_bao1x_config *config = dev->config;

	if (config->se0_gpio.port == NULL) {
		return 0;
	}

	return gpio_pin_configure_dt(&config->se0_gpio, active ? GPIO_OUTPUT_ACTIVE : GPIO_INPUT);
}

static int udc_bao1x_enable(const struct device *dev)
{
	const struct udc_bao1x_config *config = dev->config;
	struct udc_bao1x_data *priv = udc_get_private(dev);
	struct udc_bao1x_dma *dma = priv->dma;
	uint32_t devconfig;
	int ret;

	/* The bootloader leaves the controller running, enumerated by the host */
	ret = udc_bao1x_se0(dev, true);
	if (ret != 0) {
		return ret;
	}

	k_msleep(SE0_HOLD_MS);
	ret = udc_bao1x_se0(dev, false);
	if (ret != 0) {
		return ret;
	}

	udc_bao1x_stop(dev);

	/* The first reset loads the PHY settings, the second one resets the controller */
	ARRAY_FOR_EACH_PTR(udc_bao1x_phy_init, entry) {
		udc_bao1x_write(dev, entry->offset, entry->value);
	}

	ret = udc_bao1x_soft_reset(dev);
	if (ret != 0) {
		LOG_ERR("Reset timed out");
		return ret;
	}

	/* The controller wants its registers read before it is reset again */
	for (uint32_t reg = 0U; reg < 0x120U; reg += 4U) {
		(void)udc_bao1x_read(dev, reg);
	}

	ret = udc_bao1x_soft_reset(dev);
	if (ret != 0) {
		LOG_ERR("Reset timed out");
		return ret;
	}

	memset(dma, 0, sizeof(*dma));
	memset(priv->ring, 0, sizeof(priv->ring));
	priv->ring[0].base = dma->ep0_ring;
	priv->ring[0].buf = dma->ep0_buf;
	priv->ring[0].base_phys = udc_bao1x_phys(dev, dma->ep0_ring);
	priv->ring[0].buf_phys = udc_bao1x_phys(dev, dma->ep0_buf);
	udc_bao1x_ring_reset(&priv->ring[0]);
	for (uint32_t pei = 2U; pei < NUM_PEIS; pei++) {
		priv->ring[pei].base = dma->ring[pei - 2U];
		priv->ring[pei].buf = dma->buf[pei - 2U];
		priv->ring[pei].base_phys = udc_bao1x_phys(dev, dma->ring[pei - 2U]);
		priv->ring[pei].buf_phys = udc_bao1x_phys(dev, dma->buf[pei - 2U]);
		udc_bao1x_ring_reset(&priv->ring[pei]);
	}

	priv->evt_deq = dma->evt_ring;
	priv->evt_cycle = 1U;
	priv->set_addr = false;
	priv->setup_tag = 0U;

	dma->erst.addr_lo = udc_bao1x_phys(dev, dma->evt_ring);
	dma->erst.size = EVT_RING_LEN;
	barrier_dmem_fence_full();

	/* The other fields of the register keep what the reset has put there */
	devconfig = udc_bao1x_read(dev, DEVCONFIG) & ~DEVCONFIG_MAX_SPEED_MASK;
	devconfig |=
		FIELD_PREP(DEVCONFIG_MAX_SPEED_MASK,
			   config->high_speed ? DEVCONFIG_MAX_SPEED_HS : DEVCONFIG_MAX_SPEED_FS);
	udc_bao1x_write(dev, DEVCONFIG, devconfig);
	udc_bao1x_write(dev, EVENTCONFIG,
			EVENTCONFIG_CSC | EVENTCONFIG_PEC | EVENTCONFIG_PPC | EVENTCONFIG_PRC |
				EVENTCONFIG_PLC | EVENTCONFIG_CEC | EVENTCONFIG_SETUP);

	udc_bao1x_write(dev, DCBAPLO, udc_bao1x_phys(dev, dma->epcx));
	udc_bao1x_write(dev, DCBAPHI, 0U);

	udc_bao1x_write(dev, ERSTSZ, 1U);
	udc_bao1x_write(dev, ERSTBALO, udc_bao1x_phys(dev, &dma->erst));
	udc_bao1x_write(dev, ERSTBAHI, 0U);
	udc_bao1x_write(dev, ERDPHI, 0U);
	udc_bao1x_write(dev, ERDPLO, udc_bao1x_phys(dev, dma->evt_ring));

	udc_bao1x_write(dev, IMAN, IMAN_IE | IMAN_IP);
	udc_bao1x_write(dev, IMOD, 0U);

	ret = udc_bao1x_command(dev, CMD_INIT_EP0, priv->ring[0].base_phys | EPCX_DCS);
	if (ret != 0) {
		return ret;
	}

	udc_bao1x_write(dev, U3PORTPMSC, 0U);
	udc_bao1x_write(dev, U2PORTPMSC, 0U);

	priv->enabled = true;
	udc_bao1x_write(dev, USBCMD, USBCMD_RUN_STOP | USBCMD_INT_ENABLE | USBCMD_SYS_ERR_ENABLE);

	/*
	 * The controller does not finish control transfers with several packets
	 * of data until it has been given an address once.
	 */
	ret = udc_bao1x_set_address(dev, 0U);
	if (ret != 0) {
		return ret;
	}

	udc_bao1x_ep0_status(dev, false, false);
	priv->ring[0].pending = 0U;

	return 0;
}

static int udc_bao1x_disable(const struct device *dev)
{
	struct udc_bao1x_data *priv = udc_get_private(dev);

	priv->enabled = false;
	udc_bao1x_stop(dev);

	return udc_bao1x_soft_reset(dev);
}

static int udc_bao1x_init(const struct device *dev)
{
	if (udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT, USB_EP_TYPE_CONTROL, 64, 0) != 0) {
		LOG_ERR("Failed to enable control endpoint");
		return -EIO;
	}

	if (udc_ep_enable_internal(dev, USB_CONTROL_EP_IN, USB_EP_TYPE_CONTROL, 64, 0) != 0) {
		LOG_ERR("Failed to enable control endpoint");
		return -EIO;
	}

	return 0;
}

static int udc_bao1x_shutdown(const struct device *dev)
{
	if (udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT) != 0) {
		LOG_ERR("Failed to disable control endpoint");
		return -EIO;
	}

	if (udc_ep_disable_internal(dev, USB_CONTROL_EP_IN) != 0) {
		LOG_ERR("Failed to disable control endpoint");
		return -EIO;
	}

	return 0;
}

static int udc_bao1x_driver_preinit(const struct device *dev)
{
	const struct udc_bao1x_config *config = dev->config;
	struct udc_bao1x_data *priv = udc_get_private(dev);
	struct udc_data *data = dev->data;
	int ret;

	device_map(&priv->base, config->reg_addr, config->reg_size, K_MEM_CACHE_NONE);
	device_map((mm_reg_t *)&priv->dma, (uintptr_t)config->dma_phys,
		   sizeof(struct udc_bao1x_dma), K_MEM_CACHE_NONE);

	if (config->se0_gpio.port != NULL && !gpio_is_ready_dt(&config->se0_gpio)) {
		LOG_ERR_DEVICE_NOT_READY(config->se0_gpio.port);
		return -ENODEV;
	}

	k_mutex_init(&data->mutex);
	k_sem_init(&priv->sem, 0, 1);

	data->caps.hs = config->high_speed;
	data->caps.mps0 = UDC_MPS0_64;
	data->caps.addr_before_status = true;

	for (uint32_t i = 0U; i < NUM_EPS; i++) {
		struct udc_ep_config *out = &config->ep_cfg_out[i];
		struct udc_ep_config *in = &config->ep_cfg_in[i];

		out->caps.out = 1;
		in->caps.in = 1;
		if (i == 0U) {
			out->caps.control = 1;
			out->caps.mps = 64;
			in->caps.control = 1;
			in->caps.mps = 64;
		} else {
			out->caps.bulk = 1;
			out->caps.interrupt = 1;
			out->caps.mps = 1024;
			in->caps.bulk = 1;
			in->caps.interrupt = 1;
			in->caps.mps = 1024;
		}

		out->addr = USB_EP_DIR_OUT | i;
		ret = udc_register_ep(dev, out);
		if (ret != 0) {
			LOG_ERR("Failed to register endpoint");
			return ret;
		}

		in->addr = USB_EP_DIR_IN | i;
		ret = udc_register_ep(dev, in);
		if (ret != 0) {
			LOG_ERR("Failed to register endpoint");
			return ret;
		}
	}

	config->irq_config();

	k_thread_create(&priv->thread, config->stack, config->stack_size, udc_bao1x_thread,
			(void *)dev, NULL, NULL, K_PRIO_COOP(CONFIG_UDC_BAO1X_THREAD_PRIORITY),
			K_ESSENTIAL, K_NO_WAIT);
	k_thread_name_set(&priv->thread, dev->name);

	return 0;
}

static void udc_bao1x_lock(const struct device *dev)
{
	udc_lock_internal(dev, K_FOREVER);
}

static void udc_bao1x_unlock(const struct device *dev)
{
	udc_unlock_internal(dev);
}

static const struct udc_api udc_bao1x_api = {
	.lock = udc_bao1x_lock,
	.unlock = udc_bao1x_unlock,
	.device_speed = udc_bao1x_device_speed,
	.init = udc_bao1x_init,
	.enable = udc_bao1x_enable,
	.disable = udc_bao1x_disable,
	.shutdown = udc_bao1x_shutdown,
	.set_address = udc_bao1x_set_address,
	.host_wakeup = udc_bao1x_host_wakeup,
	.ep_enable = udc_bao1x_ep_enable,
	.ep_disable = udc_bao1x_ep_disable,
	.ep_set_halt = udc_bao1x_ep_set_halt,
	.ep_clear_halt = udc_bao1x_ep_clear_halt,
	.ep_enqueue = udc_bao1x_ep_enqueue,
	.ep_dequeue = udc_bao1x_ep_dequeue,
};

#define UDC_BAO1X_DEVICE_DEFINE(n)                                                                 \
	BUILD_ASSERT(DT_INST_PROP(n, num_bidir_endpoints) == NUM_EPS,                              \
		     "the controller has five endpoints");                                         \
                                                                                                   \
	K_KERNEL_STACK_DEFINE(udc_bao1x_stack_##n, CONFIG_UDC_BAO1X_STACK_SIZE);                   \
                                                                                                   \
	static struct udc_bao1x_dma udc_bao1x_dma_##n Z_GENERIC_SECTION(                           \
		LINKER_DT_NODE_REGION_NAME(DT_INST_PHANDLE(n, memory_regions)));                   \
                                                                                                   \
	static struct udc_ep_config udc_bao1x_ep_cfg_out_##n[NUM_EPS];                             \
	static struct udc_ep_config udc_bao1x_ep_cfg_in_##n[NUM_EPS];                              \
                                                                                                   \
	static void udc_bao1x_irq_config_##n(void)                                                 \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, udc_bao1x_isr, DEVICE_DT_INST_GET(n), 0);          \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static const struct udc_bao1x_config udc_bao1x_config_##n = {                              \
		.reg_addr = DT_INST_REG_ADDR(n),                                                   \
		.reg_size = DT_INST_REG_SIZE(n),                                                   \
		.dma_phys = &udc_bao1x_dma_##n,                                                    \
		.ep_cfg_in = udc_bao1x_ep_cfg_in_##n,                                              \
		.ep_cfg_out = udc_bao1x_ep_cfg_out_##n,                                            \
		.se0_gpio = GPIO_DT_SPEC_INST_GET_OR(n, se0_gpios, {0}),                           \
		.irq_config = udc_bao1x_irq_config_##n,                                            \
		.stack = udc_bao1x_stack_##n,                                                      \
		.stack_size = K_KERNEL_STACK_SIZEOF(udc_bao1x_stack_##n),                          \
		.high_speed = IS_ENABLED(CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED) &&          \
			      DT_INST_ENUM_HAS_VALUE(n, maximum_speed, high_speed),                \
	};                                                                                         \
                                                                                                   \
	static struct udc_bao1x_data udc_bao1x_priv_##n;                                           \
                                                                                                   \
	static struct udc_data udc_bao1x_data_##n = {                                              \
		.mutex = Z_MUTEX_INITIALIZER(udc_bao1x_data_##n.mutex),                            \
		.priv = &udc_bao1x_priv_##n,                                                       \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, udc_bao1x_driver_preinit, NULL, &udc_bao1x_data_##n,              \
			      &udc_bao1x_config_##n, POST_KERNEL,                                  \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &udc_bao1x_api);

DT_INST_FOREACH_STATUS_OKAY(UDC_BAO1X_DEVICE_DEFINE)
