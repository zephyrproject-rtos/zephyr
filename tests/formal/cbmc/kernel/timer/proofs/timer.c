/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel timer, kernel/timer.c.
 *
 * Each proof_*() function starts from an arbitrary timer, calls one API
 * function or the expiry handler with arbitrary arguments and asserts the
 * resulting status, what is asked of the timeout queue, which callbacks run
 * and which waiter is woken.
 *
 * The status of a timer is a count of expiries and a flag that is set while
 * an expiry is pending. The timeout queue is part of the kernel model, which
 * records what is added to it and removed from it; the proof of the expiry
 * handler calls the handler as the timeout queue does.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <ksched.h>
#include <timeout_q.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

/* The flag and the largest count of the status, as kernel/timer.c defines them. */
#define TIMER_ARMED 0x80000000U
#define COUNT_MAX   0x7fffffffU

/* Entry points of the kernel: the handler of the timeout and the cleanup of a timer. */
void z_timer_expiration_handler(struct _timeout *t);
int z_timer_cleanup(struct k_timer *timer, bool locked);

static struct k_timer timer;
static struct k_thread current;
CBMC_WAITERS_DEFINE(waiters);

/* Timer before the call. */
static struct {
	uint32_t status;
	k_timeout_t period;
	bool active;
	bool has_expiry_fn;
	bool has_stop_fn;
	void *user_data;
	size_t n_waiters;
} before;

/* Calls of the functions of the timer and the state they were made in. */
static struct {
	unsigned int expiries;
	unsigned int stops;
	bool wrong_timer;
	bool unlocked_differs;
	/* Status and requests to the timeout queue at the time of the call. */
	uint32_t status;
	unsigned int timeout_adds;
	unsigned int readied;
} callbacks;

/* The interrupt lock state the caller had. */
static bool caller_irq_locked;

/* Status other contexts leave when the caller resumes from a wait. */
static uint32_t status_resumed;

static void callback(struct k_timer *t)
{
	callbacks.wrong_timer = callbacks.wrong_timer || (t != &timer);
	/* A function of the timer runs without the lock of the timers. */
	callbacks.unlocked_differs = callbacks.unlocked_differs ||
				     (cbmc_km.irq_locked != caller_irq_locked);
	callbacks.status = timer.status;
	callbacks.timeout_adds = cbmc_km.timeout_adds;
	callbacks.readied = cbmc_km.readied;
}

static void expiry_fn(struct k_timer *t)
{
	callbacks.expiries++;
	callback(t);
}

static void stop_fn(struct k_timer *t)
{
	callbacks.stops++;
	callback(t);
}

/* The caller waits for the timer: an expiry or a stop leaves an arbitrary status. */
static void caller_pended(void)
{
	status_resumed = nondet_uint();
	timer.status = status_resumed;
}

/* Set up an arbitrary timer. */
static void timer_setup(void)
{
	size_t n_waiters = nondet_size();

	cbmc_kernel_model_init(NULL);
	cbmc_km.on_pend = caller_pended;
	caller_irq_locked = cbmc_km.irq_locked;

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;

	__CPROVER_havoc_object(&timer);
	z_waitq_init(&timer.wait_q);
	__CPROVER_assume(n_waiters <= CBMC_MAX_WAITERS);
	cbmc_waitq_fill(&timer.wait_q, waiters, n_waiters);

	before.active = nondet_bool();
	before.has_expiry_fn = nondet_bool();
	before.has_stop_fn = nondet_bool();
	cbmc_timeout_set(&timer.timeout, before.active);
	timer.expiry_fn = before.has_expiry_fn ? expiry_fn : NULL;
	timer.stop_fn = before.has_stop_fn ? stop_fn : NULL;

	before.status = timer.status;
	before.period = timer.period;
	before.user_data = timer.user_data;
	before.n_waiters = n_waiters;

	callbacks.expiries = 0U;
	callbacks.stops = 0U;
	callbacks.wrong_timer = false;
	callbacks.unlocked_differs = false;
}

/* The first threads were readied, in queue order, and the others keep waiting. */
static bool first_readied(size_t count)
{
	if (cbmc_km.readied != count) {
		return false;
	}

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < count) &&
		    ((cbmc_km.ready[i] != waiters[i]) || (waiters[i]->base.pended_on != NULL) ||
		     ((waiters[i]->base.thread_state & _THREAD_PENDING) != 0U))) {
			return false;
		}
	}

	return cbmc_waitq_is(&timer.wait_q, &waiters[count], before.n_waiters - count);
}

/* The functions, the period and the user data of the timer are those before the call. */
static bool settings_unchanged(void)
{
	return (timer.expiry_fn == (before.has_expiry_fn ? expiry_fn : NULL)) &&
	       (timer.stop_fn == (before.has_stop_fn ? stop_fn : NULL)) &&
	       K_TIMEOUT_EQ(timer.period, before.period) && (timer.user_data == before.user_data);
}

/* The lock was dropped the given number of times, unless the caller holds it. */
static bool lock_dropped(unsigned int times)
{
	return (cbmc_km.irq_locked == caller_irq_locked) &&
	       (cbmc_km.releases == (caller_irq_locked ? 0U : times));
}

/*
 * k_timer_init() produces a timer that is not running, has no expiry counted
 * and no waiters, with the functions given.
 */
void proof_k_timer_init(void)
{
	bool has_expiry_fn = nondet_bool();
	bool has_stop_fn = nondet_bool();

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&timer);

	k_timer_init(&timer, has_expiry_fn ? expiry_fn : NULL, has_stop_fn ? stop_fn : NULL);

	__CPROVER_assert((timer.expiry_fn == (has_expiry_fn ? expiry_fn : NULL)) &&
			 (timer.stop_fn == (has_stop_fn ? stop_fn : NULL)),
			 "the timer has the functions given");
	__CPROVER_assert(timer.status == 0U, "the timer is not running and counted no expiry");
	__CPROVER_assert(z_is_inactive_timeout(&timer.timeout), "no timeout is queued");
	__CPROVER_assert(timer.user_data == NULL, "the timer has no user data");
	__CPROVER_assert(cbmc_waitq_is(&timer.wait_q, waiters, 0), "no thread waits");
}

/*
 * k_timer_start() does nothing for a duration of K_FOREVER. Otherwise it
 * cancels a pending expiry, clears the count of expiries and queues the first
 * expiry after the duration, with the period given.
 */
void proof_k_timer_start(void)
{
	k_timeout_t duration = {.ticks = nondet_ticks()};
	k_timeout_t period = {.ticks = nondet_ticks()};

	timer_setup();

	k_timer_start(&timer, duration, period);

	__CPROVER_assert(first_readied(0U) && (cbmc_km.reschedules == 0U), "no thread is woken");
	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	__CPROVER_assert((callbacks.expiries == 0U) && (callbacks.stops == 0U),
			 "no function of the timer is called");

	if (K_TIMEOUT_EQ(duration, K_FOREVER)) {
		__CPROVER_assert((timer.status == before.status) && settings_unchanged() &&
				 (z_is_inactive_timeout(&timer.timeout) == !before.active) &&
				 (cbmc_km.timeout_adds == 0U) && (cbmc_km.timeout_aborts == 0U),
				 "a timer that would never expire is left as it is");
		__CPROVER_assert(lock_dropped(0U), "the lock is not used");
		return;
	}

	__CPROVER_assert(timer.status == TIMER_ARMED,
			 "the timer is running and counted no expiry");
	__CPROVER_assert(K_TIMEOUT_EQ(timer.period, period), "the timer has the period given");
	__CPROVER_assert((cbmc_km.timeout_aborts == 1U) &&
			 (cbmc_km.timeout_aborted == &timer.timeout),
			 "a pending expiry is cancelled");
	__CPROVER_assert((cbmc_km.timeout_adds == 1U) && (cbmc_km.timeout == &timer.timeout) &&
			 (cbmc_km.timeout_fn == z_timer_expiration_handler) &&
			 K_TIMEOUT_EQ(cbmc_km.timeout_duration, duration) &&
			 !z_is_inactive_timeout(&timer.timeout),
			 "the first expiry is queued after the duration");
	__CPROVER_assert((timer.expiry_fn == (before.has_expiry_fn ? expiry_fn : NULL)) &&
			 (timer.stop_fn == (before.has_stop_fn ? stop_fn : NULL)) &&
			 (timer.user_data == before.user_data),
			 "the functions and the user data are unchanged");
	__CPROVER_assert(lock_dropped(1U), "the lock is dropped once unless the caller holds it");
}

/*
 * k_timer_stop() does nothing to a timer that is not running. Otherwise it
 * cancels the pending expiry, keeps the count of expiries, calls the stop
 * function without the lock and wakes the first waiter.
 */
void proof_k_timer_stop(void)
{
	bool armed;
	size_t woken;

	timer_setup();
	armed = (before.status & TIMER_ARMED) != 0U;
	woken = (armed && (before.n_waiters != 0U)) ? 1U : 0U;

	k_timer_stop(&timer);

	__CPROVER_assert(timer.status == (before.status & ~TIMER_ARMED),
			 "the timer is not running and keeps its count of expiries");
	__CPROVER_assert(settings_unchanged(), "the settings of the timer are unchanged");
	__CPROVER_assert((cbmc_km.timeout_adds == 0U) && (callbacks.expiries == 0U) &&
			 (cbmc_km.pends == 0U),
			 "nothing is queued, the timer does not expire, the caller does not pend");
	__CPROVER_assert(first_readied(woken), "the first waiter of a running timer is woken");
	__CPROVER_assert(cbmc_km.reschedules == woken,
			 "the scheduler is invoked if a thread was woken");

	if (!armed) {
		__CPROVER_assert((cbmc_km.timeout_aborts == 0U) && (callbacks.stops == 0U) &&
				 (z_is_inactive_timeout(&timer.timeout) == !before.active),
				 "a timer that is not running is left as it is");
		__CPROVER_assert(lock_dropped(1U), "the lock is dropped once");
		return;
	}

	__CPROVER_assert((cbmc_km.timeout_aborts == 1U) &&
			 (cbmc_km.timeout_aborted == &timer.timeout) &&
			 z_is_inactive_timeout(&timer.timeout),
			 "the pending expiry is cancelled");
	__CPROVER_assert(callbacks.stops == (before.has_stop_fn ? 1U : 0U),
			 "the stop function is called once, if there is one");
	__CPROVER_assert(!before.has_stop_fn ||
			 (!callbacks.wrong_timer && !callbacks.unlocked_differs &&
			  (callbacks.status == (before.status & ~TIMER_ARMED)) &&
			  (callbacks.readied == 0U)),
			 "the stop function runs without the lock, once the timer is stopped");
	__CPROVER_assert(lock_dropped(before.has_stop_fn ? 2U : 1U),
			 "the lock is dropped for the stop function and at the end");
}

/*
 * k_timer_status_get() returns the count of expiries and clears it.
 */
void proof_k_timer_status_get(void)
{
	uint32_t ret;

	timer_setup();

	ret = k_timer_status_get(&timer);

	__CPROVER_assert(ret == (before.status & COUNT_MAX), "the count of expiries is returned");
	__CPROVER_assert(timer.status == (before.status & TIMER_ARMED),
			 "the count is cleared and the timer keeps running or not");
	__CPROVER_assert(settings_unchanged() &&
			 (z_is_inactive_timeout(&timer.timeout) == !before.active) &&
			 (cbmc_km.timeout_adds == 0U) && (cbmc_km.timeout_aborts == 0U),
			 "the timer is otherwise unchanged");
	__CPROVER_assert(first_readied(0U) && (cbmc_km.reschedules == 0U), "no thread is woken");
	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	__CPROVER_assert((callbacks.expiries == 0U) && (callbacks.stops == 0U),
			 "no function of the timer is called");
	__CPROVER_assert(lock_dropped(1U), "the lock is dropped once unless the caller holds it");
}

/*
 * k_timer_status_sync() returns the count of expiries and clears it. If the
 * count is zero and the timer is running, it first waits, without a time
 * limit, for the timer to expire or to be stopped.
 */
void proof_k_timer_status_sync(void)
{
	bool waits;
	uint32_t status;
	uint32_t ret;

	timer_setup();
	waits = before.status == TIMER_ARMED;

	/* API precondition: not called from an ISR. */
	__CPROVER_assume(!arch_is_in_isr());

	ret = k_timer_status_sync(&timer);

	status = waits ? status_resumed : before.status;

	__CPROVER_assert(cbmc_km.pends == (waits ? 1U : 0U),
			 "the caller waits exactly if the timer is running and counted no expiry");
	__CPROVER_assert(!waits || ((cbmc_km.pend_wait_q == &timer.wait_q) &&
				    K_TIMEOUT_EQ(cbmc_km.pend_timeout, K_FOREVER)),
			 "the caller waits on the timer without a time limit");
	__CPROVER_assert(ret == (status & COUNT_MAX), "the count of expiries is returned");
	__CPROVER_assert(timer.status == (status & TIMER_ARMED),
			 "the count is cleared and the timer keeps running or not");
	__CPROVER_assert(settings_unchanged() && (cbmc_km.timeout_adds == 0U) &&
			 (cbmc_km.timeout_aborts == 0U),
			 "the timer is otherwise unchanged");
	__CPROVER_assert(first_readied(0U) && (cbmc_km.reschedules == 0U),
			 "no thread is woken and the scheduler is not invoked");
	__CPROVER_assert(lock_dropped(waits ? 2U : 1U),
			 "the lock is dropped for the wait and at the end");
}

/*
 * The expiry of a timer that is running and was not started again in the
 * meantime counts the expiry, queues the next one if the timer is periodic
 * and stops the timer if not, calls the expiry function without the lock and
 * wakes the first waiter. Any other expiry is ignored.
 */
void proof_k_timer_expiry(void)
{
	bool armed;
	bool periodic;
	uint32_t count;
	uint32_t status;
	size_t woken;

	timer_setup();
	armed = (before.status & TIMER_ARMED) != 0U;
	count = before.status & COUNT_MAX;
	periodic = !K_TIMEOUT_EQ(before.period, K_NO_WAIT) &&
		   !K_TIMEOUT_EQ(before.period, K_FOREVER);

	/* API precondition: the period is a number of ticks that the clock can hold. */
	__CPROVER_assume(!periodic ||
			 ((before.period.ticks > 0) && (before.period.ticks <= (INT64_MAX / 4))));

	z_timer_expiration_handler(&timer.timeout);

	__CPROVER_assert(settings_unchanged() && (cbmc_km.timeout_aborts == 0U) &&
			 (callbacks.stops == 0U) && (cbmc_km.pends == 0U),
			 "the settings are unchanged, nothing is cancelled, no wait");
	__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");

	if (before.active || !armed) {
		__CPROVER_assert((timer.status == before.status) && (cbmc_km.timeout_adds == 0U) &&
				 (callbacks.expiries == 0U) && first_readied(0U),
				 "the expiry of a timer started again or stopped is ignored");
		__CPROVER_assert(lock_dropped(1U), "the lock is dropped once");
		return;
	}

	status = ((count == COUNT_MAX) ? COUNT_MAX : (count + 1U)) | (periodic ? TIMER_ARMED : 0U);
	woken = (before.n_waiters != 0U) ? 1U : 0U;

	__CPROVER_assert(timer.status == status,
			 "the expiry is counted and only a periodic timer keeps running");
	__CPROVER_assert(periodic ? ((cbmc_km.timeout_adds == 1U) &&
				     (cbmc_km.timeout == &timer.timeout) &&
				     (cbmc_km.timeout_fn == z_timer_expiration_handler) &&
				     !z_is_inactive_timeout(&timer.timeout))
				  : ((cbmc_km.timeout_adds == 0U) &&
				     z_is_inactive_timeout(&timer.timeout)),
			 "the next expiry of a periodic timer is queued, and no other");
	__CPROVER_assert(callbacks.expiries == (before.has_expiry_fn ? 1U : 0U),
			 "the expiry function is called once, if there is one");
	__CPROVER_assert(!before.has_expiry_fn ||
			 (!callbacks.wrong_timer && !callbacks.unlocked_differs &&
			  (callbacks.status == status) &&
			  (callbacks.timeout_adds == (periodic ? 1U : 0U)) &&
			  (callbacks.readied == 0U)),
			 "the expiry function runs without the lock, once the expiry is counted");
	__CPROVER_assert(first_readied(woken) &&
			 ((woken == 0U) || cbmc_thread_woken_with(waiters[0], 0)),
			 "the first waiter is woken");
	__CPROVER_assert(lock_dropped(before.has_expiry_fn ? 2U : 1U),
			 "the lock is dropped for the expiry function and at the end");
}

/*
 * The cleanup of a timer refuses a timer with waiters. Otherwise it stops the
 * timer without calling the stop function.
 */
void proof_k_timer_cleanup(void)
{
	bool sched_locked = nondet_bool();
	int ret;

	timer_setup();

	/* API precondition: not called from an ISR. */
	__CPROVER_assume(!arch_is_in_isr());

	ret = sched_locked ? z_timer_cleanup(&timer, true) : k_timer_cleanup(&timer);

	__CPROVER_assert(settings_unchanged() && first_readied(0U) &&
			 (cbmc_km.reschedules == 0U) && (cbmc_km.pends == 0U),
			 "the settings are unchanged and no thread is woken");
	__CPROVER_assert((cbmc_km.timeout_adds == 0U) && (callbacks.expiries == 0U) &&
			 (callbacks.stops == 0U),
			 "nothing is queued and no function of the timer is called");
	__CPROVER_assert(lock_dropped(1U), "the lock is dropped once unless the caller holds it");

	if (before.n_waiters != 0U) {
		__CPROVER_assert(ret == -EAGAIN, "a timer with waiters is not cleaned up");
		__CPROVER_assert((timer.status == before.status) &&
				 (cbmc_km.timeout_aborts == 0U) &&
				 (z_is_inactive_timeout(&timer.timeout) == !before.active),
				 "the timer is left as it is");
	} else {
		__CPROVER_assert(ret == 0, "the cleanup succeeds");
		__CPROVER_assert((timer.status == (before.status & ~TIMER_ARMED)) &&
				 (cbmc_km.timeout_aborts == 1U) &&
				 z_is_inactive_timeout(&timer.timeout),
				 "the timer is stopped and its pending expiry cancelled");
	}
}
