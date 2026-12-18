/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Mirrors hub_port_handle_change / hub_port_process ownership gates in
 * usbh_hub.c. Keep these predicates aligned with that file.
 */

#include <zephyr/ztest.h>
#include <zephyr/usb/usb_hub.h>

enum {
	TEST_PORT_HAS_UDEV = BIT(0),
	TEST_PORT_ENUM_PENDING = BIT(1),
	TEST_PORT_RESETTING = BIT(2),
	TEST_PORT_CONNECTION = BIT(3),
};

static bool hub_defer_disconnect(uint32_t flags)
{
	return (flags & TEST_PORT_RESETTING) != 0U || (flags & TEST_PORT_ENUM_PENDING) != 0U;
}

static bool hub_keep_live_child(uint32_t flags)
{
	return (flags & TEST_PORT_CONNECTION) != 0U && (flags & TEST_PORT_HAS_UDEV) != 0U;
}

static bool hub_may_schedule_enum(uint32_t flags)
{
	if ((flags & TEST_PORT_CONNECTION) == 0U) {
		return false;
	}
	if (hub_defer_disconnect(flags)) {
		return false;
	}
	if (hub_keep_live_child(flags)) {
		return false;
	}
	if ((flags & TEST_PORT_ENUM_PENDING) != 0U || (flags & TEST_PORT_RESETTING) != 0U) {
		return false;
	}
	if ((flags & TEST_PORT_HAS_UDEV) != 0U) {
		return false;
	}
	return true;
}

static bool hub_may_issue_port_reset(uint32_t flags)
{
	return (flags & TEST_PORT_HAS_UDEV) == 0U;
}

ZTEST(usbh_test, test_hub_uart_status_bits_power_only_c_connection)
{
	/* Post-reset POWER-only sample: status=0x0100 change=0x0001 */
	zassert_equal(0x0100 & USB_PORT_STAT_POWER, USB_PORT_STAT_POWER);
	zassert_equal(0x0100 & USB_PORT_STAT_CONNECTION, 0);
	zassert_equal(0x0100 & USB_PORT_STAT_ENABLE, 0);
	zassert_equal(0x0001 & USB_PORT_STAT_C_CONNECTION, USB_PORT_STAT_C_CONNECTION);
}

ZTEST(usbh_test, test_hub_defer_disconnect_while_resetting)
{
	zassert_true(hub_defer_disconnect(TEST_PORT_RESETTING));
	zassert_true(hub_defer_disconnect(TEST_PORT_ENUM_PENDING));
	zassert_false(hub_defer_disconnect(TEST_PORT_HAS_UDEV | TEST_PORT_CONNECTION));
}

ZTEST(usbh_test, test_hub_keep_live_child_blocks_reschedule)
{
	const uint32_t live = TEST_PORT_HAS_UDEV | TEST_PORT_CONNECTION;

	zassert_true(hub_keep_live_child(live));
	zassert_false(hub_may_schedule_enum(live));
	zassert_false(hub_may_issue_port_reset(live));
}

ZTEST(usbh_test, test_hub_duplicate_enum_pending_ignored)
{
	zassert_false(hub_may_schedule_enum(TEST_PORT_CONNECTION | TEST_PORT_ENUM_PENDING));
	zassert_false(hub_may_schedule_enum(TEST_PORT_CONNECTION | TEST_PORT_RESETTING));
}

ZTEST(usbh_test, test_hub_fresh_connection_schedules_once)
{
	zassert_true(hub_may_schedule_enum(TEST_PORT_CONNECTION));
	zassert_true(hub_may_issue_port_reset(0));
}
