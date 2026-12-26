/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/usb/usb_hub.h>
#include <zephyr/usb/usb_ch9.h>

void usbh_header_include_hub_then_ch9(void)
{
	ARG_UNUSED(USB_HUB_CLASS_CODE);
}
