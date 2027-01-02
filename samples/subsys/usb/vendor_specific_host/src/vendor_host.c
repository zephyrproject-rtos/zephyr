/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbh.h>

#include <usbh_class.h>
#include <usbh_desc.h>
#include <usbh_device.h>

#include "vendor_host.h"

LOG_MODULE_REGISTER(vendor_host, LOG_LEVEL_INF);

struct vendor_host_data {
	struct usb_device *udev;
	struct k_mutex lock;

	uint8_t iface;

	uint8_t bulk_in_ep;
	uint8_t bulk_out_ep;
	uint8_t intr_in_ep;
	uint8_t intr_out_ep;

	uint16_t bulk_in_mps;
	uint16_t bulk_out_mps;
	uint16_t intr_in_mps;
	uint16_t intr_out_mps;

	uint32_t probe_count;
	uint32_t remove_count;

	bool connected;
};
static struct vendor_host_data vendor_data;

static void vendor_reset_endpoints(struct vendor_host_data *data)
{
	data->bulk_in_ep = 0;
	data->bulk_out_ep = 0;
	data->intr_in_ep = 0;
	data->intr_out_ep = 0;

	data->bulk_in_mps = 0;
	data->bulk_out_mps = 0;
	data->intr_in_mps = 0;
	data->intr_out_mps = 0;
}

static const struct usbh_class_filter vendor_filters[] = {
	{
		.flags = USBH_CLASS_MATCH_VID_PID,
		.vid = VENDOR_VID,
		.pid = VENDOR_PID,
	},
	{0},
};

static int vendor_parse_endpoints(struct vendor_host_data *data, struct usb_device *udev,
				  uint8_t iface)
{
	const struct usb_if_descriptor *if_desc;
	const struct usb_desc_header *desc;
	const struct usb_ep_descriptor *ep_desc;
	uint16_t mps;
	uint8_t ep_type;

	vendor_reset_endpoints(data);
	if_desc = usbh_desc_get_iface(udev, iface);
	if (if_desc == NULL || !usbh_desc_is_valid_interface(if_desc)) {
		LOG_ERR("Interface %u not found or invalid", iface);
		return -EINVAL;
	}

	if (if_desc->bInterfaceClass != USB_BCC_VENDOR || if_desc->bInterfaceSubClass != 0xFF ||
	    if_desc->bInterfaceProtocol != 0xFF || if_desc->bAlternateSetting != 0) {
		LOG_DBG("Interface %u does not match the test protocol", iface);
		return -ENOTSUP;
	}

	desc = (const struct usb_desc_header *)if_desc;

	while ((desc = usbh_desc_get_next(desc)) != NULL) {
		if (desc->bDescriptorType == USB_DESC_INTERFACE) {
			break;
		}

		if (!usbh_desc_is_valid_endpoint(desc)) {
			continue;
		}

		ep_desc = (const struct usb_ep_descriptor *)desc;
		ep_type = ep_desc->bmAttributes & USB_EP_TRANSFER_TYPE_MASK;
		mps = sys_le16_to_cpu(ep_desc->wMaxPacketSize) & 0x7FF;

		if (mps == 0) {
			continue;
		}

		if (ep_type == USB_EP_TYPE_BULK) {
			if (USB_EP_DIR_IS_IN(ep_desc->bEndpointAddress)) {
				data->bulk_in_ep = ep_desc->bEndpointAddress;
				data->bulk_in_mps = mps;
			} else {
				data->bulk_out_ep = ep_desc->bEndpointAddress;
				data->bulk_out_mps = mps;
			}
		} else if (ep_type == USB_EP_TYPE_INTERRUPT) {
			if (USB_EP_DIR_IS_IN(ep_desc->bEndpointAddress)) {
				data->intr_in_ep = ep_desc->bEndpointAddress;
				data->intr_in_mps = mps;
			} else {
				data->intr_out_ep = ep_desc->bEndpointAddress;
				data->intr_out_mps = mps;
			}
		}
	}

	if (data->bulk_in_ep == 0 || data->bulk_out_ep == 0 || data->intr_in_ep == 0 ||
	    data->intr_out_ep == 0) {
		LOG_ERR("Required endpoints were not found");
		return -ENOTSUP;
	}

	LOG_INF("Bulk IN 0x%02x, Bulk OUT 0x%02x", data->bulk_in_ep, data->bulk_out_ep);

	LOG_INF("Interrupt IN 0x%02x, Interrupt OUT 0x%02x", data->intr_in_ep, data->intr_out_ep);

	return 0;
}

static int vendor_init(struct usbh_class_data *const c_data)
{
	struct vendor_host_data *data = c_data->priv;

	memset(data, 0, sizeof(*data));
	k_mutex_init(&data->lock);

	LOG_INF("Vendor-specific Host Class initialized");

	return 0;
}

static int vendor_probe(struct usbh_class_data *const c_data, struct usb_device *const udev,
			const uint8_t iface)
{
	struct vendor_host_data *data = c_data->priv;
	int ret;

	if (udev == NULL || udev->state != USB_STATE_CONFIGURED) {
		return -ENODEV;
	}

	if (iface == USBH_CLASS_IFNUM_DEVICE) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	if (data->connected) {
		k_mutex_unlock(&data->lock);
		return -EBUSY;
	}

	data->udev = udev;
	data->iface = iface;

	ret = vendor_parse_endpoints(data, udev, iface);
	if (ret == 0) {
		data->connected = true;
		data->probe_count++;

		LOG_INF("Vendor device bound to interface %u, probe count %u", iface,
			data->probe_count);
	} else {
		data->udev = NULL;
		data->iface = 0;
		vendor_reset_endpoints(data);
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

static int vendor_removed(struct usbh_class_data *const c_data)
{
	struct vendor_host_data *data = c_data->priv;
	uint32_t remove_count;

	k_mutex_lock(&data->lock, K_FOREVER);

	data->connected = false;
	data->remove_count++;
	remove_count = data->remove_count;

	data->udev = NULL;
	data->iface = 0;

	vendor_reset_endpoints(data);

	k_mutex_unlock(&data->lock);

	LOG_INF("Vendor device removed, remove count %u", remove_count);

	return 0;
}

static struct usbh_class_api vendor_class_api = {
	.init = vendor_init,
	.probe = vendor_probe,
	.removed = vendor_removed,
};

USBH_DEFINE_CLASS(vendor_host, &vendor_class_api, &vendor_data, vendor_filters);

bool vendor_is_connected(void)
{
	return vendor_data.connected;
}

uint32_t vendor_get_probe_count(void)
{
	return vendor_data.probe_count;
}

uint32_t vendor_get_remove_count(void)
{
	return vendor_data.remove_count;
}

int vendor_bulk_write(uint8_t endpoint_id, const uint8_t *buffer, size_t buffer_length,
		      usbh_udev_cb_t callback, void *callback_data)
{
	struct vendor_host_data *data = &vendor_data;
	struct uhc_transfer *transfer;
	int ret;

	if (buffer == NULL || buffer_length == 0U || callback == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	if (!data->connected || data->udev == NULL) {
		k_mutex_unlock(&data->lock);
		return -ENODEV;
	}

	if (USB_EP_GET_IDX(data->bulk_out_ep) != endpoint_id) {
		k_mutex_unlock(&data->lock);
		return -ENOTSUP;
	}

	transfer = usbh_xfer_alloc(data->udev, data->bulk_out_ep, callback, callback_data);
	if (transfer == NULL) {
		k_mutex_unlock(&data->lock);
		return -ENOMEM;
	}

	transfer->buf = usbh_xfer_buf_alloc(data->udev, buffer_length);
	if (transfer->buf == NULL) {
		(void)uhc_xfer_unref(transfer);
		k_mutex_unlock(&data->lock);
		return -ENOMEM;
	}

	net_buf_add_mem(transfer->buf, buffer, buffer_length);

	ret = usbh_xfer_enqueue(data->udev, transfer);
	if (ret != 0) {
		usbh_xfer_buf_free(data->udev, transfer->buf);
		transfer->buf = NULL;
		(void)uhc_xfer_unref(transfer);
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

int vendor_bulk_read(uint8_t endpoint_id, size_t buffer_length, usbh_udev_cb_t callback,
		     void *callback_data)
{
	struct vendor_host_data *data = &vendor_data;
	struct uhc_transfer *transfer;
	int ret;

	if (buffer_length == 0U || callback == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	if (!data->connected || data->udev == NULL) {
		k_mutex_unlock(&data->lock);
		return -ENODEV;
	}

	if (USB_EP_GET_IDX(data->bulk_in_ep) != endpoint_id) {
		k_mutex_unlock(&data->lock);
		return -ENOTSUP;
	}

	transfer = usbh_xfer_alloc(data->udev, data->bulk_in_ep, callback, callback_data);
	if (transfer == NULL) {
		k_mutex_unlock(&data->lock);
		return -ENOMEM;
	}

	transfer->buf = usbh_xfer_buf_alloc(data->udev, buffer_length);
	if (transfer->buf == NULL) {
		(void)uhc_xfer_unref(transfer);
		k_mutex_unlock(&data->lock);
		return -ENOMEM;
	}

	ret = usbh_xfer_enqueue(data->udev, transfer);
	if (ret != 0) {
		usbh_xfer_buf_free(data->udev, transfer->buf);
		transfer->buf = NULL;
		(void)uhc_xfer_unref(transfer);
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

int vendor_intr_write(uint8_t endpoint_id, const uint8_t *buffer, size_t buffer_length,
		      usbh_udev_cb_t callback, void *callback_data)
{
	struct vendor_host_data *data = &vendor_data;
	struct uhc_transfer *transfer;
	int ret;

	if (buffer == NULL || buffer_length == 0U || callback == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	if (!data->connected || data->udev == NULL) {
		k_mutex_unlock(&data->lock);
		return -ENODEV;
	}

	if (USB_EP_GET_IDX(data->intr_out_ep) != endpoint_id) {
		k_mutex_unlock(&data->lock);
		return -ENOTSUP;
	}

	if (buffer_length > data->intr_out_mps) {
		k_mutex_unlock(&data->lock);
		return -EMSGSIZE;
	}

	transfer = usbh_xfer_alloc(data->udev, data->intr_out_ep, callback, callback_data);

	if (transfer == NULL) {
		k_mutex_unlock(&data->lock);
		return -ENOMEM;
	}

	transfer->buf = usbh_xfer_buf_alloc(data->udev, buffer_length);
	if (transfer->buf == NULL) {
		(void)uhc_xfer_unref(transfer);
		k_mutex_unlock(&data->lock);
		return -ENOMEM;
	}

	net_buf_add_mem(transfer->buf, buffer, buffer_length);

	ret = usbh_xfer_enqueue(data->udev, transfer);
	if (ret != 0) {
		usbh_xfer_buf_free(data->udev, transfer->buf);
		transfer->buf = NULL;
		(void)uhc_xfer_unref(transfer);
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

int vendor_intr_read(uint8_t endpoint_id, size_t buffer_length, usbh_udev_cb_t callback,
		     void *callback_data)
{
	struct vendor_host_data *data = &vendor_data;
	struct uhc_transfer *transfer;
	int ret;

	if (buffer_length == 0U || callback == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	if (!data->connected || data->udev == NULL) {
		k_mutex_unlock(&data->lock);
		return -ENODEV;
	}

	if (USB_EP_GET_IDX(data->intr_in_ep) != endpoint_id) {
		k_mutex_unlock(&data->lock);
		return -ENOTSUP;
	}

	if (buffer_length > data->intr_in_mps) {
		k_mutex_unlock(&data->lock);
		return -EMSGSIZE;
	}

	transfer = usbh_xfer_alloc(data->udev, data->intr_in_ep, callback, callback_data);

	if (transfer == NULL) {
		k_mutex_unlock(&data->lock);
		return -ENOMEM;
	}

	transfer->buf = usbh_xfer_buf_alloc(data->udev, buffer_length);

	if (transfer->buf == NULL) {
		(void)uhc_xfer_unref(transfer);
		k_mutex_unlock(&data->lock);
		return -ENOMEM;
	}

	ret = usbh_xfer_enqueue(data->udev, transfer);

	if (ret != 0) {
		usbh_xfer_buf_free(data->udev, transfer->buf);
		transfer->buf = NULL;
		(void)uhc_xfer_unref(transfer);
	}
	k_mutex_unlock(&data->lock);

	return ret;
}
