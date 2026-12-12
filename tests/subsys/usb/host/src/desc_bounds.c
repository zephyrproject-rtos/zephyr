/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usb_ch9.h>
#include "usbh_desc.h"
#include "usbh_device.h"
#include <usbh_test_common.h>

/* Config + one interface (wTotalLength = 18). */
static const uint8_t sample_cfg_desc[] = {
	0x09, USB_DESC_CONFIGURATION, 0x12, 0x00, 0x01, 0x01, 0x00, 0x80, 0x32,
	0x09, USB_DESC_INTERFACE,     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static void root_port_test_reset(void)
{
	unsigned int port;

	for (port = 1U; port <= 2U; port++) {
		struct usb_device *udev;

		while ((udev = usbh_device_find_root_by_port(uhs_ctx, (uint8_t)port)) != NULL) {
			usbh_device_disconnect(uhs_ctx, udev);
		}
	}
	uhs_ctx->root = NULL;
}

ZTEST(usbh_test, test_desc_bounds_cfg_bounds_wtotal_larger_than_blob)
{
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)sample_cfg_desc;
	const void *desc_end;

	zassert_equal(usbh_desc_cfg_bounds(cfg, sizeof(sample_cfg_desc) - 1U, &desc_end),
		      -EMSGSIZE);
}

ZTEST(usbh_test, test_desc_bounds_cfg_bounds_available_smaller_than_hdr)
{
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)sample_cfg_desc;
	const void *desc_end;

	zassert_equal(usbh_desc_cfg_bounds(cfg, sizeof(*cfg) - 1U, &desc_end), -EINVAL);
}

ZTEST(usbh_test, test_desc_bounds_cfg_bounds_blength_short)
{
	static const uint8_t bad[] = {
		0x08, USB_DESC_CONFIGURATION, 0x12, 0x00, 0x01, 0x01, 0x00, 0x80, 0x32,
	};
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)bad;
	const void *desc_end;

	zassert_equal(usbh_desc_cfg_bounds(cfg, sizeof(bad), &desc_end), -EINVAL);
}

ZTEST(usbh_test, test_desc_bounds_cfg_bounds_wtotal_lt_blength)
{
	static const uint8_t bad[] = {
		0x09, USB_DESC_CONFIGURATION, 0x08, 0x00, 0x01, 0x01, 0x00, 0x80, 0x32,
	};
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)bad;
	const void *desc_end;

	zassert_equal(usbh_desc_cfg_bounds(cfg, sizeof(bad), &desc_end), -EINVAL);
}

ZTEST(usbh_test, test_desc_bounds_cfg_bounds_exact_len)
{
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)sample_cfg_desc;
	const void *desc_end;

	zassert_ok(usbh_desc_cfg_bounds(cfg, sizeof(sample_cfg_desc), &desc_end));
	zassert_equal((uintptr_t)desc_end, (uintptr_t)sample_cfg_desc + cfg->wTotalLength);
}

ZTEST(usbh_test, test_desc_bounds_valid_traversal)
{
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)sample_cfg_desc;
	const struct usb_desc_header *desc;
	const void *desc_end;

	zassert_ok(usbh_desc_cfg_bounds(cfg, sizeof(sample_cfg_desc), &desc_end));
	zassert_not_null(desc_end);

	zassert_true(usbh_desc_header_in_bounds(cfg, desc_end));

	desc = usbh_desc_get_next_function(cfg, desc_end);
	zassert_not_null(desc);
	zassert_equal(desc->bDescriptorType, USB_DESC_INTERFACE);

	desc = usbh_desc_get_next_function(desc, desc_end);
	zassert_is_null(desc);
}

ZTEST(usbh_test, test_desc_bounds_exact_wtotal)
{
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)sample_cfg_desc;
	const void *desc_end;

	zassert_ok(usbh_desc_cfg_bounds(cfg, sizeof(sample_cfg_desc), &desc_end));
	zassert_equal((uintptr_t)desc_end, (uintptr_t)sample_cfg_desc + cfg->wTotalLength);
}

ZTEST(usbh_test, test_desc_bounds_zero_blength)
{
	const uint8_t bad[] = {0x00, USB_DESC_INTERFACE};

	zassert_false(usbh_desc_header_in_bounds(bad, bad + sizeof(bad)));
}

ZTEST(usbh_test, test_desc_bounds_short_blength)
{
	const uint8_t bad[] = {0x01, USB_DESC_INTERFACE};

	zassert_false(usbh_desc_header_in_bounds(bad, bad + sizeof(bad)));
}

ZTEST(usbh_test, test_desc_bounds_past_desc_end)
{
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)sample_cfg_desc;
	const void *desc_end = (const uint8_t *)cfg + 8;

	zassert_false(usbh_desc_header_in_bounds(cfg, desc_end));
}

ZTEST(usbh_test, test_desc_bounds_exact_end_traversal)
{
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)sample_cfg_desc;
	const void *desc_end;

	zassert_ok(usbh_desc_cfg_bounds(cfg, sizeof(sample_cfg_desc), &desc_end));
	zassert_is_null(usbh_desc_get_next((const uint8_t *)cfg + cfg->wTotalLength - 1, desc_end));
}

ZTEST(usbh_test, test_desc_bounds_wtotal_smaller_than_cfg_header)
{
	/* wTotalLength (8) is shorter than a configuration descriptor (9). */
	static const uint8_t bad[] = {
		0x09, USB_DESC_CONFIGURATION, 0x08, 0x00, 0x01, 0x01, 0x00, 0x80, 0x32,
	};
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)bad;
	const void *desc_end;

	zassert_equal(usbh_desc_cfg_bounds(cfg, sizeof(bad), &desc_end), -EINVAL);
}

ZTEST(usbh_test, test_desc_bounds_wtotal_larger_than_blob)
{
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)sample_cfg_desc;
	/* Bound is shorter than wTotalLength; the config header still fits. */
	const void *desc_end = (const uint8_t *)cfg + cfg->wTotalLength - 1;
	const struct usb_desc_header *iface =
		(const struct usb_desc_header *)((const uint8_t *)cfg + 9);

	zassert_true(usbh_desc_header_in_bounds(cfg, desc_end));
	zassert_false(usbh_desc_header_in_bounds(iface, desc_end));
}

ZTEST(usbh_test, test_desc_bounds_header_exactly_at_desc_end)
{
	const uint8_t blob[] = {0x09, USB_DESC_CONFIGURATION, 0x09, 0x00};
	const void *desc_end = blob + sizeof(blob);

	zassert_false(usbh_desc_header_in_bounds(blob, desc_end));
}

ZTEST(usbh_test, test_desc_bounds_next_header_length_past_desc_end)
{
	static const uint8_t blob[] = {
		0x09, USB_DESC_CONFIGURATION, 0x12, 0x00, 0x01, 0x01, 0x00, 0x80, 0x32,
		0x09, USB_DESC_INTERFACE,     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	};
	const struct usb_cfg_descriptor *cfg = (const struct usb_cfg_descriptor *)blob;
	const void *desc_end = (const uint8_t *)cfg + 17U;

	zassert_is_null(usbh_desc_get_next_function(cfg, desc_end));
	zassert_is_null(usbh_desc_get_next((const uint8_t *)cfg + 9, desc_end));
}

ZTEST(usbh_test, test_root_port_find_empty)
{
	root_port_test_reset();
	zassert_is_null(usbh_device_find_root_by_port(uhs_ctx, 1));
	zassert_is_null(usbh_device_find_root_by_port(uhs_ctx, 2));
	zassert_is_null(usbh_device_find_root_by_port(uhs_ctx, 0));
	root_port_test_reset();
}

ZTEST(usbh_test, test_root_port_find_port1)
{
	struct usb_device *udev;

	root_port_test_reset();
	udev = usbh_device_alloc_port(uhs_ctx, NULL, 1);
	zassert_not_null(udev);
	zassert_equal(usbh_device_find_root_by_port(uhs_ctx, 1), udev);
	zassert_is_null(usbh_device_find_root_by_port(uhs_ctx, 2));
	root_port_test_reset();
}

ZTEST(usbh_test, test_root_port_find_port2)
{
	struct usb_device *udev;

	root_port_test_reset();
	udev = usbh_device_alloc_port(uhs_ctx, NULL, 2);
	zassert_not_null(udev);
	zassert_equal(usbh_device_find_root_by_port(uhs_ctx, 2), udev);
	zassert_is_null(usbh_device_find_root_by_port(uhs_ctx, 1));
	root_port_test_reset();
}

ZTEST(usbh_test, test_root_port_hub_child_not_root)
{
	struct usb_device *root;
	struct usb_device *child;

	root_port_test_reset();
	root = usbh_device_alloc_port(uhs_ctx, NULL, 1);
	child = usbh_device_alloc_port(uhs_ctx, root, 1);
	zassert_not_null(root);
	zassert_not_null(child);
	zassert_equal(usbh_device_find_root_by_port(uhs_ctx, 1), root);
	zassert_not_equal(usbh_device_find_root_by_port(uhs_ctx, 1), child);
	root_port_test_reset();
}

ZTEST(usbh_test, test_root_port_reallocate_same_port)
{
	struct usb_device *first;
	struct usb_device *second;

	root_port_test_reset();
	first = usbh_device_alloc_port(uhs_ctx, NULL, 1);
	zassert_not_null(first);
	usbh_device_disconnect(uhs_ctx, first);
	second = usbh_device_alloc_port(uhs_ctx, NULL, 1);
	zassert_not_null(second);
	zassert_equal(usbh_device_find_root_by_port(uhs_ctx, 1), second);
	root_port_test_reset();
}

ZTEST(usbh_test, test_root_port_explicit_remove)
{
	struct usb_device *udev;

	root_port_test_reset();
	udev = usbh_device_alloc_port(uhs_ctx, NULL, 2);
	zassert_not_null(udev);
	usbh_device_disconnect(uhs_ctx, udev);
	zassert_is_null(usbh_device_find_root_by_port(uhs_ctx, 2));
	root_port_test_reset();
}

ZTEST(usbh_test, test_legacy_single_root_default_port)
{
	struct usb_device *udev;

	root_port_test_reset();
	udev = usbh_device_alloc(uhs_ctx);
	zassert_not_null(udev);
	zassert_equal(udev->hub_port, 1U);
	zassert_equal(usbh_device_find_root_by_port(uhs_ctx, 1), udev);
	root_port_test_reset();
}
