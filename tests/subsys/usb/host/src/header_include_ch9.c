/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/usb/usb_ch9.h>

void usbh_header_include_ch9_only(void)
{
	(void)USB_DESC_CONFIGURATION;
}
