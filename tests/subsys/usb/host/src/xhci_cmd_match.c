/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "xhci_cmd_match.h"

ZTEST(xhci_cmd_match, test_no_waiter_rejects)
{
	zassert_false(xhci_cmd_completion_matches(0ULL, 0x1000ULL));
}

ZTEST(xhci_cmd_match, test_matching_trb_accepts)
{
	zassert_true(xhci_cmd_completion_matches(0xabcd0000ULL, 0xabcd0000ULL));
}

ZTEST(xhci_cmd_match, test_stale_trb_rejects)
{
	zassert_false(xhci_cmd_completion_matches(0x1000ULL, 0x2000ULL));
}

ZTEST(xhci_cmd_match, test_late_event_after_waiter_cleared)
{
	/* Timeout path clears cmd_wait_trb_phys to 0 before return. */
	zassert_false(xhci_cmd_completion_matches(0ULL, 0xabcd0000ULL));
}

ZTEST(xhci_cmd_match, test_zero_event_ptr_with_active_waiter)
{
	zassert_false(xhci_cmd_completion_matches(0x1000ULL, 0ULL));
}

ZTEST_SUITE(xhci_cmd_match, NULL, NULL, NULL, NULL, NULL);
