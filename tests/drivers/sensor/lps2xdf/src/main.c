/*
 * Copyright (c) 2027 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "lps2xdf.h"

BUILD_ASSERT(IS_ENABLED(CONFIG_LPS2XDF_STREAM),
	     "This test requires build-wide streaming support");

static const struct device *const dev_a =
	DEVICE_DT_GET(DT_NODELABEL(lps22df_a));
static const struct device *const dev_b =
	DEVICE_DT_GET(DT_NODELABEL(lps22df_b));
static const struct device *const dev_qs =
	DEVICE_DT_GET(DT_NODELABEL(ilps22qs_test));
static const struct device *const dev_no_irq =
	DEVICE_DT_GET(DT_NODELABEL(lps22df_no_irq));

static uint8_t watermark(const struct device *dev)
{
	struct lps2xdf_data *data = dev->data;

	return data->async.stream.watermark;
}

static int set_watermark(const struct device *dev, int32_t value)
{
	const struct sensor_value attr = {
		.val1 = value,
		.val2 = 0,
	};

	return sensor_attr_set(dev, SENSOR_CHAN_PRESS,
			       SENSOR_ATTR_FIFO_WATERMARK, &attr);
}

static void *suite_setup(void)
{
	const struct device *devices[] = {
		dev_a, dev_b, dev_qs, dev_no_irq,
	};

	for (size_t i = 0; i < ARRAY_SIZE(devices); ++i) {
		zassert_true(device_is_ready(devices[i]),
			     "%s is not ready", devices[i]->name);
	}

	return NULL;
}

ZTEST(lps2xdf_instances, test_supported_instances_are_independent)
{
	zassert_ok(set_watermark(dev_a, 4));
	zassert_ok(set_watermark(dev_b, 8));

	zassert_equal(watermark(dev_a), 4);
	zassert_equal(watermark(dev_b), 8);

	zassert_ok(set_watermark(dev_a, 16));

	zassert_equal(watermark(dev_a), 16);
	zassert_equal(watermark(dev_b), 8,
		      "Changing A modified B's watermark");
}

static void check_unsupported(const struct device *unsupported)
{
	uint8_t before = watermark(unsupported);

	zassert_ok(set_watermark(dev_a, 4));
	zassert_ok(set_watermark(dev_b, 8));

	zassert_equal(set_watermark(unsupported, 12), -ENOTSUP,
		      "%s accepted an unsupported watermark configuration",
		      unsupported->name);

	zassert_equal(watermark(unsupported), before,
		      "Rejected configuration changed instance state");
	zassert_equal(watermark(dev_a), 4);
	zassert_equal(watermark(dev_b), 8);
}

ZTEST(lps2xdf_instances, test_ilps22qs_rejects_watermark)
{
	check_unsupported(dev_qs);
}

ZTEST(lps2xdf_instances, test_instance_without_irq_rejects_watermark)
{
	check_unsupported(dev_no_irq);
}

ZTEST(lps2xdf_instances, test_invalid_value_preserves_watermark)
{
	const struct sensor_value fractional = {
		.val1 = 8,
		.val2 = 1,
	};

	zassert_ok(set_watermark(dev_a, 16));

	zassert_equal(set_watermark(dev_a, 0), -EINVAL);
	zassert_equal(set_watermark(dev_a, 128), -EINVAL);
	zassert_equal(sensor_attr_set(dev_a, SENSOR_CHAN_PRESS,
				      SENSOR_ATTR_FIFO_WATERMARK,
				      &fractional), -EINVAL);

	zassert_equal(watermark(dev_a), 16);
}

ZTEST(lps2xdf_instances, test_busy_request_preserves_watermark)
{
	struct lps2xdf_data *data = dev_a->data;
	int ret;

	zassert_ok(set_watermark(dev_a, 16));

	/*
	 * Inject a pending request state without starting an acquisition.
	 * This tests the setter's reservation guard, not stream execution.
	 */
	atomic_set(&data->async.request_state, LPS2XDF_REQUEST_POLLING);
	ret = set_watermark(dev_a, 8);
	atomic_set(&data->async.request_state, LPS2XDF_REQUEST_IDLE);

	zassert_equal(ret, -EBUSY);
	zassert_equal(watermark(dev_a), 16);
}

ZTEST(lps2xdf_instances, test_submit_busy_preserves_watermark)
{
	struct lps2xdf_data *data = dev_a->data;
	int ret;
	atomic_val_t state;

	zassert_ok(set_watermark(dev_a, 16));

	atomic_set(&data->async.submit_busy, 1);
	ret = set_watermark(dev_a, 8);
	state = atomic_get(&data->async.request_state);
	atomic_clear(&data->async.submit_busy);

	zassert_equal(ret, -EBUSY);
	zassert_equal(state, LPS2XDF_REQUEST_IDLE,
		      "Setter did not release its reservation");
	zassert_equal(watermark(dev_a), 16);
}

ZTEST_SUITE(lps2xdf_instances, NULL, suite_setup, NULL, NULL, NULL);
