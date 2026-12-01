/*
 * Copyright (c) 2022 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/usb/usb_ch9.h>
#include "uhc_common.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(uhc, CONFIG_UHC_DRIVER_LOG_LEVEL);

K_MEM_SLAB_DEFINE_STATIC_TYPE(uhc_xfer_pool, struct uhc_transfer,
			      CONFIG_UHC_XFER_COUNT);

USB_BUF_POOL_VAR_DEFINE(uhc_ep_pool,
			CONFIG_UHC_BUF_COUNT, CONFIG_UHC_BUF_POOL_SIZE,
			0, NULL);

int uhc_submit_event(const struct device *dev,
		     const enum uhc_event_type type,
		     const int status)
{
	struct uhc_data *data = dev->data;
	struct uhc_event drv_evt = {
		.type = type,
		.status = status,
		.dev = dev,
	};

	if (!uhc_is_initialized(dev)) {
		return -EPERM;
	}

	return data->event_cb(dev, &drv_evt);
}

void uhc_xfer_return(const struct device *dev,
		     struct uhc_transfer *const xfer,
		     const int err)
{
	struct uhc_data *data = dev->data;
	struct uhc_event drv_evt = {
		.type = UHC_EVT_EP_REQUEST,
		.xfer = xfer,
		.dev = dev,
	};

	sys_dlist_remove(&xfer->node);
	xfer->queued = 0;
	xfer->err = err;

	data->event_cb(dev, &drv_evt);
	(void)uhc_xfer_unref(xfer);
}

struct uhc_transfer *uhc_xfer_get_next(const struct device *dev)
{
	struct uhc_data *data = dev->data;
	struct uhc_transfer *xfer;
	sys_dnode_t *node;

	/* Draft, WIP */
	node = sys_dlist_peek_head(&data->ctrl_xfers);
	if (node == NULL) {
		node = sys_dlist_peek_head(&data->bulk_xfers);
	}

	return (node == NULL) ? NULL : SYS_DLIST_CONTAINER(node, xfer, node);
}

int uhc_xfer_append(const struct device *dev,
		    struct uhc_transfer *const xfer)
{
	struct uhc_data *data = dev->data;

	sys_dlist_append(&data->ctrl_xfers, &xfer->node);

	return 0;
}

/*
 * A transfer is in one of the lists from uhc_xfer_append() until
 * uhc_xfer_return(), both called with the UHC lock held.
 * TODO: Renesas RA keeps queued transfers in per-pipe lists.
 */
static bool ep_has_queued_xfer(const struct device *dev,
			       const struct usb_host_ep *const ep)
{
	struct uhc_data *data = dev->data;
	struct uhc_transfer *xfer;

	SYS_DLIST_FOR_EACH_CONTAINER(&data->ctrl_xfers, xfer, node) {
		if (xfer->ep == ep) {
			return true;
		}
	}

	SYS_DLIST_FOR_EACH_CONTAINER(&data->bulk_xfers, xfer, node) {
		if (xfer->ep == ep) {
			return true;
		}
	}

	return false;
}

struct net_buf *uhc_xfer_buf_alloc(const struct device *dev,
				   const size_t size)
{
	return net_buf_alloc_len(&uhc_ep_pool, size, K_NO_WAIT);
}

void uhc_xfer_buf_free(const struct device *dev, struct net_buf *const buf)
{
	net_buf_unref(buf);
}

struct uhc_transfer *uhc_xfer_alloc(const struct device *dev,
				    const uint8_t ep,
				    struct usb_device *const udev,
				    void *const cb,
				    void *const cb_priv)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	struct uhc_transfer *xfer = NULL;
	struct usb_host_ep *host_ep;

	api->lock(dev);

	if (!uhc_is_initialized(dev)) {
		goto xfer_alloc_error;
	}

	host_ep = uhc_get_udev_ep(udev, ep);
	if (!host_ep->enabled) {
		LOG_ERR("Endpoint 0x%02x is not enabled", ep);
		goto xfer_alloc_error;
	}

	LOG_DBG("Allocate xfer, ep 0x%02x mps %u cb %p", ep, host_ep->mps, cb);

	if (k_mem_slab_alloc(&uhc_xfer_pool, (void **)&xfer, K_NO_WAIT)) {
		LOG_ERR("Failed to allocate transfer");
		goto xfer_alloc_error;
	}

	memset(xfer, 0, sizeof(struct uhc_transfer));
	sys_ref_init(&xfer->ref);
	xfer->ep = host_ep;
	xfer->interval = host_ep->interval;
	xfer->udev = udev;
	xfer->cb = cb;
	xfer->priv = cb_priv;

xfer_alloc_error:
	api->unlock(dev);

	return xfer;
}

struct uhc_transfer *uhc_xfer_alloc_with_buf(const struct device *dev,
					     const uint8_t ep,
					     struct usb_device *const udev,
					     void *const cb,
					     void *const cb_priv,
					     size_t size)
{
	struct uhc_transfer *xfer;
	struct net_buf *buf;

	buf = uhc_xfer_buf_alloc(dev, size);
	if (buf == NULL) {
		return NULL;
	}

	xfer = uhc_xfer_alloc(dev, ep, udev, cb, cb_priv);
	if (xfer == NULL) {
		net_buf_unref(buf);
		return NULL;
	}

	xfer->buf = buf;

	return xfer;
}

static void uhc_xfer_release(struct sys_ref *const ref)
{
	struct uhc_transfer *const xfer = CONTAINER_OF(ref, struct uhc_transfer, ref);

	k_mem_slab_free(&uhc_xfer_pool, (void *)xfer);
}

void uhc_xfer_ref(struct uhc_transfer *const xfer)
{
	sys_ref_get(&xfer->ref);
}

bool uhc_xfer_unref(struct uhc_transfer *const xfer)
{
	return sys_ref_put(&xfer->ref, uhc_xfer_release);
}

int uhc_xfer_free(const struct device *dev, struct uhc_transfer *const xfer)
{
	ARG_UNUSED(dev);

	uhc_xfer_unref(xfer);

	return 0;
}

int uhc_xfer_buf_add(const struct device *dev,
		     struct uhc_transfer *const xfer,
		     struct net_buf *buf)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	int ret = 0;

	api->lock(dev);
	if (xfer->queued) {
		ret = -EBUSY;
	} else {
		xfer->buf = buf;
	}

	api->unlock(dev);

	return ret;
}

int uhc_ep_enable(const struct device *dev, struct usb_device *const udev, const uint8_t ep)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	struct usb_host_ep *host_ep;
	int ret = 0;

	api->lock(dev);

	if (!uhc_is_initialized(dev)) {
		ret = -EPERM;
		goto ep_enable_error;
	}

	host_ep = uhc_get_udev_ep(udev, ep);
	if (host_ep->enabled) {
		LOG_WRN("Endpoint 0x%02x is already enabled", ep);
		ret = -EALREADY;
		goto ep_enable_error;
	}

	/* A driver may need the device to configure the endpoint */
	host_ep->udev = udev;

	if (api->ep_enable != NULL) {
		ret = api->ep_enable(dev, host_ep);
	}

	/*
	 * An enabled endpoint starts with DATA0, like the device endpoint.
	 * Nothing can be queued on an endpoint that was not enabled.
	 */
	if (ret == 0 && USB_EP_GET_IDX(ep) != 0U) {
		ret = api->ep_reset(dev, host_ep);
		if (ret != 0 && api->ep_disable != NULL) {
			(void)api->ep_disable(dev, host_ep);
		}
	}

	if (ret == 0) {
		host_ep->enabled = true;
	} else {
		host_ep->priv = NULL;
		host_ep->udev = NULL;
	}

ep_enable_error:
	api->unlock(dev);

	return ret;
}

int uhc_ep_disable(const struct device *dev, struct usb_device *const udev, const uint8_t ep)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	struct usb_host_ep *host_ep;
	int ret = 0;

	api->lock(dev);

	if (!uhc_is_initialized(dev)) {
		ret = -EPERM;
		goto ep_disable_error;
	}

	host_ep = uhc_get_udev_ep(udev, ep);
	if (!host_ep->enabled) {
		ret = -EALREADY;
		goto ep_disable_error;
	}

	if (api->ep_disable != NULL) {
		ret = api->ep_disable(dev, host_ep);
	}

	if (ret == 0) {
		host_ep->enabled = false;
		host_ep->priv = NULL;
		host_ep->udev = NULL;
	}

ep_disable_error:
	api->unlock(dev);

	return ret;
}

int uhc_ep_reset(const struct device *dev, struct usb_device *const udev, const uint8_t ep)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	struct usb_host_ep *host_ep;
	int ret;

	if (USB_EP_GET_IDX(ep) == 0U) {
		return -EINVAL;
	}

	api->lock(dev);

	if (!uhc_is_initialized(dev)) {
		ret = -EPERM;
		goto ep_reset_error;
	}

	host_ep = uhc_get_udev_ep(udev, ep);
	if (!host_ep->enabled) {
		ret = -EIO;
		goto ep_reset_error;
	}

	if (ep_has_queued_xfer(dev, host_ep)) {
		ret = -EBUSY;
		goto ep_reset_error;
	}

	ret = api->ep_reset(dev, host_ep);

ep_reset_error:
	api->unlock(dev);

	return ret;
}

int uhc_ep_enqueue(const struct device *dev, struct uhc_transfer *const xfer)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	int ret;

	api->lock(dev);

	if (!uhc_is_initialized(dev)) {
		ret = -EPERM;
		goto ep_enqueue_error;
	}

	if (!xfer->ep->enabled) {
		ret = -ENODEV;
		goto ep_enqueue_error;
	}

	xfer->queued = 1;
	uhc_xfer_ref(xfer);
	ret = api->ep_enqueue(dev, xfer);
	if (ret) {
		xfer->queued = 0;
		uhc_xfer_unref(xfer);
	}

ep_enqueue_error:
	api->unlock(dev);

	return ret;
}

int uhc_ep_dequeue(const struct device *dev, struct uhc_transfer *const xfer)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	int ret;

	api->lock(dev);

	if (!uhc_is_initialized(dev)) {
		ret = -EPERM;
		goto ep_dequeue_error;
	}

	if (!xfer->ep->enabled) {
		ret = -ENODEV;
		goto ep_dequeue_error;
	}

	ret = api->ep_dequeue(dev, xfer);
	xfer->queued = 0;

ep_dequeue_error:
	api->unlock(dev);

	return ret;
}

int uhc_enable(const struct device *dev)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	struct uhc_data *data = dev->data;
	int ret;

	api->lock(dev);

	if (!uhc_is_initialized(dev)) {
		ret = -EPERM;
		goto uhc_enable_error;
	}

	if (uhc_is_enabled(dev)) {
		ret = -EALREADY;
		goto uhc_enable_error;
	}

	ret = api->enable(dev);
	if (ret == 0) {
		atomic_set_bit(&data->status, UHC_STATUS_ENABLED);
	}

uhc_enable_error:
	api->unlock(dev);

	return ret;
}

int uhc_disable(const struct device *dev)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	struct uhc_data *data = dev->data;
	int ret;

	api->lock(dev);

	if (!uhc_is_enabled(dev)) {
		ret = -EALREADY;
		goto uhc_disable_error;
	}

	ret = api->disable(dev);
	atomic_clear_bit(&data->status, UHC_STATUS_ENABLED);

uhc_disable_error:
	api->unlock(dev);

	return ret;
}

int uhc_init(const struct device *dev,
	     uhc_event_cb_t event_cb, const void *const event_ctx)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	struct uhc_data *data = dev->data;
	int ret;

	if (event_cb == NULL) {
		return -EINVAL;
	}

	api->lock(dev);

	if (uhc_is_initialized(dev)) {
		ret = -EALREADY;
		goto uhc_init_error;
	}

	data->event_cb = event_cb;
	data->event_ctx = event_ctx;
	sys_dlist_init(&data->ctrl_xfers);
	sys_dlist_init(&data->bulk_xfers);

	ret = api->init(dev);
	if (ret == 0) {
		atomic_set_bit(&data->status, UHC_STATUS_INITIALIZED);
	}

uhc_init_error:
	api->unlock(dev);

	return ret;
}

int uhc_shutdown(const struct device *dev)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	struct uhc_data *data = dev->data;
	int ret;

	api->lock(dev);

	if (uhc_is_enabled(dev)) {
		ret = -EBUSY;
		goto uhc_shutdown_error;
	}

	if (!uhc_is_initialized(dev)) {
		ret = -EALREADY;
		goto uhc_shutdown_error;
	}

	ret = api->shutdown(dev);
	atomic_clear_bit(&data->status, UHC_STATUS_INITIALIZED);

uhc_shutdown_error:
	api->unlock(dev);

	return ret;
}
