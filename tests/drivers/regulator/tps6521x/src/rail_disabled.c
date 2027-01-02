/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/ztest.h>

#include "emul_tps6521x.h"

#define REG_ENABLE_CTRL 0x02U
#define REG_BUCK3_VOUT  0x08U

/* BUCK3 is boot-on with an init voltage in app.overlay */
ZTEST(regulator_tps6521x_rail_disabled, test_disabled_rail_is_left_alone)
{
	const struct emul *pmic_emul = EMUL_DT_GET(DT_NODELABEL(pmic));
	uint8_t en = emul_tps6521x_get(pmic_emul, REG_ENABLE_CTRL);

	zexpect_is_null(device_get_binding(DEVICE_DT_NAME(DT_NODELABEL(buck3))),
			"BUCK3 has a device");
	zexpect_equal(emul_tps6521x_get(pmic_emul, REG_BUCK3_VOUT), 0U, "BUCK3 voltage written");
	zexpect_equal(en & BIT(2), 0U, "BUCK3 enabled");

	zassert_true(device_is_ready(DEVICE_DT_GET(DT_NODELABEL(buck1))), "BUCK1 not ready");
	zassert_not_equal(en & BIT(0), 0U, "BUCK1 not enabled");
}

ZTEST_SUITE(regulator_tps6521x_rail_disabled, NULL, NULL, NULL, NULL, NULL);
