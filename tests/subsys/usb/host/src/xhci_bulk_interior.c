/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
#include <zephyr/ztest.h>

#include "xhci_bulk.h"

LOG_MODULE_REGISTER(uhc_dwc3, LOG_LEVEL_INF);
#include "xhci_hw.h"

ZTEST(xhci_bulk_interior, test_short_packet_on_chained_normal_is_terminal)
{
	struct xhci_td td = {.trb_count = 3U};

	zassert_false(
		xhci_bulk_event_is_interior(&td, 0x1000ULL, XHCI_COMP_SHORT_PACKET, 0x2000ULL),
		"Short Packet must complete the TD, not be treated as interior");
}

ZTEST(xhci_bulk_interior, test_success_on_non_ioc_still_interior)
{
	struct xhci_td td = {.trb_count = 3U};

	zassert_true(xhci_bulk_event_is_interior(&td, 0x1000ULL, XHCI_COMP_SUCCESS, 0x2000ULL),
		     "Chained Normal success before IOC TRB is non-terminal");
}

ZTEST(xhci_bulk_interior, test_single_trb_never_interior)
{
	struct xhci_td td = {.trb_count = 1U};

	zassert_false(xhci_bulk_event_is_interior(&td, 0x1000ULL, XHCI_COMP_SUCCESS, 0x1000ULL));
}

ZTEST_SUITE(xhci_bulk_interior, NULL, NULL, NULL, NULL, NULL);
