/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief System timer low-power companion tests.
 *
 * Validate CONFIG_SYSTEM_TIMER_LPM_COMPANION_*: keeping time while the system
 * timer is stopped in a low-power state. Uses the public PM API only, so it
 * runs on any vendor's companion (Counter- or hook-based).
 */

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/state.h>
#include <zephyr/sys/atomic.h>

/* Sleep durations (ms) from the zephyr,user "sleep-durations-ms" property.
 * Default in app.overlay; override per board via boards/<board>.overlay.
 */
#define SLEEP_DURATIONS_NODE DT_PATH(zephyr_user)

BUILD_ASSERT(DT_NODE_HAS_PROP(SLEEP_DURATIONS_NODE, sleep_durations_ms),
	     "define sleep-durations-ms on the zephyr,user node (see app.overlay)");

static const uint32_t sleep_durations_ms[] = DT_PROP(SLEEP_DURATIONS_NODE, sleep_durations_ms);

/* Optional: expected PM state for each sleep duration, as phandles to the
 * zephyr,power-state nodes in the "expected-pm-states" property.
 */
#if DT_NODE_HAS_PROP(SLEEP_DURATIONS_NODE, expected_pm_states)
#define CHECK_PM_STATES 1

BUILD_ASSERT(DT_PROP_LEN(SLEEP_DURATIONS_NODE, expected_pm_states) ==
		     DT_PROP_LEN(SLEEP_DURATIONS_NODE, sleep_durations_ms),
	     "expected-pm-states must have one entry per sleep duration");

#define EXPECTED_PM_STATE_INIT(idx, node_id)                                                       \
	{                                                                                          \
		.state = PM_STATE_DT_INIT(DT_PHANDLE_BY_IDX(node_id, expected_pm_states, idx)),    \
		.substate_id = DT_PROP_OR(DT_PHANDLE_BY_IDX(node_id, expected_pm_states, idx),     \
					  substate_id, 0),                                         \
	},

static const struct pm_state_info expected_pm_states[] = {
	LISTIFY(DT_PROP_LEN(SLEEP_DURATIONS_NODE, expected_pm_states), EXPECTED_PM_STATE_INIT, (),
		SLEEP_DURATIONS_NODE)
};
#endif

/* Allowed k_msleep() overshoot; derived from PM-state exit latencies at runtime. */
static uint32_t overshoot_tolerance_ms;

/* Shortest sleep (ms) that should trigger a low-power entry: the shallowest PM
 * state's min_residency + exit_latency (see policy_default.c). Runtime-derived.
 */
static uint32_t lpm_threshold_ms;

static atomic_t lpm_entries;
static atomic_t lpm_exits;

/* Last PM state and substate entered; PM_STATE_ACTIVE if none. */
static atomic_t lpm_last_state;
static atomic_t lpm_last_substate;

static void lpm_state_entry(enum pm_state state, uint8_t substate_id)
{
	atomic_set(&lpm_last_state, state);
	atomic_set(&lpm_last_substate, substate_id);
	atomic_inc(&lpm_entries);
}

static void lpm_state_exit(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
	atomic_inc(&lpm_exits);
}

static struct pm_notifier lpm_notifier = {
	.substate_entry = lpm_state_entry,
	.substate_exit = lpm_state_exit,
	.report_substate = true,
};

static void reset_counters(void)
{
	atomic_clear(&lpm_entries);
	atomic_clear(&lpm_exits);
	atomic_set(&lpm_last_state, PM_STATE_ACTIVE);
	atomic_set(&lpm_last_substate, 0);
}

/*
 * @brief Timekeeping stays accurate across low-power sleeps.
 *
 * Elapsed uptime must be at least the request (never early) and overshoot by no
 * more than the exit latency, proving the companion kept time while the system
 * timer was stopped. Entry count: none below the threshold, exactly one above.
 * Skipped if nothing reached a low-power state.
 */
ZTEST(system_timer_lpm, test_timekeeping_accuracy)
{
	const size_t count = ARRAY_SIZE(sleep_durations_ms);
	int64_t elapsed[ARRAY_SIZE(sleep_durations_ms)];
	int32_t entries[ARRAY_SIZE(sleep_durations_ms)];
	int32_t exits[ARRAY_SIZE(sleep_durations_ms)];
	enum pm_state states[ARRAY_SIZE(sleep_durations_ms)];
	uint8_t substates[ARRAY_SIZE(sleep_durations_ms)];
	int32_t total_wakeups = 0;
	bool state_mismatch = false;
	bool overshoot_exceeded = false;

	for (size_t i = 0; i < count; i++) {
		int64_t start;

		reset_counters();
		start = k_uptime_get();
		k_msleep(sleep_durations_ms[i]);
		elapsed[i] = k_uptime_get() - start;
		entries[i] = (int32_t)atomic_get(&lpm_entries);
		exits[i] = (int32_t)atomic_get(&lpm_exits);
		states[i] = (enum pm_state)atomic_get(&lpm_last_state);
		substates[i] = (uint8_t)atomic_get(&lpm_last_substate);
	}

	for (size_t i = 0; i < count; i++) {
		uint32_t requested = sleep_durations_ms[i];
		uint32_t guard_ms = k_ticks_to_ms_ceil32(2) + 2U;
		bool below = (requested + guard_ms <= lpm_threshold_ms);
		bool above = (requested >= lpm_threshold_ms + guard_ms);

		if (below) {
			TC_PRINT("requested %u ms, elapsed %lld ms, state %s (substate %u), "
				 "wakeups %d (expected 0)\n",
				 requested, elapsed[i], pm_state_to_str(states[i]), substates[i],
				 entries[i]);
		} else if (above) {
			TC_PRINT("requested %u ms, elapsed %lld ms, state %s (substate %u), "
				 "wakeups %d (expected >= 1)\n",
				 requested, elapsed[i], pm_state_to_str(states[i]), substates[i],
				 entries[i]);
		} else {
			TC_PRINT("requested %u ms, elapsed %lld ms, state %s (substate %u), "
				 "wakeups %d (near %u ms threshold)\n",
				 requested, elapsed[i], pm_state_to_str(states[i]), substates[i],
				 entries[i], lpm_threshold_ms);
		}

		zassert_true(elapsed[i] >= (int64_t)requested - 1,
			     "woke early: requested %u ms, elapsed %lld ms", requested, elapsed[i]);
		/* Not asserted here so that every sleep duration is still reported;
		 * the failure is raised after the loop.
		 */
		if (elapsed[i] > (int64_t)requested + overshoot_tolerance_ms) {
			TC_PRINT("  overshoot too large: %lld ms over the request "
				 "(tolerance %u ms)\n",
				 elapsed[i] - (int64_t)requested, overshoot_tolerance_ms);
			overshoot_exceeded = true;
		}
		zassert_equal(entries[i], exits[i],
			      "unbalanced transitions on %u ms sleep: %d entries, "
			      "%d exits",
			      requested, entries[i], exits[i]);

		/* None below the threshold; at least one above. Another interrupt
		 * (e.g. a console TX complete) can legitimately wake the CPU and
		 * idle then enters again, so more than one balanced entry is fine;
		 * timekeeping is checked by the elapsed time above.
		 */
		if (below) {
			zassert_equal(entries[i], 0,
				      "%u ms sleep made %d low-power entries, "
				      "expected none",
				      requested, entries[i]);
		} else if (above) {
			zassert_true(entries[i] >= 1,
				     "%u ms sleep made %d low-power entries, "
				     "expected at least 1",
				     requested, entries[i]);
		}

#ifdef CHECK_PM_STATES
		if ((states[i] != expected_pm_states[i].state) ||
		    (substates[i] != expected_pm_states[i].substate_id)) {
			TC_PRINT("  entered %s substate %u, expected %s substate %u\n",
				 pm_state_to_str(states[i]), substates[i],
				 pm_state_to_str(expected_pm_states[i].state),
				 expected_pm_states[i].substate_id);
			state_mismatch = true;
		}
#endif

		total_wakeups += entries[i];
	}

	zassert_false(overshoot_exceeded, "woke later than the tolerance, see log above");
	zassert_false(state_mismatch, "unexpected power state entered, see log above");

	if (total_wakeups == 0) {
		TC_PRINT("companion never engaged (no sleep reached a low-power "
			 "state); skipping\n");
		ztest_test_skip();
	}
}

static void *setup(void)
{
	const struct pm_state_info *states;
	uint8_t count;
	uint32_t deepest_exit_latency_us = 0U;
	uint32_t shallowest_residency_us = UINT32_MAX;
	uint32_t shallowest_exit_latency_us = 0U;

	count = pm_state_cpu_get_all(0U, &states);
	zassert_true(count > 0, "no PM states defined for CPU 0");

	/* pm_state_cpu_get_all() returns devicetree order, not sorted by depth. */
	for (uint8_t i = 0; i < count; i++) {
		if (states[i].exit_latency_us > deepest_exit_latency_us) {
			deepest_exit_latency_us = states[i].exit_latency_us;
		}
		if (states[i].min_residency_us < shallowest_residency_us) {
			shallowest_residency_us = states[i].min_residency_us;
			shallowest_exit_latency_us = states[i].exit_latency_us;
		}
	}

	/* Overshoot budget: deepest exit latency + two ticks + small margin. */
	overshoot_tolerance_ms = (deepest_exit_latency_us / 1000U) + k_ticks_to_ms_ceil32(2) + 5U;

	/* The shallowest state (lowest residency) sets the entry threshold. */
	lpm_threshold_ms =
		DIV_ROUND_UP(shallowest_residency_us + shallowest_exit_latency_us, 1000U);

	TC_PRINT("PM states %u, overshoot tolerance %u ms, low-power entry "
		 "threshold %u ms\n",
		 count, overshoot_tolerance_ms, lpm_threshold_ms);

	pm_notifier_register(&lpm_notifier);

	return NULL;
}

static void teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)pm_notifier_unregister(&lpm_notifier);
}

ZTEST_SUITE(system_timer_lpm, NULL, setup, NULL, NULL, teardown);
