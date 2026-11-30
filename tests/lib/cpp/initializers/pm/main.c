/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/pm/state.h>
#include <zephyr/ztest.h>

#ifndef __cplusplus
#if PM_STATE_DT_INIT(DT_NODELABEL(probe_state)) !=                                                 \
	DT_ENUM_IDX(DT_NODELABEL(probe_state), power_state_name)
#error "PM_STATE_DT_INIT changed the devicetree index"
#endif

BUILD_ASSERT(SAME_TYPE(PM_STATE_DT_INIT(DT_NODELABEL(probe_state)),
		       DT_ENUM_IDX(DT_NODELABEL(probe_state), power_state_name)),
	     "PM_STATE_DT_INIT changed the C expression type");
#endif

ZTEST(initializer_probe, test_pm)
{
	static const struct pm_state_info state = PM_STATE_INFO_DT_INIT(DT_NODELABEL(probe_state));
	static const enum pm_state state_id = PM_STATE_DT_INIT(DT_NODELABEL(probe_state));

	zassert_equal(state_id, PM_STATE_SUSPEND_TO_IDLE);
	zassert_equal(state.state, state_id);
	zassert_equal(state.substate_id, 3);
	zassert_true(state.pm_device_disabled);
	zassert_equal(state.min_residency_us, 42);
	zassert_equal(state.exit_latency_us, 7);
}

ZTEST_SUITE(initializer_probe, NULL, NULL, NULL, NULL, NULL);
