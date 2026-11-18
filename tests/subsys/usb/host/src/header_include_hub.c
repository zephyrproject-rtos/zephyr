/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/usb/usb_hub.h>

void usbh_header_include_hub_only(void)
{
	(void)sizeof(struct usb_port_status);
}
