/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/ztest.h>

#include "emul_tps6521x.h"

#define REG_LDO1_VOUT 0x07U
#define LDO1_BYP      BIT(6)

ZTEST(regulator_tps6521x_ldo1_boot_ldo, test_list_is_stable_across_mode_change)
{
	const struct emul *pmic_emul = EMUL_DT_GET(DT_NODELABEL(pmic));
	const struct device *ldo1 = DEVICE_DT_GET(DT_NODELABEL(ldo1));
	unsigned int count;
	int32_t uv;

	zassert_true(device_is_ready(ldo1));

	count = regulator_count_voltages(ldo1);
	zassert_equal(count, 57U);

	emul_tps6521x_set(pmic_emul, REG_LDO1_VOUT,
			  emul_tps6521x_get(pmic_emul, REG_LDO1_VOUT) | LDO1_BYP);
	zexpect_equal(regulator_count_voltages(ldo1), count);

	for (unsigned int idx = 0U; idx < count; idx++) {
		uv = 0;
		zexpect_ok(regulator_list_voltage(ldo1, idx, &uv), "index %u", idx);
		zexpect_equal(uv, 600000 + (int32_t)idx * 50000, "index %u: %d uV", idx, uv);
	}
	zexpect_equal(regulator_list_voltage(ldo1, count, &uv), -EINVAL);

	/* set still follows the mode the rail is in */
	zexpect_equal(regulator_set_voltage(ldo1, 1000000, 1000000), -EINVAL);
	zexpect_ok(regulator_set_voltage(ldo1, 1800000, 1800000));
}

ZTEST_SUITE(regulator_tps6521x_ldo1_boot_ldo, NULL, NULL, NULL, NULL, NULL);
