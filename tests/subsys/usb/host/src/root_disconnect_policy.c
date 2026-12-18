/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/usb/usbh.h>

#include <usbh_device.h>
#include <usbh_test_common.h>

ZTEST(usbh_test, test_root_removed_with_configured_descendant)
{
	struct usb_device *root;
	struct usb_device *child;
	const uint8_t port = 22U;

	root = usbh_device_alloc_port(uhs_ctx, NULL, port);
	zassert_not_null(root);
	root->state = USB_STATE_CONFIGURED;

	child = usbh_device_alloc_port(uhs_ctx, root, 1U);
	zassert_not_null(child);
	child->level = (uint8_t)(root->level + 1U);
	child->state = USB_STATE_CONFIGURED;

	zassert_true(usbh_device_handle_root_removed(uhs_ctx, port));
	zassert_is_null(usbh_device_find_root_by_port(uhs_ctx, port));

	/* Root hub teardown disconnects children via hub class in production. */
	usbh_device_disconnect(uhs_ctx, child);
}
