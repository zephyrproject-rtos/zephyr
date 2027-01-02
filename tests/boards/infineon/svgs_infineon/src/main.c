/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/infineon_svgs.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define SVGS_NODE                  DT_NODELABEL(svgs0)
#define SVGS_TEST_BASE             ((mm_reg_t)DT_REG_ADDR(SVGS_NODE))
#define SVGS_TEST_INTR_OFFSET      0x20U
#define SVGS_TEST_INTR_SET_OFFSET  0x24U
#define SVGS_TEST_INTR_MASK_OFFSET 0x28U
#define SVGS_TEST_INTR_ALL         0x1FU
#define SVGS_TEST_READY_TIMEOUT_US 10000U

/* SVGS_INTR_SET hardware bit definitions for software interrupt injection. */
#define SVGS_TEST_HW_INTR_UVC  BIT(0)
#define SVGS_TEST_HW_INTR_OVC  BIT(1)
#define SVGS_TEST_HW_INTR_UVFC BIT(2)
#define SVGS_TEST_HW_INTR_NVC  BIT(3)
#define SVGS_TEST_HW_INTR_HVC  BIT(4)

static const struct device *const svgs_dev = DEVICE_DT_GET(SVGS_NODE);

static struct k_sem trig_sem;
static struct k_sem cb_entered_sem;
static struct k_sem cb_release_sem;
static struct k_timer cb_release_timer;
static uint32_t trig_count;
static bool trig_in_isr;
static bool cb_finished;
static int cb_wait_ret;
static int self_unreg_ret;
static const struct sensor_trigger *trig_ptr_seen;

static const struct sensor_trigger svgs_test_trig = {
	.type = (enum sensor_trigger_type)SENSOR_TRIG_INFINEON_SVGS_GLITCH,
	.chan = (enum sensor_channel)SENSOR_CHAN_INFINEON_SVGS_EVENTS,
};

static uint32_t svgs_test_events_to_hw_intr(uint32_t events)
{
	static const struct {
		uint32_t event;
		uint32_t hw;
	} hw_map[] = {
		{SVGS_INFINEON_GLITCH_UVC, SVGS_TEST_HW_INTR_UVC},
		{SVGS_INFINEON_GLITCH_OVC, SVGS_TEST_HW_INTR_OVC},
		{SVGS_INFINEON_GLITCH_UVFC, SVGS_TEST_HW_INTR_UVFC},
		{SVGS_INFINEON_GLITCH_NVC, SVGS_TEST_HW_INTR_NVC},
		{SVGS_INFINEON_GLITCH_HVC, SVGS_TEST_HW_INTR_HVC},
	};
	uint32_t hw_intr = 0U;

	ARRAY_FOR_EACH(hw_map, i) {
		if ((events & hw_map[i].event) != 0U) {
			hw_intr |= hw_map[i].hw;
		}
	}

	return hw_intr;
}

static void svgs_test_wait_rearmed(void)
{
	zassert_true(WAIT_FOR(sys_read32(SVGS_TEST_BASE + SVGS_TEST_INTR_MASK_OFFSET) != 0U,
			      SVGS_TEST_READY_TIMEOUT_US, k_msleep(1)),
		     "SVGS interrupt mask remained disabled before injection");
}

static void svgs_test_inject_glitch(uint32_t events)
{
	svgs_test_wait_rearmed();

	sys_write32(svgs_test_events_to_hw_intr(events),
		    SVGS_TEST_BASE + SVGS_TEST_INTR_SET_OFFSET);
}

static void svgs_test_trigger_handler(const struct device *dev,
				      const struct sensor_trigger *trigger)
{
	ARG_UNUSED(dev);

	trig_in_isr = k_is_in_isr();
	trig_ptr_seen = trigger;
	trig_count++;
	k_sem_give(&trig_sem);
}

static void svgs_test_blocking_handler(const struct device *dev,
				       const struct sensor_trigger *trigger)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(trigger);

	k_sem_give(&cb_entered_sem);
	cb_wait_ret = k_sem_take(&cb_release_sem, K_MSEC(200));
	cb_finished = true;
}

static void svgs_test_self_unregister_handler(const struct device *dev,
					      const struct sensor_trigger *trigger)
{
	self_unreg_ret = sensor_trigger_set(dev, trigger, NULL);
	trig_count++;
	k_sem_give(&trig_sem);
}

static void svgs_test_release_timer_cb(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	k_sem_give(&cb_release_sem);
}

ZTEST(svgs_infineon, test_device_ready)
{
	zassert_not_null(svgs_dev, "SVGS device pointer is NULL");
	zassert_true(device_is_ready(svgs_dev), "SVGS device is not ready");
}

ZTEST(svgs_infineon, test_empty_fetch_and_invalid_args)
{
	const enum sensor_channel svgs_chan = (enum sensor_channel)SENSOR_CHAN_INFINEON_SVGS_EVENTS;
	const struct sensor_trigger bad_type_trig = {
		.type = SENSOR_TRIG_DELTA,
		.chan = svgs_chan,
	};
	const struct sensor_trigger bad_chan_trig = {
		.type = (enum sensor_trigger_type)SENSOR_TRIG_INFINEON_SVGS_GLITCH,
		.chan = SENSOR_CHAN_DIE_TEMP,
	};
	struct sensor_value val;

	zassert_ok(sensor_sample_fetch(svgs_dev));
	zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
	zassert_equal(val.val1, 0, "Expected 0 events on clean fetch, got 0x%x", val.val1);
	zassert_equal(val.val2, 0, "Expected val2 == 0, got %d", val.val2);

	zassert_equal(sensor_sample_fetch_chan(svgs_dev, SENSOR_CHAN_DIE_TEMP), -ENOTSUP);
	zassert_equal(sensor_channel_get(svgs_dev, SENSOR_CHAN_DIE_TEMP, &val), -ENOTSUP);
	zassert_equal(sensor_channel_get(svgs_dev, svgs_chan, NULL), -EINVAL);
	zassert_equal(sensor_trigger_set(svgs_dev, NULL, svgs_test_trigger_handler), -EINVAL);
	zassert_equal(sensor_trigger_set(svgs_dev, &bad_type_trig, svgs_test_trigger_handler),
		      -ENOTSUP);
	zassert_equal(sensor_trigger_set(svgs_dev, &bad_chan_trig, svgs_test_trigger_handler),
		      -ENOTSUP);
}

ZTEST(svgs_infineon, test_trigger_on_injected_glitch)
{
	const enum sensor_channel svgs_chan = (enum sensor_channel)SENSOR_CHAN_INFINEON_SVGS_EVENTS;
	static const struct {
		uint32_t flag;
		const char *name;
	} glitch_cases[] = {
		{SVGS_INFINEON_GLITCH_UVC, "UVC"},   {SVGS_INFINEON_GLITCH_OVC, "OVC"},
		{SVGS_INFINEON_GLITCH_UVFC, "UVFC"}, {SVGS_INFINEON_GLITCH_NVC, "NVC"},
		{SVGS_INFINEON_GLITCH_HVC, "HVC"},   {SVGS_INFINEON_GLITCH_ALL, "ALL"},
	};
	struct sensor_value val;

	zassert_ok(sensor_sample_fetch(svgs_dev));
	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, svgs_test_trigger_handler));

	ARRAY_FOR_EACH(glitch_cases, i) {
		k_sem_reset(&trig_sem);
		trig_in_isr = true;
		trig_ptr_seen = NULL;

		svgs_test_inject_glitch(glitch_cases[i].flag);

		zassert_ok(k_sem_take(&trig_sem, K_MSEC(100)),
			   "Trigger handler was not invoked for %s glitch (0x%08x)",
			   glitch_cases[i].name, glitch_cases[i].flag);
		zassert_false(trig_in_isr, "Trigger handler ran in ISR context");
		zassert_equal(trig_ptr_seen, &svgs_test_trig,
			      "Trigger pointer mismatch in handler");

		zassert_ok(sensor_sample_fetch(svgs_dev));
		zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
		zassert_equal((uint32_t)val.val1, glitch_cases[i].flag,
			      "Expected %s glitch (0x%08x), got 0x%08x", glitch_cases[i].name,
			      glitch_cases[i].flag, (uint32_t)val.val1);
		zassert_equal(val.val2, 0);

		/* Verify subsequent fetch returns no stale events. */
		zassert_ok(sensor_sample_fetch(svgs_dev));
		zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
		zassert_equal(val.val1, 0);

		TC_PRINT("Received SVGS %s glitch (0x%02x)\n", glitch_cases[i].name,
			 glitch_cases[i].flag);
	}

	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, NULL));
}

ZTEST(svgs_infineon, test_consecutive_events_accumulated)
{
	const enum sensor_channel svgs_chan = (enum sensor_channel)SENSOR_CHAN_INFINEON_SVGS_EVENTS;
	struct sensor_value val;

	zassert_ok(sensor_sample_fetch(svgs_dev));
	k_sem_reset(&trig_sem);
	trig_count = 0U;

	/* Observe two separate IRQ + recovery + handler cycles without fetching in between. */
	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, svgs_test_trigger_handler));

	svgs_test_inject_glitch(SVGS_INFINEON_GLITCH_UVC);
	zassert_ok(k_sem_take(&trig_sem, K_MSEC(100)), "First glitch handler did not complete");

	svgs_test_inject_glitch(SVGS_INFINEON_GLITCH_OVC);
	zassert_ok(k_sem_take(&trig_sem, K_MSEC(100)), "Second glitch handler did not complete");

	zassert_equal(trig_count, 2U, "Expected 2 handler completions, got %u", trig_count);
	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, NULL));

	zassert_ok(sensor_sample_fetch(svgs_dev));
	zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
	zassert_equal((uint32_t)val.val1, SVGS_INFINEON_GLITCH_UVC | SVGS_INFINEON_GLITCH_OVC,
		      "Expected accumulated UVC|OVC mask, got 0x%08x", (uint32_t)val.val1);
	zassert_equal(val.val2, 0);

	/* Repeated channel_get() without another fetch must return the same snapshot. */
	val.val1 = 0;
	zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
	zassert_equal((uint32_t)val.val1, SVGS_INFINEON_GLITCH_UVC | SVGS_INFINEON_GLITCH_OVC);

	/* Next fetch clears the snapshot. */
	zassert_ok(sensor_sample_fetch(svgs_dev));
	zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
	zassert_equal(val.val1, 0);
}

ZTEST(svgs_infineon, test_poll_while_notification_pending)
{
	const enum sensor_channel svgs_chan = (enum sensor_channel)SENSOR_CHAN_INFINEON_SVGS_EVENTS;
	struct sensor_value val;
	bool isr_ran;
	int fetch_ret;
	int get_ret;

	zassert_ok(sensor_sample_fetch(svgs_dev));
	k_sem_reset(&trig_sem);
	trig_count = 0U;

	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, svgs_test_trigger_handler));
	svgs_test_wait_rearmed();

	/*
	 * Hold off the system workqueue while the IRQ fires, wait boundedly for
	 * the ISR to mask SVGS interrupts, then fetch from the poller thread
	 * before the worker runs. Unlock the scheduler before asserting.
	 */
	k_sched_lock();
	sys_write32(SVGS_TEST_HW_INTR_UVC, SVGS_TEST_BASE + SVGS_TEST_INTR_SET_OFFSET);
	isr_ran = WAIT_FOR(sys_read32(SVGS_TEST_BASE + SVGS_TEST_INTR_MASK_OFFSET) == 0U,
			   SVGS_TEST_READY_TIMEOUT_US, k_busy_wait(1U));
	fetch_ret = sensor_sample_fetch(svgs_dev);
	get_ret = sensor_channel_get(svgs_dev, svgs_chan, &val);
	k_sched_unlock();

	zassert_true(isr_ran, "SVGS ISR did not run while worker was deferred");
	zassert_ok(fetch_ret);
	zassert_ok(get_ret);
	zassert_equal((uint32_t)val.val1, SVGS_INFINEON_GLITCH_UVC,
		      "Poller expected UVC glitch, got 0x%08x", (uint32_t)val.val1);
	zassert_ok(k_sem_take(&trig_sem, K_MSEC(100)),
		   "Polling sample_fetch() dropped a pending trigger callback");
	zassert_equal(trig_count, 1U);

	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, NULL));
}

ZTEST(svgs_infineon, test_trigger_unregister_and_reregister)
{
	const enum sensor_channel svgs_chan = (enum sensor_channel)SENSOR_CHAN_INFINEON_SVGS_EVENTS;
	struct sensor_value val;

	zassert_ok(sensor_sample_fetch(svgs_dev));
	k_sem_reset(&trig_sem);
	k_sem_reset(&cb_entered_sem);
	k_sem_reset(&cb_release_sem);
	trig_count = 0U;
	cb_finished = false;
	cb_wait_ret = -EFAULT;
	self_unreg_ret = -EFAULT;

	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, svgs_test_trigger_handler));
	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, NULL));

	svgs_test_inject_glitch(SVGS_INFINEON_GLITCH_OVC);

	zassert_equal(k_sem_take(&trig_sem, K_MSEC(50)), -EAGAIN,
		      "Trigger handler ran despite unregistration");
	zassert_equal(trig_count, 0U);

	/* Retained event must trigger once when handler is registered again. */
	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, svgs_test_trigger_handler));
	zassert_ok(k_sem_take(&trig_sem, K_MSEC(100)),
		   "Trigger handler did not fire for retained event after re-registration");
	zassert_ok(sensor_sample_fetch(svgs_dev));
	zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
	zassert_true(((uint32_t)val.val1 & SVGS_INFINEON_GLITCH_OVC) != 0U,
		     "Expected retained OVC flag, got 0x%08x", (uint32_t)val.val1);

	/* Unregistering from another thread must wait for an in-flight callback to finish. */
	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, svgs_test_blocking_handler));
	svgs_test_inject_glitch(SVGS_INFINEON_GLITCH_NVC);
	zassert_ok(k_sem_take(&cb_entered_sem, K_MSEC(100)), "Blocking callback did not start");

	k_timer_start(&cb_release_timer, K_MSEC(20), K_NO_WAIT);
	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, NULL));
	k_timer_stop(&cb_release_timer);
	zassert_ok(cb_wait_ret, "Blocking callback timed out before release timer fired");
	zassert_true(cb_finished, "Unregister returned before in-flight callback completed");

	/* Self-unregistering from inside the callback must not deadlock. */
	k_sem_reset(&trig_sem);
	trig_count = 0U;
	zassert_ok(sensor_sample_fetch(svgs_dev));
	zassert_ok(
		sensor_trigger_set(svgs_dev, &svgs_test_trig, svgs_test_self_unregister_handler));
	svgs_test_inject_glitch(SVGS_INFINEON_GLITCH_HVC);
	zassert_ok(k_sem_take(&trig_sem, K_MSEC(100)), "Self-unregister callback did not run");
	zassert_ok(self_unreg_ret, "Self-unregister inside callback failed");
	zassert_equal(trig_count, 1U);
	zassert_ok(sensor_sample_fetch(svgs_dev));
}

#ifdef CONFIG_PM_DEVICE
static atomic_t deepsleep_exits;
static struct k_sem pm_wq_blocker_entered_sem;
static struct k_sem pm_wq_blocker_release_sem;

static void svgs_test_pm_state_exit(enum pm_state state)
{
	if ((state == PM_STATE_SUSPEND_TO_IDLE) || (state == PM_STATE_SUSPEND_TO_RAM)) {
		atomic_inc(&deepsleep_exits);
	}
}

static void svgs_test_pm_wq_blocker(struct k_work *work)
{
	ARG_UNUSED(work);

	k_sem_give(&pm_wq_blocker_entered_sem);
	(void)k_sem_take(&pm_wq_blocker_release_sem, K_MSEC(500));
}

ZTEST(svgs_infineon, test_pm_suspend_resume)
{
	const enum sensor_channel svgs_chan = (enum sensor_channel)SENSOR_CHAN_INFINEON_SVGS_EVENTS;
	enum pm_device_state init_state = PM_DEVICE_STATE_OFF;
	enum pm_device_state susp_state = PM_DEVICE_STATE_ACTIVE;
	enum pm_device_state res_state = PM_DEVICE_STATE_OFF;
	uint32_t mask_during_suspend;
	uint32_t intr_while_suspended = 0U;
	uint32_t mask_after_resume;
	int susp_ret;
	int sem_while_suspended = -EINVAL;
	int res_ret = -EINVAL;
	struct sensor_value val;

	zassert_ok(sensor_sample_fetch(svgs_dev));
	k_sem_reset(&trig_sem);
	trig_count = 0U;

	zassert_ok(pm_device_state_get(svgs_dev, &init_state));
	zassert_equal(init_state, PM_DEVICE_STATE_ACTIVE,
		      "Expected ACTIVE initial PM state, got %d", init_state);

	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, svgs_test_trigger_handler));
	svgs_test_wait_rearmed();

	/*
	 * Keep system PM out of DeepSleep while suspended so hardware does not
	 * power-gate SVGS during the wait before checking latched events.
	 */
	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);

	susp_ret = pm_device_action_run(svgs_dev, PM_DEVICE_ACTION_SUSPEND);
	(void)pm_device_state_get(svgs_dev, &susp_state);
	mask_during_suspend = sys_read32(SVGS_TEST_BASE + SVGS_TEST_INTR_MASK_OFFSET);

	if (susp_ret == 0) {
		sys_write32(SVGS_TEST_HW_INTR_UVC, SVGS_TEST_BASE + SVGS_TEST_INTR_SET_OFFSET);
		sem_while_suspended = k_sem_take(&trig_sem, K_MSEC(50));
		intr_while_suspended = sys_read32(SVGS_TEST_BASE + SVGS_TEST_INTR_OFFSET);
		res_ret = pm_device_action_run(svgs_dev, PM_DEVICE_ACTION_RESUME);
		(void)pm_device_state_get(svgs_dev, &res_state);
	}

	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);

	zassert_ok(susp_ret);
	zassert_equal(susp_state, PM_DEVICE_STATE_SUSPENDED, "Expected SUSPENDED state, got %d",
		      susp_state);
	zassert_equal(mask_during_suspend, 0U, "Expected SVGS_INTR_MASK == 0 while suspended");
	zassert_equal(sem_while_suspended, -EAGAIN,
		      "Trigger handler fired while SVGS was suspended");
	zassert_true((intr_while_suspended & SVGS_TEST_HW_INTR_UVC) != 0U,
		     "Glitch did not latch in SVGS_INTR while suspended");
	zassert_ok(res_ret);
	zassert_equal(res_state, PM_DEVICE_STATE_ACTIVE,
		      "Expected ACTIVE state after resume, got %d", res_state);

	zassert_ok(k_sem_take(&trig_sem, K_MSEC(100)),
		   "Latched glitch while suspended did not fire on resume");
	mask_after_resume = sys_read32(SVGS_TEST_BASE + SVGS_TEST_INTR_MASK_OFFSET);
	zassert_equal(mask_after_resume, SVGS_TEST_INTR_ALL,
		      "Expected SVGS_INTR_MASK == 0x%02x after resume, got 0x%08x",
		      SVGS_TEST_INTR_ALL, mask_after_resume);

	zassert_ok(sensor_sample_fetch(svgs_dev));
	zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
	zassert_equal((uint32_t)val.val1, SVGS_INFINEON_GLITCH_UVC);

	/* Verify normal glitch detection and re-arming continue working after resume. */
	svgs_test_inject_glitch(SVGS_INFINEON_GLITCH_OVC);
	zassert_ok(k_sem_take(&trig_sem, K_MSEC(100)), "Post-resume glitch handler did not fire");
	zassert_ok(sensor_sample_fetch(svgs_dev));
	zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
	zassert_equal((uint32_t)val.val1, SVGS_INFINEON_GLITCH_OVC);
	zassert_equal(trig_count, 2U);

	if (IS_ENABLED(CONFIG_PM)) {
		static struct pm_notifier pm_test_notifier = {
			.state_exit = svgs_test_pm_state_exit,
		};
		atomic_val_t exits;

		atomic_set(&deepsleep_exits, 0);
		pm_notifier_register(&pm_test_notifier);
		k_msleep(10);
		zassert_ok(pm_notifier_unregister(&pm_test_notifier));

		exits = atomic_get(&deepsleep_exits);
		/* Confirms system PM ran SVGS suspend/resume, not silicon power-down. */
		zassert_true(exits > 0,
			     "Expected a system PM suspend-to-idle cycle during idle wait");

		/* Verify SVGS re-armed and detects glitches after system PM resume. */
		svgs_test_inject_glitch(SVGS_INFINEON_GLITCH_UVFC);
		zassert_ok(k_sem_take(&trig_sem, K_MSEC(100)),
			   "Post-PM-resume glitch handler did not fire");
		zassert_ok(sensor_sample_fetch(svgs_dev));
		zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
		zassert_equal((uint32_t)val.val1, SVGS_INFINEON_GLITCH_UVFC);
		zassert_equal(trig_count, 3U);
	}

	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, NULL));
}

ZTEST(svgs_infineon, test_pm_workqueue_suspend_race)
{
	const enum sensor_channel svgs_chan = (enum sensor_channel)SENSOR_CHAN_INFINEON_SVGS_EVENTS;
	static struct k_work blocker_work;
	bool isr_ran = false;
	uint32_t mask_after_worker = 0U;
	uint32_t mask_after_resume;
	int submit_ret;
	int blocker_entered_ret;
	int susp_ret = -EINVAL;
	int worker_ran_ret = -EINVAL;
	int res_ret = -EINVAL;
	struct sensor_value val;

	k_sem_reset(&pm_wq_blocker_entered_sem);
	k_sem_reset(&pm_wq_blocker_release_sem);
	k_work_init(&blocker_work, svgs_test_pm_wq_blocker);

	zassert_ok(sensor_sample_fetch(svgs_dev));
	k_sem_reset(&trig_sem);
	trig_count = 0U;

	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, svgs_test_trigger_handler));
	svgs_test_wait_rearmed();

	pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);

	submit_ret = k_work_submit(&blocker_work);
	blocker_entered_ret = k_sem_take(&pm_wq_blocker_entered_sem, K_MSEC(100));
	if ((submit_ret >= 0) && (blocker_entered_ret == 0)) {
		/* Queue SVGS recovery work behind the blocker, then suspend before it runs. */
		sys_write32(SVGS_TEST_HW_INTR_NVC, SVGS_TEST_BASE + SVGS_TEST_INTR_SET_OFFSET);
		isr_ran = WAIT_FOR(sys_read32(SVGS_TEST_BASE + SVGS_TEST_INTR_MASK_OFFSET) == 0U,
				   SVGS_TEST_READY_TIMEOUT_US, k_busy_wait(1U));
		susp_ret = pm_device_action_run(svgs_dev, PM_DEVICE_ACTION_SUSPEND);
		k_sem_give(&pm_wq_blocker_release_sem);
		worker_ran_ret = k_sem_take(&trig_sem, K_MSEC(100));
		mask_after_worker = sys_read32(SVGS_TEST_BASE + SVGS_TEST_INTR_MASK_OFFSET);
		res_ret = pm_device_action_run(svgs_dev, PM_DEVICE_ACTION_RESUME);
	} else {
		k_sem_give(&pm_wq_blocker_release_sem);
	}

	pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_IDLE, PM_ALL_SUBSTATES);

	zassert_true(submit_ret >= 0, "Failed to submit workqueue blocker (%d)", submit_ret);
	zassert_ok(blocker_entered_ret, "Workqueue blocker did not start");
	zassert_true(isr_ran, "SVGS ISR did not run while workqueue was blocked");
	zassert_ok(susp_ret);
	zassert_ok(worker_ran_ret, "SVGS worker did not notify after workqueue unblocked");
	zassert_equal(mask_after_worker, 0U,
		      "Worker unmasked SVGS_INTR_MASK (0x%08x) while suspended", mask_after_worker);
	zassert_ok(res_ret);

	mask_after_resume = sys_read32(SVGS_TEST_BASE + SVGS_TEST_INTR_MASK_OFFSET);
	zassert_equal(mask_after_resume, SVGS_TEST_INTR_ALL,
		      "Expected SVGS_INTR_MASK == 0x%02x after resume, got 0x%08x",
		      SVGS_TEST_INTR_ALL, mask_after_resume);

	zassert_ok(sensor_sample_fetch(svgs_dev));
	zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
	zassert_equal((uint32_t)val.val1, SVGS_INFINEON_GLITCH_NVC);

	svgs_test_inject_glitch(SVGS_INFINEON_GLITCH_HVC);
	zassert_ok(k_sem_take(&trig_sem, K_MSEC(100)), "Post-resume glitch handler did not fire");
	zassert_ok(sensor_sample_fetch(svgs_dev));
	zassert_ok(sensor_channel_get(svgs_dev, svgs_chan, &val));
	zassert_equal((uint32_t)val.val1, SVGS_INFINEON_GLITCH_HVC);
	zassert_equal(trig_count, 2U);

	zassert_ok(sensor_trigger_set(svgs_dev, &svgs_test_trig, NULL));
}
#endif /* CONFIG_PM_DEVICE */

static void *svgs_setup(void)
{
	k_sem_init(&trig_sem, 0, 10);
	k_sem_init(&cb_entered_sem, 0, 1);
	k_sem_init(&cb_release_sem, 0, 1);
	k_timer_init(&cb_release_timer, svgs_test_release_timer_cb, NULL);
#ifdef CONFIG_PM_DEVICE
	k_sem_init(&pm_wq_blocker_entered_sem, 0, 1);
	k_sem_init(&pm_wq_blocker_release_sem, 0, 1);
#endif /* CONFIG_PM_DEVICE */
	return NULL;
}

ZTEST_SUITE(svgs_infineon, NULL, svgs_setup, NULL, NULL, NULL);
