/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "usbh_device.h"
#include "usbh_xfer_lifetime.h"

int usbh_xfer_enqueue(const struct usb_device *udev, struct uhc_transfer *const xfer)
{
	return usbh_xfer_submit(udev, xfer, false);
}

int usbh_xfer_enqueue_outer_held(const struct usb_device *udev, struct uhc_transfer *const xfer)
{
	return usbh_xfer_submit(udev, xfer, true);
}
