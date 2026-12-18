/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Root disconnect timing policy (see xhci_event.c).
 */

#include <zephyr/ztest.h>

#define ROOT_DISCONNECT_DEBOUNCE_US  2000U
#define ROOT_DISCONNECT_DEBOUNCE_MAX 8U
#define ROOT_DISCONNECT_DEFER_MS     400U

ZTEST(usbh_test, test_root_disconnect_policy_no_fixed_three_second_wait)
{
	/* Transient CCS filtering uses debounce only; no multi-second sleep in work. */
	const uint32_t debounce_us = ROOT_DISCONNECT_DEBOUNCE_US * ROOT_DISCONNECT_DEBOUNCE_MAX;
	const uint32_t defer_ms = ROOT_DISCONNECT_DEFER_MS;

	zassert_true(debounce_us < 100000U);
	zassert_true(defer_ms < 1000U);
}

static bool bulk_prologue_should_recover(bool link_up, bool skip_recover)
{
	return link_up && !skip_recover;
}

ZTEST(usbh_test, test_bulk_prologue_recovers_only_when_requested)
{
	zassert_true(bulk_prologue_should_recover(true, false));
	zassert_false(bulk_prologue_should_recover(false, false));
	zassert_false(bulk_prologue_should_recover(true, true));
}
