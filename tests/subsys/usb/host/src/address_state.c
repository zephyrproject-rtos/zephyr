/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/drivers/usb/uhc.h>

#include <usbh_device.h>
#include <usbh_test_common.h>

#if IS_ENABLED(CONFIG_ZTEST)
int usbh_test_set_address_inject_ret;
static bool inject_use_fake;

int usbh_test_set_address_inject(struct usb_device *udev, uint8_t addr)
{
	ARG_UNUSED(udev);
	ARG_UNUSED(addr);

	return inject_use_fake ? 0 : -ENOTSUP;
}
#endif

ZTEST(usbh_test, test_set_address_duplicate_current)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 3U);
	int prev = 1;
	int err;

	zassert_not_null(udev);
	udev->addr = 10U;
	err = sys_bitarray_test_and_set_bit(uhs_ctx->addr_ba, 10U, &prev);
	zassert_ok(err);
	zassert_equal(prev, 0);

	err = usbh_device_set_address(udev, 10U);
	zassert_ok(err);
	zassert_equal(udev->addr, 10U);

	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_set_address_new_addr_already_reserved)
{
	struct usb_device *udev_a = usbh_device_alloc_port(uhs_ctx, NULL, 4U);
	struct usb_device *udev_b = usbh_device_alloc_port(uhs_ctx, NULL, 5U);
	int prev = 1;
	int err;

	zassert_not_null(udev_a);
	zassert_not_null(udev_b);

	udev_a->addr = 11U;
	err = sys_bitarray_test_and_set_bit(uhs_ctx->addr_ba, 11U, &prev);
	zassert_ok(err);

	prev = 0;
	err = sys_bitarray_test_and_set_bit(uhs_ctx->addr_ba, 12U, &prev);
	zassert_ok(err);
	zassert_equal(prev, 0);

	err = usbh_device_set_address(udev_b, 12U);
	zassert_equal(err, -EBUSY);
	zassert_equal(udev_b->addr, 0U);

	usbh_device_disconnect(uhs_ctx, udev_a);
	usbh_device_disconnect(uhs_ctx, udev_b);
}

ZTEST(usbh_test, test_set_address_invalid_gt_127)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 7U);

	zassert_not_null(udev);
	zassert_equal(usbh_device_set_address(udev, 200U), -EINVAL);
	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_set_address_rejects_zero)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 8U);
	int prev = 0;
	int err;

	zassert_not_null(udev);
	udev->addr = 9U;
	err = sys_bitarray_test_and_set_bit(uhs_ctx->addr_ba, 9U, &prev);
	zassert_ok(err);

	err = usbh_device_set_address(udev, 0U);
	zassert_equal(err, -EINVAL);
	zassert_equal(udev->addr, 9U);

	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_disconnect_releases_address_once)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 9U);
	int prev = 0;
	int err;

	zassert_not_null(udev);
	udev->addr = 15U;
	err = sys_bitarray_test_and_set_bit(uhs_ctx->addr_ba, 15U, &prev);
	zassert_ok(err);

	usbh_device_disconnect(uhs_ctx, udev);

	err = sys_bitarray_test_bit(uhs_ctx->addr_ba, 15U, &prev);
	zassert_ok(err);
	zassert_equal(prev, 0, "address bit must be cleared after disconnect");
}

ZTEST(usbh_test, test_alloc_device_address_skips_bit_zero)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 10U);
	int zero = 0;

	zassert_not_null(udev);
	zassert_ok(sys_bitarray_test_bit(uhs_ctx->addr_ba, 0U, &zero));
	zassert_equal(zero, 0, "address bit 0 must never be reserved");
	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_set_address_request_failure_preserves_old)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 11U);
	int prev = 0;
	int err;

	zassert_not_null(udev);
	udev->addr = 20U;
	err = sys_bitarray_test_and_set_bit(uhs_ctx->addr_ba, 20U, &prev);
	zassert_ok(err);
	udev->state = USB_STATE_ADDRESSED;

	inject_use_fake = true;
	usbh_test_set_address_inject_ret = -EIO;

	err = usbh_device_set_address(udev, 21U);
	zassert_equal(err, -EIO);
	zassert_equal(udev->addr, 20U);
	zassert_equal(udev->state, USB_STATE_ADDRESSED);

	err = sys_bitarray_test_bit(uhs_ctx->addr_ba, 21U, &prev);
	zassert_ok(err);
	zassert_equal(prev, 0, "failed transition must not leak new reservation");

	inject_use_fake = false;
	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_set_address_busy_sends_no_request)
{
	struct usb_device *udev_a = usbh_device_alloc_port(uhs_ctx, NULL, 12U);
	struct usb_device *udev_b = usbh_device_alloc_port(uhs_ctx, NULL, 13U);
	int prev = 0;
	int err;

	zassert_not_null(udev_a);
	zassert_not_null(udev_b);

	inject_use_fake = true;
	usbh_test_set_address_inject_ret = -EINVAL;

	err = sys_bitarray_test_and_set_bit(uhs_ctx->addr_ba, 22U, &prev);
	zassert_ok(err);

	err = usbh_device_set_address(udev_b, 22U);
	zassert_equal(err, -EBUSY);

	inject_use_fake = false;
	usbh_device_disconnect(uhs_ctx, udev_a);
	usbh_device_disconnect(uhs_ctx, udev_b);
}
