/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

ZTEST(regulator_tps6521x_parent_disabled, test_drivers_are_left_out)
{
	zassert_false(IS_ENABLED(CONFIG_REGULATOR_TPS6521X), "regulator driver built");
	zassert_false(IS_ENABLED(CONFIG_MFD_TPS6521X), "MFD driver built");
}

ZTEST_SUITE(regulator_tps6521x_parent_disabled, NULL, NULL, NULL, NULL, NULL);
