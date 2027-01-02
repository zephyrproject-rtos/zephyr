/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/drivers/usb/uhc.h>

#include "xhci_ep_interval.h"

ZTEST(xhci_ep_interval, test_fs_ls_interval)
{
	/* Interval = fls(8*bInterval)-1, clamped [3,10]. */
	zassert_equal(xhci_ep_context_interval_value(0U, USB_SPEED_SPEED_FS), 3U);
	zassert_equal(xhci_ep_context_interval_value(1U, USB_SPEED_SPEED_FS), 3U);
	zassert_equal(xhci_ep_context_interval_value(2U, USB_SPEED_SPEED_FS), 4U);
	zassert_equal(xhci_ep_context_interval_value(3U, USB_SPEED_SPEED_FS), 4U);
	zassert_equal(xhci_ep_context_interval_value(4U, USB_SPEED_SPEED_FS), 5U);
	zassert_equal(xhci_ep_context_interval_value(8U, USB_SPEED_SPEED_FS), 6U);
	zassert_equal(xhci_ep_context_interval_value(10U, USB_SPEED_SPEED_FS), 6U);
	zassert_equal(xhci_ep_context_interval_value(16U, USB_SPEED_SPEED_FS), 7U);
	zassert_equal(xhci_ep_context_interval_value(32U, USB_SPEED_SPEED_FS), 8U);
	zassert_equal(xhci_ep_context_interval_value(255U, USB_SPEED_SPEED_FS), 10U);

	zassert_equal(xhci_ep_context_interval_value(1U, USB_SPEED_SPEED_LS), 3U);
	zassert_equal(xhci_ep_context_interval_value(10U, USB_SPEED_SPEED_LS), 6U);
	zassert_equal(xhci_ep_context_interval_value(255U, USB_SPEED_SPEED_LS), 10U);
}

ZTEST(xhci_ep_interval, test_hs_interval)
{
	/* Interval = bInterval - 1 (clamp bInterval to 1..16). */
	zassert_equal(xhci_ep_context_interval_value(0U, USB_SPEED_SPEED_HS), 0U);
	zassert_equal(xhci_ep_context_interval_value(1U, USB_SPEED_SPEED_HS), 0U);
	zassert_equal(xhci_ep_context_interval_value(4U, USB_SPEED_SPEED_HS), 3U);
	zassert_equal(xhci_ep_context_interval_value(16U, USB_SPEED_SPEED_HS), 15U);
	zassert_equal(xhci_ep_context_interval_value(32U, USB_SPEED_SPEED_HS), 15U);
}

ZTEST(xhci_ep_interval, test_ss_interval)
{
	zassert_equal(xhci_ep_context_interval_value(1U, USB_SPEED_SPEED_SS), 0U);
	zassert_equal(xhci_ep_context_interval_value(4U, USB_SPEED_SPEED_SS), 3U);
	zassert_equal(xhci_ep_context_interval_value(16U, USB_SPEED_SPEED_SS), 15U);
	zassert_equal(xhci_ep_context_interval_value(32U, USB_SPEED_SPEED_SS), 15U);
}

ZTEST_SUITE(xhci_ep_interval, NULL, NULL, NULL, NULL, NULL);
