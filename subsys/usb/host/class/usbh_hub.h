/*
 * Copyright 2025 - 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _USBH_HUB_H_
#define _USBH_HUB_H_

#include <zephyr/sys/slist.h>
#include "usbh_ch11.h"

#define USBH_HUB_INT_BUFFER_SIZE 8

enum usbh_hub_state {
	HUB_STATE_INIT,
	HUB_STATE_OPERATIONAL,
	HUB_STATE_ERROR,
};

struct usb_hub_port {
	struct usb_device *udev;
	struct usbh_hub_data *hub;
	enum usbh_port_state state;
	uint8_t reset_count;
	uint8_t num;
	bool enum_pending;
};

struct usbh_hub_data {
	struct usbh_context *uhs_ctx;
	struct usb_device *udev;
	struct usb_hub_port port_list[7];
	const struct usb_ep_descriptor *int_ep;
	struct uhc_transfer *interrupt_transfer;
	struct k_work hub_work;
	struct k_work_delayable irq_restart_work;
	struct k_mutex lock;
	union {
		struct usb_hub_descriptor hub_desc;
		uint8_t hub_desc_buf[USB_HUB_DESC_BUF_SIZE];
	};
	struct usb_hub_status status;
	uint8_t int_buffer[USBH_HUB_INT_BUFFER_SIZE];
	enum usbh_hub_state state;
	uint8_t port_count;
	bool connected;
};

/** Clear parent hub port child pointer when the device is torn down out-of-band. */
void usbh_hub_orphan_port_child(struct usb_device *child);

/** Poll hub @a port (GET_PORT_STATUS) and run normal connect/disconnect logic. */
void usbh_hub_force_port_scan(struct usb_device *hub, uint8_t port);

#endif /* _USBH_HUB_H_ */
