/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Unified USB MSC LUN registry (transport → SCSI device → block volume)
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/scsi/scsi.h>
#include <zephyr/usb/usb_msc_disk.h>
#include <zephyr/usb/usb_msc_scsi.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/usbh_msc_transport_errno.h>

#include "../usbh_device.h"
#include "../usbh_msc_bot_iface.h"
#include "../usbh_msc_bot_transport.h"
#include "../usbh_msc_flow.h"
#include <zephyr/drivers/disk/scsi_disk_volume.h>

LOG_MODULE_REGISTER(usb_msc_lun, CONFIG_USBH_LOG_LEVEL);

#ifndef CONFIG_USBH_MSC_LUN_SLOTS
#error "CONFIG_USBH_MSC_LUN_SLOTS must be set when USBH_MSC is enabled"
#endif

static struct usb_msc_lun usb_msc_luns[CONFIG_USBH_MSC_LUN_SLOTS];

static struct usb_msc_lun *usb_msc_lun_find(struct usb_device *udev, uint8_t lun)
{
	if (udev == NULL) {
		return NULL;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(usb_msc_luns); i++) {
		struct usb_msc_lun *entry = &usb_msc_luns[i];

		if (entry->state != USB_MSC_LUN_FREE && entry->udev == udev && entry->lun == lun) {
			return entry;
		}
	}

	return NULL;
}

static struct usb_msc_lun *usb_msc_lun_find_sdev(struct scsi_device *sdev)
{
	if (sdev == NULL) {
		return NULL;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(usb_msc_luns); i++) {
		struct usb_msc_lun *entry = &usb_msc_luns[i];

		if (entry->state != USB_MSC_LUN_FREE && &entry->sdev == sdev) {
			return entry;
		}
	}

	return NULL;
}

static struct usb_msc_lun *usb_msc_lun_alloc(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(usb_msc_luns); i++) {
		struct usb_msc_lun *entry = &usb_msc_luns[i];

		if (entry->state == USB_MSC_LUN_FREE) {
			(void)memset(entry, 0, sizeof(*entry));
			entry->state = USB_MSC_LUN_BOUND;
			return entry;
		}
	}

	return NULL;
}

static void usb_msc_lun_release(struct usb_msc_lun *lun)
{
	if (lun == NULL || lun->state == USB_MSC_LUN_FREE) {
		return;
	}

	if (lun->state == USB_MSC_LUN_DISK) {
		return;
	}

	lun->state = USB_MSC_LUN_FREE;
	lun->udev = NULL;
	lun->uhc = NULL;
	(void)memset(&lun->msc, 0, sizeof(lun->msc));
	lun->lun = 0U;
	lun->disk_name[0] = '\0';
	lun->sdev.state = SCSI_DEV_REMOVED;
}

static int usb_msc_lun_bind(struct usb_msc_lun *lun, const struct device *uhc,
			    struct usb_device *udev, const struct usbh_msc_iface *msc,
			    uint8_t lun_id)
{
	if (lun == NULL || uhc == NULL || udev == NULL || msc == NULL) {
		return -EINVAL;
	}

	if (lun->state == USB_MSC_LUN_FREE) {
		lun->state = USB_MSC_LUN_BOUND;
	}

	if (scsi_device_init(&lun->sdev, uhc, &usb_msc_scsi_api, lun_id) != 0) {
		return -EINVAL;
	}

	lun->uhc = uhc;
	lun->udev = udev;
	lun->msc = *msc;
	lun->lun = lun_id;
	lun->sdev.state = SCSI_DEV_INIT;

	return 0;
}

static void usb_msc_lun_unbind(struct usb_msc_lun *lun)
{
	if (lun == NULL || lun->state == USB_MSC_LUN_FREE) {
		return;
	}

	if (lun->state == USB_MSC_LUN_DISK) {
		return;
	}

	usb_msc_lun_release(lun);
}

static int usb_msc_lun_finish_transport(struct usb_msc_lun *lun, int ret, const char *op)
{
	if (ret == USBH_MSC_TRANSPORT_ERR_CSW_PHASE_ERROR) {
		LOG_WRN("%s: CSW PHASE_ERR — BOT transport reset", op);
		if (lun->uhc != NULL) {
			usbh_msc_bot_transport_recover_after_err(lun->udev, lun->msc.iface_num,
								 lun->uhc);
		}
		return -EIO;
	}

	return ret;
}

static int usb_msc_scsi_exec(const struct device *dev, struct scsi_xfer *xfer)
{
	struct usb_msc_lun *lun;
	struct usbh_msc_bot_iface *bot;
	bool data_in;
	struct net_buf *in_data = NULL;
	int ret;

	if (dev == NULL || xfer == NULL) {
		return -EINVAL;
	}

	lun = usb_msc_lun_find_sdev(xfer->sdev);
	if (lun == NULL) {
		return -ENODEV;
	}

	if (lun->udev == NULL || lun->udev->state != USB_STATE_CONFIGURED) {
		lun->sdev.state = SCSI_DEV_REMOVED;
		return -ENOTCONN;
	}

	if (xfer->lun > lun->msc.max_lun) {
		return -EINVAL;
	}

	switch (xfer->dir) {
	case SCSI_DATA_READ:
		data_in = true;
		break;
	case SCSI_DATA_WRITE:
		data_in = false;
		break;
	case SCSI_DATA_NONE:
	default:
		data_in = false;
		break;
	}

	bot = usbh_msc_bot_iface_get(lun->udev, lun->msc.iface_num);
	if (bot == NULL) {
		return -ENOMEM;
	}

	k_mutex_lock(&bot->cmd_lock, K_FOREVER);
	if (atomic_get(&bot->dying) != 0) {
		k_mutex_unlock(&bot->cmd_lock);
		return -ENOTCONN;
	}

	ret = usbh_msc_bot_issue(bot, lun->udev, &lun->msc, xfer->lun, xfer->cdb, xfer->cdb_len,
				 data_in, xfer->data_len,
				 data_in ? NULL : (const uint8_t *)xfer->data, "SCSI",
				 data_in ? &in_data : NULL, lun->uhc, xfer->timeout_ms);
	k_mutex_unlock(&bot->cmd_lock);

	if ((ret == -EIO || ret == -ENODEV) && lun->udev != NULL && lun->udev->hub != NULL) {
		usbh_device_notify_bulk_transport_error(lun->udev);
	} else if ((ret == -EIO || ret == -ENODEV) && lun->udev != NULL &&
		   usbh_device_accepts_io(lun->udev, NULL)) {
		LOG_INF("MSC transport err %d — disconnect addr %u (hub port replug)", ret,
			lun->udev->addr);
		usbh_device_disconnect((struct usbh_context *)lun->udev->ctx, lun->udev);
	}

	if (ret == 0) {
		/*
		 * BOT may return success after a DATA-IN STALL when CSW is GOOD but no
		 * payload was received (actlen 0 / in_data NULL). That must not surface
		 * as SCSI GOOD with an unfilled initiator buffer. Short DATA-IN with
		 * len > 0 (e.g. REQUEST SENSE 28/32) remains valid.
		 */
		if (data_in && xfer->data_len > 0U && (in_data == NULL || in_data->len == 0U)) {
			if (in_data != NULL) {
				usbh_xfer_buf_free(lun->udev, in_data);
			}
			xfer->transport_error = -EIO;
			return -EIO;
		}

		xfer->status = SCSI_STATUS_GOOD;
		if (data_in && in_data != NULL && xfer->data != NULL) {
			if (in_data->len > xfer->data_len) {
				usbh_xfer_buf_free(lun->udev, in_data);
				xfer->transport_error = -EIO;
				return -EIO;
			}
			(void)memcpy(xfer->data, in_data->data, in_data->len);
			usbh_xfer_buf_free(lun->udev, in_data);
		}
		return 0;
	}

	if (in_data != NULL) {
		usbh_xfer_buf_free(lun->udev, in_data);
		in_data = NULL;
	}

	if (ret == USBH_MSC_TRANSPORT_ERR_CSW_COMMAND_FAILED) {
		xfer->status = SCSI_STATUS_CHECK_CONDITION;
		return 0;
	}

	ret = usb_msc_lun_finish_transport(lun, ret, "SCSI");
	xfer->transport_error = ret;

	return ret;
}

static int usb_msc_scsi_reset(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* SCSI mid-layer does not call transport reset; use BOT recovery per device. */
	return -ENOTSUP;
}

static int usb_msc_scsi_get_max_lun(const struct device *dev, uint8_t *max_lun)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(max_lun);

	return -ENOTSUP;
}

const struct scsi_driver_api usb_msc_scsi_api = {
	.exec = usb_msc_scsi_exec,
	.reset = usb_msc_scsi_reset,
	.get_max_lun = usb_msc_scsi_get_max_lun,
};

int usb_msc_scsi_bind(struct scsi_device *sdev, const struct device *uhc, struct usb_device *udev,
		      const struct usbh_msc_iface *msc, uint8_t lun)
{
	struct usb_msc_lun *entry = usb_msc_lun_find_sdev(sdev);

	if (entry == NULL) {
		return -EINVAL;
	}

	return usb_msc_lun_bind(entry, uhc, udev, msc, lun);
}

void usb_msc_scsi_unbind(struct scsi_device *sdev)
{
	struct usb_msc_lun *entry = usb_msc_lun_find_sdev(sdev);

	if (entry == NULL) {
		return;
	}

	usb_msc_lun_unbind(entry);
}

int usb_msc_scsi_with_lun(const struct device *uhc, struct usb_device *udev,
			  const struct usbh_msc_iface *msc, uint8_t lun, usb_msc_scsi_lun_fn fn,
			  void *ctx)
{
	struct usb_msc_lun *entry;
	const struct device *bind_uhc = uhc;
	bool temp = false;
	int ret;

	if (udev == NULL || msc == NULL || fn == NULL) {
		return -EINVAL;
	}

	entry = usb_msc_lun_find(udev, lun);
	if (entry != NULL && entry->msc.iface_num != msc->iface_num) {
		entry = NULL;
	}

	if (entry != NULL && bind_uhc == NULL) {
		bind_uhc = entry->uhc;
	}

	if (entry == NULL) {
		if (bind_uhc == NULL) {
			return -EINVAL;
		}

		entry = usb_msc_lun_alloc();
		if (entry == NULL) {
			return -ENOMEM;
		}

		ret = usb_msc_lun_bind(entry, bind_uhc, udev, msc, lun);
		if (ret != 0) {
			usb_msc_lun_release(entry);
			return ret;
		}
		temp = true;
	}

	ret = fn(&entry->sdev, ctx);
	if (temp) {
		usb_msc_lun_release(entry);
	}

	return ret;
}

#if IS_ENABLED(CONFIG_USBH_MSC_DISK)

int usb_msc_disk_format_volume_name(unsigned int vol_index, char *buf, size_t buflen)
{
	if (buf == NULL || buflen == 0U) {
		return -EINVAL;
	}

	if (vol_index == 0U) {
		return snprintk(buf, buflen, "%s", CONFIG_USBH_MSC_DISK_NAME);
	}

	return snprintk(buf, buflen, "%s%u", CONFIG_USBH_MSC_DISK_NAME, vol_index);
}

static bool usb_msc_disk_name_in_use(const char *name)
{
	if (name == NULL) {
		return false;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(usb_msc_luns); i++) {
		const struct usb_msc_lun *entry = &usb_msc_luns[i];

		if (entry->state == USB_MSC_LUN_DISK &&
		    strncmp(entry->disk_name, name, sizeof(entry->disk_name)) == 0) {
			return true;
		}
	}

	return false;
}

static int usb_msc_disk_assign_volume_name(struct usb_device *udev, uint8_t lun_id, char *buf,
					   size_t buflen)
{
	const struct usb_msc_lun *existing = usb_msc_lun_find(udev, lun_id);

	if (existing != NULL && existing->state == USB_MSC_LUN_DISK &&
	    existing->disk_name[0] != '\0') {
		return snprintk(buf, buflen, "%s", existing->disk_name);
	}

	for (unsigned int vol = 0U; vol < CONFIG_USBH_MSC_LUN_SLOTS; vol++) {
		char candidate[16];
		int len;

		len = usb_msc_disk_format_volume_name(vol, candidate, sizeof(candidate));
		if (len < 0 || len >= (int)sizeof(candidate)) {
			return -ENOSPC;
		}

		if (!usb_msc_disk_name_in_use(candidate)) {
			return snprintk(buf, buflen, "%s", candidate);
		}
	}

	return -ENOSPC;
}

static void usb_msc_disk_log_ready(const struct usb_msc_lun *lun, const char *disk_name)
{
	const uint64_t sectors = lun->sdev.block_count;
	const uint64_t mib = (sectors * lun->sdev.block_size) / (1024ULL * 1024ULL);

	LOG_INF("USB disk \"%s\" ready (~%llu MiB LUN%u)", disk_name, (unsigned long long)mib,
		lun->lun);
}

int usb_msc_disk_attach(struct usb_msc_lun *lun, const struct device *uhc, struct usb_device *udev,
			const struct usbh_msc_iface *msc, uint8_t lun_id, const char *disk_name)
{
	int ret;

	if (lun == NULL || uhc == NULL || udev == NULL || msc == NULL || disk_name == NULL) {
		return -EINVAL;
	}

	if (lun->state == USB_MSC_LUN_DISK) {
		return -EALREADY;
	}

	ret = usb_msc_lun_bind(lun, uhc, udev, msc, lun_id);
	if (ret != 0) {
		return ret;
	}

	ret = scsi_device_probe(&lun->sdev);
#if IS_ENABLED(CONFIG_USBH_MSC_PROBE_BOT_RESET)
	if (ret != 0 && lun->uhc != NULL && lun->udev != NULL) {
		LOG_WRN("usb_msc_disk: probe err=%d — BOT reset retry", ret);
		usbh_msc_bot_reset(lun->udev, lun->uhc);
		usbh_msc_bot_transport_session_seed(lun->udev, lun->msc.iface_num);
		ret = scsi_device_probe(&lun->sdev);
	}
#endif
	if (ret != 0) {
		usb_msc_lun_release(lun);
		return ret;
	}

	(void)strncpy(lun->disk_name, disk_name, sizeof(lun->disk_name) - 1U);
	lun->disk_name[sizeof(lun->disk_name) - 1U] = '\0';

	ret = scsi_disk_volume_register(&lun->sdev, lun->disk_name);
	if (ret != 0) {
		usb_msc_lun_release(lun);
		return ret;
	}

	lun->state = USB_MSC_LUN_DISK;
	usb_msc_disk_log_ready(lun, lun->disk_name);

	return 0;
}

void usb_msc_disk_detach(struct usb_msc_lun *lun)
{
	if (lun == NULL || lun->state == USB_MSC_LUN_FREE) {
		return;
	}

	if (lun->state == USB_MSC_LUN_DISK && lun->udev != NULL) {
		scsi_device_mark_removed(&lun->sdev);
		usbh_msc_bot_iface_wait_cmd_idle(lun->udev, lun->msc.iface_num);
	}

	(void)scsi_disk_volume_unregister(&lun->sdev);

	lun->state = USB_MSC_LUN_FREE;
	lun->udev = NULL;
	lun->uhc = NULL;
	(void)memset(&lun->msc, 0, sizeof(lun->msc));
	lun->lun = 0U;
	lun->disk_name[0] = '\0';
	lun->sdev.state = SCSI_DEV_REMOVED;
}

static void usb_msc_lun_drop_stale(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(usb_msc_luns); i++) {
		struct usb_msc_lun *entry = &usb_msc_luns[i];

		if (entry->state == USB_MSC_LUN_FREE || entry->udev == NULL) {
			continue;
		}

		if (usbh_device_still_connected(entry->udev)) {
			continue;
		}

		if (entry->state == USB_MSC_LUN_DISK) {
			usb_msc_disk_detach(entry);
		} else {
			usb_msc_lun_release(entry);
		}
	}
}

int usb_msc_disk_detach_udev(struct usb_device *udev, uint8_t lun)
{
	struct usb_msc_lun *entry;

	if (udev == NULL) {
		return -EINVAL;
	}

	entry = usb_msc_lun_find(udev, lun);
	if (entry == NULL || entry->state != USB_MSC_LUN_DISK) {
		return -ENOENT;
	}

	usb_msc_disk_detach(entry);
	return 0;
}

void usb_msc_disk_device_removed(struct usb_device *udev)
{
	if (udev == NULL) {
		return;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(usb_msc_luns); i++) {
		struct usb_msc_lun *entry = &usb_msc_luns[i];

		if (entry->state == USB_MSC_LUN_DISK && entry->udev == udev) {
			LOG_INF("USB disk LUN%u removed — replug to enumerate again", entry->lun);
			scsi_device_mark_removed(&entry->sdev);
			usbh_msc_bot_iface_quiesce(udev, entry->msc.iface_num);
			usb_msc_disk_detach(entry);
		}
	}

	usbh_msc_bot_iface_release_device(udev);
	usb_msc_lun_drop_stale();
}

int usb_msc_disk_attach_lun(const struct device *uhc, struct usb_device *udev,
			    const struct usbh_msc_iface *msc, uint8_t lun)
{
	struct usb_msc_lun *entry;
	char disk_name[16];
	int name_len;

	if (uhc == NULL || udev == NULL || msc == NULL) {
		return -EINVAL;
	}

	usb_msc_lun_drop_stale();

	entry = usb_msc_lun_find(udev, lun);
	if (entry != NULL && entry->state == USB_MSC_LUN_DISK) {
		usb_msc_disk_detach(entry);
	}

	if (entry == NULL || entry->state == USB_MSC_LUN_FREE) {
		entry = usb_msc_lun_alloc();
		if (entry == NULL) {
			return -ENOMEM;
		}
	}

	name_len = usb_msc_disk_assign_volume_name(udev, lun, disk_name, sizeof(disk_name));
	if (name_len < 0 || name_len >= (int)sizeof(disk_name)) {
		if (entry->state != USB_MSC_LUN_DISK) {
			usb_msc_lun_release(entry);
		}
		return -ENOSPC;
	}

	return usb_msc_disk_attach(entry, uhc, udev, msc, lun, disk_name);
}

int usb_msc_disk_attach_lun0(const struct device *uhc, struct usb_device *udev,
			     const struct usbh_msc_iface *msc)
{
	return usb_msc_disk_attach_lun(uhc, udev, msc, 0U);
}

int usb_msc_disk_get_volume_name(struct usb_device *udev, uint8_t lun, char *buf, size_t buflen)
{
	const struct usb_msc_lun *entry;

	if (buf == NULL || buflen == 0U) {
		return -EINVAL;
	}

	entry = usb_msc_lun_find(udev, lun);
	if (entry == NULL || entry->state != USB_MSC_LUN_DISK) {
		return -ENOENT;
	}

	return snprintk(buf, buflen, "%s", entry->disk_name);
}

int usb_msc_disk_format_device_volumes(struct usb_device *udev, char *buf, size_t buflen)
{
	size_t pos = 0U;
	bool first = true;

	if (udev == NULL || buf == NULL || buflen == 0U) {
		return -EINVAL;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(usb_msc_luns); i++) {
		const struct usb_msc_lun *entry = &usb_msc_luns[i];
		int n;

		if (entry->state != USB_MSC_LUN_DISK || entry->udev != udev) {
			continue;
		}

		if (!first) {
			if (pos + 1U >= buflen) {
				return -ENOSPC;
			}

			buf[pos++] = ',';
		}

		first = false;

		n = snprintk(buf + pos, buflen - pos, "%s", entry->disk_name);
		if (n < 0 || (size_t)n >= buflen - pos) {
			return -ENOSPC;
		}

		pos += (size_t)n;
	}

	if (first) {
		buf[0] = '\0';
		return -ENOENT;
	}

	return (int)pos;
}

#endif /* CONFIG_USBH_MSC_DISK */
