/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef COUNTER_PM_TEST_H_
#define COUNTER_PM_TEST_H_

#include <zephyr/devicetree.h>
#include <zephyr/pm/device.h>
#include <zephyr/ztest.h>

#define COUNTER_PM_COUNTER_NODE DT_ALIAS(counter_pm_counter)
#define COUNTER_PM_OWNER_NODE   DT_ALIAS(counter_pm_owner)

BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(COUNTER_PM_COUNTER_NODE), "Missing Counter test endpoint");
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(COUNTER_PM_OWNER_NODE), "Missing Counter test PM owner");

static inline void expect_pm_state(const struct device *dev, enum pm_device_state expected)
{
	enum pm_device_state state;

	zassert_ok(pm_device_state_get(dev, &state), "%s: read PM state", dev->name);
	zassert_equal(state, expected, "%s: PM state %d, expected %d", dev->name, state, expected);
}

#endif /* COUNTER_PM_TEST_H_ */
