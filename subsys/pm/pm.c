/*
 * Copyright (c) 2018 Intel Corporation.
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/state.h>
#include <zephyr/pm/policy.h>
#include <zephyr/tracing/tracing.h>

#include "pm_stats.h"
#include "device_system_managed.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(pm, CONFIG_PM_LOG_LEVEL);

#if defined(CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS) && defined(CONFIG_MULTITHREADING) && \
	defined(CONFIG_LOG)
#define PM_TRANSITION_REPORT_INTERVAL_MS 1000U

static struct pm_entry_failure {
	enum pm_state state;
	uint8_t substate_id;
	int error;
	unsigned int additional_failures;
} entry_failure;
static int64_t next_transition_report_tick;

static void report_transition_work(struct k_work *work)
{
	ARG_UNUSED(work);

	unsigned int key = irq_lock();
	struct pm_entry_failure report = entry_failure;

	entry_failure = (struct pm_entry_failure){0};
	next_transition_report_tick = k_uptime_ticks() +
				      k_ms_to_ticks_ceil32(PM_TRANSITION_REPORT_INTERVAL_MS);
	irq_unlock(key);

	pm_report_device_transition();
	if (report.error == -EBUSY) {
		LOG_DBG("State %u/%u entry busy", report.state, report.substate_id);
	} else if (report.error != 0) {
		LOG_ERR("State %u/%u entry failed (%d)", report.state, report.substate_id,
			report.error);
	}
	if (report.additional_failures != 0U) {
		LOG_ERR("%u additional state entry failures", report.additional_failures);
	}
}

static K_WORK_DELAYABLE_DEFINE(transition_report_work, report_transition_work);

#if defined(CONFIG_LOG_MODE_DEFERRED) && !defined(CONFIG_LOG_FRONTEND) && \
	!defined(CONFIG_LOG_BLOCK_IN_THREAD)
#define PM_TRANSITION_REPORT_QUEUE (&k_sys_work_q)
#else
/* A synchronous backend can wait for completion on the system workqueue. */
static struct k_work_q transition_report_queue;
static K_KERNEL_STACK_DEFINE(transition_report_stack, CONFIG_SYSTEM_WORKQUEUE_STACK_SIZE);
#define PM_TRANSITION_REPORT_QUEUE (&transition_report_queue)

static int transition_report_init(void)
{
	const struct k_work_queue_config config = {.name = "pm_report"};

	k_work_queue_start(&transition_report_queue, transition_report_stack,
			   K_KERNEL_STACK_SIZEOF(transition_report_stack),
			   K_LOWEST_APPLICATION_THREAD_PRIO, &config);
	return 0;
}

SYS_INIT(transition_report_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
#endif
#endif

static void queue_transition_report(const struct pm_state_info *state, int entry_error)
{
#if defined(CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS) && defined(CONFIG_MULTITHREADING) && \
	defined(CONFIG_LOG)
	if (entry_error != 0 &&
	    Z_LOG_CONST_LEVEL_CHECK(entry_error == -EBUSY ? LOG_LEVEL_DBG : LOG_LEVEL_ERR)) {
		if (entry_failure.error == 0 || entry_failure.error == -EBUSY) {
			entry_failure = (struct pm_entry_failure){
				.state = state->state,
				.substate_id = state->substate_id,
				.error = entry_error,
			};
		} else if (entry_error != -EBUSY) {
			entry_failure.additional_failures++;
		}
	}
	if (entry_failure.error != 0 || pm_device_transition_report_pending()) {
		/*
		 * A timeout wakes the workqueue even if idle falls back to k_cpu_idle().
		 * Coalesce repeated errors without forcing another idle attempt each tick.
		 */
		int64_t delay = MAX(1, next_transition_report_tick - k_uptime_ticks());

		(void)k_work_schedule_for_queue(PM_TRANSITION_REPORT_QUEUE, &transition_report_work,
						K_TICKS(delay));
	}
#else
	ARG_UNUSED(state);
	ARG_UNUSED(entry_error);
#endif
}

static ATOMIC_DEFINE(z_post_ops_required, CONFIG_MP_MAX_NUM_CPUS);
static sys_slist_t pm_notifiers = SYS_SLIST_STATIC_INIT(&pm_notifiers);

/* Convert exit-latency-us to ticks using specified method. */
#define EXIT_LATENCY_US_TO_TICKS(us)						    \
	IS_ENABLED(CONFIG_PM_PREWAKEUP_CONV_MODE_NEAR) ? k_us_to_ticks_near32(us) : \
	IS_ENABLED(CONFIG_PM_PREWAKEUP_CONV_MODE_CEIL) ? k_us_to_ticks_ceil32(us) : \
		k_us_to_ticks_floor32(us)

/* State pointers which are set to NULL indicate ACTIVE state. */
static const struct pm_state_info *z_cpus_pm_state[CONFIG_MP_MAX_NUM_CPUS];
static const struct pm_state_info *z_cpus_pm_forced_state[CONFIG_MP_MAX_NUM_CPUS];

static struct k_spinlock pm_forced_state_lock;
static struct k_spinlock pm_notifier_lock;

/*
 * Default for a timer driver without its own sys_clock_idle_enter(). Before
 * that hook existed, this path called sys_clock_set_timeout() with idle set
 * only when the power state had an exit latency to bring the deadline forward
 * by, and never without a deadline. A driver keying on the idle argument may
 * reprogram its hardware on that call, so keep making it under the same
 * conditions.
 */
void __weak sys_clock_idle_enter(sys_clock_ticks_t ticks)
{
	uint32_t exit_latency_ticks =
		EXIT_LATENCY_US_TO_TICKS(z_cpus_pm_state[CPU_ID]->exit_latency_us);

	if ((ticks != SYS_CLOCK_IDLE_FOREVER) && (exit_latency_ticks > 0U)) {
		sys_clock_set_timeout(ticks, true);
	}
}

/*
 * Function called to notify when the system is entering / exiting a
 * power state
 */
static inline void pm_state_notify(bool entering_state)
{
	struct pm_notifier *notifier;
	k_spinlock_key_t pm_notifier_key;
	union {
		void (*without_substate)(enum pm_state state);
		void (*with_substate)(enum pm_state state, uint8_t substate_id);
	} callback;

	pm_notifier_key = k_spin_lock(&pm_notifier_lock);
	SYS_SLIST_FOR_EACH_CONTAINER(&pm_notifiers, notifier, _node) {
		if (entering_state) {
			/* should be equivalent to also setting the "with substate" */
			callback.without_substate = notifier->state_entry;
		} else {
			/* should be equivalent to also setting the "with substate" */
			callback.without_substate = notifier->state_exit;
		}

		if (callback.with_substate && notifier->report_substate) {
			callback.with_substate(z_cpus_pm_state[CPU_ID]->state,
					       z_cpus_pm_state[CPU_ID]->substate_id);
		} else if (callback.without_substate) {
			callback.without_substate(z_cpus_pm_state[CPU_ID]->state);
		} else {
			/* intentionally empty */
		};
	}
	k_spin_unlock(&pm_notifier_lock, pm_notifier_key);
}

static inline int32_t ticks_expiring_sooner(int64_t ticks1, int64_t ticks2)
{
	int64_t ticks;

	/*
	 * Ticks are relative numbers that defines the number of ticks
	 * until the next event.
	 * "Nothing pending" is reported as a negative value: the kernel
	 * timeout is K_TICKS_FOREVER, which is -1 once it is held in a signed
	 * tick variable, and the policy getters return -1. Test the sign
	 * instead of comparing against K_TICKS_FOREVER, whose underlying
	 * k_ticks_t is unsigned when CONFIG_TIMEOUT_64BIT=n and would then not
	 * compare equal to -1 at this width.
	 * We need to find out which one is the closest
	 */

	__ASSERT(ticks1 >= -1, "ticks1 has unexpected negative value");
	__ASSERT(ticks2 >= -1, "ticks2 has unexpected negative value");

	if (ticks1 < 0) {
		ticks = ticks2;
	} else if (ticks2 < 0) {
		ticks = ticks1;
	} else {
		/* At this step ticks1 and ticks2 are positive */
		ticks = MIN(ticks1, ticks2);
	}

	/*
	 * pm_policy_next_state() takes the result as int32_t ticks, where a
	 * negative value means "nothing pending". Clamp to that range rather
	 * than truncate: a far future event must not wrap negative, or it would
	 * be read as "no wakeup pending" and select the deepest state while a
	 * real wakeup is still due.
	 */
	return (int32_t)CLAMP(ticks, -1, (int64_t)SYS_CLOCK_MAX_WAIT);
}

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED
static bool system_manages_devices(const struct pm_state_info *info)
{
	return IS_ENABLED(CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS) ||
	       (info->state != PM_STATE_RUNTIME_IDLE && !info->pm_device_disabled);
}
#endif

static void system_resume(bool state_entered)
{
	uint8_t id = CPU_ID;

	/*
	 * Complete PM resume bookkeeping after the CPU leaves the selected power
	 * state. If IRQ dispatch is kept blocked across system PM resume, this must
	 * complete before the idle thread restores its saved interrupt key.
	 */
	if (atomic_test_and_clear_bit(z_post_ops_required, id)) {
		if (IS_ENABLED(CONFIG_PM_EARLY_SYSTEM_TIMER_RESUME)) {
			if (state_entered) {
				pm_state_exit_post_ops(z_cpus_pm_state[id]->state,
						       z_cpus_pm_state[id]->substate_id);
			}
#ifdef CONFIG_SYS_CLOCK_EXISTS
			sys_clock_idle_exit();
#endif /* CONFIG_SYS_CLOCK_EXISTS */
		}
#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED
		if (atomic_add(&_cpus_active, 1) == 0) {
			if (system_manages_devices(z_cpus_pm_state[id])) {
				pm_resume_devices(state_entered);
			}
		}
#endif
		if (state_entered && !IS_ENABLED(CONFIG_PM_EARLY_SYSTEM_TIMER_RESUME)) {
			pm_state_exit_post_ops(z_cpus_pm_state[id]->state,
					       z_cpus_pm_state[id]->substate_id);
		}
		pm_state_notify(false);
#ifdef CONFIG_SYS_CLOCK_EXISTS
		if (!IS_ENABLED(CONFIG_PM_EARLY_SYSTEM_TIMER_RESUME)) {
			sys_clock_idle_exit();
		}
#endif /* CONFIG_SYS_CLOCK_EXISTS */
		z_cpus_pm_state[id] = NULL;
		_kernel.idle = 0;
	}
}

void pm_system_resume(void)
{
	system_resume(true);
}

bool pm_state_force(uint8_t cpu, const struct pm_state_info *info)
{
	k_spinlock_key_t key;

	__ASSERT(info->state < PM_STATE_COUNT,
		 "Invalid power state %d!", info->state);

	info = pm_state_get(cpu, info->state, info->substate_id);
	if (info == NULL) {
		/* Return false if the state could not be retrieved */
		return false;
	}

	key = k_spin_lock(&pm_forced_state_lock);
	z_cpus_pm_forced_state[cpu] = info;
	k_spin_unlock(&pm_forced_state_lock, key);

	return true;
}

bool pm_system_suspend(int32_t kernel_ticks)
{
	uint8_t id = CPU_ID;
	const struct pm_state_info *info;
	k_spinlock_key_t key;
	int32_t ticks;
	int64_t events_ticks;
	uint32_t exit_latency_ticks;
	bool state_entered = true;
	int entry_error = 0;

	SYS_PORT_TRACING_FUNC_ENTER(pm, system_suspend, kernel_ticks);

	if (!pm_policy_state_any_active() && (z_cpus_pm_forced_state[id] == NULL)) {
		/* Return early if all states are unavailable. */
		SYS_PORT_TRACING_FUNC_EXIT(pm, system_suspend, kernel_ticks, PM_STATE_ACTIVE);
		return false;
	}

	/*
	 * CPU needs to be fully wake up before the event is triggered.
	 * We need to find out first the ticks to the next event
	 */
	events_ticks = pm_policy_next_event_ticks();
	ticks = ticks_expiring_sooner(kernel_ticks, events_ticks);

#ifdef CONFIG_PM_CUSTOM_TICKS_HOOK
	int64_t custom_ticks = pm_policy_next_custom_ticks();

	ticks = ticks_expiring_sooner(custom_ticks, ticks);
#endif /* CONFIG_PM_CUSTOM_TICKS_HOOK */

	key = k_spin_lock(&pm_forced_state_lock);
	if (z_cpus_pm_forced_state[id] != NULL) {
		z_cpus_pm_state[id] = z_cpus_pm_forced_state[id];
		z_cpus_pm_forced_state[id] = NULL;
	} else {
		z_cpus_pm_state[id] = pm_policy_next_state(id, ticks);
	}
	k_spin_unlock(&pm_forced_state_lock, key);

	info = z_cpus_pm_state[id];
	if (info == NULL) {
		/* A pending report can shorten checked idle while IRQs are locked. */
		if (!IS_ENABLED(CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS)) {
			LOG_DBG("No PM operations done.");
		}
		SYS_PORT_TRACING_FUNC_EXIT(pm, system_suspend, ticks, PM_STATE_ACTIVE);
		return false;
	}

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED
	if (atomic_sub(&_cpus_active, 1) == 1) {
		if (system_manages_devices(info)) {
			if (!pm_suspend_devices(info)) {
				pm_resume_devices(false);
				z_cpus_pm_state[id] = NULL;
				(void)atomic_add(&_cpus_active, 1);
				queue_transition_report(info, 0);
				SYS_PORT_TRACING_FUNC_EXIT(pm, system_suspend, ticks,
							   PM_STATE_ACTIVE);
				return false;
			}
		}
	}
#endif

	exit_latency_ticks = EXIT_LATENCY_US_TO_TICKS(info->exit_latency_us);

	/*
	 * Nothing to wake up for is handed over as SYS_CLOCK_IDLE_FOREVER, so a
	 * driver able to stop its clock outright can do so; recovery is
	 * sys_clock_idle_exit(). A real deadline is brought forward to
	 * accommodate the time the CPU needs to fully wake up.
	 */
	sys_clock_ticks_t idle_ticks =
		(ticks == K_TICKS_FOREVER)
			? SYS_CLOCK_IDLE_FOREVER
			: (sys_clock_ticks_t)MAX(0, (int64_t)ticks - (int64_t)exit_latency_ticks);

	key = sys_clock_lock();
	sys_clock_idle_enter(idle_ticks);
	sys_clock_unlock(key);

	/*
	 * This function runs with interrupts locked. If a power state is
	 * entered, the caller owns the original interrupt key and restores
	 * it after PM resume housekeeping is complete. We don't want to be
	 * scheduled out yet, first we need
	 * to send a notification about leaving the idle state. So,
	 * we lock the scheduler here and unlock just after we have
	 * sent the notification in pm_system_resume().
	 */
	k_sched_lock();

	if (IS_ENABLED(CONFIG_PM_STATS)) {
		pm_stats_start();
	}
	/* Enter power state */
	pm_state_notify(true);
	atomic_set_bit(z_post_ops_required, id);
	/* IRQ-locked PM resume is owned by this PM core path, not by wake ISRs. */
	if (!IS_ENABLED(CONFIG_PM_STATE_SET_IRQ_UNLOCKED)) {
		_kernel.idle = 0;
	}
#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
	/* Entry notifiers can initialize or reactivate affected devices. */
	entry_error = pm_devices_ready_for_power_loss(info)
			      ? pm_state_set_with_result(info->state, info->substate_id) : -EBUSY;
	state_entered = (entry_error == 0);
#else
	pm_state_set(info->state, info->substate_id);
#endif

	if (state_entered && IS_ENABLED(CONFIG_PM_STATS)) {
		pm_stats_stop();
		pm_stats_update(z_cpus_pm_state[id] ?
				z_cpus_pm_state[id]->state : PM_STATE_ACTIVE);
	}

	system_resume(state_entered);
	queue_transition_report(info, entry_error);
	k_sched_unlock();
	SYS_PORT_TRACING_FUNC_EXIT(pm, system_suspend, ticks,
				   state_entered ? info->state : PM_STATE_ACTIVE);

	return state_entered;
}

void pm_notifier_register(struct pm_notifier *notifier)
{
	k_spinlock_key_t pm_notifier_key = k_spin_lock(&pm_notifier_lock);

	sys_slist_append(&pm_notifiers, &notifier->_node);
	k_spin_unlock(&pm_notifier_lock, pm_notifier_key);
}

int pm_notifier_unregister(struct pm_notifier *notifier)
{
	int ret = -EINVAL;
	k_spinlock_key_t pm_notifier_key;

	pm_notifier_key = k_spin_lock(&pm_notifier_lock);
	if (sys_slist_find_and_remove(&pm_notifiers, &(notifier->_node))) {
		ret = 0;
	}
	k_spin_unlock(&pm_notifier_lock, pm_notifier_key);

	return ret;
}

const struct pm_state_info *pm_state_next_get(uint8_t cpu)
{
	static const struct pm_state_info active = {
		.state = PM_STATE_ACTIVE
	};

	return z_cpus_pm_state[cpu] ? z_cpus_pm_state[cpu] : &active;
}
