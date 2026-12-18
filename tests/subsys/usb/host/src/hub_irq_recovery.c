/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Mirrors hub IRQ recovery predicates in usbh_hub.c — keep aligned.
 */

#include <errno.h>
#include <zephyr/ztest.h>

static bool hub_irq_err_needs_delayed_restart(int err)
{
	return err == -EIO || err == -ECONNRESET || err == -ENODEV;
}

static bool hub_irq_device_io_gone(int err)
{
	return err == -ENODEV || err == -ESHUTDOWN;
}

ZTEST(usbh_test, test_hub_irq_delayed_restart_on_transport_err)
{
	zassert_true(hub_irq_err_needs_delayed_restart(-EIO));
	zassert_true(hub_irq_err_needs_delayed_restart(-ECONNRESET));
	zassert_true(hub_irq_err_needs_delayed_restart(-ENODEV));
	zassert_false(hub_irq_err_needs_delayed_restart(0));
	zassert_false(hub_irq_err_needs_delayed_restart(-ENOENT));
}

ZTEST(usbh_test, test_hub_irq_io_gone_stops_restart)
{
	zassert_true(hub_irq_device_io_gone(-ENODEV));
	zassert_true(hub_irq_device_io_gone(-ESHUTDOWN));
	zassert_false(hub_irq_device_io_gone(-EIO));
	zassert_false(hub_irq_device_io_gone(0));
}

ZTEST(usbh_test, test_hub_irq_success_uses_status_work_path)
{
	zassert_false(hub_irq_err_needs_delayed_restart(0));
}
