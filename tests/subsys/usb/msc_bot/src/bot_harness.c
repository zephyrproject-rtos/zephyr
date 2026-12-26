/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/ztest.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usb_ch9.h>

#include "usbh_device.h"
#include "usbh_test_common.h"
#include "usbh_vrt_test.h"
#include "usbh_xfer_test_evt.h"

#include "bot_harness.h"

USBH_CONTROLLER_DEFINE(test_uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));
struct usbh_context *const uhs_ctx = &test_uhs_ctx;

int usbh_test_set_address_inject_ret;

static struct bot_harness harness;
static uint8_t dev_port;

static struct usb_ep_descriptor harness_ep_out = {
	.bLength = sizeof(struct usb_ep_descriptor),
	.bDescriptorType = USB_DESC_ENDPOINT,
	.bEndpointAddress = 0x01U,
	.bmAttributes = USB_EP_TYPE_BULK,
	.wMaxPacketSize = sys_cpu_to_le16(512U),
	.bInterval = 0U,
};

static struct usb_ep_descriptor harness_ep_in = {
	.bLength = sizeof(struct usb_ep_descriptor),
	.bDescriptorType = USB_DESC_ENDPOINT,
	.bEndpointAddress = 0x81U,
	.bmAttributes = USB_EP_TYPE_BULK,
	.wMaxPacketSize = sys_cpu_to_le16(512U),
	.bInterval = 0U,
};

K_THREAD_STACK_DEFINE(bot_issue_stack, 4096);
static struct k_thread bot_issue_tcb;

struct bot_harness *bot_harness_get(void)
{
	return &harness;
}

void bot_harness_reset(void)
{
	usbh_vrt_test_hooks_reset();
	usbh_xfer_test_evt_reset();

	if (harness.udev != NULL) {
		usbh_msc_bot_iface_release_device(harness.udev);
	} else {
		harness.udev = usbh_device_alloc_port(uhs_ctx, NULL, ++dev_port);
		zassert_not_null(harness.udev);

		harness.udev->dev_desc.bMaxPacketSize0 = 64U;
		harness.udev->ep_out[1].desc = &harness_ep_out;
		harness.udev->ep_in[1].desc = &harness_ep_in;
		harness.udev->state = USB_STATE_CONFIGURED;
		harness.udev->addr = 1U;

		harness.msc.iface_num = 0U;
		harness.msc.ep_out_addr = 0x01U;
		harness.msc.ep_in_addr = 0x81U;
		harness.msc.ep_out_num = 1U;
		harness.msc.ep_in_num = 1U;
		harness.msc.max_lun = 0U;
	}

	harness.bot = usbh_msc_bot_iface_get(harness.udev, 0U);
	zassert_not_null(harness.bot);
}

struct uhc_transfer *bot_wait_held_xfer(int timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (k_uptime_get() < end) {
		struct uhc_transfer *xfer = usbh_vrt_test_pop_held_xfer();

		if (xfer != NULL) {
			return xfer;
		}
		k_msleep(1);
	}

	return NULL;
}

void bot_csw_fill(struct uhc_transfer *xfer, uint32_t tag, uint8_t status, uint32_t residue,
		  uint32_t signature)
{
	struct net_buf *buf = xfer->buf;
	uint8_t *p;

	zassert_not_null(buf);
	zassert_true(net_buf_tailroom(buf) >= sizeof(struct usb_msc_bot_csw));
	p = net_buf_add(buf, sizeof(struct usb_msc_bot_csw));
	sys_put_le32(signature, p);
	sys_put_le32(tag, p + 4);
	sys_put_le32(residue, p + 8);
	p[12] = status;
}

static void bot_issue_thread(void *p1, void *p2, void *p3)
{
	struct bot_issue_job *job = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_mutex_lock(&job->h->bot->cmd_lock, K_FOREVER);
	job->ret = usbh_msc_bot_issue(job->h->bot, job->h->udev, &job->h->msc, 0U, job->cdb,
				      job->cdb_len, job->data_in, job->data_len, job->data_out,
				      "ztest", job->data_in_out, NULL, job->timeout_ms);
	k_mutex_unlock(&job->h->bot->cmd_lock);
	k_sem_give(&job->done);
}

void bot_issue_run_async(struct bot_issue_job *job)
{
	(void)bot_issue_join_async(K_NO_WAIT);
	k_sem_init(&job->done, 0, 1);
	k_thread_create(&bot_issue_tcb, bot_issue_stack, K_THREAD_STACK_SIZEOF(bot_issue_stack),
			bot_issue_thread, job, NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
}

int bot_issue_join_async(k_timeout_t timeout)
{
	return k_thread_join(&bot_issue_tcb, timeout);
}

int bot_issue_run_sync(struct bot_harness *h, const uint8_t *cdb, uint8_t cdb_len, bool data_in,
		       uint32_t data_len, const uint8_t *data_out, uint32_t timeout_ms,
		       struct net_buf **data_in_out)
{
	int ret;

	k_mutex_lock(&h->bot->cmd_lock, K_FOREVER);
	ret = usbh_msc_bot_issue(h->bot, h->udev, &h->msc, 0U, cdb, cdb_len, data_in, data_len,
				 data_out, "ztest", data_in_out, NULL, timeout_ms);
	k_mutex_unlock(&h->bot->cmd_lock);
	return ret;
}

void bot_usb_host_setup_once(void)
{
	static bool ready;

	if (ready) {
		return;
	}

	zassert_ok(usbh_init(uhs_ctx));
	zassert_ok(usbh_enable(uhs_ctx));
	ready = true;
}
