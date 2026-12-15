/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/logging/log.h>

#include "vendor_device.h"
#include "vendor_host.h"
#include "vendor_protocol.h"

LOG_MODULE_REGISTER(vendor_device, LOG_LEVEL_INF);

USBD_DEVICE_DEFINE(vendor_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), VENDOR_VID, VENDOR_PID);
USBD_DESC_LANG_DEFINE(lang_desc);
USBD_DESC_MANUFACTURER_DEFINE(mfr_desc, "Zephyr Vendor Sensor");
USBD_DESC_PRODUCT_DEFINE(product_desc, "Zephyr Vendor");
USBD_CONFIGURATION_DEFINE(vendor_cfg, 0, 100, NULL);

static int vendor_usbd_init(struct usbd_class_data *const c_data)
{
	return 0;
}

#define VENDOR_IN_EPT_ADDR            (0x81)
#define VENDOR_OUT_EPT_ADDR           (0x1)
#define VENDOR_INTERRUPT_IN_EPT_ADDR  (0x82)
#define VENDOR_INTERRUPT_OUT_EPT_ADDR (0x2)
#define VENDOR_EPT_DATA_SIZE          (64)

/* Interface descriptor */
struct usb_if_descriptor if_desc = {
	.bLength = sizeof(struct usb_if_descriptor),
	.bDescriptorType = USB_DESC_INTERFACE,
	.bInterfaceNumber = 0,
	.bAlternateSetting = 0,
	.bNumEndpoints = 4,
	.bInterfaceClass = USB_BCC_VENDOR,
	.bInterfaceSubClass = 0xFF,
	.bInterfaceProtocol = 0xFF,
	.iInterface = 0,
};

/* Bulk IN endpoint */
struct usb_ep_descriptor in_ept = {
	.bLength = sizeof(struct usb_ep_descriptor),
	.bDescriptorType = USB_DESC_ENDPOINT,
	.bEndpointAddress = VENDOR_IN_EPT_ADDR,
	.bmAttributes = USB_EP_TYPE_BULK,
	.wMaxPacketSize = sys_cpu_to_le16(VENDOR_EPT_DATA_SIZE),
	.bInterval = 0,
};

/* Bulk OUT endpoint */
struct usb_ep_descriptor out_ept = {
	.bLength = sizeof(struct usb_ep_descriptor),
	.bDescriptorType = USB_DESC_ENDPOINT,
	.bEndpointAddress = VENDOR_OUT_EPT_ADDR,
	.bmAttributes = USB_EP_TYPE_BULK,
	.wMaxPacketSize = sys_cpu_to_le16(VENDOR_EPT_DATA_SIZE),
	.bInterval = 0,
};

/* Interrupt IN endpoint */
struct usb_ep_descriptor interrupt_in_ept = {
	.bLength = sizeof(struct usb_ep_descriptor),
	.bDescriptorType = USB_DESC_ENDPOINT,
	.bEndpointAddress = VENDOR_INTERRUPT_IN_EPT_ADDR,
	.bmAttributes = USB_EP_TYPE_INTERRUPT,
	.wMaxPacketSize = sys_cpu_to_le16(VENDOR_EPT_DATA_SIZE),
	.bInterval = 10,
};

/* Interrupt OUT endpoint */
struct usb_ep_descriptor interrupt_out_ept = {
	.bLength = sizeof(struct usb_ep_descriptor),
	.bDescriptorType = USB_DESC_ENDPOINT,
	.bEndpointAddress = VENDOR_INTERRUPT_OUT_EPT_ADDR,
	.bmAttributes = USB_EP_TYPE_INTERRUPT,
	.wMaxPacketSize = sys_cpu_to_le16(VENDOR_EPT_DATA_SIZE),
	.bInterval = 10,
};

struct vendor_device_desc {
	struct usb_if_descriptor *if_desc;
	struct usb_ep_descriptor *in_ept;
	struct usb_ep_descriptor *out_ept;
	struct usb_ep_descriptor *interrupt_in_ept;
	struct usb_ep_descriptor *interrupt_out_ept;
	struct usb_desc_header *sentinel;
} __packed;

struct vendor_device_desc vendor_desc = {
	.if_desc = &if_desc,
	.in_ept = &in_ept,
	.out_ept = &out_ept,
	.interrupt_in_ept = &interrupt_in_ept,
	.interrupt_out_ept = &interrupt_out_ept,
	.sentinel = NULL,
};

/*
 * Device-side state.
 * measurement_started is set when the host sends START_MEASUREMENT via
 * Interrupt OUT.  sample_counter is incremented on every READ_DATA response.
 */
static bool measurement_started;
static uint32_t sample_counter;

/* Bulk IN response buffer, populated by the Bulk OUT handler */
static uint8_t bulk_in_buf[sizeof(struct vendor_response)];
static size_t bulk_in_len;

/* Interrupt IN event buffer, populated by the Interrupt OUT handler */
static uint8_t intr_in_buf[sizeof(struct vendor_event)];

static K_SEM_DEFINE(device_bulk_out_done_sem, 0, 1);
static int device_bulk_out_submit_err;
static K_SEM_DEFINE(device_intr_out_done_sem, 0, 1);
static int device_intr_out_submit_err;

/* ------------------------------------------------------------------ */
/*  Internal submit helpers                                            */
/* ------------------------------------------------------------------ */

static int vendor_usbd_submit_bulk_in(struct usbd_class_data *const c_data)
{
	struct net_buf *buf;
	int ret;

	buf = usbd_ep_buf_alloc(c_data, in_ept.bEndpointAddress, VENDOR_EPT_DATA_SIZE);
	if (buf == NULL) {
		return -ENOMEM;
	}

	net_buf_add_mem(buf, bulk_in_buf, MIN(bulk_in_len, net_buf_tailroom(buf)));
	ret = usbd_ep_enqueue(c_data, buf);
	if (ret != 0) {
		(void)usbd_ep_buf_free(usbd_class_get_ctx(c_data), buf);
	}
	return ret;
}

static int vendor_usbd_submit_bulk_out(struct usbd_class_data *const c_data)
{
	struct net_buf *buf;
	int ret;

	buf = usbd_ep_buf_alloc(c_data, out_ept.bEndpointAddress, VENDOR_EPT_DATA_SIZE);
	if (buf == NULL) {
		return -ENOMEM;
	}

	ret = usbd_ep_enqueue(c_data, buf);
	if (ret != 0) {
		(void)usbd_ep_buf_free(usbd_class_get_ctx(c_data), buf);
	}
	return ret;
}

static int vendor_usbd_submit_interrupt_in(struct usbd_class_data *const c_data)
{
	struct net_buf *buf;
	int ret;

	buf = usbd_ep_buf_alloc(c_data, interrupt_in_ept.bEndpointAddress, VENDOR_EPT_DATA_SIZE);
	if (buf == NULL) {
		return -ENOMEM;
	}

	net_buf_add_mem(buf, intr_in_buf, MIN(sizeof(intr_in_buf), net_buf_tailroom(buf)));
	ret = usbd_ep_enqueue(c_data, buf);
	if (ret != 0) {
		(void)usbd_ep_buf_free(usbd_class_get_ctx(c_data), buf);
	}
	return ret;
}

static int vendor_usbd_submit_interrupt_out(struct usbd_class_data *const c_data)
{
	struct net_buf *buf;
	int ret;

	buf = usbd_ep_buf_alloc(c_data, interrupt_out_ept.bEndpointAddress, VENDOR_EPT_DATA_SIZE);
	if (buf == NULL) {
		return -ENOMEM;
	}

	ret = usbd_ep_enqueue(c_data, buf);
	if (ret != 0) {
		(void)usbd_ep_buf_free(usbd_class_get_ctx(c_data), buf);
	}
	return ret;
}

/* ------------------------------------------------------------------ */
/*  Bulk OUT command dispatch                                          */
/* ------------------------------------------------------------------ */

static void vendor_handle_bulk_out(struct usbd_class_data *const c_data, const uint8_t *data,
				   size_t len)
{
	const struct vendor_command *cmd;
	struct vendor_response *rsp = (struct vendor_response *)bulk_in_buf;

	memset(bulk_in_buf, 0, sizeof(bulk_in_buf));
	bulk_in_len = sizeof(struct vendor_response);

	if (len < sizeof(struct vendor_command)) {
		LOG_WRN("Bulk OUT too short: %zu bytes", len);
		rsp->command_id = 0;
		rsp->status = VENDOR_STATUS_INVALID_COMMAND;
		rsp->payload_length = 0;
		rsp->reserved = 0;
		goto enqueue;
	}

	cmd = (const struct vendor_command *)data;

	if (cmd->payload_length > len - sizeof(*cmd)) {
		LOG_WRN("Bulk OUT payload too short: declared %u, received %zu",
			cmd->payload_length, len - sizeof(*cmd));
		rsp->command_id = cmd->id;
		rsp->status = VENDOR_STATUS_INVALID_COMMAND;
		rsp->payload_length = 0;
		rsp->reserved = 0;
		goto enqueue;
	}

	rsp->command_id = cmd->id;
	rsp->reserved = 0;

	switch (cmd->id) {
	case VENDOR_CMD_GET_DEVICE_INFO: {
		struct vendor_device_info *info = (struct vendor_device_info *)rsp->payload;

		info->protocol_major = 1;
		info->protocol_minor = 0;
		info->sensor_count = 1;
		info->capabilities = 0x01;

		rsp->status = VENDOR_STATUS_OK;
		rsp->payload_length = sizeof(struct vendor_device_info);
		LOG_INF("Device: GET_DEVICE_INFO processed");
		break;
	}

	case VENDOR_CMD_READ_DATA: {
		if (!measurement_started) {
			rsp->status = VENDOR_STATUS_NOT_READY;
			rsp->payload_length = 0;
			LOG_WRN("Device: READ_DATA rejected - measurement not started");
			break;
		}

		struct vendor_sensor_data *sensor = (struct vendor_sensor_data *)rsp->payload;

		sample_counter++;
		sensor->temperature_centi_c = (int16_t)sys_cpu_to_le16((uint16_t)2550);
		sensor->humidity_centi_percent = sys_cpu_to_le16(6000);
		sensor->sample_counter = sys_cpu_to_le32(sample_counter);

		rsp->status = VENDOR_STATUS_OK;
		rsp->payload_length = sizeof(struct vendor_sensor_data);
		LOG_INF("Device: READ_DATA processed, sample %u", sample_counter);
		break;
	}

	default:
		rsp->status = VENDOR_STATUS_INVALID_COMMAND;
		rsp->payload_length = 0;
		LOG_WRN("Device: unknown command 0x%02x", cmd->id);
		break;
	}

enqueue:
	device_bulk_out_submit_err = vendor_usbd_submit_bulk_in(c_data);
	if (device_bulk_out_submit_err != 0) {
		LOG_ERR("Failed to submit Bulk IN response (%d)", device_bulk_out_submit_err);
	}
	k_sem_give(&device_bulk_out_done_sem);
}

/* ------------------------------------------------------------------ */
/*  Interrupt OUT command dispatch                                     */
/* ------------------------------------------------------------------ */

static void vendor_handle_interrupt_out(struct usbd_class_data *const c_data, const uint8_t *data,
					size_t len)
{
	const struct vendor_command *cmd;
	struct vendor_event *evt = (struct vendor_event *)intr_in_buf;

	device_intr_out_submit_err = 0;
	memset(intr_in_buf, 0, sizeof(intr_in_buf));

	if (len < sizeof(struct vendor_command)) {
		LOG_WRN("Interrupt OUT too short: %zu bytes", len);
		device_intr_out_submit_err = -EINVAL;
		k_sem_give(&device_intr_out_done_sem);
		return;
	}

	cmd = (const struct vendor_command *)data;

	if (cmd->id == VENDOR_CMD_START_MEASUREMENT) {
		measurement_started = true;

		evt->id = VENDOR_EVENT_DATA_READY;
		evt->status = VENDOR_STATUS_OK;
		evt->sequence = sys_cpu_to_le16(1);

		device_intr_out_submit_err = vendor_usbd_submit_interrupt_in(c_data);
		if (device_intr_out_submit_err != 0) {
			LOG_ERR("Failed to submit DATA_READY event (%d)",
				device_intr_out_submit_err);
		} else {
			LOG_INF("Device: START_MEASUREMENT received, DATA_READY queued");
		}
	} else {
		device_intr_out_submit_err = -ENOTSUP;
		LOG_WRN("Device: unexpected Interrupt OUT command 0x%02x", cmd->id);
	}

	k_sem_give(&device_intr_out_done_sem);
}

/* ------------------------------------------------------------------ */
/*  USBD class callbacks                                               */
/* ------------------------------------------------------------------ */

static const void *vendor_usbd_get_desc(struct usbd_class_data *const c_data,
					const enum usbd_speed speed)
{
	return &vendor_desc;
}

static int vendor_usbd_request(struct usbd_class_data *const c_data, struct net_buf *buf, int err)
{
	struct udc_buf_info *bi = (struct udc_buf_info *)net_buf_user_data(buf);
	const uint8_t ep = bi->ep;
	int ret;

	if (ep == out_ept.bEndpointAddress) {
		if (err == 0) {
			vendor_handle_bulk_out(c_data, buf->data, buf->len);
		} else if (err != -ECONNABORTED) {
			LOG_WRN("Bulk OUT error: %d", err);
		}

		ret = usbd_ep_buf_free(usbd_class_get_ctx(c_data), buf);
		if (ret != 0) {
			LOG_ERR("Failed to free Bulk OUT buffer (%d)", ret);
			return ret;
		}

		if (err != -ECONNABORTED) {
			ret = vendor_usbd_submit_bulk_out(c_data);
			if (ret != 0) {
				LOG_ERR("Failed to re-arm Bulk OUT endpoint (%d)", ret);
			}
		}

		return 0;
	} else if (ep == interrupt_out_ept.bEndpointAddress) {
		if (err == 0) {
			vendor_handle_interrupt_out(c_data, buf->data, buf->len);
		} else if (err != -ECONNABORTED) {
			LOG_WRN("Interrupt OUT error: %d", err);
		}

		ret = usbd_ep_buf_free(usbd_class_get_ctx(c_data), buf);
		if (ret != 0) {
			LOG_ERR("Failed to free Interrupt OUT buffer (%d)", ret);
			return ret;
		}

		if (err != -ECONNABORTED) {
			ret = vendor_usbd_submit_interrupt_out(c_data);
			if (ret != 0) {
				LOG_ERR("Failed to re-arm Interrupt OUT endpoint (%d)", ret);
			}
		}

		return 0;
	}

	return usbd_ep_buf_free(usbd_class_get_ctx(c_data), buf);
}

static void vendor_usbd_enable(struct usbd_class_data *const c_data)
{
	measurement_started = false;
	sample_counter = 0;

	(void)vendor_usbd_submit_bulk_out(c_data);
	(void)vendor_usbd_submit_interrupt_out(c_data);
}

static const struct usbd_class_api vendor_usbd_api = {
	.init = vendor_usbd_init,
	.get_desc = vendor_usbd_get_desc,
	.request = vendor_usbd_request,
	.enable = vendor_usbd_enable,
};

USBD_DEFINE_CLASS(vendor_class_data, &vendor_usbd_api, NULL, NULL);

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

int vendor_device_enable(void)
{
	int ret;

	ret = usbd_add_descriptor(&vendor_usbd, &lang_desc);
	if (ret != 0) {
		return ret;
	}

	ret = usbd_device_set_bcd_usb(&vendor_usbd, USBD_SPEED_FS, 0x0200);
	if (ret != 0) {
		return ret;
	}

	ret = usbd_add_descriptor(&vendor_usbd, &mfr_desc);
	if (ret != 0) {
		return ret;
	}

	ret = usbd_add_descriptor(&vendor_usbd, &product_desc);
	if (ret != 0) {
		return ret;
	}

	ret = usbd_add_configuration(&vendor_usbd, USBD_SPEED_FS, &vendor_cfg);
	if (ret != 0) {
		return ret;
	}

	ret = usbd_register_class(&vendor_usbd, "vendor_class_data", USBD_SPEED_FS, 1);
	if (ret != 0) {
		return ret;
	}

	ret = usbd_device_set_code_triple(&vendor_usbd, USBD_SPEED_FS, 0, 0, 0);
	if (ret != 0) {
		return ret;
	}

	ret = usbd_init(&vendor_usbd);
	if (ret != 0) {
		return ret;
	}

	return usbd_enable(&vendor_usbd);
}

int vendor_device_disable(void)
{
	int ret;

	ret = usbd_disable(&vendor_usbd);
	if (ret != 0) {
		return ret;
	}

	return usbd_shutdown(&vendor_usbd);
}

int vendor_device_wait_bulk_out(k_timeout_t timeout)
{
	int ret;

	ret = k_sem_take(&device_bulk_out_done_sem, timeout);
	if (ret != 0) {
		return ret;
	}

	return device_bulk_out_submit_err;
}

int vendor_device_wait_interrupt_out(k_timeout_t timeout)
{
	int ret;

	ret = k_sem_take(&device_intr_out_done_sem, timeout);
	if (ret != 0) {
		return ret;
	}

	return device_intr_out_submit_err;
}
