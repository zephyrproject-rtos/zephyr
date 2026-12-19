/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/drivers/regulator/regulator_consumer.h>
#include <zephyr/ztest.h>

/*
 * There is no regulator_put(), so every consumer below is acquired once and
 * each test works on its own rail.
 */
#define ZTEST_REGULATOR_CONSUMER(node)                                                             \
	{                                                                                          \
		.rdev = DEVICE_DT_GET(DT_NODELABEL(node))                                          \
	}

static struct regulator ref_a = ZTEST_REGULATOR_CONSUMER(vreg1);
static struct regulator ref_b = ZTEST_REGULATOR_CONSUMER(vreg1);
static struct regulator volt_a = ZTEST_REGULATOR_CONSUMER(vreg2);
static struct regulator volt_b = ZTEST_REGULATOR_CONSUMER(vreg2);
static struct regulator dbl = ZTEST_REGULATOR_CONSUMER(vreg3);
static struct regulator shared = ZTEST_REGULATOR_CONSUMER(vreg4);
static struct regulator late_excl = ZTEST_REGULATOR_CONSUMER(vreg4);
static struct regulator excl_a = ZTEST_REGULATOR_CONSUMER(vreg5);
static struct regulator excl_b = ZTEST_REGULATOR_CONSUMER(vreg5);

ZTEST(regulator_consumer, test_get_twice)
{
	zassert_equal(regulator_get(&dbl), 0);
	zassert_equal(regulator_get(&dbl), -EINVAL);
}

ZTEST(regulator_consumer, test_exclusive)
{
	/* an exclusive get is refused once the rail has another consumer */
	zassert_equal(regulator_get(&shared), 0);
	zassert_equal(regulator_get_type(&late_excl, REGULATOR_EXCLUSIVE), -EINVAL);

	/* and no other consumer is accepted on an exclusive rail */
	zassert_equal(regulator_get_type(&excl_a, REGULATOR_EXCLUSIVE), 0);
	zassert_equal(regulator_get(&excl_b), -EPERM);
}

ZTEST(regulator_consumer, test_refcount)
{
	zassert_equal(regulator_get(&ref_a), 0);
	zassert_equal(regulator_get(&ref_b), 0);

	zassert_equal(regulator_enable(&ref_a), 0);
	zassert_equal(regulator_enable(&ref_b), 0);
	zassert_true(regulator_is_enabled(&ref_a));

	/* the rail stays on while another consumer still needs it */
	zassert_equal(regulator_disable(&ref_a), 0);
	zassert_true(regulator_is_enabled(&ref_a));

	zassert_equal(regulator_disable(&ref_b), 0);
	zassert_false(regulator_is_enabled(&ref_a));

	/* unbalanced disable */
	zassert_equal(regulator_disable(&ref_b), -EINVAL);
}

ZTEST(regulator_consumer, test_voltage)
{
	int32_t uv;

	zassert_equal(regulator_get(&volt_a), 0);
	zassert_equal(regulator_get(&volt_b), 0);

	/* outside the devicetree range */
	zassert_equal(regulator_set_voltage(&volt_a, 500000, 600000), -EINVAL);

	/* the rail follows the highest minimum among the consumers */
	zassert_equal(regulator_set_voltage(&volt_a, 1200000, 3000000), 0);
	zassert_equal(regulator_get_voltage(&volt_a, &uv), 0);
	zassert_equal(uv, 1200000);

	zassert_equal(regulator_set_voltage(&volt_b, 1500000, 3000000), 0);
	zassert_equal(regulator_get_voltage(&volt_a, &uv), 0);
	zassert_equal(uv, 1500000);

	/* lowering a vote falls back to the other consumer's minimum */
	zassert_equal(regulator_set_voltage(&volt_b, 1100000, 3000000), 0);
	zassert_equal(regulator_get_voltage(&volt_a, &uv), 0);
	zassert_equal(uv, 1200000);

	/* a request no longer satisfiable together with the others is rejected */
	zassert_equal(regulator_set_voltage(&volt_b, 1000000, 1100000), -EINVAL);
	zassert_equal(regulator_get_voltage(&volt_a, &uv), 0);
	zassert_equal(uv, 1200000);
}

ZTEST_SUITE(regulator_consumer, NULL, NULL, NULL, NULL, NULL);
