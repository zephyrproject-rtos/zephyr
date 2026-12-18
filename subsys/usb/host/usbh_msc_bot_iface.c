/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/usb/usbh_msc_bot.h>

#include "usbh_device.h"
#include "usbh_msc_bot_iface.h"

static struct usbh_msc_bot_iface bot_ifaces[CONFIG_USBH_MSC_BOT_IFACE_SLOTS];

static struct usbh_msc_bot_iface *bot_iface_find(struct usb_device *udev, uint8_t iface_num)
{
	for (size_t i = 0U; i < ARRAY_SIZE(bot_ifaces); i++) {
		struct usbh_msc_bot_iface *entry = &bot_ifaces[i];

		if (entry->in_use && entry->udev == udev && entry->iface_num == iface_num) {
			return entry;
		}
	}

	return NULL;
}

struct usbh_msc_bot_iface *usbh_msc_bot_iface_get(struct usb_device *udev, uint8_t iface_num)
{
	struct usbh_msc_bot_iface *entry;

	if (udev == NULL) {
		return NULL;
	}

	entry = bot_iface_find(udev, iface_num);
	if (entry != NULL) {
		return entry;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(bot_ifaces); i++) {
		entry = &bot_ifaces[i];

		if (!entry->in_use) {
			(void)memset(entry, 0, sizeof(*entry));
			k_mutex_init(&entry->cmd_lock);
			entry->in_use = true;
			entry->udev = udev;
			entry->iface_num = iface_num;
			entry->tag = USB_MSC_BOT_CBW_INQUIRY_TAG_LE;
			atomic_set(&entry->dying, 0);
			return entry;
		}
	}

	return NULL;
}

void usbh_msc_bot_iface_seed(struct usbh_msc_bot_iface *iface)
{
	if (iface == NULL) {
		return;
	}

	iface->tag = USB_MSC_BOT_CBW_INQUIRY_TAG_LE;
}

void usbh_msc_bot_iface_mark_dying(struct usb_device *udev, uint8_t iface_num)
{
	struct usbh_msc_bot_iface *iface = bot_iface_find(udev, iface_num);

	if (iface != NULL) {
		atomic_set(&iface->dying, 1);
	}
}

void usbh_msc_bot_iface_track_xfer(struct usbh_msc_bot_iface *iface, struct uhc_transfer *xfer)
{
	k_spinlock_key_t key;

	if (iface == NULL) {
		return;
	}

	key = k_spin_lock(&iface->active_lock);
	iface->active_xfer = xfer;
	k_spin_unlock(&iface->active_lock, key);
}

void usbh_msc_bot_iface_untrack_xfer(struct usbh_msc_bot_iface *iface,
				     const struct uhc_transfer *xfer)
{
	k_spinlock_key_t key;

	if (iface == NULL) {
		return;
	}

	key = k_spin_lock(&iface->active_lock);
	if (iface->active_xfer == xfer) {
		iface->active_xfer = NULL;
	}
	k_spin_unlock(&iface->active_lock, key);
}

void usbh_msc_bot_iface_cancel_inflight(struct usbh_msc_bot_iface *iface)
{
	struct uhc_transfer *xfer;
	k_spinlock_key_t key;

	if (iface == NULL || iface->udev == NULL) {
		return;
	}

	key = k_spin_lock(&iface->active_lock);
	xfer = iface->active_xfer;
	k_spin_unlock(&iface->active_lock, key);

	if (xfer != NULL) {
		(void)usbh_xfer_dequeue(iface->udev, xfer);
	}
}

void usbh_msc_bot_iface_quiesce(struct usb_device *udev, uint8_t iface_num)
{
	struct usbh_msc_bot_iface *iface = bot_iface_find(udev, iface_num);

	if (iface == NULL) {
		return;
	}

	atomic_set(&iface->dying, 1);
	usbh_msc_bot_iface_cancel_inflight(iface);
	usbh_msc_bot_iface_wait_cmd_idle(udev, iface_num);
}

void usbh_msc_bot_iface_wait_cmd_idle(struct usb_device *udev, uint8_t iface_num)
{
	struct usbh_msc_bot_iface *iface = bot_iface_find(udev, iface_num);

	if (iface == NULL) {
		return;
	}

	k_mutex_lock(&iface->cmd_lock, K_FOREVER);
	k_mutex_unlock(&iface->cmd_lock);
}

void usbh_msc_bot_iface_release_device(struct usb_device *udev)
{
	for (size_t i = 0U; i < ARRAY_SIZE(bot_ifaces); i++) {
		struct usbh_msc_bot_iface *entry = &bot_ifaces[i];

		if (entry->in_use && entry->udev == udev) {
			usbh_msc_bot_iface_quiesce(udev, entry->iface_num);
			entry->in_use = false;
			entry->udev = NULL;
			entry->active_xfer = NULL;
		}
	}
}
