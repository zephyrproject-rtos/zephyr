/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/drivers/usb/uhc.h>

#include <usbh_class_api.h>
#include <usbh_device.h>
#include <usbh_device_lifecycle.h>
#include <usbh_host.h>
#include <usbh_test_common.h>

ZTEST(usbh_test, test_usbh_class_init_optional_no_callback)
{
	static struct usbh_class_api api = {
		/* All callbacks optional; missing init is a successful no-op. */
	};
	struct usbh_class_data c_data = {
		.api = &api,
	};

	zassert_ok(usbh_class_init(&c_data));
}

ZTEST(usbh_test, test_usbh_disable_returns_success_on_virtual_hc)
{
	int ret;

	ret = usbh_disable(uhs_ctx);
	zassert_ok(ret, "disable must return the UHC status (0 on success)");
}

ZTEST(usbh_test, test_usbh_device_interface_set_invalid_iface)
{
	struct usb_device *udev = usbh_device_get_any(uhs_ctx);
	int err;

	zassert_not_null(udev);

	err = usbh_device_interface_set(udev, UHC_INTERFACES_MAX + 1U, 0, true);
	zassert_equal(err, -EINVAL, "unknown interface must surface EINVAL");
}

ZTEST(usbh_test, test_still_connected_false_before_configure)
{
	struct usb_device *udev;

	udev = usbh_device_alloc_port(uhs_ctx, NULL, 40U);
	zassert_not_null(udev);
	zassert_false(usbh_device_still_connected(udev));
	usbh_device_disconnect(uhs_ctx, udev);
	zassert_is_null(usbh_device_find_root_by_port(uhs_ctx, 40U));
}

ZTEST(usbh_test, test_xfer_enqueue_rejected_after_disconnect_begins)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 6U);

	zassert_not_null(udev);
	atomic_set_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING);
	zassert_is_null(usbh_xfer_alloc(udev, 0x00U, NULL, NULL));
	atomic_clear_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING);
	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_root_cache_lowest_port_after_remove)
{
	struct usb_device *enum_root = usbh_device_get_root(uhs_ctx);
	struct usb_device *low = usbh_device_alloc_port(uhs_ctx, NULL, 90U);
	struct usb_device *high = usbh_device_alloc_port(uhs_ctx, NULL, 91U);

	zassert_not_null(low);
	zassert_not_null(high);
	usbh_host_lock(uhs_ctx);
	uhs_ctx->root = low;
	usbh_host_unlock(uhs_ctx);

	usbh_device_disconnect(uhs_ctx, low);
	zassert_true(usbh_device_get_root(uhs_ctx) != low,
		     "root cache must move off disconnected device");
	if (enum_root == NULL) {
		zassert_equal_ptr(usbh_device_get_root(uhs_ctx), high);
	}

	usbh_device_disconnect(uhs_ctx, high);
	zassert_equal_ptr(usbh_device_get_root(uhs_ctx), enum_root);
}

ZTEST(usbh_test, test_alloc_port_mutex_initialized_before_listed)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 14U);

	zassert_not_null(udev);
	zassert_ok(k_mutex_lock(&udev->mutex, K_NO_WAIT));
	k_mutex_unlock(&udev->mutex);
	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_disconnect_null_device_noop)
{
	usbh_device_disconnect(uhs_ctx, NULL);
}
