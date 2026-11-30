/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/counter.h>
#include <zephyr/ztest.h>

ZTEST(initializer_probe, test_counter)
{
	static const struct counter_capture_dt_spec capture_index =
		COUNTER_CAPTURE_DT_SPEC_GET_BY_IDX(DT_NODELABEL(probe_capture),
						   test_counter_captures, 0);
	static const struct counter_capture_dt_spec capture_name =
		COUNTER_CAPTURE_DT_SPEC_GET_BY_NAME(DT_NODELABEL(probe_capture),
						    test_counter_captures, capture);

	zassert_equal_ptr(capture_index.dev, DEVICE_DT_GET(DT_NODELABEL(counter0)));
	zassert_equal_ptr(capture_name.dev, capture_index.dev);
	zassert_equal(capture_index.flags, 3);
	zassert_equal(capture_name.flags, 3);
	zassert_equal(capture_index.chan_id, 1);
	zassert_equal(capture_name.chan_id, 1);
}

ZTEST_SUITE(initializer_probe, NULL, NULL, NULL, NULL, NULL);
