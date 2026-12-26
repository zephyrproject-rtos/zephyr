/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef SUBSYS_USB_HOST_USBH_MSC_BOT_IFACE_H_
#define SUBSYS_USB_HOST_USBH_MSC_BOT_IFACE_H_

#include <stdatomic.h>
#include <stdint.h>

#include <zephyr/kernel.h>

struct usb_device;
struct uhc_transfer;
struct usbh_msc_iface;

/**
 * Bulk-Only transport state for one USB MSC interface (all LUNs share this).
 */
struct usbh_msc_bot_iface {
	bool in_use;
	struct usb_device *udev;
	uint8_t iface_num;
	struct k_mutex cmd_lock;
	atomic_t dying;
	uint32_t tag;
	/** Valid only while cmd_lock is held during usbh_msc_bot_issue(). */
	uint32_t cmd_timeout_ms;
	struct k_spinlock active_lock;
	struct uhc_transfer *active_xfer;
};

struct usbh_msc_bot_iface *usbh_msc_bot_iface_get(struct usb_device *udev, uint8_t iface_num);

void usbh_msc_bot_iface_seed(struct usbh_msc_bot_iface *iface);

void usbh_msc_bot_iface_mark_dying(struct usb_device *udev, uint8_t iface_num);

/**
 * Wait until no BOT command is active on this interface (cmd_lock available).
 */
void usbh_msc_bot_iface_quiesce(struct usb_device *udev, uint8_t iface_num);

/**
 * Wait until the current BOT command (if any) finishes on this interface.
 * Does not set @c dying; safe when other LUNs on the same interface stay up.
 */
void usbh_msc_bot_iface_wait_cmd_idle(struct usb_device *udev, uint8_t iface_num);

void usbh_msc_bot_iface_release_device(struct usb_device *udev);

void usbh_msc_bot_iface_track_xfer(struct usbh_msc_bot_iface *iface, struct uhc_transfer *xfer);

void usbh_msc_bot_iface_untrack_xfer(struct usbh_msc_bot_iface *iface,
				     const struct uhc_transfer *xfer);

void usbh_msc_bot_iface_cancel_inflight(struct usbh_msc_bot_iface *iface);

#endif /* SUBSYS_USB_HOST_USBH_MSC_BOT_IFACE_H_ */
