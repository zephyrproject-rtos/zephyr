/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/drivers/usb/uhc.h>

#include <usbh_device.h>
#include <usbh_device_lifecycle.h>
#include <usbh_host.h>
#include <usbh_test_common.h>

static void test_device_drop(struct usb_device *const udev)
{
	atomic_clear_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING);
	atomic_clear_bit(&udev->lifecycle, USBH_DEV_LC_REMOVED);
	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_drain_wait_returns_when_ops_clear)
{
	struct usb_device *udev;

	udev = usbh_device_alloc_port(uhs_ctx, NULL, 19U);
	zassert_not_null(udev);

	zassert_ok(usbh_device_op_get(udev));
	(void)usbh_device_lifecycle_begin_disconnect(udev);
	usbh_device_op_put(udev);

	usbh_device_lifecycle_wait_drained(udev);
	zassert_equal(atomic_get(&udev->active_ops), 0);

	test_device_drop(udev);
}

ZTEST(usbh_test, test_drain_wait_no_lost_wakeup_stress)
{
	struct usb_device *udev;
	unsigned int i;

	udev = usbh_device_alloc_port(uhs_ctx, NULL, 21U);
	zassert_not_null(udev);

	for (i = 0U; i < 100U; i++) {
		zassert_ok(usbh_device_op_get(udev));
		(void)usbh_device_lifecycle_begin_disconnect(udev);
		usbh_device_op_put(udev);
		usbh_device_lifecycle_wait_drained(udev);
		zassert_equal(atomic_get(&udev->active_ops), 0);
		atomic_clear_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING);
	}

	test_device_drop(udev);
}

ZTEST(usbh_test, test_disconnect_root_port_twice_is_idempotent)
{
	usbh_device_disconnect_root_port(uhs_ctx, 22U);
	usbh_device_disconnect_root_port(uhs_ctx, 22U);
}
