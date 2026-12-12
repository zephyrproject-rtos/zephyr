/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * USB endpoint bInterval to xHCI endpoint-context Interval field.
 */

#ifndef ZEPHYR_USB_XHCI_EP_INTERVAL_H
#define ZEPHYR_USB_XHCI_EP_INTERVAL_H

#include <stdint.h>

#include <zephyr/drivers/usb/uhc.h>

#include "xhci_hw.h"

/** xHCI EP Context interval byte (before XHCI_EP_CTX_EP_INFO_INTERVAL shift). */
static inline uint8_t xhci_ep_context_interval_value(uint8_t b_interval,
						     enum usb_device_speed speed)
{
	uint8_t b = b_interval;

	if (b < 1U) {
		b = 1U;
	}

	switch (speed) {
	case USB_SPEED_SPEED_HS:
		if (b > 16U) {
			b = 16U;
		}
		return b;
	case USB_SPEED_SPEED_SS:
		/* xHCI 6.2.3.1: SS interrupt context Interval = bInterval - 1 (0..15). */
		if (b > 16U) {
			b = 16U;
		}
		return (uint8_t)(b - 1U);
	default:
		if (b > 255U) {
			b = 255U;
		}
		return b;
	}
}

static inline uint32_t xhci_int_ep_info_interval_field(const struct usb_ep_descriptor *epd,
						       enum usb_device_speed speed)
{
	return XHCI_EP_CTX_EP_INFO_INTERVAL(xhci_ep_context_interval_value(epd->bInterval, speed));
}

#endif /* ZEPHYR_USB_XHCI_EP_INTERVAL_H */
