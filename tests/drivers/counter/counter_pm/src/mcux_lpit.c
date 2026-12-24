/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/init.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/atomic.h>

#include <fsl_lpit.h>

#include "counter_pm.h"

#define SHORT_NODE COUNTER_PM_COUNTER_NODE
#define LONG_NODE  DT_ALIAS(lpit_peer)
#define LPIT_NODE  COUNTER_PM_OWNER_NODE

#define SHORT_PERIOD_US 6000U
#define LONG_PERIOD_US  17000U

BUILD_ASSERT(DT_SAME_NODE(LPIT_NODE, DT_PARENT(SHORT_NODE)) &&
		     DT_SAME_NODE(LPIT_NODE, DT_PARENT(LONG_NODE)),
	     "Both Counter endpoints must use the same LPIT module");
BUILD_ASSERT(!DT_SAME_NODE(SHORT_NODE, LONG_NODE), "Select two different LPIT channels");

static const struct device *const lpit = DEVICE_DT_GET(LPIT_NODE);
static const struct device *const lpit_clock = DEVICE_DT_GET(DT_CLOCKS_CTLR(LPIT_NODE));
static const clock_control_subsys_t lpit_clock_subsys =
	(clock_control_subsys_t)DT_CLOCKS_CELL(LPIT_NODE, name);
static LPIT_Type *const regs = (LPIT_Type *)DT_REG_ADDR(LPIT_NODE);

struct channel {
	const struct device *dev;
	uint32_t period_us;
	uint32_t ticks;
	uint8_t index;
	atomic_t callbacks;
};

static struct channel channels[] = {
	{.dev = DEVICE_DT_GET(SHORT_NODE), .period_us = SHORT_PERIOD_US,
	 .index = DT_REG_ADDR(SHORT_NODE)},
	{.dev = DEVICE_DT_GET(LONG_NODE), .period_us = LONG_PERIOD_US,
	 .index = DT_REG_ADDR(LONG_NODE)},
};

#define BOTH_CHANNELS BIT_MASK(ARRAY_SIZE(channels))
#define SHORT_CHANNEL BIT(0)
#define LONG_CHANNEL  BIT(1)

static void on_top(const struct device *dev, void *user_data)
{
	struct channel *ch = user_data;

	ARG_UNUSED(dev);
	atomic_inc(&ch->callbacks);
}

static void configure_channels(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		struct channel *ch = &channels[i];
		struct counter_top_cfg cfg = {
			.ticks = counter_us_to_ticks(ch->dev, ch->period_us),
			.callback = on_top,
			.user_data = ch,
		};

		zassert_true(cfg.ticks > 2U, "%s: no usable counter clock", ch->dev->name);
		zassert_ok(counter_set_top_value(ch->dev, &cfg), "%s: configure", ch->dev->name);
		ch->ticks = cfg.ticks;
	}
}

static void start_channels(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		zassert_ok(counter_start(channels[i].dev), "%s: start", channels[i].dev->name);
	}
}

static void stop_channels(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		zassert_ok(counter_stop(channels[i].dev), "%s: stop", channels[i].dev->name);
	}
}

static void expect_callbacks(uint32_t running, uint32_t suspended)
{
	atomic_val_t before[ARRAY_SIZE(channels)];

	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		before[i] = atomic_get(&channels[i].callbacks);
	}

	/* Only the system PM cases should let the CPU idle. */
	k_busy_wait(3U * LONG_PERIOD_US);

	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		if (((running | suspended) & BIT(i)) == 0U) {
			continue;
		}

		bool advanced = atomic_get(&channels[i].callbacks) != before[i];

		zassert_equal(advanced, (running & BIT(i)) != 0U,
			      "%s: unexpected callback activity", channels[i].dev->name);
	}
}

static void expect_state(enum pm_device_state expected)
{
	enum clock_control_status clock_status;

	expect_pm_state(lpit, expected);
	clock_status = clock_control_get_status(lpit_clock, lpit_clock_subsys);
	if (clock_status != CLOCK_CONTROL_STATUS_UNKNOWN) {
		zassert_equal(clock_status, expected == PM_DEVICE_STATE_ACTIVE
						    ? CLOCK_CONTROL_STATUS_ON
						    : CLOCK_CONTROL_STATUS_OFF,
			      "LPIT clock gate does not match the device state");
	}
	if (expected == PM_DEVICE_STATE_ACTIVE) {
		zassert_not_equal(regs->MCR & LPIT_MCR_M_CEN_MASK, 0U,
				  "LPIT module clock is disabled while active");
	}
}

static void expect_restored_channels(void)
{
	expect_state(PM_DEVICE_STATE_ACTIVE);
	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		const struct channel *ch = &channels[i];

		/* The Counter API can report the cached period even if the hardware lost it. */
		zassert_equal(regs->CHANNEL[ch->index].TVAL + 1U, ch->ticks,
			      "%s: hardware period was not restored", ch->dev->name);
	}
	start_channels();
	expect_callbacks(BOTH_CHANNELS, 0U);
	stop_channels();
}

#if defined(CONFIG_TEST_COUNTER_PM_RUNTIME)

static uint32_t references;
static int initial_channel_state_ret[ARRAY_SIZE(channels)];
static enum pm_device_state initial_channel_state[ARRAY_SIZE(channels)];

static int capture_initial_channel_state(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		initial_channel_state_ret[i] =
			pm_device_state_get(channels[i].dev, &initial_channel_state[i]);
	}

	return 0;
}

SYS_INIT(capture_initial_channel_state, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static void get_runtime_reference(size_t i)
{
	zassert_true(pm_device_runtime_is_enabled(channels[i].dev),
		     "%s: Runtime PM not enabled", channels[i].dev->name);
	zassert_ok(pm_device_runtime_get(channels[i].dev), "%s: get", channels[i].dev->name);
	references |= BIT(i);
}

static int put_runtime_reference(size_t i)
{
	int ret = pm_device_runtime_put(channels[i].dev);

	if (ret == 0) {
		references &= ~BIT(i);
	}
	return ret;
}

#ifndef CONFIG_TEST_COUNTER_PM_MCUX_LPIT_SYSTEM
ZTEST(lpit_pm, test_runtime_initial_channel_state)
{
	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		zassert_ok(initial_channel_state_ret[i], "%s: read initial PM state",
			   channels[i].dev->name);
		zassert_equal(initial_channel_state[i], PM_DEVICE_STATE_OFF,
			      "%s: initial PM state %d", channels[i].dev->name,
			      initial_channel_state[i]);
	}
}

ZTEST(lpit_pm, test_runtime_suspends_clock)
{
	expect_state(PM_DEVICE_STATE_SUSPENDED);
}

ZTEST(lpit_pm, test_runtime_suspend_resume)
{
	const struct device *dev = channels[0].dev;

	expect_state(PM_DEVICE_STATE_SUSPENDED);

	get_runtime_reference(0);
	get_runtime_reference(1);
	configure_channels();
	start_channels();
	zassert_equal(put_runtime_reference(0), -EBUSY, "released a running channel");
	zassert_ok(counter_stop(channels[0].dev));
	zassert_ok(put_runtime_reference(0));
	expect_state(PM_DEVICE_STATE_ACTIVE);
	zassert_equal(counter_start(channels[0].dev), -EACCES,
		      "started a suspended channel while its peer held the module");
	expect_callbacks(LONG_CHANNEL, SHORT_CHANNEL);

	zassert_equal(put_runtime_reference(1), -EBUSY, "released the last running channel");
	zassert_ok(counter_stop(channels[1].dev));
	zassert_ok(put_runtime_reference(1));
	expect_state(PM_DEVICE_STATE_SUSPENDED);

	get_runtime_reference(0);
	get_runtime_reference(1);
	expect_restored_channels();
	zassert_ok(put_runtime_reference(0));
	zassert_ok(put_runtime_reference(1));
	expect_state(PM_DEVICE_STATE_SUSPENDED);

	zassert_ok(pm_device_runtime_disable(dev));
	expect_pm_state(dev, PM_DEVICE_STATE_ACTIVE);
	zassert_ok(counter_start(dev), "counter unusable after disabling Runtime PM");
	zassert_equal(pm_device_runtime_enable(dev), -EBUSY, "suspended a running channel");
	zassert_false(pm_device_runtime_is_enabled(dev));
	expect_callbacks(SHORT_CHANNEL, 0U);
	zassert_ok(counter_stop(dev));

	/* The idle channel must keep the module available after its peer releases it. */
	get_runtime_reference(1);
	zassert_ok(put_runtime_reference(1));
	expect_state(PM_DEVICE_STATE_ACTIVE);
	zassert_ok(counter_start(dev));
	expect_callbacks(SHORT_CHANNEL, 0U);
	zassert_ok(counter_stop(dev));

	zassert_ok(pm_device_runtime_enable(dev));
	expect_pm_state(dev, PM_DEVICE_STATE_SUSPENDED);
	expect_state(PM_DEVICE_STATE_SUSPENDED);
}
#endif
#endif

#if defined(CONFIG_TEST_COUNTER_PM_MCUX_LPIT_SYSTEM)

static const struct pm_state_info sleep = PM_STATE_INFO_DT_INIT(DT_NODELABEL(sleep));
static const struct pm_state_info deep_sleep = PM_STATE_INFO_DT_INIT(DT_NODELABEL(deep_sleep));
static enum pm_state requested_state;
static atomic_t lpit_state_at_entry;
static atomic_t exited;

static bool state_locked(const struct pm_state_info *info)
{
	return pm_policy_state_lock_is_active(info->state, info->substate_id);
}

static void wait_for_deep_sleep_available(void)
{
	/* A pending UART transmission can hold the state lock at test entry. */
	zassert_true(WAIT_FOR(!state_locked(&deep_sleep), 100U * USEC_PER_MSEC, k_msleep(1)),
		     "Deep Sleep already locked before LPIT starts");
}

static void state_entry(enum pm_state state)
{
	if (state == requested_state) {
		enum pm_device_state lpit_state;
		int ret = pm_device_state_get(lpit, &lpit_state);

		atomic_set(&lpit_state_at_entry, ret == 0 ? (atomic_val_t)lpit_state : ret);
	}
}

static void state_exit(enum pm_state state)
{
	if (state == requested_state) {
		atomic_set(&exited, 1);
	}
}

static struct pm_notifier notifier = {
	.state_entry = state_entry,
	.state_exit = state_exit,
};

static void enter_state(const struct pm_state_info *info, enum pm_device_state expected)
{
	bool forced;

	requested_state = info->state;
	atomic_set(&lpit_state_at_entry, -EAGAIN);
	atomic_clear(&exited);

	/* Prevent further policy-selected transitions while waiting for the forced one. */
	pm_policy_state_lock_get(sleep.state, sleep.substate_id);
	pm_policy_state_lock_get(deep_sleep.state, deep_sleep.substate_id);
	pm_notifier_register(&notifier);
	forced = pm_state_force(0, info);
	if (forced) {
		k_msleep(50);
	}
	pm_notifier_unregister(&notifier);
	pm_policy_state_lock_put(deep_sleep.state, deep_sleep.substate_id);
	pm_policy_state_lock_put(sleep.state, sleep.substate_id);

	zassert_true(forced && atomic_get(&exited), "did not enter and exit state %d", info->state);
	zassert_equal(atomic_get(&lpit_state_at_entry), expected,
		      "unexpected LPIT state on entry to state %d", info->state);
}

#ifdef CONFIG_TEST_COUNTER_PM_RUNTIME
ZTEST(lpit_pm, test_runtime_deep_sleep_restores_channels)
{
	const struct device *dev = channels[0].dev;

	wait_for_deep_sleep_available();
	get_runtime_reference(0);
	get_runtime_reference(1);
	configure_channels();
	start_channels();
	stop_channels();
	zassert_ok(put_runtime_reference(0));
	zassert_ok(put_runtime_reference(1));
	expect_state(PM_DEVICE_STATE_SUSPENDED);

	enter_state(&deep_sleep, PM_DEVICE_STATE_OFF);
	expect_state(PM_DEVICE_STATE_SUSPENDED);
	get_runtime_reference(0);
	get_runtime_reference(1);
	expect_restored_channels();

	enter_state(&deep_sleep, PM_DEVICE_STATE_OFF);
	expect_restored_channels();
	zassert_ok(put_runtime_reference(0));
	zassert_ok(put_runtime_reference(1));
	expect_state(PM_DEVICE_STATE_SUSPENDED);

	zassert_ok(pm_device_runtime_disable(dev));
	wait_for_deep_sleep_available();
	enter_state(&deep_sleep, PM_DEVICE_STATE_OFF);
	expect_state(PM_DEVICE_STATE_ACTIVE);
	zassert_ok(counter_start(dev), "disabled channel unusable after Deep Sleep");
	expect_callbacks(SHORT_CHANNEL, 0U);
	zassert_ok(counter_stop(dev));
	zassert_ok(pm_device_runtime_enable(dev));
	expect_state(PM_DEVICE_STATE_SUSPENDED);
}
#else
ZTEST(lpit_pm, test_running_channels_allow_sleep)
{
	wait_for_deep_sleep_available();
	configure_channels();

	zassert_ok(counter_start(channels[0].dev));
	zassert_true(state_locked(&deep_sleep), "first channel did not lock Deep Sleep");
	zassert_false(state_locked(&sleep), "running LPIT locked ordinary Sleep");
	zassert_ok(counter_start(channels[1].dev));

	enter_state(&sleep, PM_DEVICE_STATE_ACTIVE);
	expect_callbacks(BOTH_CHANNELS, 0U);

	zassert_ok(counter_stop(channels[0].dev));
	zassert_true(state_locked(&deep_sleep), "stopping one channel released the lock");
	zassert_ok(counter_stop(channels[1].dev));
	zassert_false(state_locked(&deep_sleep), "last stop did not release the lock");
}

ZTEST(lpit_pm, test_deep_sleep_restores_channels)
{
	wait_for_deep_sleep_available();
	configure_channels();
	enter_state(&deep_sleep, PM_DEVICE_STATE_OFF);
	expect_restored_channels();
}
#endif

#elif !defined(CONFIG_TEST_COUNTER_PM_RUNTIME)

static bool suspended;

ZTEST(lpit_pm, test_suspend_resume)
{
	configure_channels();
	start_channels();
	zassert_equal(pm_device_action_run(lpit, PM_DEVICE_ACTION_SUSPEND), -EBUSY,
		      "suspend did not reject running channels");
	expect_callbacks(BOTH_CHANNELS, 0U);

	zassert_ok(counter_stop(channels[0].dev));
	zassert_equal(pm_device_action_run(lpit, PM_DEVICE_ACTION_SUSPEND), -EBUSY,
		      "suspend did not reject the remaining running channel");
	expect_callbacks(LONG_CHANNEL, 0U);
	zassert_ok(counter_stop(channels[1].dev));

	zassert_ok(pm_device_action_run(lpit, PM_DEVICE_ACTION_SUSPEND));
	suspended = true;
	expect_state(PM_DEVICE_STATE_SUSPENDED);
	zassert_equal(counter_start(channels[0].dev), -EACCES,
		      "counter started while the LPIT module was suspended");
	zassert_ok(pm_device_action_run(lpit, PM_DEVICE_ACTION_RESUME));
	suspended = false;
	expect_restored_channels();
}

#endif

static void *setup(void)
{
	zassert_true(device_is_ready(lpit), "%s: PM owner not ready", lpit->name);
	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		zassert_true(device_is_ready(channels[i].dev), "%s: not ready",
			     channels[i].dev->name);
	}
	return NULL;
}

#ifndef CONFIG_TEST_COUNTER_PM_RUNTIME
static void stop_active_channels(void)
{
	enum pm_device_state state;
	int ret = pm_device_state_get(lpit, &state);

	zexpect_ok(ret, "read LPIT state for cleanup");
	if (ret == 0 && state == PM_DEVICE_STATE_ACTIVE) {
		for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
			zexpect_ok(counter_stop(channels[i].dev), "%s: cleanup",
				   channels[i].dev->name);
		}
	}
}
#endif

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

#if defined(CONFIG_TEST_COUNTER_PM_RUNTIME)
	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		if ((references & BIT(i)) != 0U) {
			zexpect_ok(counter_stop(channels[i].dev), "%s: cleanup",
				   channels[i].dev->name);
			zexpect_ok(put_runtime_reference(i), "%s: release test reference",
				   channels[i].dev->name);
		}
	}
	if (!pm_device_runtime_is_enabled(channels[0].dev)) {
		int ret = counter_stop(channels[0].dev);

		zexpect_true(ret == 0 || ret == -EACCES, "%s: cleanup (%d)", channels[0].dev->name,
			     ret);
		zexpect_ok(pm_device_runtime_enable(channels[0].dev), "%s: re-enable Runtime PM",
			   channels[0].dev->name);
	}
#else
#ifndef CONFIG_TEST_COUNTER_PM_MCUX_LPIT_SYSTEM
	if (suspended) {
		int ret = pm_device_action_run(lpit, PM_DEVICE_ACTION_RESUME);

		zexpect_ok(ret, "resume LPIT during cleanup");
		suspended = ret != 0;
	}
#endif

	stop_active_channels();
#endif
}

ZTEST_SUITE(lpit_pm, NULL, setup, NULL, after, NULL);
