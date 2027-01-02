/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * USB endpoint bInterval to xHCI endpoint-context Interval field.
 *
 * xHCI Endpoint Context Interval is an exponent over 125 us microframes
 * (service period = 2^Interval * 125 us). Encoding follows xHCI §6.2.3 and
 * USB bInterval semantics:
 *
 * - HS/SS interrupt: Interval = bInterval - 1 (bInterval is already an
 *   exponent over 125 us; clamp to 1..16 → Interval 0..15).
 * - FS/LS interrupt: bInterval is period in 1 ms frames → convert to
 *   microframes (×8) then take floor(log2): Interval = fls(8*bInterval)-1,
 *   clamped to [3,10] (1 ms .. 128 ms).
 */

#ifndef ZEPHYR_USB_XHCI_EP_INTERVAL_H
#define ZEPHYR_USB_XHCI_EP_INTERVAL_H

#include <stdint.h>

#include <zephyr/arch/common/ffs.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/sys/util.h>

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
	case USB_SPEED_SPEED_SS:
		/* Descriptor exponent over 125 us → context Interval = bInterval - 1. */
		if (b > 16U) {
			b = 16U;
		}
		return (uint8_t)(b - 1U);
	default: {
		/* FS/LS interrupt: bInterval is in 1 ms frames. */
		unsigned int interval;

		if (b > 255U) {
			b = 255U;
		}
		/* fls(8*b)-1 == floor(log2(8*b)); clamp to xHCI FS/LS INT range. */
		interval = find_msb_set((uint32_t)b * 8U) - 1U;
		return (uint8_t)CLAMP(interval, 3U, 10U);
	}
	}
}

static inline uint32_t xhci_int_ep_info_interval_field(const struct usb_ep_descriptor *epd,
						       enum usb_device_speed speed)
{
	return XHCI_EP_CTX_EP_INFO_INTERVAL(xhci_ep_context_interval_value(epd->bInterval, speed));
}

#endif /* ZEPHYR_USB_XHCI_EP_INTERVAL_H */
