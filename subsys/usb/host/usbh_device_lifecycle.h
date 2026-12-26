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

/**
 * @brief Initialise lifecycle fields on a newly allocated usb_device.
 */
void usbh_device_lifecycle_init(struct usb_device *udev);

/**
 * @brief Whether new I/O may start on @p udev.
 *
 * @param err_out Optional; set to -ENODEV if removed, -ESHUTDOWN if disconnecting.
 */
bool usbh_device_accepts_io(const struct usb_device *udev, int *err_out);

/**
 * @brief Acquire one active operation reference on @p udev.
 */
int usbh_device_op_get(struct usb_device *udev);

/**
 * @brief Release an active operation reference on @p udev.
 */
void usbh_device_op_put(struct usb_device *udev);

/**
 * @brief Begin disconnect; returns false if disconnect already started or device removed.
 *
 * Call with host lock held.
 */
bool usbh_device_lifecycle_begin_disconnect(struct usb_device *udev);

/**
 * @brief Block until active_ops drops to zero (may not hold host/ch9 locks).
 */
void usbh_device_lifecycle_wait_drained(struct usb_device *udev);

/**
 * @brief Mark device removed after drain and before HCD/slab release.
 */
void usbh_device_lifecycle_mark_removed(struct usb_device *udev);

#endif /* ZEPHYR_SUBSYS_USBH_DEVICE_LIFECYCLE_H */
