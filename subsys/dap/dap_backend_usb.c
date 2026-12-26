/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/usb/usbd.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/drivers/usb/usb_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/dap/dap_link.h>

#include "cmsis_dap.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dap_usb, CONFIG_DAP_LOG_LEVEL);

/*
 * This file implements CMSIS DAP USB backend function using bulk endpoints.
 */

#define DAP_USB_BUF_SIZE MAX(USBD_MAX_BULK_MPS, CONFIG_CMSIS_DAP_USB_FS_PACKET_SIZE)

BUILD_ASSERT(CONFIG_CMSIS_DAP_USB_FS_PACKET_SIZE % 64U == 0U,
	     "Full-speed CMSIS-DAP packet size must be a multiple of 64");

static uint8_t response_buf[512];

UDC_BUF_POOL_DEFINE(dap_func_pool, CONFIG_CMSIS_DAP_PACKET_COUNT, DAP_USB_BUF_SIZE,
		    sizeof(struct udc_buf_info), NULL);

struct dap_func_desc {
	struct usb_if_descriptor if0;
	struct usb_ep_descriptor if0_out_ep;
	struct usb_ep_descriptor if0_in_ep;
	struct usb_ep_descriptor if0_hs_out_ep;
	struct usb_ep_descriptor if0_hs_in_ep;
	struct usb_desc_header nil_desc;
};

#define SAMPLE_FUNCTION_ENABLED		0

struct dap_func_data {
	struct dap_func_desc *const desc;
	const struct usb_desc_header *const *const fs_desc;
	const struct usb_desc_header *const *const hs_desc;
	struct usbd_desc_node *const iface_str_desc_nd;
	atomic_t state;
	struct dap_link_context *dap_link_ctx;
};

static uint8_t dap_func_get_bulk_out(struct usbd_class_data *const c_data)
{
	struct dap_func_data *data = usbd_class_get_private(c_data);
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	struct dap_func_desc *desc = data->desc;

	if (usbd_bus_speed(uds_ctx) == USBD_SPEED_HS) {
		return desc->if0_hs_out_ep.bEndpointAddress;
	}

	return desc->if0_out_ep.bEndpointAddress;
}

static const struct usb_ep_descriptor *dap_func_get_bulk_in(struct usbd_class_data *const c_data)
{
	struct dap_func_data *data = usbd_class_get_private(c_data);
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	struct dap_func_desc *desc = data->desc;

	if (usbd_bus_speed(uds_ctx) == USBD_SPEED_HS) {
		return &desc->if0_hs_in_ep;
	}

	return &desc->if0_in_ep;
}

static uint16_t dap_func_packet_size(struct usbd_context *uds_ctx)
{
	if (USBD_SUPPORTS_HIGH_SPEED && usbd_bus_speed(uds_ctx) == USBD_SPEED_HS) {
		return 512U;
	}

	return CONFIG_CMSIS_DAP_USB_FS_PACKET_SIZE;
}

static int dap_func_queue_out(struct usbd_class_data *const c_data, struct net_buf *buf)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	struct udc_buf_info *bi = udc_get_buf_info(buf);
	int ret;

	net_buf_reset(buf);
	buf->size = dap_func_packet_size(uds_ctx);
	memset(bi, 0, sizeof(*bi));
	bi->ep = dap_func_get_bulk_out(c_data);
	ret = usbd_ep_enqueue(c_data, buf);
	if (ret != 0) {
		LOG_ERR("Failed to enqueue buffer for ep 0x%02x: %d", bi->ep, ret);
		usbd_ep_buf_free(uds_ctx, buf);
	}

	return ret;
}

static int dap_func_request_handler(struct usbd_class_data *c_data,
				  struct net_buf *buf, int err)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	struct dap_func_data *data = usbd_class_get_private(c_data);
	struct udc_buf_info *bi = udc_get_buf_info(buf);

	LOG_DBG("Transfer finished %p -> ep 0x%02x, len %u, err %d",
		(void *)c_data, bi->ep, buf->len, err);

	if (!atomic_test_bit(&data->state, SAMPLE_FUNCTION_ENABLED)) {
		usbd_ep_buf_free(uds_ctx, buf);
		return 0;
	}

	if (err == 0 && USB_EP_DIR_IS_OUT(bi->ep) && buf->len != 0U) {
		const struct usb_ep_descriptor *ep = dap_func_get_bulk_in(c_data);
		size_t len = dap_link_execute_cmd(data->dap_link_ctx,
						   buf->data, response_buf);

		net_buf_reset(buf);
		LOG_DBG("response length %u, starting with [0x%02X, 0x%02X]",
			len, response_buf[0], response_buf[1]);
		net_buf_add_mem(buf, response_buf, MIN(len, net_buf_tailroom(buf)));
		memset(bi, 0, sizeof(*bi));
		bi->ep = ep->bEndpointAddress;

		if (buf->len != 0U && buf->len < buf->size &&
		    buf->len % sys_le16_to_cpu(ep->wMaxPacketSize) == 0U) {
			udc_ep_buf_set_zlp(buf);
		}

		int ret = usbd_ep_enqueue(c_data, buf);

		if (ret == 0) {
			return 0;
		}

		LOG_ERR("Failed to enqueue buffer for ep 0x%02x: %d", bi->ep, ret);
	}

	return dap_func_queue_out(c_data, buf);
}

static const void *dap_func_get_desc(struct usbd_class_data *const c_data,
				     const enum usbd_speed speed)
{
	struct dap_func_data *data = usbd_class_get_private(c_data);

	if (speed == USBD_SPEED_HS) {
		return data->hs_desc;
	}

	return data->fs_desc;
}

static void dap_func_enable(struct usbd_class_data *const c_data)
{
	struct dap_func_data *data = usbd_class_get_private(c_data);
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);

	LOG_INF("Configuration enabled");

	if (atomic_test_and_set_bit(&data->state, SAMPLE_FUNCTION_ENABLED)) {
		return;
	}

	dap_link_set_pkt_size(data->dap_link_ctx, dap_func_packet_size(uds_ctx));

	/* Each buffer stays with its command from USB OUT through USB IN. */
	for (size_t i = 0; i < CONFIG_CMSIS_DAP_PACKET_COUNT; i++) {
		struct net_buf *buf = net_buf_alloc_fixed(&dap_func_pool, K_NO_WAIT);

		if (buf == NULL) {
			/* Buffers awaiting completion can be requeued by the request handler. */
			break;
		}

		if (dap_func_queue_out(c_data, buf) != 0) {
			break;
		}
	}
}

static void dap_func_disable(struct usbd_class_data *const c_data)
{
	struct dap_func_data *data = usbd_class_get_private(c_data);

	atomic_clear_bit(&data->state, SAMPLE_FUNCTION_ENABLED);
	LOG_INF("Configuration disabled");
}

static int dap_func_init(struct usbd_class_data *c_data)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	struct dap_func_data *data = usbd_class_get_private(c_data);
	struct dap_func_desc *desc = data->desc;

	if (data->dap_link_ctx == NULL) {
		LOG_ERR("No DAP Link context provided");
		return -EIO;
	}

	LOG_DBG("Init class instance %p", (void *)c_data);

	if (usbd_add_descriptor(uds_ctx, data->iface_str_desc_nd)) {
		LOG_ERR("Failed to add interface string descriptor");
	} else {
		desc->if0.iInterface = usbd_str_desc_get_idx(data->iface_str_desc_nd);
	}

	return 0;
}

static const struct usbd_class_api dap_func_api = {
	.request = dap_func_request_handler,
	.get_desc = dap_func_get_desc,
	.enable = dap_func_enable,
	.disable = dap_func_disable,
	.init = dap_func_init,
};

#define DAP_FUNC_DESCRIPTOR_DEFINE(n, _)					\
static struct dap_func_desc dap_func_desc_##n = {				\
	/* Interface descriptor 0 */						\
	.if0 = {								\
		.bLength = sizeof(struct usb_if_descriptor),			\
		.bDescriptorType = USB_DESC_INTERFACE,				\
		.bInterfaceNumber = 0,						\
		.bAlternateSetting = 0,						\
		.bNumEndpoints = 2,						\
		.bInterfaceClass = USB_BCC_VENDOR,				\
		.bInterfaceSubClass = 0,					\
		.bInterfaceProtocol = 0,					\
		.iInterface = 0,						\
	},									\
										\
	/* Endpoint OUT */							\
	.if0_out_ep = {								\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = 0x01,					\
		.bmAttributes = USB_EP_TYPE_BULK,				\
		.wMaxPacketSize = sys_cpu_to_le16(64U),				\
		.bInterval = 0x00,						\
	},									\
										\
	/* Endpoint IN */							\
	.if0_in_ep = {								\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = 0x81,					\
		.bmAttributes = USB_EP_TYPE_BULK,				\
		.wMaxPacketSize = sys_cpu_to_le16(64U),				\
		.bInterval = 0x00,						\
	},									\
										\
	/* High-speed Endpoint OUT */						\
	.if0_hs_out_ep = {							\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = 0x01,					\
		.bmAttributes = USB_EP_TYPE_BULK,				\
		.wMaxPacketSize = sys_cpu_to_le16(512),				\
		.bInterval = 0x00,						\
	},									\
										\
	/* High-speed Endpoint IN */						\
	.if0_hs_in_ep = {							\
		.bLength = sizeof(struct usb_ep_descriptor),			\
		.bDescriptorType = USB_DESC_ENDPOINT,				\
		.bEndpointAddress = 0x81,					\
		.bmAttributes = USB_EP_TYPE_BULK,				\
		.wMaxPacketSize = sys_cpu_to_le16(512),				\
		.bInterval = 0x00,						\
	},									\
										\
	/* Termination descriptor */						\
	.nil_desc = {								\
		.bLength = 0,							\
		.bDescriptorType = 0,						\
	},									\
};										\
										\
const static struct usb_desc_header *const dap_func_fs_desc_##n[] = {		\
	(struct usb_desc_header *) &dap_func_desc_##n.if0,			\
	(struct usb_desc_header *) &dap_func_desc_##n.if0_out_ep,		\
	(struct usb_desc_header *) &dap_func_desc_##n.if0_in_ep,		\
	(struct usb_desc_header *) &dap_func_desc_##n.nil_desc,			\
};										\
										\
const static struct usb_desc_header *const dap_func_hs_desc_##n[] = {		\
	(struct usb_desc_header *) &dap_func_desc_##n.if0,			\
	(struct usb_desc_header *) &dap_func_desc_##n.if0_hs_out_ep,		\
	(struct usb_desc_header *) &dap_func_desc_##n.if0_hs_in_ep,		\
	(struct usb_desc_header *) &dap_func_desc_##n.nil_desc,			\
};


#define DAP_FUNC_FUNCTION_DATA_DEFINE(n, _)					\
	USBD_DESC_STRING_DEFINE(iface_str_desc_nd_##n,				\
				"CMSIS-DAP v2",					\
				USBD_DUT_STRING_INTERFACE);			\
										\
	static struct dap_func_data dap_func_data_##n = {			\
		.desc = &dap_func_desc_##n,					\
		.fs_desc = dap_func_fs_desc_##n,				\
		.hs_desc = dap_func_hs_desc_##n,				\
		.iface_str_desc_nd = &iface_str_desc_nd_##n,			\
	};									\
										\
	USBD_DEFINE_CLASS(dap_func_##n, &dap_func_api, &dap_func_data_##n, NULL);

LISTIFY(1, DAP_FUNC_DESCRIPTOR_DEFINE, ())
LISTIFY(1, DAP_FUNC_FUNCTION_DATA_DEFINE, ())

int dap_link_backend_usb_init(struct dap_link_context *const dap_link_ctx)
{
	struct usbd_class_data *const c_data = &dap_func_0;
	struct dap_func_data *data = usbd_class_get_private(c_data);

	if (atomic_test_bit(&data->state, SAMPLE_FUNCTION_ENABLED)) {
		return -EALREADY;
	}

	data->dap_link_ctx = dap_link_ctx;

	return 0;
}
