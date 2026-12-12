/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/drivers/usb/uhc.h>

#include "xhci_ep_interval.h"

ZTEST(xhci_ep_interval, test_fs_interval)
{
	zassert_equal(xhci_ep_context_interval_value(10U, USB_SPEED_SPEED_FS), 10U);
	zassert_equal(xhci_ep_context_interval_value(0U, USB_SPEED_SPEED_FS), 1U);
	zassert_equal(xhci_ep_context_interval_value(10U, USB_SPEED_SPEED_LS), 10U);
}

ZTEST(xhci_ep_interval, test_hs_interval)
{
	zassert_equal(xhci_ep_context_interval_value(4U, USB_SPEED_SPEED_HS), 4U);
	zassert_equal(xhci_ep_context_interval_value(32U, USB_SPEED_SPEED_HS), 16U);
}

ZTEST(xhci_ep_interval, test_ss_interval)
{
	zassert_equal(xhci_ep_context_interval_value(1U, USB_SPEED_SPEED_SS), 0U);
	zassert_equal(xhci_ep_context_interval_value(4U, USB_SPEED_SPEED_SS), 3U);
	zassert_equal(xhci_ep_context_interval_value(32U, USB_SPEED_SPEED_SS), 15U);
}

ZTEST_SUITE(xhci_ep_interval, NULL, NULL, NULL, NULL, NULL);
