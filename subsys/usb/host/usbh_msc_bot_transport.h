/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef SUBSYS_USB_HOST_USBH_MSC_BOT_TRANSPORT_H_
#define SUBSYS_USB_HOST_USBH_MSC_BOT_TRANSPORT_H_

#include <stdint.h>

#include <zephyr/net_buf.h>
#include <zephyr/usb/usbh_msc.h>

struct usb_device;
struct usbh_msc_bot_iface;

/**
 * Run one Bulk-Only transaction (CBW, optional DATA, CSW) on @a bot.
 *
 * Caller must hold @a bot->cmd_lock and ensure @a bot is not dying.
 */
int usbh_msc_bot_issue(struct usbh_msc_bot_iface *bot, struct usb_device *udev,
		       const struct usbh_msc_iface *msc, uint8_t lun, const uint8_t *cdb,
		       uint8_t cdb_len, bool data_in, uint32_t data_len,
		       const uint8_t *data_out_payload, const char *phase,
		       struct net_buf **data_in_out, const struct device *uhc_host,
		       uint32_t timeout_ms);

void usbh_msc_bot_reset(struct usb_device *udev, const struct device *uhc_dev);

void usbh_msc_bot_transport_session_seed(struct usb_device *udev, uint8_t iface_num);

void usbh_msc_bot_transport_recover_after_err(struct usb_device *udev, uint8_t iface_num,
					      const struct device *uhc_dev);

void usbh_msc_bot_transport_after_tur_ok(struct usb_device *udev, uint8_t iface_num);

#endif /* SUBSYS_USB_HOST_USBH_MSC_BOT_TRANSPORT_H_ */
