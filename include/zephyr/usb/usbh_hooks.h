/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief USB host application and class driver weak hooks
 *
 * The host core defines weak defaults in @c usbh_device.c. Applications or
 * class drivers provide strong definitions to observe device lifecycle events.
 * Only one strong override per hook is linked per image.
 *
 * @since 4.5
 */

#ifndef ZEPHYR_INCLUDE_USB_USBH_HOOKS_H_
#define ZEPHYR_INCLUDE_USB_USBH_HOOKS_H_

#include <stdint.h>

#include <zephyr/drivers/usb/uhc.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Weak hook to prefer a configuration descriptor during enumeration.
 *
 * Override from a class driver or application. Default accepts every descriptor.
 *
 * @param udev USB device being enumerated
 * @param cfg_desc Configuration descriptor candidate
 * @param len Length of @a cfg_desc in bytes
 *
 * @retval 0 Prefer this descriptor
 * @retval negative errno Reject and try other configurations if any
 */
int usbh_device_configuration_prefers(const struct usb_device *udev, const void *cfg_desc,
				      uint16_t len);

/**
 * @brief Weak hook after configuration completes (synchronous, thread context).
 *
 * Called after class probe for the device and outside the device mutex.
 * @a udev remains on the host device list until disconnect.
 *
 * @param udev USB device that completed configuration
 */
void usbh_device_configured_notify(struct usb_device *udev);

/**
 * @brief Weak hook before host class removal on disconnect (synchronous).
 *
 * Invoked during device teardown before class @c removed handlers.
 * Unmount application filesystems here while disk_access volumes are still
 * registered. @a udev is valid for the callback duration but is no longer on
 * the host @c udevs list.
 *
 * Runs synchronously in the disconnect thread; do not call @c usbh_device_disconnect()
 * or start new USB transfers from this hook. Avoid deadlocking against USB worker
 * threads (e.g. do not wait on shell threads holding application FS locks).
 *
 * @param udev USB device that is disconnecting
 */
void usbh_device_disconnecting_notify(struct usb_device *udev);

/**
 * @brief Weak hook after class removal and host I/O drain (synchronous).
 *
 * Called after class removal and @c usbh_device_lifecycle_wait_drained(),
 * immediately before the device object is freed. Do not start new USB or
 * disk I/O; @a udev storage is released on return.
 *
 * @param udev USB device that was removed from the host stack
 */
void usbh_device_removed_notify(struct usb_device *udev);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_USB_USBH_HOOKS_H_ */
