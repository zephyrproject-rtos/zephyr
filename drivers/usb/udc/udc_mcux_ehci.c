/*
 * Copyright 2024-2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_ehci

#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <soc.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control.h>

#include "udc_common.h"
#include <usb.h>
#include <usb_device_config.h>
#include <usb_device_mcux_drv_port.h>
#include <usb_device_ehci.h>
#include <usb_phy.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(udc_mcux, CONFIG_UDC_DRIVER_LOG_LEVEL);

/*
 * There is no real advantage to change control endpoint size
 * but we can use it for testing UDC driver API and higher layers.
 */
#define USB_MCUX_MPS0		UDC_MPS0_64
#define USB_MCUX_EP0_SIZE	64

#define PRV_DATA_HANDLE(_handle) CONTAINER_OF(_handle, struct udc_mcux_data, mcux_device)

/* Required by DEVICE_MMIO_NAMED_* macros */
#define DEV_CFG(_dev) ((const struct udc_mcux_config *)(_dev)->config)
#define DEV_DATA(_dev) ((struct udc_mcux_data *)(udc_get_private(_dev)))

struct udc_mcux_config {
	const usb_device_controller_interface_struct_t *mcux_if;
	void (*irq_enable_func)(const struct device *dev);
	void (*irq_disable_func)(const struct device *dev);
	void (*make_thread)(const struct device *dev);
	size_t num_of_eps;
	struct udc_ep_config *ep_cfg_in;
	struct udc_ep_config *ep_cfg_out;
	DEVICE_MMIO_NAMED_ROM(reg_base);
	const struct pinctrl_dev_config *pincfg;
	usb_phy_config_struct_t *phy_config;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
	clock_control_subsys_rate_t clock_rate;
	const struct device *phy_clock_dev;
	clock_control_subsys_t phy_clock_subsys;
	clock_control_subsys_rate_t phy_clock_rate;
};

/*
 * Event bits posted to the driver thread through k_event.
 * Completed transfer buffers are queued on the complete_bufs slist and
 * coalesced under the single UDC_MCUX_EVT_XFER bit.
 */
#define UDC_MCUX_EVT_XFER	BIT(0)
#define UDC_MCUX_EVT_RESET	BIT(1)
#define UDC_MCUX_EVT_DEQUEUE	BIT(2)

struct udc_mcux_data {
	DEVICE_MMIO_NAMED_RAM(reg_base);
	const struct device *dev;
	usb_device_struct_t mcux_device;
	struct k_thread thread_data;
	struct k_event events;
	struct k_spinlock lock;
	sys_slist_t complete_bufs;
	uint32_t ep_dequeue;
	struct k_condvar dequeue_cond;
	bool setup_received;
	bool vbus_present;
	uint8_t setup[8];
	uint8_t controller_id; /* 0xFF is invalid value */
};

/* Convert an endpoint address to a bit position in the ep_dequeue mask and
 * back. OUT endpoints occupy bits 0..15, IN endpoints occupy bits 16..31.
 */
static inline uint8_t udc_mcux_ep2bit(uint8_t ep)
{
	return USB_EP_GET_IDX(ep) | (USB_EP_DIR_IS_IN(ep) ? 0x10U : 0U);
}

static inline uint8_t udc_mcux_bit2ep(uint8_t bitpos)
{
	return (bitpos & 0x0FU) | ((bitpos & 0x10U) ? USB_EP_DIR_IN : USB_EP_DIR_OUT);
}


static void udc_mcux_lock(const struct device *dev)
{
	udc_lock_internal(dev, K_FOREVER);
}

static void udc_mcux_unlock(const struct device *dev)
{
	udc_unlock_internal(dev);
}

static int udc_mcux_control(const struct device *dev, usb_device_control_type_t command,
				void *param)
{
	const struct udc_mcux_config *config = dev->config;
	const usb_device_controller_interface_struct_t *mcux_if = config->mcux_if;
	struct udc_mcux_data *priv = udc_get_private(dev);
	usb_status_t status;

	status = mcux_if->deviceControl(priv->mcux_device.controllerHandle,
			command, param);

	if (status != kStatus_USB_Success) {
		return -ENOMEM;
	}

	return 0;
}

/* If ep is busy, return busy. Otherwise feed the buf to controller */
static int udc_mcux_ep_feed(const struct device *dev,
			struct udc_ep_config *const cfg,
			struct net_buf *const buf)
{
	const struct udc_mcux_config *config = dev->config;
	const usb_device_controller_interface_struct_t *mcux_if = config->mcux_if;
	struct udc_mcux_data *priv = udc_get_private(dev);
	usb_status_t status = kStatus_USB_Success;
	uint8_t *data;
	uint32_t len;
	usb_device_endpoint_status_struct_t ep_status;

	ep_status.endpointAddress = cfg->addr;
	udc_mcux_control(dev, kUSB_DeviceControlGetEndpointStatus, &ep_status);
	if (ep_status.endpointStatus == kUSB_DeviceEndpointStateStalled) {
		return -EACCES; /* stalled */
	}

	udc_mcux_lock(dev);
	if (!udc_ep_is_busy(cfg)) {
		udc_ep_set_busy(cfg, true);
		udc_mcux_unlock(dev);

		if (USB_EP_DIR_IS_OUT(cfg->addr)) {
			len = net_buf_tailroom(buf);
			data = net_buf_tail(buf);
			status = mcux_if->deviceRecv(priv->mcux_device.controllerHandle,
					cfg->addr, data, len);
		} else {
			len = buf->len;
			data = buf->data;
			status = mcux_if->deviceSend(priv->mcux_device.controllerHandle,
					cfg->addr, data, len);
		}

		udc_mcux_lock(dev);
		if (status != kStatus_USB_Success) {
			udc_ep_set_busy(cfg, false);
		}
		udc_mcux_unlock(dev);
	} else {
		udc_mcux_unlock(dev);
		return -EBUSY;
	}

	return (status == kStatus_USB_Success ? 0 : -EIO);
}

/* return success if the ep is busy or stalled. */
static int udc_mcux_ep_try_feed(const struct device *dev,
			struct udc_ep_config *const cfg)
{
	struct net_buf *feed_buf;

	feed_buf = udc_buf_peek(cfg);
	if (feed_buf) {
		int ret = udc_mcux_ep_feed(dev, cfg, feed_buf);

		return ((ret == -EBUSY || ret == -EACCES || ret == 0) ? 0 : -EIO);
	}

	return 0;
}

static void udc_mcux_handle_setup(const struct device *dev)
{
	struct udc_mcux_data *priv = udc_get_private(dev);
	struct usb_setup_packet setup_pkt;
	struct usb_setup_packet *setup;
	k_spinlock_key_t key;

	LOG_DBG("setup packet");

	/*
	 * Take a stable snapshot of the setup packet. The spinlock guards
	 * priv->setup against the writer in udc_mcux_notify_xfer().
	 */
	key = k_spin_lock(&priv->lock);
	memcpy(&setup_pkt, priv->setup, sizeof(setup_pkt));
	priv->setup_received = false;
	k_spin_unlock(&priv->lock, key);
	setup = &setup_pkt;

	if (setup->RequestType.type == USB_REQTYPE_TYPE_STANDARD &&
	    setup->RequestType.direction == USB_REQTYPE_DIR_TO_DEVICE &&
	    setup->bRequest == USB_SREQ_SET_ADDRESS &&
	    setup->wLength == 0) {
		udc_mcux_control(dev, kUSB_DeviceControlPreSetDeviceAddress,
			&setup->wValue);
	}

	udc_setup_received(dev, setup);
}

/* return true - zlp is feed; false - no zlp */
static bool udc_mcux_handler_zlt(const struct device *dev, uint8_t ep, struct net_buf *buf,
				uint32_t mcux_len)
{
	const struct udc_mcux_config *config = dev->config;
	const usb_device_controller_interface_struct_t *mcux_if = config->mcux_if;
	struct udc_mcux_data *priv = udc_get_private(dev);

	if (mcux_len == USB_CANCELLED_TRANSFER_LENGTH) {
		return false;
	}

	/* The whole transfer is already done by MCUX controller driver. */
	if (mcux_len >= buf->len) {
		if (udc_ep_buf_has_zlp(buf)) {
			usb_status_t status;

			udc_ep_buf_clear_zlp(buf);
			status = mcux_if->deviceSend(priv->mcux_device.controllerHandle,
					ep, NULL, 0);
			if (status != kStatus_USB_Success) {
				udc_submit_event(dev, UDC_EVT_ERROR, -EIO);
				return false;
			}
			return true;
		}
	}

	return false;
}

/*
 * Report a completed transfer buffer to the stack and feed the next request
 * queued on the same endpoint. Runs in the driver thread context.
 */
static void udc_mcux_xfer_done(const struct device *dev, struct net_buf *buf)
{
	struct udc_buf_info *bi = udc_get_buf_info(buf);
	struct udc_ep_config *const cfg = udc_get_ep_cfg(dev, bi->ep);
	int err;

	udc_mcux_lock(dev);
	udc_ep_set_busy(cfg, false);
	udc_mcux_unlock(dev);

	err = udc_submit_ep_event(dev, buf, bi->err);
	if (unlikely(err)) {
		udc_submit_event(dev, UDC_EVT_ERROR, err);
	}

	if (USB_EP_GET_IDX(cfg->addr) != 0) {
		udc_mcux_ep_try_feed(dev, cfg);
	}
}

/*
 * Handle a transfer completion (or setup) reported by the HAL for a given
 * endpoint. The net_buf is updated in-place here, then detached from the
 * endpoint queue and appended to the complete_bufs slist; the driver thread
 * is then notified to report it. Multiple completions coalesce into a single
 * wake-up.
 */
static void udc_mcux_notify_xfer(const struct device *dev, uint8_t ep,
				 const usb_device_callback_message_struct_t *mcux_msg)
{
	struct udc_ep_config *const cfg = udc_get_ep_cfg(dev, ep);
	struct udc_mcux_data *priv = udc_get_private(dev);
	uint32_t mcux_len = mcux_msg->length;
	struct udc_buf_info *bi;
	k_spinlock_key_t key;
	struct net_buf *buf;

	if (mcux_msg->isSetup) {
		/* The spinlock guards priv->setup against the reader in
		 * udc_mcux_handle_setup() running in the driver thread.
		 */
		key = k_spin_lock(&priv->lock);
		memcpy(priv->setup, mcux_msg->buffer, sizeof(priv->setup));
		priv->setup_received = true;
		k_spin_unlock(&priv->lock, key);
		k_event_post(&priv->events, UDC_MCUX_EVT_XFER);
		return;
	}

	buf = udc_buf_peek(cfg);
	if (buf == NULL) {
		udc_submit_event(dev, UDC_EVT_ERROR, -ENOBUFS);
		return;
	}

	bi = udc_get_buf_info(buf);
	bi->err = 0;

	if (mcux_len == USB_CANCELLED_TRANSFER_LENGTH) {
		bi->err = -ECONNABORTED;
	} else if (USB_EP_DIR_IS_IN(ep)) {
		/* A pending ZLP is handled here without completing the buffer */
		if (udc_mcux_handler_zlt(dev, ep, buf, mcux_len)) {
			return;
		}

		net_buf_pull(buf, MIN(buf->len, mcux_len));
	} else {
		net_buf_add(buf, MIN(net_buf_tailroom(buf), mcux_len));
	}

	/* Remove the buffer from the endpoint queue and hand it to the thread */
	buf = udc_buf_get(cfg);
	if (buf == NULL) {
		udc_submit_event(dev, UDC_EVT_ERROR, -ENOBUFS);
		return;
	}

	/*
	 * complete_bufs is shared between this notification path and the
	 * driver thread (get).
	 */
	key = k_spin_lock(&priv->lock);
	sys_slist_append(&priv->complete_bufs, &buf->node);
	k_spin_unlock(&priv->lock, key);

	k_event_post(&priv->events, UDC_MCUX_EVT_XFER);
}

static void udc_mcux_handle_reset(const struct device *dev)
{
	struct udc_mcux_data *priv = udc_get_private(dev);
	struct udc_ep_config *cfg;
	k_spinlock_key_t key;

	key = k_spin_lock(&priv->lock);
	priv->setup_received = false;
	k_spin_unlock(&priv->lock, key);

	udc_mcux_control(dev, kUSB_DeviceControlSetDefaultStatus, NULL);
	cfg = udc_get_ep_cfg(dev, USB_CONTROL_EP_OUT);
	if (cfg->stat.enabled) {
		udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT);
	}
	cfg = udc_get_ep_cfg(dev, USB_CONTROL_EP_IN);
	if (cfg->stat.enabled) {
		udc_ep_disable_internal(dev, USB_CONTROL_EP_IN);
	}
	if (udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT, USB_EP_TYPE_CONTROL,
				   USB_MCUX_EP0_SIZE, 0)) {
		LOG_ERR("Failed to enable control endpoint");
	}
	if (udc_ep_enable_internal(dev, USB_CONTROL_EP_IN, USB_EP_TYPE_CONTROL,
				   USB_MCUX_EP0_SIZE, 0)) {
		LOG_ERR("Failed to enable control endpoint");
	}
	udc_submit_event(dev, UDC_EVT_RESET, 0);
}

static void udc_mcux_thread_handler(void *arg1, void *arg2, void *arg3)
{
	const struct device *dev = (const struct device *)arg1;
	struct udc_mcux_data *priv = udc_get_private(dev);
	uint32_t evt;

	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (true) {
		evt = k_event_wait(&priv->events, UINT32_MAX, false, K_FOREVER);

		if (evt & UDC_MCUX_EVT_XFER) {
			k_event_clear(&priv->events, UDC_MCUX_EVT_XFER);

			if (priv->setup_received) {
				udc_mcux_handle_setup(dev);
			}

			while (true) {
				k_spinlock_key_t key;
				struct net_buf *buf;
				sys_snode_t *node;

				key = k_spin_lock(&priv->lock);
				node = sys_slist_get(&priv->complete_bufs);
				k_spin_unlock(&priv->lock, key);

				if (node == NULL) {
					break;
				}

				buf = CONTAINER_OF(node, struct net_buf, node);
				udc_mcux_xfer_done(dev, buf);
			}
		}

		if (evt & UDC_MCUX_EVT_RESET) {
			k_event_clear(&priv->events, UDC_MCUX_EVT_RESET);
			udc_mcux_handle_reset(dev);
		}

		if (evt & UDC_MCUX_EVT_DEQUEUE) {
			k_event_clear(&priv->events, UDC_MCUX_EVT_DEQUEUE);

			/*
			 * Cancel the transfers still queued in the endpoint
			 * FIFO here, in the driver thread. The HAL controller
			 * cancellation was already requested from the dequeue
			 * caller; its cancelled transfers are reported through
			 * the complete_bufs path above (UDC_MCUX_EVT_XFER),
			 * so handling the FIFO cancellation in the same thread
			 * preserves the callback order.
			 */
			udc_mcux_lock(dev);
			while (priv->ep_dequeue) {
				uint8_t bitpos = find_lsb_set(priv->ep_dequeue) - 1;
				struct udc_ep_config *ep_cfg =
					udc_get_ep_cfg(dev, udc_mcux_bit2ep(bitpos));

				udc_ep_cancel_queued(dev, ep_cfg);
				priv->ep_dequeue &= ~BIT(bitpos);
			}

			k_condvar_broadcast(&priv->dequeue_cond);
			udc_mcux_unlock(dev);
		}
	}
}

static int udc_mcux_update_vbus(const struct device *dev, bool present)
{
	struct udc_mcux_data *priv = udc_get_private(dev);
	int ret;

	if (priv->vbus_present == present) {
		return 0;
	}

	ret = udc_submit_event(dev, present ? UDC_EVT_VBUS_READY : UDC_EVT_VBUS_REMOVED, 0);
	if (ret != 0) {
		LOG_ERR("Failed to submit VBUS event: %d", ret);
		return ret;
	}

	priv->vbus_present = present;
	return 0;
}

static int udc_mcux_sample_vbus(const struct device *dev, uintptr_t base)
{
#if (defined USB_DEVICE_CONFIG_DETACH_ENABLE) && (USB_DEVICE_CONFIG_DETACH_ENABLE > 0U)
	const struct udc_mcux_config *config = dev->config;
	struct udc_mcux_data *priv = udc_get_private(dev);
	usb_status_t status;
	int ret;

	/* Sample before enabling the IRQ; a pending change is deduplicated by the callback. */
	ret = udc_mcux_update_vbus(dev, (((USBHS_Type *)base)->OTGSC &
					 USBHS_OTGSC_BSV_MASK) != 0U);
	if (ret != 0) {
		status = config->mcux_if->deviceDeinit(priv->mcux_device.controllerHandle);
		if (status != kStatus_USB_Success) {
			LOG_ERR("Failed to deinitialize USB controller");
		}
		return ret;
	}
#else
	ARG_UNUSED(dev);
	ARG_UNUSED(base);
#endif

	return 0;
}

/* NXP MCUX controller driver notify transfers/status through this interface */
usb_status_t USB_DeviceNotificationTrigger(void *handle, void *msg)
{
	usb_device_callback_message_struct_t *mcux_msg = msg;
	usb_device_notification_t mcux_notify;
	struct udc_mcux_data *priv;
	const struct device *dev;
	usb_status_t mcux_status = kStatus_USB_Success;

	if ((NULL == msg) || (NULL == handle)) {
		return kStatus_USB_InvalidHandle;
	}

	mcux_notify = (usb_device_notification_t)mcux_msg->code;
	priv = (struct udc_mcux_data *)(PRV_DATA_HANDLE(handle));
	dev = priv->dev;

	switch (mcux_notify) {
	case kUSB_DeviceNotifyBusReset:
		k_event_post(&priv->events, UDC_MCUX_EVT_RESET);
		break;
	case kUSB_DeviceNotifyError:
		udc_submit_event(dev, UDC_EVT_ERROR, -EIO);
		break;
	case kUSB_DeviceNotifySuspend:
		udc_set_suspended(dev, true);
		udc_submit_event(dev, UDC_EVT_SUSPEND, 0);
		break;
	case kUSB_DeviceNotifyResume:
		udc_set_suspended(dev, false);
		udc_submit_event(dev, UDC_EVT_RESUME, 0);
		break;
	case kUSB_DeviceNotifyLPMSleep:
		break;
	case kUSB_DeviceNotifyDetach:
		if (udc_mcux_update_vbus(dev, false) != 0) {
			mcux_status = kStatus_USB_Error;
		}
		break;
	case kUSB_DeviceNotifyAttach:
		if (udc_mcux_update_vbus(dev, true) != 0) {
			mcux_status = kStatus_USB_Error;
		}
		break;
	case kUSB_DeviceNotifySOF:
		udc_submit_sof_event(dev);
		break;
	default:
		/* Usually called from ISR context.
		 * If a transfer is canceled, it runs in the context of the caller
		 * performing the cancellation.
		 */
		udc_mcux_notify_xfer(dev, (uint8_t)mcux_msg->code, mcux_msg);
		break;
	}

	return mcux_status;
}

static void udc_mcux_isr(const struct device *dev)
{
	struct udc_mcux_data *priv = udc_get_private(dev);

	USB_DeviceEhciIsrFunction((void *)(&priv->mcux_device));
}

/* Return actual USB device speed */
static enum udc_bus_speed udc_mcux_device_speed(const struct device *dev)
{
	int err;
	uint8_t mcux_speed;

	err = udc_mcux_control(dev, kUSB_DeviceControlGetSpeed, &mcux_speed);
	if (err) {
		/*
		 * In the current version of all NXP USB device drivers,
		 * no error is returned if the parameter is correct.
		 */
		return UDC_BUS_SPEED_FS;
	}

	switch (mcux_speed) {
	case USB_SPEED_HIGH:
		return UDC_BUS_SPEED_HS;
	case USB_SPEED_LOW:
		__ASSERT(false, "Low speed mode not supported");
		__fallthrough;
	case USB_SPEED_FULL:
		__fallthrough;
	default:
		return UDC_BUS_SPEED_FS;
	}
}

static int udc_mcux_ep_enqueue(const struct device *dev,
			       struct udc_ep_config *const cfg,
			       struct net_buf *const buf)
{
	if (cfg->addr == USB_CONTROL_EP_OUT) {
		struct udc_buf_info *bi = udc_get_buf_info(buf);

		if (bi->setup) {
			udc_buf_put(cfg, buf);

			/* SETUP can be received without any action */
			return 0;
		}
	}

	udc_buf_put(cfg, buf);
	if (cfg->stat.halted) {
		LOG_DBG("ep 0x%02x halted", cfg->addr);
		return 0;
	}

	/*
	 * The buf is queued, so the buf belongs to the driver from
	 * here on and must not be handed back to the caller.
	 */
	if (udc_mcux_ep_try_feed(dev, cfg) != 0) {
		LOG_DBG("ep 0x%02x not fed", cfg->addr);
	}

	return 0;
}

static int udc_mcux_ep_dequeue(const struct device *dev,
			       struct udc_ep_config *const cfg)
{
	const struct udc_mcux_config *config = dev->config;
	const usb_device_controller_interface_struct_t *mcux_if = config->mcux_if;
	struct udc_mcux_data *priv = udc_get_private(dev);
	struct udc_data *data = dev->data;
	usb_status_t status;

	cfg->stat.halted = false;

	/*
	 * Ask the HAL controller to cancel the transfer it currently owns.
	 * Those transfers are reported back (with -ECONNABORTED) through the
	 * driver thread via the complete_bufs path.
	 */
	status = mcux_if->deviceCancel(priv->mcux_device.controllerHandle, cfg->addr);
	if (status != kStatus_USB_Success) {
		LOG_WRN("Failed to cancel endpoint 0x%02x", cfg->addr);
	}

	/*
	 * The transfers still queued in the endpoint FIFO must also be
	 * cancelled from the driver thread so that their -ECONNABORTED
	 * callbacks are delivered in the same order as (and after) the
	 * transfers cancelled by the HAL controller above. Signal the thread
	 * and wait for it to finish. The UDC mutex is held here (acquired by
	 * api->lock() in udc_ep_dequeue()) and is used with the condvar.
	 */
	priv->ep_dequeue |= BIT(udc_mcux_ep2bit(cfg->addr));

	/*
	 * Lock the scheduler around the post + wait to avoid a meaningless
	 * context switch: k_event_post() may wake the driver thread right
	 * away, but data->mutex is still held by this thread until
	 * k_condvar_wait() releases it below, so the driver thread would
	 * just block on the mutex and get switched out again. Keeping the
	 * scheduler locked defers that switch until the mutex is actually
	 * available.
	 */
	k_sched_lock();
	k_event_post(&priv->events, UDC_MCUX_EVT_DEQUEUE);
	k_condvar_wait(&priv->dequeue_cond, &data->mutex, K_FOREVER);
	k_sched_unlock();

	return 0;
}

static int udc_mcux_ep_set_halt(const struct device *dev,
				struct udc_ep_config *const cfg)
{
	return udc_mcux_control(dev, kUSB_DeviceControlEndpointStall, &cfg->addr);
}

static int udc_mcux_ep_clear_halt(const struct device *dev,
				  struct udc_ep_config *const cfg)
{
	(void)udc_mcux_control(dev, kUSB_DeviceControlEndpointUnstall, &cfg->addr);
	/* transfer is enqueued after stalled */
	if (udc_mcux_ep_try_feed(dev, cfg) != 0) {
		LOG_DBG("ep 0x%02x not fed", cfg->addr);
	}

	return 0;
}

static int udc_mcux_ep_enable(const struct device *dev,
			      struct udc_ep_config *const cfg)
{
	usb_device_endpoint_init_struct_t ep_init;

	LOG_DBG("Enable ep 0x%02x", cfg->addr);

	ep_init.zlt             = 0U;
	ep_init.interval        = cfg->interval;
	ep_init.endpointAddress = cfg->addr;
	/* HAL expects wMaxPacketSize value directly in maxPacketSize field */
	ep_init.maxPacketSize   = cfg->mps;

	switch (cfg->attributes & USB_EP_TRANSFER_TYPE_MASK) {
	case USB_EP_TYPE_CONTROL:
		ep_init.transferType = USB_ENDPOINT_CONTROL;
		break;
	case USB_EP_TYPE_BULK:
		ep_init.transferType = USB_ENDPOINT_BULK;
		break;
	case USB_EP_TYPE_INTERRUPT:
		ep_init.transferType = USB_ENDPOINT_INTERRUPT;
		break;
	case USB_EP_TYPE_ISO:
		ep_init.transferType = USB_ENDPOINT_ISOCHRONOUS;
		break;
	default:
		return -EINVAL;
	}

	return udc_mcux_control(dev, kUSB_DeviceControlEndpointInit, &ep_init);
}

static int udc_mcux_ep_disable(const struct device *dev,
			       struct udc_ep_config *const cfg)
{
	LOG_DBG("Disable ep 0x%02x", cfg->addr);

	return udc_mcux_control(dev, kUSB_DeviceControlEndpointDeinit, &cfg->addr);
}

static int udc_mcux_host_wakeup(const struct device *dev)
{
	return -ENOTSUP;
}

static int udc_mcux_set_address(const struct device *dev, const uint8_t addr)
{
	uint8_t temp_addr = addr;

	return udc_mcux_control(dev, kUSB_DeviceControlSetDeviceAddress, &temp_addr);
}

static int udc_mcux_enable(const struct device *dev)
{
	if (udc_ep_enable_internal(dev, USB_CONTROL_EP_OUT, USB_EP_TYPE_CONTROL,
				   USB_MCUX_EP0_SIZE, 0)) {
		LOG_ERR("Failed to enable control endpoint");
	}

	if (udc_ep_enable_internal(dev, USB_CONTROL_EP_IN, USB_EP_TYPE_CONTROL,
				   USB_MCUX_EP0_SIZE, 0)) {
		LOG_ERR("Failed to enable control endpoint");
	}

	return udc_mcux_control(dev, kUSB_DeviceControlRun, NULL);
}

static int udc_mcux_disable(const struct device *dev)
{
	struct udc_ep_config *cfg;

	cfg = udc_get_ep_cfg(dev, USB_CONTROL_EP_OUT);
	if (cfg->stat.enabled) {
		udc_ep_disable_internal(dev, USB_CONTROL_EP_OUT);
	}
	cfg = udc_get_ep_cfg(dev, USB_CONTROL_EP_IN);
	if (cfg->stat.enabled) {
		udc_ep_disable_internal(dev, USB_CONTROL_EP_IN);
	}

	return udc_mcux_control(dev, kUSB_DeviceControlStop, NULL);
}

static int udc_mcux_init(const struct device *dev)
{
	const struct udc_mcux_config *config = dev->config;
	const usb_device_controller_interface_struct_t *mcux_if = config->mcux_if;
	struct udc_mcux_data *priv = udc_get_private(dev);
	usb_status_t status;
	int ret;
	uintptr_t base;

	if (priv->controller_id == 0xFFu) {
		return -ENOMEM;
	}

	base = (uintptr_t)DEVICE_MMIO_NAMED_GET(dev, reg_base);
	config->irq_disable_func(dev);
	priv->vbus_present = false;

#ifdef CONFIG_DT_HAS_NXP_USBPHY_ENABLED
	if (config->phy_config != NULL) {
		USB_EhciPhyInit(priv->controller_id, 0u, config->phy_config);
	}
#endif

	/* Init MCUX USB device driver. */
	status = mcux_if->deviceInit(priv->controller_id,
		&priv->mcux_device, &(priv->mcux_device.controllerHandle));
	if (status != kStatus_USB_Success) {
		return -ENOMEM;
	}

	if (!IS_ENABLED(CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED)) {
		USBHS_Type *usbBase = (USBHS_Type *)base;

		usbBase->PORTSC1 |= USBHS_PORTSC1_PFSC_MASK;
	}

	ret = udc_mcux_sample_vbus(dev, base);
	if (ret != 0) {
		return ret;
	}

	/* enable USB interrupt */
	config->irq_enable_func(dev);

	LOG_DBG("Initialized USB controller %x", (uint32_t)base);

	return 0;
}

static int udc_mcux_shutdown(const struct device *dev)
{
	const struct udc_mcux_config *config = dev->config;
	const usb_device_controller_interface_struct_t *mcux_if = config->mcux_if;
	struct udc_mcux_data *priv = udc_get_private(dev);
	usb_status_t status;

	/* Disable interrupt */
	config->irq_disable_func(dev);

	/* De-init MCUX USB device driver. */
	status = mcux_if->deviceDeinit(priv->mcux_device.controllerHandle);
	if (status != kStatus_USB_Success) {
		return -ENOMEM;
	}

	return 0;
}

static inline void udc_mcux_get_hal_driver_id(const struct device *dev)
{
	struct udc_data *data = dev->data;
	struct udc_mcux_data *priv = data->priv;
	uintptr_t base;

	base = (uintptr_t)DEVICE_MMIO_NAMED_GET(dev, reg_base);

	/*
	 * MCUX USB controller drivers use an ID to tell the HAL drivers
	 * which controller is being used. This part of the code converts
	 * the base address to the ID value.
	 */
#ifdef USBHS_STACK_BASE_ADDRS
	uintptr_t usb_base_addrs[] = USBHS_STACK_BASE_ADDRS;
#else
	uintptr_t usb_base_addrs[] = USBHS_BASE_ADDRS;
#endif

	/* get the right controller id */
	priv->controller_id = 0xFFu; /* invalid value */
	for (uint8_t i = 0; i < ARRAY_SIZE(usb_base_addrs); i++) {
		if (usb_base_addrs[i] == base) {
			priv->controller_id = kUSB_ControllerEhci0 + i;
			break;
		}
	}
}

static int udc_mcux_driver_preinit(const struct device *dev)
{
	const struct udc_mcux_config *config = dev->config;
	struct udc_data *data = dev->data;
	struct udc_mcux_data *priv = data->priv;
	int err;

	DEVICE_MMIO_NAMED_MAP(dev, reg_base, K_MEM_CACHE_NONE | K_MEM_DIRECT_MAP);

	udc_mcux_get_hal_driver_id(dev);
	if (priv->controller_id == 0xFFu) {
		return -ENOMEM;
	}

	if (config->clock_dev && config->clock_rate) {
		if (!device_is_ready(config->clock_dev)) {
			return -ENODEV;
		}

		err = clock_control_on(config->clock_dev, config->clock_subsys);
		if (err != 0) {
			return err;
		}

		err = clock_control_set_rate(
			config->clock_dev,
			config->clock_subsys,
			config->clock_rate
		);
		if (err != 0) {
			return err;
		}
	}

	if (config->phy_clock_dev && config->phy_clock_rate) {
		if (!device_is_ready(config->phy_clock_dev)) {
			return -ENODEV;
		}

		err = clock_control_on(config->phy_clock_dev, config->phy_clock_subsys);
		if (err != 0) {
			return err;
		}

		err = clock_control_set_rate(
			config->phy_clock_dev,
			config->phy_clock_subsys,
			config->phy_clock_rate
		);
		if (err != 0) {
			return err;
		}
	}

	k_mutex_init(&data->mutex);
	k_event_init(&priv->events);
	k_condvar_init(&priv->dequeue_cond);
	sys_slist_init(&priv->complete_bufs);

	for (int i = 0; i < config->num_of_eps; i++) {
		config->ep_cfg_out[i].caps.out = 1;
		if (i == 0) {
			config->ep_cfg_out[i].caps.control = 1;
			config->ep_cfg_out[i].caps.mps = 64;
		} else {
			config->ep_cfg_out[i].caps.bulk = 1;
			config->ep_cfg_out[i].caps.interrupt = 1;
			config->ep_cfg_out[i].caps.iso = 1;
			config->ep_cfg_out[i].caps.mps = 1024;
			config->ep_cfg_out[i].caps.high_bandwidth = 1;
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
			config->ep_cfg_in[i].caps.iso = 1;
			config->ep_cfg_in[i].caps.mps = 1024;
			config->ep_cfg_in[i].caps.high_bandwidth = 1;
		}

		config->ep_cfg_in[i].addr = USB_EP_DIR_IN | i;
		err = udc_register_ep(dev, &config->ep_cfg_in[i]);
		if (err != 0) {
			LOG_ERR("Failed to register endpoint");
			return err;
		}
	}

	/* Requires udc_mcux_host_wakeup() implementation */
	data->caps.rwup = false;
	data->caps.mps0 = USB_MCUX_MPS0;
	data->caps.hs = true;
#if (defined USB_DEVICE_CONFIG_DETACH_ENABLE) && (USB_DEVICE_CONFIG_DETACH_ENABLE > 0U)
	data->caps.can_detect_vbus = true;
#endif
	priv->dev = dev;

	config->make_thread(dev);

	pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);

	return 0;
}

static const struct udc_api udc_mcux_api = {
	.device_speed = udc_mcux_device_speed,
	.ep_enqueue = udc_mcux_ep_enqueue,
	.ep_dequeue = udc_mcux_ep_dequeue,
	.ep_set_halt = udc_mcux_ep_set_halt,
	.ep_clear_halt = udc_mcux_ep_clear_halt,
	.ep_try_config = NULL,
	.ep_enable = udc_mcux_ep_enable,
	.ep_disable = udc_mcux_ep_disable,
	.host_wakeup = udc_mcux_host_wakeup,
	.set_address = udc_mcux_set_address,
	.enable = udc_mcux_enable,
	.disable = udc_mcux_disable,
	.init = udc_mcux_init,
	.shutdown = udc_mcux_shutdown,
	.lock = udc_mcux_lock,
	.unlock = udc_mcux_unlock,
};

/* EHCI device driver interface */
static const usb_device_controller_interface_struct_t udc_mcux_if = {
	USB_DeviceEhciInit, USB_DeviceEhciDeinit, USB_DeviceEhciSend,
	USB_DeviceEhciRecv, USB_DeviceEhciCancel, USB_DeviceEhciControl
};

#define UDC_MCUX_USB_CLK_DEFINE(n)							\
	.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_IDX(n, 0)),			\
	.clock_subsys = (clock_control_subsys_t)					\
		DT_INST_CLOCKS_CELL_BY_IDX(n, 0, name),					\
	.clock_rate = (void *)(uintptr_t)DT_INST_PROP_BY_IDX(n, clock_rates, 0),

#define UDC_MCUX_USB_CLK_DEFINE_OR(n)							\
	IF_ENABLED(DT_INST_CLOCKS_HAS_IDX(n, 0),					\
		   (IF_ENABLED(DT_INST_PROP_HAS_IDX(n, clock_rates, 0),			\
			       (UDC_MCUX_USB_CLK_DEFINE(n)))))

#define UDC_MCUX_USB_PHY_CLK_DEFINE(n)							\
	.phy_clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_IDX(n, 1)),		\
	.phy_clock_subsys = (clock_control_subsys_t)					\
		DT_INST_CLOCKS_CELL_BY_IDX(n, 1, name),					\
	.phy_clock_rate = (void *)(uintptr_t)DT_INST_PROP_BY_IDX(n, clock_rates, 1),

#define UDC_MCUX_USB_PHY_CLK_DEFINE_OR(n)						\
	IF_ENABLED(DT_INST_CLOCKS_HAS_IDX(n, 1),					\
		   (IF_ENABLED(DT_INST_PROP_HAS_IDX(n, clock_rates, 1),			\
			       (UDC_MCUX_USB_PHY_CLK_DEFINE(n)))))

#define UDC_MCUX_PHY_DEFINE(n)								\
static usb_phy_config_struct_t phy_config_##n = {					\
	.D_CAL = DT_PROP_OR(DT_INST_PHANDLE(n, phy_handle), tx_d_cal, 0),		\
	.TXCAL45DP = DT_PROP_OR(DT_INST_PHANDLE(n, phy_handle), tx_cal_45_dp_ohms, 0),	\
	.TXCAL45DM = DT_PROP_OR(DT_INST_PHANDLE(n, phy_handle), tx_cal_45_dm_ohms, 0),	\
}

#define UDC_MCUX_PHY_DEFINE_OR(n)							\
	COND_CODE_1(DT_NODE_HAS_PROP(DT_DRV_INST(n), phy_handle),			\
		    (UDC_MCUX_PHY_DEFINE(n)), ())

#define UDC_MCUX_PHY_CFG_PTR_OR_NULL(n)							\
	COND_CODE_1(DT_NODE_HAS_PROP(DT_DRV_INST(n), phy_handle),			\
		    (&phy_config_##n), (NULL))

#define UDC_MCUX_EHCI_IRQ_DEFINE_OR(n)							\
	COND_CODE_1(CONFIG_UHC_NXP_EHCI,						\
	(irq_connect_dynamic(DT_INST_IRQN(n), DT_INST_IRQ(n, priority),			\
			     (void (*)(const void *))udc_mcux_isr,			\
			     DEVICE_DT_INST_GET(n), 0)),				\
	(IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), udc_mcux_isr,		\
		     DEVICE_DT_INST_GET(n), 0)))

#define USB_MCUX_EHCI_DEVICE_DEFINE(n)							\
	UDC_MCUX_PHY_DEFINE_OR(n);							\
											\
	static void udc_irq_enable_func##n(const struct device *dev)			\
	{										\
		UDC_MCUX_EHCI_IRQ_DEFINE_OR(n);						\
		irq_enable(DT_INST_IRQN(n));						\
	}										\
											\
	static void udc_irq_disable_func##n(const struct device *dev)			\
	{										\
		irq_disable(DT_INST_IRQN(n));						\
	}										\
											\
	static struct udc_ep_config							\
		ep_cfg_out##n[DT_INST_PROP(n, num_bidir_endpoints)];			\
	static struct udc_ep_config							\
		ep_cfg_in##n[DT_INST_PROP(n, num_bidir_endpoints)];			\
											\
	PINCTRL_DT_INST_DEFINE(n);							\
											\
	K_KERNEL_STACK_DEFINE(udc_mcux_stack_##n,					\
			      CONFIG_UDC_NXP_EHCI_THREAD_STACK_SIZE);			\
											\
	static void udc_mcux_thread_##n(void *dev, void *arg1, void *arg2)		\
	{										\
		udc_mcux_thread_handler(dev, arg1, arg2);				\
	}										\
											\
	static void udc_mcux_make_thread_##n(const struct device *dev)			\
	{										\
		struct udc_mcux_data *priv = udc_get_private(dev);			\
											\
		k_thread_create(&priv->thread_data, udc_mcux_stack_##n,			\
				K_KERNEL_STACK_SIZEOF(udc_mcux_stack_##n),		\
				udc_mcux_thread_##n, (void *)dev, NULL, NULL,		\
				K_PRIO_COOP(CONFIG_UDC_NXP_EHCI_THREAD_PRIORITY),	\
				K_ESSENTIAL, K_NO_WAIT);				\
		k_thread_name_set(&priv->thread_data, dev->name);			\
	}										\
											\
	static const struct udc_mcux_config priv_config_##n = {				\
		DEVICE_MMIO_NAMED_ROM_INIT(reg_base, DT_DRV_INST(n)),			\
		.irq_enable_func = udc_irq_enable_func##n,				\
		.irq_disable_func = udc_irq_disable_func##n,				\
		.make_thread = udc_mcux_make_thread_##n,				\
		.num_of_eps = DT_INST_PROP(n, num_bidir_endpoints),			\
		.ep_cfg_in = ep_cfg_in##n,						\
		.ep_cfg_out = ep_cfg_out##n,						\
		.mcux_if = &udc_mcux_if,						\
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),				\
		.phy_config = UDC_MCUX_PHY_CFG_PTR_OR_NULL(n),				\
		UDC_MCUX_USB_CLK_DEFINE_OR(n)						\
		UDC_MCUX_USB_PHY_CLK_DEFINE_OR(n)					\
	};										\
											\
	static struct udc_mcux_data priv_data_##n = {					\
	};										\
											\
	static struct udc_data udc_data_##n = {						\
		.mutex = Z_MUTEX_INITIALIZER(udc_data_##n.mutex),			\
		.priv = &priv_data_##n,							\
	};										\
											\
	DEVICE_DT_INST_DEFINE(n, udc_mcux_driver_preinit, NULL,				\
			      &udc_data_##n, &priv_config_##n,				\
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE,		\
			      &udc_mcux_api);

DT_INST_FOREACH_STATUS_OKAY(USB_MCUX_EHCI_DEVICE_DEFINE)
