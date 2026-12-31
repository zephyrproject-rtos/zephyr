/*
 * Copyright (c) 2025 Bootlin
 * Copyright (c) 2027 Gaiaochos Inc (gaiaochos.com)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "udc_common.h"
#include "zephyr/net_buf.h"

#include <stdint.h>
#include <string.h>
#include <stdio.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>

#include <hal_ch32fun.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(udc_wch, CONFIG_UDC_DRIVER_LOG_LEVEL);

#define UDC_WCH_NUM_EPS 8
#define UDC_WCH_EP_MPS  64

/* Hardware send from UEPn_DMA + 64*/
#define UDC_WCH_TX_OFFSET 64

#define EP_DMA(regs, idx)     ((&(regs)->UEP0_DMA)[idx])
#define EP_TX_LEN(regs, idx)  (((volatile uint16_t *)&(regs)->UEP0_TX_LEN)[2 * (idx)])
#define EP_TX_CTRL(regs, idx) ((&(regs)->UEP0_TX_CTRL)[4 * (idx)])
#define EP_RX_CTRL(regs, idx) ((&(regs)->UEP0_RX_CTRL)[4 * (idx)])

/* Map the CH32V20x names to the USBFS_* names used in this driver */
#if defined(CH32V20x)
#define USBFS_UC_CLR_ALL      USBOTG_UC_CLR_ALL
#define USBFS_UC_DEV_PU_EN    USBOTG_UC_DEV_PU_EN
#define USBFS_UC_DMA_EN       USBOTG_UC_DMA_EN
#define USBFS_UC_INT_BUSY     USBOTG_UC_INT_BUSY
#define USBFS_UC_RESET_SIE    USBOTG_UC_RESET_SIE
#define USBFS_UD_PD_DIS       USBOTG_UD_PD_DIS
#define USBFS_UD_PORT_EN      USBOTG_UD_PORT_EN
#define USBFS_UEP1_RX_EN      USBOTG_UEP1_RX_EN
#define USBFS_UEP1_TX_EN      USBOTG_UEP1_TX_EN
#define USBFS_UEP2_RX_EN      USBOTG_UEP2_RX_EN
#define USBFS_UEP2_TX_EN      USBOTG_UEP2_TX_EN
#define USBFS_UEP3_RX_EN      USBOTG_UEP3_RX_EN
#define USBFS_UEP3_TX_EN      USBOTG_UEP3_TX_EN
#define USBFS_UEP4_RX_EN      USBOTG_UEP4_RX_EN
#define USBFS_UEP4_TX_EN      USBOTG_UEP4_TX_EN
#define USBFS_UEP5_RX_EN      USBOTG_UEP5_RX_EN
#define USBFS_UEP5_TX_EN      USBOTG_UEP5_TX_EN
#define USBFS_UEP6_RX_EN      USBOTG_UEP6_RX_EN
#define USBFS_UEP6_TX_EN      USBOTG_UEP6_TX_EN
#define USBFS_UEP7_RX_EN      USBOTG_UEP7_RX_EN
#define USBFS_UEP7_TX_EN      USBOTG_UEP7_TX_EN
#define USBFS_UEP_R_RES_ACK   USBOTG_UEP_R_RES_ACK
#define USBFS_UEP_R_RES_MASK  USBOTG_UEP_R_RES_MASK
#define USBFS_UEP_R_RES_NAK   USBOTG_UEP_R_RES_NAK
#define USBFS_UEP_R_TOG       USBOTG_UEP_R_TOG
#define USBFS_UEP_T_RES_ACK   USBOTG_UEP_T_RES_ACK
#define USBFS_UEP_T_RES_MASK  USBOTG_UEP_T_RES_MASK
#define USBFS_UEP_T_RES_NAK   USBOTG_UEP_T_RES_NAK
#define USBFS_UEP_T_RES_NONE  USBOTG_UEP_T_RES_NONE
#define USBFS_UEP_T_RES_STALL USBOTG_UEP_T_RES_STALL
#define USBFS_UEP_T_TOG       USBOTG_UEP_T_TOG
#define USBFS_UIE_BUS_RST     USBOTG_UIE_BUS_RST
#define USBFS_UIE_SUSPEND     USBOTG_UIE_SUSPEND
#define USBFS_UIE_TRANSFER    USBOTG_UIE_TRANSFER
#define USBFS_UIS_ENDP_MASK   USBOTG_UIS_ENDP
#define USBFS_UIS_TOG_OK      USBOTG_UIS_TOG_OK
#define USBFS_UIS_TOKEN_IN    0x20
#define USBFS_UIS_TOKEN_MASK  USBOTG_UIS_TOKEN
#define USBFS_UIS_TOKEN_OUT   0x00
#define USBFS_UIS_TOKEN_SETUP 0x30
#define USBFS_UMS_BUS_RESET   USBOTG_UMS_BUS_RESET
#define USBFS_UMS_SUSPEND     USBOTG_UMS_SUSPEND
#endif

#if defined(CH32H41x)
typedef USBFSD_TypeDef udc_wch_regs_t;
#else
typedef USBOTG_FS_TypeDef udc_wch_regs_t;
#endif

struct udc_wch_config {
	udc_wch_regs_t *regs;
	size_t num_of_eps;
	struct udc_ep_config *ep_cfg_in;
	struct udc_ep_config *ep_cfg_out;
	void (*make_thread)(const struct device *dev);
	int speed_idx;
	const struct device *clock_dev;
	uint8_t clock_id;
	void (*irq_enable_func)(const struct device *dev);
};

struct udc_wch_data {
	struct k_thread thread_data;
	uint8_t ep0_buf[64] __aligned(4);
	uint8_t ep_buf[UDC_WCH_NUM_EPS - 1][2 * UDC_WCH_EP_MPS] __aligned(4);
	uint8_t iso_buf[1028] __aligned(4);
	uint8_t setup[8];
	bool setup_pending;
};

enum udc_wch_event_type {
	/* Shim driver event to trigger next transfer */
	UDC_WCH_EVT_XFER,
	UDC_WCH_EVT_SETUP,
};

struct udc_wch_evt {
	enum udc_wch_event_type type;
	uint8_t ep;
};

K_MSGQ_DEFINE(drv_msgq, sizeof(struct udc_wch_evt), CONFIG_UDC_WCH_MAX_QMESSAGES, sizeof(uint32_t));

static void udc_wch_isr_setup(const struct device *dev)
{
	struct udc_wch_data *priv = udc_get_private(dev);
	const struct udc_wch_config *config = dev->config;
	udc_wch_regs_t *regs = config->regs;
	struct udc_wch_evt evt = {.type = UDC_WCH_EVT_SETUP, .ep = USB_CONTROL_EP_OUT};

	regs->UEP0_TX_CTRL = USBFS_UEP_T_TOG | USBFS_UEP_T_RES_NAK;
	regs->UEP0_RX_CTRL = USBFS_UEP_R_TOG | USBFS_UEP_R_RES_NAK;

	memcpy(priv->setup, priv->ep0_buf, sizeof(priv->setup));
	priv->setup_pending = true;

	if (k_msgq_put(&drv_msgq, &evt, K_NO_WAIT) != 0) {
		udc_submit_event(dev, UDC_EVT_ERROR, -ENOBUFS);
	}
}

static void udc_wch_handle_setup(const struct device *dev)
{
	struct udc_wch_data *priv = udc_get_private(dev);
	uint8_t setup[8];
	unsigned int key;

	key = irq_lock();
	if (!priv->setup_pending) {
		/* Handled Earlier */
		irq_unlock(key);
		return;
	}

	memcpy(setup, priv->setup, sizeof(setup));
	priv->setup_pending = false;
	udc_get_ep_cfg(dev, USB_CONTROL_EP_OUT)->stat.halted = false;
	udc_get_ep_cfg(dev, USB_CONTROL_EP_IN)->stat.halted = false;
	irq_unlock(key);

	udc_setup_received(dev, setup);
}

static void udc_wch_ep0_load_in(const struct device *dev, struct net_buf *const buf)
{
	const struct udc_wch_config *config = dev->config;
	struct udc_wch_data *priv = udc_get_private(dev);
	size_t len = MIN(sizeof(priv->ep0_buf), buf->len);

	memcpy(priv->ep0_buf, buf->data, len);
	net_buf_pull(buf, len);
	config->regs->UEP0_TX_LEN = len;
}

static void udc_wch_ep0_xfer_next(const struct device *dev, struct udc_ep_config *const cfg)
{
	const struct udc_wch_config *config = dev->config;
	struct udc_wch_data *priv = udc_get_private(dev);
	udc_wch_regs_t *regs = config->regs;
	struct net_buf *buf;
	unsigned int key;

	key = irq_lock();

	buf = udc_buf_peek(cfg);
	if (buf == NULL || udc_ep_is_busy(cfg) || priv->setup_pending) {
		goto unlock;
	}

	if (cfg->addr == USB_CONTROL_EP_OUT) {
		if (udc_get_buf_info(buf)->setup) {
			/* No Arming */
			goto unlock;
		}

		udc_ep_set_busy(cfg, true);
		regs->UEP0_RX_CTRL = USBFS_UEP_R_TOG | USBFS_UEP_R_RES_ACK;
	} else {
		udc_ep_set_busy(cfg, true);
		udc_wch_ep0_load_in(dev, buf);
		regs->UEP0_TX_CTRL = USBFS_UEP_T_TOG | USBFS_UEP_T_RES_ACK;
	}

unlock:
	irq_unlock(key);
}

static void udc_wch_ep0_isr_in(const struct device *dev)
{
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, USB_CONTROL_EP_IN);
	const struct udc_wch_config *config = dev->config;
	udc_wch_regs_t *regs = config->regs;
	struct net_buf *buf = udc_buf_peek(cfg);

	if (buf == NULL || !udc_ep_is_busy(cfg)) {
		return;
	}

	if (buf->len != 0) {
		udc_wch_ep0_load_in(dev, buf);
		regs->UEP0_TX_CTRL ^= USBFS_UEP_T_TOG;
		return;
	}

	if (udc_ep_buf_has_zlp(buf)) {
		udc_ep_buf_clear_zlp(buf);
		regs->UEP0_TX_LEN = 0;
		regs->UEP0_TX_CTRL ^= USBFS_UEP_T_TOG;
		return;
	}

	regs->UEP0_TX_CTRL = USBFS_UEP_T_RES_NAK;
	buf = udc_buf_get(cfg);
	udc_ep_set_busy(cfg, false);
	udc_submit_ep_event(dev, buf, 0);
}

static void udc_wch_ep0_isr_out(const struct device *dev)
{
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, USB_CONTROL_EP_OUT);
	const struct udc_wch_config *config = dev->config;
	struct udc_wch_data *priv = udc_get_private(dev);
	udc_wch_regs_t *regs = config->regs;
	struct net_buf *buf = udc_buf_peek(cfg);
	size_t len;

	if (buf == NULL || !udc_ep_is_busy(cfg)) {
		return;
	}

	if (!(regs->INT_ST & USBFS_UIS_TOG_OK)) {
		/* Host repeated a packet */
		return;
	}

	len = MIN(regs->RX_LEN, net_buf_tailroom(buf));
	net_buf_add_mem(buf, priv->ep0_buf, len);

	if (udc_get_buf_info(buf)->data && len == cfg->mps && net_buf_tailroom(buf) != 0) {
		regs->UEP0_RX_CTRL ^= USBFS_UEP_R_TOG;
		return;
	}

	regs->UEP0_RX_CTRL = USBFS_UEP_R_RES_NAK;
	buf = udc_buf_get(cfg);
	udc_ep_set_busy(cfg, false);
	udc_submit_ep_event(dev, buf, 0);
}

static void udc_wch_ep_set_res(const struct device *dev, const uint8_t ep, const uint8_t res)
{
	const struct udc_wch_config *config = dev->config;
	udc_wch_regs_t *regs = config->regs;
	const uint8_t idx = USB_EP_GET_IDX(ep);

	if (USB_EP_DIR_IS_IN(ep)) {
		EP_TX_CTRL(regs, idx) = (EP_TX_CTRL(regs, idx) & ~USBFS_UEP_T_RES_MASK) | res;
	} else {
		EP_RX_CTRL(regs, idx) = (EP_RX_CTRL(regs, idx) & ~USBFS_UEP_R_RES_MASK) | res;
	}
}

static bool udc_wch_is_iso(const struct udc_ep_config *const cfg)
{
	return (cfg->attributes & USB_EP_TRANSFER_TYPE_MASK) == USB_EP_TYPE_ISO;
}

static void udc_wch_ep_load_in(const struct device *dev, struct udc_ep_config *const cfg,
			       struct net_buf *const buf)
{
	const struct udc_wch_config *config = dev->config;
	struct udc_wch_data *priv = udc_get_private(dev);
	const uint8_t idx = USB_EP_GET_IDX(cfg->addr);
	size_t len = MIN(udc_mps_ep_size(cfg), buf->len);
	uint8_t *dst =
		udc_wch_is_iso(cfg) ? priv->iso_buf : &priv->ep_buf[idx - 1][UDC_WCH_TX_OFFSET];

	memcpy(dst, buf->data, len);
	net_buf_pull(buf, len);
	EP_TX_LEN(config->regs, idx) = len;
}

/* Call from thenread and from ISR */
static void udc_wch_xfer_next(const struct device *dev, const uint8_t ep)
{
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, ep);
	struct net_buf *buf;
	unsigned int key;

	if (USB_EP_GET_IDX(ep) == 0) {
		udc_wch_ep0_xfer_next(dev, cfg);
		return;
	}

	key = irq_lock();

	buf = udc_buf_peek(cfg);
	if (buf != NULL && !udc_ep_is_busy(cfg) && !cfg->stat.halted) {
		udc_ep_set_busy(cfg, true);
		if (USB_EP_DIR_IS_IN(ep)) {
			udc_wch_ep_load_in(dev, cfg, buf);
		}

		udc_wch_ep_set_res(
			dev, ep, udc_wch_is_iso(cfg) ? USBFS_UEP_T_RES_NONE : USBFS_UEP_T_RES_ACK);
	}

	irq_unlock(key);
}

static void udc_wch_xfer_done(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct net_buf *buf;

	/* Close while no buffer */
	if (!cfg->stat.halted) {
		udc_wch_ep_set_res(dev, cfg->addr, USBFS_UEP_T_RES_NAK);
	}

	buf = udc_buf_get(cfg);
	udc_ep_set_busy(cfg, false);
	udc_submit_ep_event(dev, buf, 0);

	udc_wch_xfer_next(dev, cfg->addr);
}

static ALWAYS_INLINE void wch_thread_handler(void *const arg)
{
	const struct device *dev = (const struct device *)arg;

	LOG_DBG("Driver %p thread started", dev);
	while (true) {
		struct udc_wch_evt evt;

		int ret = k_msgq_get(&drv_msgq, &evt, K_FOREVER);

		if (ret != 0) {
			printk("k_msgq_get failed, %d\n", ret);
			continue;
		}

		udc_lock_internal(dev, K_FOREVER);

		switch (evt.type) {
		case UDC_WCH_EVT_XFER:
			udc_wch_xfer_next(dev, evt.ep);
			break;
		case UDC_WCH_EVT_SETUP:
			udc_wch_handle_setup(dev);
			break;
		default:
			LOG_ERR("Unknown Event (%d)", evt.type);
		}

		udc_unlock_internal(dev);
	}
}

static void udc_wch_xfer_in(const struct device *dev)
{
	const struct udc_wch_config *config = dev->config;
	udc_wch_regs_t *regs = config->regs;
	const uint8_t idx = regs->INT_ST & USBFS_UIS_ENDP_MASK;
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, idx | USB_EP_DIR_IN);
	struct net_buf *buf;

	if (idx == 0) {
		udc_wch_ep0_isr_in(dev);
		return;
	}

	if (cfg == NULL || !udc_ep_is_busy(cfg)) {
		return;
	}

	buf = udc_buf_peek(cfg);
	if (buf == NULL) {
		return;
	}

	if (!udc_wch_is_iso(cfg)) {
		EP_TX_CTRL(regs, idx) ^= USBFS_UEP_T_TOG;
	}

	if (buf->len != 0) {
		udc_wch_ep_load_in(dev, cfg, buf);
		return;
	}

	if (udc_ep_buf_has_zlp(buf)) {
		udc_ep_buf_clear_zlp(buf);
		EP_TX_LEN(regs, idx) = 0;
		return;
	}

	udc_wch_xfer_done(dev, cfg);
}

static void udc_wch_xfer_out(const struct device *dev)
{
	const struct udc_wch_config *config = dev->config;
	struct udc_wch_data *priv = udc_get_private(dev);
	udc_wch_regs_t *regs = config->regs;
	const uint8_t int_status = regs->INT_ST;
	uint8_t idx = int_status & USBFS_UIS_ENDP_MASK;
	struct udc_ep_config *cfg = udc_get_ep_cfg(dev, idx);
	struct net_buf *buf;
	size_t len;
	bool iso;

	if (idx == 0) {
		udc_wch_ep0_isr_out(dev);
		return;
	}

	if (cfg == NULL || !udc_ep_is_busy(cfg)) {
		return;
	}

	iso = udc_wch_is_iso(cfg);

	/* Host repeated */
	if (!iso && !(int_status & USBFS_UIS_TOG_OK)) {
		return;
	}

	buf = udc_buf_peek(cfg);
	if (buf == NULL || !udc_ep_is_busy(cfg)) {
		return;
	}

	if (!iso) {
		EP_RX_CTRL(regs, idx) ^= USBFS_UEP_R_TOG;
	}

	len = MIN(regs->RX_LEN, net_buf_tailroom(buf));
	net_buf_add_mem(buf, iso ? priv->iso_buf : priv->ep_buf[idx - 1], len);

	if (!iso && len == udc_mps_ep_size(cfg) && net_buf_tailroom(buf) >= udc_mps_ep_size(cfg)) {
		/* Stay Acked since we have a full packet and expect another */
		return;
	}

	udc_wch_xfer_done(dev, cfg);
}

static void udc_wch_isr_handler(const struct device *dev)
{
	const struct udc_wch_config *config = dev->config;
	udc_wch_regs_t *regs = config->regs;
	uint8_t int_flag, int_status;
	int suspend_status, reset_status;

	int_flag = regs->INT_FG;
	if (int_flag & USBFS_UIE_TRANSFER) {

		int_status = regs->INT_ST;
		if ((int_status & USBFS_UIS_TOKEN_MASK) == USBFS_UIS_TOKEN_OUT) {
			udc_wch_xfer_out(dev);
		} else if ((int_status & USBFS_UIS_TOKEN_MASK) == USBFS_UIS_TOKEN_IN) {

			udc_wch_xfer_in(dev);
		} else if ((int_status & USBFS_UIS_TOKEN_MASK) == USBFS_UIS_TOKEN_SETUP) {
			udc_wch_isr_setup(dev);
		}
		regs->INT_FG = USBFS_UIE_TRANSFER;
	}

	if (int_flag & USBFS_UIE_BUS_RST) {

		reset_status = regs->MIS_ST & USBFS_UMS_BUS_RESET;
		if (reset_status) {
			udc_submit_event(dev, UDC_EVT_RESET, 0);

			udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT);
			udc_ep_disable_internal(dev, USB_CONTROL_EP_IN);

			udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT, USB_EP_TYPE_CONTROL, 64, 0);
			udc_ep_enable_internal(dev, USB_CONTROL_EP_IN, USB_EP_TYPE_CONTROL, 64, 0);
		}

		regs->INT_FG = USBFS_UIE_BUS_RST;
	}

	if (int_flag & USBFS_UIE_SUSPEND) {

		suspend_status = regs->MIS_ST & USBFS_UMS_SUSPEND;
		if (suspend_status) {
			udc_submit_event(dev, UDC_EVT_SUSPEND, 0);
		} else {
			udc_submit_event(dev, UDC_EVT_RESUME, 0);
		}

		regs->INT_FG = USBFS_UIE_SUSPEND;
	}
}

static int udc_wch_ep_enqueue(const struct device *dev, struct udc_ep_config *const cfg,
			      struct net_buf *buf)
{
	struct udc_wch_evt evt;

	udc_buf_put(cfg, buf);

	if (cfg->stat.halted) {
		LOG_DBG("ep 0x%02x halted", cfg->addr);
		return 0;
	}

	evt.ep = cfg->addr;
	evt.type = UDC_WCH_EVT_XFER;
	k_msgq_put(&drv_msgq, &evt, K_NO_WAIT);

	return 0;
}

static int udc_wch_ep_dequeue(const struct device *dev, struct udc_ep_config *const cfg)
{
	unsigned int lock_key;

	lock_key = irq_lock();

	if (!cfg->stat.halted) {
		udc_wch_ep_set_res(dev, cfg->addr, USBFS_UEP_T_RES_NAK);
	}

	udc_ep_set_busy(cfg, false);
	udc_ep_cancel_queued(dev, cfg);

	irq_unlock(lock_key);

	return 0;
}

static int udc_wch_ep_enable(const struct device *dev, struct udc_ep_config *const cfg)
{
	const struct udc_wch_config *config = dev->config;
	struct udc_wch_data *priv = udc_get_private(dev);
	udc_wch_regs_t *regs = config->regs;
	const uint8_t idx = USB_EP_GET_IDX(cfg->addr);
	uint32_t dma;

	LOG_DBG("Enable ep 0x%02x", cfg->addr);

	if (cfg->addr == USB_CONTROL_EP_IN) {
		regs->UEP0_TX_CTRL = USBFS_UEP_T_RES_NAK;
		regs->UEP0_DMA = (uint32_t)priv->ep0_buf;
	} else if (cfg->addr == USB_CONTROL_EP_OUT) {
		regs->UEP0_RX_CTRL = USBFS_UEP_R_RES_ACK;
	} else {
		dma = (uint32_t)priv->ep_buf[idx - 1];
		if (idx == 3) {
			struct udc_ep_config *other =
				udc_get_ep_cfg(dev, cfg->addr ^ USB_EP_DIR_IN);
			uint8_t mode = USBFS_UEP3_RX_EN | USBFS_UEP3_TX_EN;

			/* larger than 64 need EP 3 in one direction only */
			if (other->stat.enabled && (udc_wch_is_iso(cfg) || udc_wch_is_iso(other))) {
				LOG_ERR("ISO needs EP 3 in one direction");
				return -ENOTSUP;
			}

			if (udc_wch_is_iso(cfg)) {
				mode = USB_EP_DIR_IS_IN(cfg->addr) ? USBFS_UEP3_TX_EN
								   : USBFS_UEP3_RX_EN;
				dma = (uint32_t)priv->iso_buf;
			}

			regs->UEP2_3_MOD =
				(regs->UEP2_3_MOD & ~(USBFS_UEP3_RX_EN | USBFS_UEP3_TX_EN)) | mode;
		}

		EP_DMA(regs, idx) = dma;
		udc_ep_set_busy(cfg, false);

		/* NAK until a buffer is queued */
		if (USB_EP_DIR_IS_IN(cfg->addr)) {
			EP_TX_CTRL(regs, idx) = USBFS_UEP_T_RES_NAK;
		} else {
			EP_RX_CTRL(regs, idx) = USBFS_UEP_R_RES_NAK;
		}
	}

	return 0;
}

static int udc_wch_ep_disable(const struct device *dev, struct udc_ep_config *const cfg)
{

	LOG_DBG("Disable ep 0x%02x", cfg->addr);

	if (USB_EP_GET_IDX(cfg->addr) != 0) {
		udc_wch_ep_set_res(dev, cfg->addr, USBFS_UEP_T_RES_NAK);
	}
	return 0;
}

static int udc_wch_ep_set_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	struct udc_wch_data *priv = udc_get_private(dev);
	struct udc_data *data = dev->data;
	unsigned int key;

	LOG_DBG("Set halt ep 0x%02x", cfg->addr);

	key = irq_lock();

	if (USB_EP_GET_IDX(cfg->addr) != 0 || !(priv->setup_pending || data->setup_pending)) {
		udc_wch_ep_set_res(dev, cfg->addr, USBFS_UEP_T_RES_STALL);
		cfg->stat.halted = true;
	}

	irq_unlock(key);

	return 0;
}

static int udc_wch_ep_clear_halt(const struct device *dev, struct udc_ep_config *const cfg)
{
	LOG_DBG("Clear halt ep 0x%02x", cfg->addr);
	const struct udc_wch_config *config = dev->config;
	udc_wch_regs_t *regs = config->regs;
	const uint8_t idx = USB_EP_GET_IDX(cfg->addr);
	unsigned int key;
	uint8_t res;

	if (idx == 0) {
		LOG_DBG("Recovering EP0");
		return 0;
	}

	key = irq_lock();

	cfg->stat.halted = false;

	res = udc_ep_is_busy(cfg) ? USBFS_UEP_T_RES_ACK : USBFS_UEP_T_RES_NAK;
	if (USB_EP_DIR_IS_IN(cfg->addr)) {
		EP_TX_CTRL(regs, idx) = res;
	} else {
		EP_RX_CTRL(regs, idx) = res;
	}

	irq_unlock(key);

	udc_wch_xfer_next(dev, cfg->addr);

	return 0;
}

static int udc_wch_set_address(const struct device *dev, const uint8_t addr)
{
	LOG_DBG("Set new address %u for %p", addr, dev);

	const struct udc_wch_config *config = dev->config;
	udc_wch_regs_t *regs = config->regs;

	regs->DEV_ADDR = (regs->DEV_ADDR & USBFS_UDA_GP_BIT) | addr;
	return 0;
}

static int udc_wch_host_wakeup(const struct device *dev)
{
	LOG_DBG("Remote wakeup from %p", dev);

	return 0;
}

/* Return actual USB device speed */
static enum udc_bus_speed udc_wch_device_speed(const struct device *dev)
{
	struct udc_data *data = dev->data;

	return data->caps.hs ? UDC_BUS_SPEED_HS : UDC_BUS_SPEED_FS;
}

static int udc_wch_enable(const struct device *dev)
{

	const struct udc_wch_config *config = dev->config;
	udc_wch_regs_t *regs = config->regs;

	regs->BASE_CTRL = USBFS_UC_DEV_PU_EN | USBFS_UC_INT_BUSY | USBFS_UC_DMA_EN;
	regs->UDEV_CTRL = USBFS_UD_PD_DIS | USBFS_UD_PORT_EN;

	LOG_DBG("Enable device %p", dev);

	return 0;
}

static int udc_wch_disable(const struct device *dev)
{
	LOG_DBG("Disable device %p", dev);
	return 0;
}

/*
 * Prepare and configure most of the parts, if the controller has a way
 * of detecting VBUS activity it should be enabled here.
 * Only udc_skeleton_enable() makes device visible to the host.
 */
static int udc_wch_init(const struct device *dev)
{
	const struct udc_wch_config *config = dev->config;
	struct udc_wch_data *priv = udc_get_private(dev);
	udc_wch_regs_t *regs = config->regs;
	clock_control_subsys_t clock_sys = (clock_control_subsys_t *)(uintptr_t)config->clock_id;

	clock_control_on(config->clock_dev, clock_sys);

	regs->BASE_CTRL = USBFS_UC_RESET_SIE | USBFS_UC_CLR_ALL;
	k_usleep(10);
	regs->BASE_CTRL = 0;

	/* NAK all before enabling RX and TX */
	for (uint8_t idx = 1; idx < UDC_WCH_NUM_EPS; idx++) {
		EP_DMA(regs, idx) = (uint32_t)priv->ep_buf[idx - 1];
		EP_TX_CTRL(regs, idx) = USBFS_UEP_T_RES_NAK;
		EP_RX_CTRL(regs, idx) = USBFS_UEP_R_RES_NAK;
	}

	regs->UEP4_1_MOD =
		USBFS_UEP1_RX_EN | USBFS_UEP1_TX_EN | USBFS_UEP4_RX_EN | USBFS_UEP4_TX_EN;
	regs->UEP2_3_MOD =
		USBFS_UEP2_RX_EN | USBFS_UEP2_TX_EN | USBFS_UEP3_RX_EN | USBFS_UEP3_TX_EN;
	regs->UEP5_6_MOD =
		USBFS_UEP5_RX_EN | USBFS_UEP5_TX_EN | USBFS_UEP6_RX_EN | USBFS_UEP6_TX_EN;
	regs->UEP7_MOD = USBFS_UEP7_RX_EN | USBFS_UEP7_TX_EN;

	regs->INT_EN = USBFS_UIE_SUSPEND | USBFS_UIE_BUS_RST | USBFS_UIE_TRANSFER;

	if (udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT, USB_EP_TYPE_CONTROL, 64, 0)) {
		LOG_ERR("Failed to enable control endpoint");
		return -EIO;
	}

	if (udc_ep_enable_internal(dev, USB_CONTROL_EP_IN, USB_EP_TYPE_CONTROL, 64, 0)) {
		LOG_ERR("Failed to enable control endpoint");
		return -EIO;
	}

	config->irq_enable_func(dev);

	return 0;
}

/* Shut down the controller completely */
static int udc_wch_shutdown(const struct device *dev)
{
	if (udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT)) {
		LOG_ERR("Failed to disable control endpoint");
		return -EIO;
	}

	if (udc_ep_disable_internal(dev, USB_CONTROL_EP_IN)) {
		LOG_ERR("Failed to disable control endpoint");
		return -EIO;
	}

	return 0;
}

/*
 * This is called once to initialize the controller and endpoints
 * capabilities, and register endpoint structures.
 */
static int udc_wch_driver_preinit(const struct device *dev)
{
	const struct udc_wch_config *config = dev->config;
	struct udc_data *data = dev->data;
	uint16_t mps = UDC_WCH_EP_MPS;
	int err;

	/*
	 * You do not need to initialize it if your driver does not use
	 * udc_lock_internal() / udc_unlock_internal(), but implements its
	 * own mechanism.
	 */
	k_mutex_init(&data->mutex);

	data->caps.rwup = true;
	data->caps.mps0 = UDC_MPS0_64;
	if (config->speed_idx == 2) {
		data->caps.hs = true;
	}

	for (int i = 0; i < config->num_of_eps; i++) {
		config->ep_cfg_out[i].caps.out = 1;
		if (i == 0) {
			config->ep_cfg_out[i].caps.control = 1;
			config->ep_cfg_out[i].caps.mps = 64;
		} else {
			config->ep_cfg_out[i].caps.bulk = 1;
			config->ep_cfg_out[i].caps.interrupt = 1;
			config->ep_cfg_out[i].caps.iso = (i == 3);
			config->ep_cfg_out[i].caps.mps = (i == 3) ? 1023 : mps;
		}

		config->ep_cfg_out[i].addr = USB_EP_DIR_OUT | i;
		err = udc_register_ep(dev, &config->ep_cfg_out[i]);
		if (err != 0) {
			LOG_ERR("Failed to register endpoint");
			return err;
		}
	}

	for (int i = 0; i < config->num_of_eps; i++) {
		config->ep_cfg_in[i].caps.in = 1;
		if (i == 0) {
			config->ep_cfg_in[i].caps.control = 1;
			config->ep_cfg_in[i].caps.mps = 64;
		} else {
			config->ep_cfg_in[i].caps.bulk = 1;
			config->ep_cfg_in[i].caps.interrupt = 1;
			config->ep_cfg_in[i].caps.iso = (i == 3);
			config->ep_cfg_in[i].caps.mps = (i == 3) ? 1023 : mps;
		}

		config->ep_cfg_in[i].addr = USB_EP_DIR_IN | i;
		err = udc_register_ep(dev, &config->ep_cfg_in[i]);
		if (err != 0) {
			LOG_ERR("Failed to register endpoint");
			return err;
		}
	}

	config->make_thread(dev);
	LOG_INF("Device %p (max. speed %d)", dev, config->speed_idx);

	return 0;
}

static void udc_wch_lock(const struct device *dev)
{
	udc_lock_internal(dev, K_FOREVER);
}

static void udc_wch_unlock(const struct device *dev)
{
	udc_unlock_internal(dev);
}

/*
 * UDC API structure.
 * Note, you do not need to implement basic checks, these are done by
 * the UDC common layer udc_common.c
 */
static const struct udc_api udc_wch_api = {
	.lock = udc_wch_lock,
	.unlock = udc_wch_unlock,
	.device_speed = udc_wch_device_speed,
	.init = udc_wch_init,
	.enable = udc_wch_enable,
	.disable = udc_wch_disable,
	.shutdown = udc_wch_shutdown,
	.set_address = udc_wch_set_address,
	.host_wakeup = udc_wch_host_wakeup,
	.ep_enable = udc_wch_ep_enable,
	.ep_disable = udc_wch_ep_disable,
	.ep_set_halt = udc_wch_ep_set_halt,
	.ep_clear_halt = udc_wch_ep_clear_halt,
	.ep_enqueue = udc_wch_ep_enqueue,
	.ep_dequeue = udc_wch_ep_dequeue,
};

#define DT_DRV_COMPAT wch_usbfs

#define UDC_WCH_DEVICE_DEFINE(n)                                                                   \
	BUILD_ASSERT(DT_INST_PROP(n, num_bidir_endpoints) <= UDC_WCH_NUM_EPS);                     \
	K_THREAD_STACK_DEFINE(udc_wch_stack_##n, CONFIG_UDC_WCH_STACK_SIZE);                       \
                                                                                                   \
	static void udc_wch_thread_##n(void *dev, void *arg1, void *arg2)                          \
	{                                                                                          \
		wch_thread_handler(dev);                                                           \
	}                                                                                          \
                                                                                                   \
	static void udc_wch_make_thread_##n(const struct device *dev)                              \
	{                                                                                          \
		struct udc_wch_data *priv = udc_get_private(dev);                                  \
                                                                                                   \
		k_thread_create(&priv->thread_data, udc_wch_stack_##n,                             \
				K_THREAD_STACK_SIZEOF(udc_wch_stack_##n), udc_wch_thread_##n,      \
				(void *)dev, NULL, NULL,                                           \
				K_PRIO_COOP(CONFIG_UDC_WCH_THREAD_PRIORITY), K_ESSENTIAL,          \
				K_NO_WAIT);                                                        \
		k_thread_name_set(&priv->thread_data, dev->name);                                  \
	}                                                                                          \
                                                                                                   \
	static struct udc_ep_config ep_cfg_out[DT_INST_PROP(n, num_bidir_endpoints)];              \
	static struct udc_ep_config ep_cfg_in[DT_INST_PROP(n, num_bidir_endpoints)];               \
                                                                                                   \
	static void udc_wch_irq_enable_func_##n(const struct device *dev)                          \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), udc_wch_isr_handler,        \
			    DEVICE_DT_INST_GET(n), 0);                                             \
                                                                                                   \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static const struct udc_wch_config udc_wch_config_##n = {                                  \
		.regs = (udc_wch_regs_t *)DT_INST_REG_ADDR(n),                                     \
		.num_of_eps = DT_INST_PROP(n, num_bidir_endpoints),                                \
		.ep_cfg_in = ep_cfg_out,                                                           \
		.ep_cfg_out = ep_cfg_in,                                                           \
		.make_thread = udc_wch_make_thread_##n,                                            \
		.speed_idx = DT_ENUM_IDX(DT_DRV_INST(n), maximum_speed),                           \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),                                \
		.clock_id = DT_INST_CLOCKS_CELL(n, id),                                            \
		.irq_enable_func = udc_wch_irq_enable_func_##n,                                    \
	};                                                                                         \
                                                                                                   \
	static struct udc_wch_data udc_priv_##n = {};                                              \
                                                                                                   \
	static struct udc_data udc_data_##n = {                                                    \
		.mutex = Z_MUTEX_INITIALIZER(udc_data_##n.mutex),                                  \
		.priv = &udc_priv_##n,                                                             \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, udc_wch_driver_preinit, NULL, &udc_data_##n, &udc_wch_config_##n, \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &udc_wch_api);

DT_INST_FOREACH_STATUS_OKAY(UDC_WCH_DEVICE_DEFINE)
