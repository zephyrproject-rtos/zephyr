/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/ztest.h>

static bool bulk_quiesce_after_io_err(int br, bool skip_recover)
{
	return br == -EIO && skip_recover;
}

ZTEST(usbh_test, test_bulk_quiesce_only_on_teardown)
{
	zassert_false(bulk_quiesce_after_io_err(0, true));
	zassert_false(bulk_quiesce_after_io_err(-EPIPE, true));
	zassert_true(bulk_quiesce_after_io_err(-EIO, true));
	zassert_false(bulk_quiesce_after_io_err(-EIO, false));
}
