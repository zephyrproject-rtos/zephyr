/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef BOT_HARNESS_H
#define BOT_HARNESS_H

#include <zephyr/kernel.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/usbh_msc.h>
#include <zephyr/usb/usbh_msc_bot.h>

#include "usbh_msc_bot_iface.h"
#include "usbh_msc_bot_transport.h"

struct bot_harness {
	struct usb_device *udev;
	struct usbh_msc_iface msc;
	struct usbh_msc_bot_iface *bot;
};

void bot_usb_host_setup_once(void);
void bot_harness_reset(void);
struct bot_harness *bot_harness_get(void);

struct bot_issue_job {
	int ret;
	struct k_sem done;
	struct bot_harness *h;
	uint8_t cdb[16];
	uint8_t cdb_len;
	bool data_in;
	uint32_t data_len;
	const uint8_t *data_out;
	uint32_t timeout_ms;
	struct net_buf **data_in_out;
};

void bot_issue_run_async(struct bot_issue_job *job);
int bot_issue_join_async(k_timeout_t timeout);
int bot_issue_run_sync(struct bot_harness *h, const uint8_t *cdb, uint8_t cdb_len, bool data_in,
		       uint32_t data_len, const uint8_t *data_out, uint32_t timeout_ms,
		       struct net_buf **data_in_out);

struct uhc_transfer *bot_wait_held_xfer(int timeout_ms);
void bot_csw_fill(struct uhc_transfer *xfer, uint32_t tag, uint8_t status, uint32_t residue,
		  uint32_t signature);

#endif /* BOT_HARNESS_H */
