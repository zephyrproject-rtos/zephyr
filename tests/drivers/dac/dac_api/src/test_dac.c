/*
 * Copyright (c) 2020 Libre Solar Technologies GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */


#include <zephyr/drivers/dac.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

static const struct dac_dt_spec dac_spec =
	DAC_DT_SPEC_GET_BY_NAME_OR(DT_PATH(zephyr_user), dac1, {0});

static int init_dac(void)
{
	int ret;

	if (!dac_spec.dev) {
		return -ENODEV;
	}

	zassert_true(dac_is_ready_dt(&dac_spec), "DAC device is not ready");

	ret = dac_channel_setup_dt(&dac_spec);
	zassert_ok(ret, "Setting up of the first channel failed with code %d", ret);
	return ret;
}

/*
 * test_dac_write_value
 */
ZTEST(dac, test_task_write_value)
{
	int ret;

	ret = init_dac();
	if (ret == -ENODEV) {
		TC_PRINT("No io-channel named 'dac1' available for testing.\n");
		ztest_test_skip();
		return;
	}

	/* write a value of half the full scale resolution */
	ret = dac_write_value_dt(&dac_spec, (1U << dac_spec.channel_cfg.resolution) / 2);
	zassert_ok(ret, "dac_write_value_dt() failed with code %d", ret);
}

/*
 * test_dac_read_value
 */
ZTEST_USER(dac, test_task_read_value)
{
	uint32_t value = (1U << dac_spec.channel_cfg.resolution) / 4;
	uint32_t readback;
	int ret;

	ret = init_dac();
	if (ret == -ENODEV) {
		TC_PRINT("No io-channel named 'dac1' available for testing.\n");
		ztest_test_skip();
		return;
	}

	ret = dac_write_value_dt(&dac_spec, value);
	zassert_ok(ret, "dac_write_value_dt() failed with code %d", ret);

	ret = dac_read_value_dt(&dac_spec, &readback);
	if (ret == -ENOSYS) {
		TC_PRINT("DAC driver does not support reading back values.\n");
		ztest_test_skip();
		return;
	}
	zassert_ok(ret, "dac_read_value_dt() failed with code %d", ret);
	zassert_equal(readback, value, "Read back %u, expected %u", readback, value);
}

static void check_conversion_boundary(dac_x_to_raw_fn convert, uint32_t reference)
{
	uint32_t value = reference - 1U;

	zassert_ok(convert(1200, 10, &value));
	zassert_equal(value, 1023U);

	value = reference;
	zassert_equal(convert(1200, 10, &value), -ERANGE);
	zassert_equal(value, reference);

	value = reference + 1U;
	zassert_equal(convert(1200, 10, &value), -ERANGE);
	zassert_equal(value, reference + 1U);

	value = reference / 2U;
	zassert_ok(convert(1200, 32, &value));
	zassert_equal(value, BIT(31));
}

ZTEST(dac, test_millivolts_to_raw_boundary)
{
	check_conversion_boundary(dac_millivolts_to_raw, 1200U);
}

ZTEST(dac, test_microvolts_to_raw_boundary)
{
	check_conversion_boundary(dac_microvolts_to_raw, 1200000U);
}

static void *dac_setup(void)
{
	k_object_access_grant(dac_spec.dev, k_current_get());

	return NULL;
}

ZTEST_SUITE(dac, NULL, dac_setup, NULL, NULL, NULL);
