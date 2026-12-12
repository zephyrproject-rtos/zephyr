/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Bulk DMA staging size limits (shared by driver and unit tests).
 */

#ifndef ZEPHYR_USB_XHCI_STAGING_LIMITS_H
#define ZEPHYR_USB_XHCI_STAGING_LIMITS_H

#include <stdbool.h>
#include <stdint.h>

/** Per-DCI bulk IN bounce buffer when len > 64 and staging is required. */
#define UHC_DWC3_BULK_IN_DATABUF_SZ 512U

/** Per-DCI bulk IN small bounce buffer (len <= 64). */
#define UHC_DWC3_BULK_IN_SMALLBUF_SZ 64U

static inline bool xhci_bulk_in_staging_fits(uint32_t len)
{
	return len <= UHC_DWC3_BULK_IN_DATABUF_SZ;
}

#endif /* ZEPHYR_USB_XHCI_STAGING_LIMITS_H */
