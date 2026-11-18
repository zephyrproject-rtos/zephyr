/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "xhci_xfer_account.h"

ZTEST(xhci_in_bytes, test_spec_residual)
{
	zassert_equal(xhci_in_bytes_from_event(100U, 40U, XHCI_COMP_SUCCESS, false), 60U);
	zassert_equal(xhci_in_bytes_from_event(64U, 64U, XHCI_COMP_SUCCESS, false), 0U);
	zassert_equal(xhci_in_bytes_from_event(8U, 12U, XHCI_COMP_SUCCESS, false), 0U);
	zassert_equal(xhci_in_bytes_from_event(0U, 0U, XHCI_COMP_SUCCESS, false), 0U);
}

ZTEST(xhci_in_bytes, test_short_packet)
{
	zassert_equal(xhci_in_bytes_from_event(512U, 400U, XHCI_COMP_SHORT_PACKET, false), 112U);
}

ZTEST(xhci_in_bytes, test_versal_quirk_full_length)
{
	zassert_equal(xhci_in_bytes_from_event(512U, 512U, XHCI_COMP_SUCCESS, true), 512U);
	zassert_equal(xhci_in_bytes_from_event(64U, 64U, XHCI_COMP_SHORT_PACKET, true), 64U);
	zassert_equal(xhci_in_bytes_from_event(512U, 512U, XHCI_COMP_SUCCESS, false), 0U);
}

ZTEST(xhci_in_bytes, test_invalid_residual_no_overcount)
{
	zassert_equal(xhci_in_bytes_from_event(64U, 96U, XHCI_COMP_SUCCESS, false), 0U);
	zassert_equal(xhci_in_bytes_from_event(512U, 512U, XHCI_COMP_STALL_ERROR, true), 0U);
}

ZTEST_SUITE(xhci_in_bytes, NULL, NULL, NULL, NULL, NULL);
