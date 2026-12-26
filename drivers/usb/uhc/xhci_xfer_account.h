/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure xHCI transfer-event length accounting (unit-testable).
 */

#ifndef ZEPHYR_USB_XHCI_XFER_ACCOUNT_H
#define ZEPHYR_USB_XHCI_XFER_ACCOUNT_H

#include <stdint.h>

#include "xhci_hw.h"

/**
 * Decode bytes transferred from an xHCI Transfer Event length field.
 *
 * Per xHCI Rev 1.2c §6.4.2.1 / §4.11.2.2, the Event TRB Length field is the
 * residual (bytes not transferred). Verified on VCK190 without inverted residual.
 */
static inline uint32_t xhci_in_bytes_from_event(uint32_t buf_len, uint32_t lenfield, uint32_t cc)
{
	(void)cc;

	if (buf_len > lenfield) {
		return buf_len - lenfield;
	}

	return 0U;
}

#endif /* ZEPHYR_USB_XHCI_XFER_ACCOUNT_H */
