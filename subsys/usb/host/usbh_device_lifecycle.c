/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include "usbh_device_lifecycle.h"

void usbh_device_lifecycle_init(struct usb_device *udev)
{
	atomic_set(&udev->lifecycle, 0);
}

static bool lifecycle_has(const struct usb_device *udev, unsigned int bit)
{
	return (atomic_get(&udev->lifecycle) & BIT(bit)) != 0U;
}

bool usbh_device_accepts_io(const struct usb_device *udev, int *err_out)
{
	int err = 0;

	if (udev == NULL) {
		err = -EINVAL;
		goto out;
	}

	if (lifecycle_has(udev, USBH_DEV_LC_REMOVED)) {
		err = -ENODEV;
		goto out;
	}

	if (lifecycle_has(udev, USBH_DEV_LC_DISCONNECTING)) {
		err = -ESHUTDOWN;
		goto out;
	}

out:
	if (err_out != NULL) {
		*err_out = err;
	}

	return err == 0;
}

bool usbh_device_lifecycle_begin_disconnect(struct usb_device *udev)
{
	return atomic_test_and_set_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING) == 0;
}

void usbh_device_lifecycle_mark_removed(struct usb_device *udev)
{
	atomic_set_bit(&udev->lifecycle, USBH_DEV_LC_REMOVED);
}
