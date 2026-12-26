/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/ztest.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usb_msc_scsi.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/usbh_msc.h>

extern struct usbh_context *const uhs_ctx;

static struct usb_device dev_a;
static struct usb_device dev_b;
static struct usbh_msc_iface msc_a;
static struct usbh_msc_iface msc_b;

static struct scsi_device *nested_b_sdev;

static int nested_b_fn(struct scsi_device *sdev, void *ctx)
{
	ARG_UNUSED(ctx);

	nested_b_sdev = sdev;
	return 0;
}

static int nested_a_fn(struct scsi_device *sdev_a, void *ctx)
{
	const struct usbh_msc_iface *msc_other = ctx;
	const struct device *uhc = uhs_ctx->dev;
	int ret;

	ret = usb_msc_scsi_with_lun(uhc, &dev_b, msc_other, 0U, nested_b_fn, NULL);
	zassert_ok(ret, "nested with_lun on second device");
	zassert_not_null(nested_b_sdev);
	zassert_not_equal(sdev_a, nested_b_sdev,
			  "UHC+LUN must not alias another device's SCSI context");

	return 0;
}

ZTEST(msc_lun_routing, test_two_devices_same_uhc_distinct_lun_bindings)
{
	const struct device *uhc = uhs_ctx->dev;
	int ret;

	dev_a.state = USB_STATE_CONFIGURED;
	dev_b.state = USB_STATE_CONFIGURED;

	msc_a.iface_num = 0U;
	msc_a.ep_out_addr = 0x01U;
	msc_a.ep_in_addr = 0x81U;
	msc_a.ep_out_num = 1U;
	msc_a.ep_in_num = 1U;
	msc_a.max_lun = 0U;

	msc_b = msc_a;
	msc_b.iface_num = 0U;
	msc_b.ep_out_addr = 0x02U;
	msc_b.ep_in_addr = 0x82U;

	nested_b_sdev = NULL;
	ret = usb_msc_scsi_with_lun(uhc, &dev_a, &msc_a, 0U, nested_a_fn, &msc_b);
	zassert_ok(ret);
}

ZTEST_SUITE(msc_lun_routing, NULL, NULL, NULL, NULL, NULL);
