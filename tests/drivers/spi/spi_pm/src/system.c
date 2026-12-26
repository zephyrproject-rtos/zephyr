/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

#include <zephyr/drivers/flash.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#define NOR_NODE DT_ALIAS(spi_pm_target)

static const struct device *const nor = DEVICE_DT_GET(NOR_NODE);
static const struct device *const bus = DEVICE_DT_GET(DT_BUS(NOR_NODE));
static const uint8_t expected_id[] = DT_PROP(NOR_NODE, jedec_id);
static atomic_t wakeups[PM_STATE_COUNT];
static atomic_t standby_bus_off;

const struct pm_state_info *pm_policy_next_state(uint8_t cpu, int32_t ticks)
{
	ARG_UNUSED(cpu);
	ARG_UNUSED(ticks);

	return NULL;
}

static void on_wake(enum pm_state state)
{
	atomic_inc(&wakeups[state]);
}

static void on_sleep(enum pm_state state)
{
	enum pm_device_state bus_state;

	if (state == PM_STATE_STANDBY) {
		atomic_set(&standby_bus_off, pm_device_state_get(bus, &bus_state) == 0 &&
					       bus_state == PM_DEVICE_STATE_OFF);
	}
}

static struct pm_notifier notifier = {.state_entry = on_sleep, .state_exit = on_wake};

static void check_nor(void)
{
	uint8_t id[sizeof(expected_id)];
	enum pm_device_state state;

	if (!pm_device_runtime_is_enabled(nor)) {
		zassert_ok(pm_device_state_get(nor, &state));
		zassert_equal(state, PM_DEVICE_STATE_ACTIVE, "NOR did not resume: state %d", state);
	}
	zassert_ok(flash_read_jedec_id(nor, id));
	zassert_mem_equal(id, expected_id, sizeof(id));
}

static void sleep_and_check_nor(enum pm_state state)
{
	const struct pm_state_info *info = pm_state_get(0, state, 0);
	atomic_val_t before = atomic_get(&wakeups[state]);
	bool runtime = pm_device_runtime_is_enabled(nor);

	zassert_not_null(info);
	/* NOR transitions make blocking SPI calls and must run in a thread. */
	if (!runtime) {
		zassert_ok(pm_device_action_run(nor, PM_DEVICE_ACTION_SUSPEND));
	}
	zassert_true(pm_state_force(0, info));
	k_msleep(20);
	zassert_equal(atomic_get(&wakeups[state]), before + 1, "state %d was not entered", state);
	if (state == PM_STATE_STANDBY) {
		zassert_true(atomic_get(&standby_bus_off), "LPSPI was not notified of power loss");
	}
	if (!runtime) {
		int ret = pm_device_action_run(nor, PM_DEVICE_ACTION_RESUME);

		zassert_equal(ret, 0, "NOR resume from state %d returned %d", state, ret);
	}
	check_nor();
}

ZTEST(spi_pm_system, test_nor_access_after_sleep)
{
	check_nor();

	for (int i = 0; i < 5; i++) {
		sleep_and_check_nor(PM_STATE_SUSPEND_TO_IDLE);
		sleep_and_check_nor(PM_STATE_STANDBY);
	}
}

#if defined(CONFIG_PM_DEVICE_RUNTIME_ASYNC) && defined(CONFIG_PM_DEVICE_RUNTIME_DEFAULT_ENABLE)
ZTEST(spi_pm_system, test_standby_waits_for_runtime_suspend)
{
	const struct pm_state_info *info = pm_state_get(0, PM_STATE_STANDBY, 0);
	atomic_val_t before = atomic_get(&wakeups[PM_STATE_STANDBY]);
	enum pm_device_state state;

	zassert_not_null(info);
	zassert_ok(pm_device_runtime_get(bus));
	zassert_ok(pm_device_runtime_put_async(bus, K_MSEC(100)));
	zassert_ok(pm_device_state_get(bus, &state));
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDING);

	zassert_true(pm_state_force(0, info));
	k_msleep(20);
	zexpect_equal(atomic_get(&wakeups[PM_STATE_STANDBY]), before,
		      "Deep Sleep entered during LPSPI runtime suspend");
	zassert_ok(pm_device_runtime_get(bus));
	zassert_ok(pm_device_runtime_put(bus));
}
#endif

static void *setup(void)
{
	zassert_true(device_is_ready(nor));
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME_DEFAULT_ENABLE)) {
		zassert_true(pm_device_runtime_is_enabled(nor));
		zassert_true(pm_device_runtime_is_enabled(bus));
	}
	pm_notifier_register(&notifier);
	return NULL;
}

static void teardown(void *fixture)
{
	ARG_UNUSED(fixture);
	zassert_ok(pm_notifier_unregister(&notifier));
}

ZTEST_SUITE(spi_pm_system, NULL, setup, NULL, NULL, teardown);
