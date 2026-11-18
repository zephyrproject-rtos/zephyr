/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_USBH_DEVICE_LIFECYCLE_H
#define ZEPHYR_SUBSYS_USBH_DEVICE_LIFECYCLE_H

#include <stdbool.h>

#include <zephyr/drivers/usb/uhc.h>

/** @brief Device is in disconnect teardown; new I/O must be rejected. */
#define USBH_DEV_LC_DISCONNECTING 0U
/**
 * @brief Device entered final destructive teardown; not externally accessible.
 *
 * Set before address/HCD/config/slab release. Only internal teardown may
 * touch the object until the slab slot is freed.
 */
#define USBH_DEV_LC_REMOVED       1U

void usbh_device_lifecycle_init(struct usb_device *udev);
bool usbh_device_accepts_io(const struct usb_device *udev, int *err_out);
bool usbh_device_lifecycle_begin_disconnect(struct usb_device *udev);
void usbh_device_lifecycle_mark_removed(struct usb_device *udev);

#endif /* ZEPHYR_SUBSYS_USBH_DEVICE_LIFECYCLE_H */
