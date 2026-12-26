/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * xHCI platform quirks (xhci_hcd.quirks / xhci-plat devicetree properties).
 */

#ifndef ZEPHYR_USB_XHCI_PLAT_H
#define ZEPHYR_USB_XHCI_PLAT_H

#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>

/*
 * Platform quirks placeholder (see drivers/usb/uhc/XHCI_QUIRKS.rst).
 * quirks is zero until a Devicetree-backed flag is defined.
 */

struct xhci_plat_config {
	uint32_t quirks;
};

/** Populate struct xhci_plat_config from snps,dwc3 instance @a n. */
#define XHCI_PLAT_CONFIG_INIT(n)                                                                   \
	{                                                                                          \
		.quirks = 0U,                                                                      \
	}

#endif /* ZEPHYR_USB_XHCI_PLAT_H */
