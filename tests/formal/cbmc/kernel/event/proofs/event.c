/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel event object, kernel/events.c.
 *
 * Each proof_*() function starts from an arbitrary event object that satisfies
 * the event invariant, calls one API function with arbitrary arguments and
 * asserts the resulting events, the return value, which waiters are woken with
 * which events and the scheduler requests.
 *
 * Event invariant: every waiting thread waits for at least one event, and the
 * events of the object do not meet the condition of any waiting thread.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

/* Wait options a waiting thread leaves in its thread object, as kernel/events.c defines them. */
#define WAIT_ALL     0x01U
#define OPTION_RESET 0x02U
#define OPTION_CLEAR 0x04U

/* Operations per run of the sequence proof. */
#define SEQUENCE_STEPS 4

static struct k_event event;
static struct k_thread current;
CBMC_WAITERS_DEFINE(waiters);

/* Events of the object and conditions of the waiters before the call. */
static struct {
	uint32_t events;
	size_t n;
	uint32_t desired[CBMC_MAX_WAITERS];
	uint32_t options[CBMC_MAX_WAITERS];
} before;

/* Events the call left behind when it dropped the lock. */
static struct {
	bool valid;
	uint32_t events;
	uint32_t events_after;
} released;

/* Condition the caller left in its thread object when it pended and the events it is given. */
static struct {
	uint32_t desired;
	uint32_t options;
	uint32_t received;
} pended;

/* Events that meet a condition: any of the desired ones, or all of them or none. */
static uint32_t matching(uint32_t desired, uint32_t events, uint32_t options)
{
	uint32_t match = events & desired;

	return (((options & WAIT_ALL) != 0U) && (match != desired)) ? 0U : match;
}

/*
 * Other contexts run once the lock is dropped. Record the events the call
 * produced and replace them with arbitrary ones, so that a proof fails if the
 * call depends on the events after dropping the lock.
 */
static void event_released(void)
{
	released.valid = true;
	released.events = event.events;
	event.events = nondet_uint();
	released.events_after = event.events;
}

/* The caller waits. A context that posts events gives it the events it is woken with. */
static void caller_pended(void)
{
	pended.desired = current.events;
	pended.options = current.event_options;

	event_released();

	pended.received = nondet_uint();
	current.events = pended.received;
}

/* Set up an arbitrary event object meeting the invariant. */
static void event_setup(void)
{
	size_t n = nondet_size();

	cbmc_kernel_model_init(event_released);
	cbmc_km.on_pend = caller_pended;
	released.valid = false;

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;

	__CPROVER_havoc_object(&event);
	z_waitq_init(&event.wait_q);
	__CPROVER_assume(n <= CBMC_MAX_WAITERS);
	cbmc_waitq_fill(&event.wait_q, waiters, n);

	before.events = event.events;
	before.n = n;
	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		uint32_t desired = waiters[i]->events;
		uint32_t options = waiters[i]->event_options;

		if (i < n) {
			__CPROVER_assume(desired != 0U);
			__CPROVER_assume((options & ~(WAIT_ALL | OPTION_RESET | OPTION_CLEAR)) ==
					 0U);
			__CPROVER_assume(matching(desired, event.events, options) == 0U);
		}
		before.desired[i] = desired;
		before.options[i] = options;
	}
}

/*
 * Return the events the call produced and check how it handled the lock:
 * dropped as often as expected, and with no write to the events afterwards.
 */
static uint32_t event_result(bool irq_locked, unsigned int releases)
{
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(cbmc_km.releases == (irq_locked ? 0U : releases),
			 "the lock is dropped once if taken, unless the caller holds it");

	if (!released.valid) {
		return event.events;
	}

	__CPROVER_assert(event.events == released.events_after,
			 "the events are not written after the lock is dropped");

	return released.events;
}

/* The waiters and their conditions are those before the call. */
static bool waiters_unchanged(void)
{
	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < before.n) && ((waiters[i]->events != before.desired[i]) ||
				       (waiters[i]->event_options != before.options[i]))) {
			return false;
		}
	}

	return cbmc_waitq_is(&event.wait_q, waiters, before.n) && (cbmc_km.readied == 0U);
}

/*
 * A change of the events to the given value: every waiter whose condition the
 * new events meet is woken with the events that meet it, in queue order, the
 * others keep waiting, and the events a woken waiter asked to clear are
 * removed.
 */
static void check_post(bool irq_locked, uint32_t events)
{
	struct k_thread *kept[CBMC_MAX_WAITERS];
	size_t n_kept = 0U;
	size_t n_woken = 0U;
	uint32_t cleared = 0U;
	uint32_t result = event_result(irq_locked, 1U);

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		uint32_t match = matching(before.desired[i], events, before.options[i]);

		if (i >= before.n) {
			continue;
		}

		__CPROVER_assert(waiters[i]->event_options == before.options[i],
				 "the options of a waiter are unchanged");

		if (match != 0U) {
			__CPROVER_assert((cbmc_km.ready[n_woken] == waiters[i]) &&
					 cbmc_thread_woken_with(waiters[i], 0),
					 "a waiter whose condition is met is woken in queue order");
			__CPROVER_assert(waiters[i]->events == match,
					 "a woken waiter gets the events that meet its condition");
			if ((before.options[i] & OPTION_CLEAR) != 0U) {
				cleared |= match;
			}
			n_woken++;
		} else {
			__CPROVER_assert(waiters[i]->events == before.desired[i],
					 "a waiter whose condition is not met is unchanged");
			kept[n_kept] = waiters[i];
			n_kept++;
		}
	}

	__CPROVER_assert(cbmc_km.readied == n_woken, "no other thread is readied");
	__CPROVER_assert(cbmc_waitq_is(&event.wait_q, kept, n_kept),
			 "the other waiters keep waiting in order");
	__CPROVER_assert(result == (events & ~cleared),
			 "the events are the new ones without those a woken waiter clears");
	__CPROVER_assert(cbmc_km.reschedules == 1U, "the scheduler is invoked");
	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		__CPROVER_assert((i >= before.n) ||
				 (matching(before.desired[i], events, before.options[i]) != 0U) ||
				 (matching(before.desired[i], result, before.options[i]) == 0U),
				 "the events meet the condition of no thread left waiting");
	}
}

/*
 * A wait for events: the events present are returned if they meet the
 * condition, and removed if the caller asked for that. Otherwise the caller
 * pends with its condition unless it may not wait, and returns the events it
 * is woken with or 0. A reset discards the events present first.
 */
static void check_wait(bool all, bool safe)
{
	uint32_t events = nondet_uint();
	bool reset = nondet_bool();
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	uint32_t options = (all ? WAIT_ALL : 0U) | (safe ? OPTION_CLEAR : 0U) |
			   (reset ? OPTION_RESET : 0U);
	bool untouched = (events == 0U) && !reset;
	bool irq_locked;
	uint32_t present;
	uint32_t match;
	uint32_t result;
	uint32_t ret;

	event_setup();
	irq_locked = cbmc_km.irq_locked;

	/* API precondition: only K_NO_WAIT is allowed in an ISR. */
	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	if (all && safe) {
		ret = k_event_wait_all_safe(&event, events, reset, timeout);
	} else if (all) {
		ret = k_event_wait_all(&event, events, reset, timeout);
	} else if (safe) {
		ret = k_event_wait_safe(&event, events, reset, timeout);
	} else {
		ret = k_event_wait(&event, events, reset, timeout);
	}

	result = event_result(irq_locked, untouched ? 0U : 1U);
	present = reset ? 0U : before.events;
	match = matching(events, present, options);

	__CPROVER_assert(waiters_unchanged(), "the waiters are unchanged");
	__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");

	if (events == 0U) {
		__CPROVER_assert(ret == 0U, "a wait for no event returns 0");
		__CPROVER_assert(result == present, "the events are unchanged unless reset");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else if (match != 0U) {
		__CPROVER_assert(ret == match, "the events that meet the condition are returned");
		__CPROVER_assert(result == (safe ? (present & ~match) : present),
				 "the events returned are removed only if the caller asks for it");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == 0U, "events that are not present are not waited for");
		__CPROVER_assert(result == present, "the events are unchanged unless reset");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else {
		__CPROVER_assert((cbmc_km.pends == 1U) && (cbmc_km.pend_wait_q == &event.wait_q) &&
				 K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout),
				 "the caller pends on the event object with the given timeout");
		__CPROVER_assert((pended.desired == events) && (pended.options == options),
				 "the caller pends with its condition");
		__CPROVER_assert(result == present, "the events are unchanged unless reset");
		__CPROVER_assert(ret == ((cbmc_km.pend_ret == 0) ? pended.received : 0U),
				 "the events the caller is woken with are returned, or 0");
	}
}

/*
 * k_event_init() produces an event object with no events and no waiters.
 */
void proof_k_event_init(void)
{
	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&event);

	/* API precondition: not called from an ISR. */
	__CPROVER_assume(!arch_is_in_isr());

	k_event_init(&event);

	__CPROVER_assert(event.events == 0U, "no event is set");
	__CPROVER_assert(cbmc_waitq_is(&event.wait_q, waiters, 0), "no thread waits");
}

/*
 * k_event_post() adds events and returns which of them were set before.
 */
void proof_k_event_post(void)
{
	uint32_t events = nondet_uint();
	bool irq_locked;
	uint32_t ret;

	event_setup();
	irq_locked = cbmc_km.irq_locked;

	ret = k_event_post(&event, events);

	__CPROVER_assert(ret == (before.events & events),
			 "the posted events set before are returned");
	check_post(irq_locked, before.events | events);
}

/*
 * k_event_set() replaces the events and returns those set before.
 */
void proof_k_event_set(void)
{
	uint32_t events = nondet_uint();
	bool irq_locked;
	uint32_t ret;

	event_setup();
	irq_locked = cbmc_km.irq_locked;

	ret = k_event_set(&event, events);

	__CPROVER_assert(ret == before.events, "the events set before are returned");
	check_post(irq_locked, events);
}

/*
 * k_event_set_masked() replaces the events of a mask and returns which of
 * them were set before.
 */
void proof_k_event_set_masked(void)
{
	uint32_t events = nondet_uint();
	uint32_t mask = nondet_uint();
	bool irq_locked;
	uint32_t ret;

	event_setup();
	irq_locked = cbmc_km.irq_locked;

	ret = k_event_set_masked(&event, events, mask);

	__CPROVER_assert(ret == (before.events & mask),
			 "the events of the mask set before are returned");
	check_post(irq_locked, (before.events & ~mask) | (events & mask));
}

/*
 * k_event_clear() removes events and returns which of them were set before.
 */
void proof_k_event_clear(void)
{
	uint32_t events = nondet_uint();
	bool irq_locked;
	uint32_t ret;

	event_setup();
	irq_locked = cbmc_km.irq_locked;

	ret = k_event_clear(&event, events);

	__CPROVER_assert(ret == (before.events & events),
			 "the cleared events set before are returned");
	check_post(irq_locked, before.events & ~events);
	__CPROVER_assert(cbmc_km.readied == 0U, "removing events wakes no waiter");
}

/* k_event_wait() waits for any of the events and leaves them set. */
void proof_k_event_wait(void)
{
	check_wait(false, false);
}

/* k_event_wait_all() waits for all of the events and leaves them set. */
void proof_k_event_wait_all(void)
{
	check_wait(true, false);
}

/* k_event_wait_safe() waits for any of the events and removes those it returns. */
void proof_k_event_wait_safe(void)
{
	check_wait(false, true);
}

/* k_event_wait_all_safe() waits for all of the events and removes them. */
void proof_k_event_wait_all_safe(void)
{
	check_wait(true, true);
}

/*
 * From initialization on, any sequence of non-blocking operations by a single
 * context keeps the events equal to those of a set of bits.
 */
void proof_k_event_sequence(void)
{
	uint32_t set = 0U;

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;
	__CPROVER_havoc_object(&event);
	__CPROVER_assume(!arch_is_in_isr());

	k_event_init(&event);

	for (size_t i = 0; i < SEQUENCE_STEPS; i++) {
		uint32_t events = nondet_uint();
		uint32_t mask = nondet_uint();
		bool reset = nondet_bool();
		uint32_t match;

		switch (nondet_uint() % 6U) {
		case 0U:
			__CPROVER_assert(k_event_post(&event, events) == (set & events),
					 "the posted events set before are returned");
			set |= events;
			break;
		case 1U:
			__CPROVER_assert(k_event_set_masked(&event, events, mask) == (set & mask),
					 "the events of the mask set before are returned");
			set = (set & ~mask) | (events & mask);
			break;
		case 2U:
			__CPROVER_assert(k_event_clear(&event, events) == (set & events),
					 "the cleared events set before are returned");
			set &= ~events;
			break;
		case 3U:
			if (reset) {
				set = 0U;
			}
			__CPROVER_assert(k_event_wait(&event, events, reset, K_NO_WAIT) ==
					 (set & events),
					 "any of the events that are set are returned");
			break;
		case 4U:
			if (reset) {
				set = 0U;
			}
			match = ((set & events) == events) ? events : 0U;
			__CPROVER_assert(k_event_wait_all_safe(&event, events, reset, K_NO_WAIT) ==
					 match,
					 "the events are returned if all of them are set");
			set &= ~match;
			break;
		default:
			__CPROVER_assert(k_event_test(&event, mask) == (set & mask),
					 "the events of the mask that are set are returned");
			break;
		}

		__CPROVER_assert(event.events == set, "the events are those of the set");
	}

	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.readied == 0U),
			 "no thread pends or is readied");
}
