/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "xhci_hw.h"
#include "xhci_ring.h"

ZTEST(xhci_evt_cycle, test_consumer_cycle_match)
{
	struct xhci_trb trb = {.control = XHCI_TRB_CYCLE};

	zassert_true(xhci_evt_trb_valid_for_consumer(&trb, 1U));
	trb.control = 0U;
	zassert_false(xhci_evt_trb_valid_for_consumer(&trb, 1U));
	zassert_true(xhci_evt_trb_valid_for_consumer(&trb, 0U));
}

ZTEST_SUITE(xhci_evt_cycle, NULL, NULL, NULL, NULL, NULL);
