/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/sensor/zynq7000_xadc.h>
#include <zephyr/ztest.h>

ZTEST(zynq_xadc, test_internal_monitors)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(xadc));
	struct sensor_value v;
	int64_t uv[6];

	zassert_true(device_is_ready(dev));
	zassert_ok(sensor_sample_fetch(dev));
	for (int i = 0; i < ARRAY_SIZE(uv); i++) {
		enum sensor_channel chan = (enum sensor_channel)(SENSOR_CHAN_XADC_VCCINT + i);

		zassert_ok(sensor_channel_get(dev, chan, &v));
		uv[i] = sensor_value_to_micro(&v);
		printk("Rail %d: %lld uV\n", i, (long long)uv[i]);
		zassert_true(uv[i] > 0 && uv[i] < 3000000);
	}
	/* The auxiliary supplies are higher than their respective core supplies. */
	zassert_true(uv[1] > uv[0] && uv[4] > uv[3]);
	zassert_ok(sensor_sample_fetch_chan(dev, SENSOR_CHAN_DIE_TEMP));
	zassert_ok(sensor_channel_get(dev, (enum sensor_channel)SENSOR_CHAN_XADC_VCCINT, &v));
	zassert_equal(sensor_value_to_micro(&v), uv[0]);
}

ZTEST_SUITE(zynq_xadc, NULL, NULL, NULL, NULL, NULL);
