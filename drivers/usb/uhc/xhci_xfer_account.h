/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure xHCI transfer-event length accounting (unit-testable).
 */

#ifndef ZEPHYR_USB_XHCI_XFER_ACCOUNT_H
#define ZEPHYR_USB_XHCI_XFER_ACCOUNT_H

#include <stdbool.h>
#include <stdint.h>

#include "xhci_hw.h"

static inline uint32_t xhci_in_bytes_from_event(uint32_t buf_len, uint32_t lenfield, uint32_t cc,
						bool residual_inverted)
{
	uint32_t got;

	if (buf_len > lenfield) {
		got = buf_len - lenfield;
	} else {
		got = 0U;
	}

	/*
	 * Normal xHCI: lenfield is bytes not transferred (residual).
	 * Versal integrated DWC3+xHCI may report residual == TD length on full IN success.
	 */
	if (residual_inverted && (cc == XHCI_COMP_SUCCESS || cc == XHCI_COMP_SHORT_PACKET) &&
	    got == 0U && lenfield > 0U && lenfield == buf_len) {
		got = lenfield;
	}

	return got;
}

#endif /* ZEPHYR_USB_XHCI_XFER_ACCOUNT_H */
