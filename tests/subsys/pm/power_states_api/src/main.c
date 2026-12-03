/*
 * Copyright (c) 2020 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_driver.h"

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/pm/pm.h>

/* Last state has not declared a minimum residency, so it should be
 * set the default 0 value
 */
static struct pm_state_info infos[] = {
	{.state = PM_STATE_SUSPEND_TO_IDLE, .min_residency_us = 10000, .exit_latency_us = 100},
	{.state = PM_STATE_STANDBY, .min_residency_us = 20000, .exit_latency_us = 200},
	{.state = PM_STATE_SUSPEND_TO_RAM, .min_residency_us = 50000, .exit_latency_us = 500},
};
static enum pm_state states[] = {PM_STATE_SUSPEND_TO_IDLE,
			PM_STATE_STANDBY, PM_STATE_SUSPEND_TO_RAM};
static enum pm_state wrong_states[] = {PM_STATE_SUSPEND_TO_DISK,
		PM_STATE_SUSPEND_TO_RAM, PM_STATE_SUSPEND_TO_RAM};

static uint8_t suspend_to_ram_count;

static void assert_state_infos(const struct pm_state_info *actual)
{
	for (size_t i = 0; i < ARRAY_SIZE(infos); i++) {
		zassert_equal(actual[i].state, infos[i].state);
		zassert_equal(actual[i].substate_id, infos[i].substate_id);
		zassert_equal(actual[i].pm_device_disabled, infos[i].pm_device_disabled);
		zassert_equal(actual[i].min_residency_us, infos[i].min_residency_us);
		zassert_equal(actual[i].exit_latency_us, infos[i].exit_latency_us);
	}
}

void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(substate_id);

	if (state == PM_STATE_SUSPEND_TO_RAM) {
		suspend_to_ram_count++;
	}

	k_cpu_idle();
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
}

static void *power_states_setup(void)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(test_dev));

	test_driver_release_init_constraints(dev);
	return NULL;
}

ZTEST(power_states_1cpu, test_device_constraints_during_init)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(test_dev));

	test_driver_check_init_constraints(dev);
}

/**
 * @brief Verify the CPU power states match the devicetree definitions.
 *
 * @details
 * The set of system power states available to a CPU is defined in the
 * devicetree. The test compares the states and state information reported by
 * pm_state_cpu_get_all() and the devicetree helper macros against the
 * expected set, including a mismatching set as a negative check.
 *
 * @see pm_state_cpu_get_all()
 *
 * @ingroup power_tests
 * @verifies ZEP-SRS-13-4
 */
ZTEST(power_states_1cpu, test_power_states)
{
	uint8_t ret;
	const struct pm_state_info *cpu_states;
	enum pm_state dts_states[] =
		PM_STATE_LIST_FROM_DT_CPU(DT_NODELABEL(cpu0));
	struct pm_state_info dts_infos[] =
		PM_STATE_INFO_LIST_FROM_DT_CPU(DT_NODELABEL(cpu0));
	uint32_t dts_states_len =
		DT_NUM_CPU_POWER_STATES(DT_NODELABEL(cpu0));

	zassert_true(ARRAY_SIZE(states) == dts_states_len,
		     "Invalid number of pm states");
	assert_state_infos(dts_infos);
	zassert_true(memcmp(states, dts_states, ARRAY_SIZE(dts_states)) == 0,
		     "Invalid pm-states array");

	zassert_false(memcmp(wrong_states, dts_states, ARRAY_SIZE(dts_states)) == 0,
		     "Invalid pm-states array");

	ret = pm_state_cpu_get_all(CONFIG_MP_MAX_NUM_CPUS + 1, &cpu_states);
	zassert_true(ret == 0, "Invalid pm_state_cpu_get_all return");

	ret = pm_state_cpu_get_all(0U, &cpu_states);
	zassert_true(ret == dts_states_len,
		     "Invalid number of pm states");
	assert_state_infos(cpu_states);
}

/**
 * @brief Verify the set of defined system power states.
 *
 * @details
 * The power management subsystem defines an active state, a runtime idle
 * state, a suspend-to-idle state, a standby state, a suspend-to-RAM
 * state, a suspend-to-disk state and a soft-off state. The test checks
 * each state is defined, that the states are distinct, and that they are
 * ordered from shallowest to deepest so policy comparisons hold.
 *
 * @ingroup power_tests
 * @verifies ZEP-SRS-13-15
 * @verifies ZEP-SRS-13-16
 * @verifies ZEP-SRS-13-17
 * @verifies ZEP-SRS-13-18
 * @verifies ZEP-SRS-13-19
 * @verifies ZEP-SRS-13-20
 * @verifies ZEP-SRS-13-21
 */
ZTEST(power_states_1cpu, test_power_states_definition)
{
	static const enum pm_state all_states[] = {
		PM_STATE_ACTIVE,   PM_STATE_RUNTIME_IDLE,   PM_STATE_SUSPEND_TO_IDLE,
		PM_STATE_STANDBY,  PM_STATE_SUSPEND_TO_RAM, PM_STATE_SUSPEND_TO_DISK,
		PM_STATE_SOFT_OFF,
	};

	zassert_equal(ARRAY_SIZE(all_states), PM_STATE_COUNT,
		      "set of defined power states changed");

	for (size_t i = 1; i < ARRAY_SIZE(all_states); i++) {
		zassert_true(all_states[i - 1] < all_states[i],
			     "states must be distinct and ordered by depth");
	}
}

ZTEST(power_states_1cpu, test_device_power_state_constraints)
{
	static const struct device *const dev =
		DEVICE_DT_GET(DT_NODELABEL(test_dev));
	suspend_to_ram_count = 0;

	test_driver_async_operation(dev);

	/** Lets sleep long enough to suspend the CPU with `suspend to ram`
	 *  power state. If everything works well the cpu should not use this
	 *  state due the constraint set by `test_dev`.
	 */
	k_sleep(K_USEC(60000));

	zassert_true(suspend_to_ram_count == 0, "Invalid suspend to ram count");

	/** Now lets check ensure that if there is no ongoing work
	 *  the cpu will suspend to ram.
	 */
	k_sleep(K_MSEC(600));

	zassert(suspend_to_ram_count != 0, "Not suspended to ram");
}

ZTEST_SUITE(power_states_1cpu, NULL, power_states_setup, ztest_simple_1cpu_before,
			ztest_simple_1cpu_after, NULL);
