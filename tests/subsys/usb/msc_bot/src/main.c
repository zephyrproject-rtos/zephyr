/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/ztest.h>

#include "bot_harness.h"
#include "usbh_msc_bot_iface.h"

static void *msc_bot_setup(void)
{
	bot_usb_host_setup_once();
	return NULL;
}

static struct usb_device fake_a;
static struct usb_device fake_b;

ZTEST(msc_bot_iface, test_separate_interface_contexts)
{
	struct usbh_msc_bot_iface *i0;
	struct usbh_msc_bot_iface *i1;

	i0 = usbh_msc_bot_iface_get(&fake_a, 0U);
	i1 = usbh_msc_bot_iface_get(&fake_b, 0U);

	zassert_not_null(i0);
	zassert_not_null(i1);
	zassert_not_equal(i0, i1);
	zassert_not_equal(i0->tag, 0U);
}

ZTEST(msc_bot_iface, test_shared_lun_interface)
{
	struct usbh_msc_bot_iface *a0;
	struct usbh_msc_bot_iface *a0b;

	a0 = usbh_msc_bot_iface_get(&fake_a, 1U);
	a0b = usbh_msc_bot_iface_get(&fake_a, 1U);

	zassert_equal(a0, a0b);
}

ZTEST(msc_bot_iface, test_quiesce_marks_dying)
{
	struct usbh_msc_bot_iface *iface;

	iface = usbh_msc_bot_iface_get(&fake_a, 2U);
	zassert_not_null(iface);

	usbh_msc_bot_iface_quiesce(&fake_a, 2U);
	zassert_equal(atomic_get(&iface->dying), 1);
}

ZTEST(msc_bot_iface, test_release_device_idempotent)
{
	struct usbh_msc_bot_iface *iface;

	iface = usbh_msc_bot_iface_get(&fake_a, 3U);
	zassert_not_null(iface);

	usbh_msc_bot_iface_release_device(&fake_a);
	usbh_msc_bot_iface_release_device(&fake_a);

	iface = usbh_msc_bot_iface_get(&fake_a, 3U);
	zassert_not_null(iface, "BOT iface slot reusable after duplicate release");
}

ZTEST(msc_bot_iface, test_slot_exhaustion)
{
	struct usb_device extras[CONFIG_USBH_MSC_BOT_IFACE_SLOTS];
	struct usbh_msc_bot_iface *got;
	struct bot_harness *h = bot_harness_get();
	size_t i;

	usbh_msc_bot_iface_release_device(&fake_a);
	usbh_msc_bot_iface_release_device(&fake_b);
	if (h->udev != NULL) {
		usbh_msc_bot_iface_release_device(h->udev);
	}

	for (i = 0U; i < ARRAY_SIZE(extras); i++) {
		got = usbh_msc_bot_iface_get(&extras[i], (uint8_t)i);
		zassert_not_null(got, "slot %zu", i);
	}

	got = usbh_msc_bot_iface_get(&fake_b, 99U);
	zassert_is_null(got, "no free BOT iface slots");
}

static void msc_bot_iface_teardown(void *unused)
{
	ARG_UNUSED(unused);

	usbh_msc_bot_iface_release_device(&fake_a);
	usbh_msc_bot_iface_release_device(&fake_b);
}

ZTEST_SUITE(msc_bot_iface, NULL, msc_bot_setup, NULL, msc_bot_iface_teardown, NULL);
