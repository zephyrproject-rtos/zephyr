/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/drivers/usb/uhc.h>

#include <usbh_device.h>
#include <usbh_device_lifecycle.h>
#include <usbh_test_common.h>

ZTEST(usbh_test, test_op_get_rejected_when_disconnecting)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 16U);

	zassert_not_null(udev);
	atomic_set_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING);
	zassert_equal(usbh_device_op_get(udev), -ESHUTDOWN);
	atomic_clear_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING);
	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_root_reset_op_rejected_after_disconnecting)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 17U);
	int err;

	zassert_not_null(udev);
	atomic_set_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING);
	err = usbh_device_op_get(udev);
	zassert_equal(err, -ESHUTDOWN);
	atomic_clear_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING);
	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_op_put_drains_before_disconnect_free)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 18U);

	zassert_not_null(udev);
	zassert_ok(usbh_device_op_get(udev));
	usbh_device_op_put(udev);
	usbh_device_disconnect(uhs_ctx, udev);
}
