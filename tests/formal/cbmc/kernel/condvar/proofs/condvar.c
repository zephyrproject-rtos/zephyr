/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel condition variable, kernel/condvar.c.
 *
 * Each proof_*() function starts from an arbitrary condition variable with
 * arbitrary waiters, calls one API function with arbitrary arguments and
 * asserts which waiters are woken, the return value and the scheduler
 * requests.
 *
 * A wait unlocks and locks a mutex. The mutex is not analyzed again here: its
 * own proofs cover kernel/mutex.c, and this file replaces k_mutex_unlock() and
 * k_mutex_lock() by functions that record how and when the wait calls them and
 * return an arbitrary result.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

static struct k_condvar condvar;
static struct k_mutex mutex;
static struct k_thread current;
CBMC_WAITERS_DEFINE(waiters);

/* Number of threads that wait on the condition variable before the call. */
static size_t n_waiters;

/* A call of the mutex API: its arguments and the state it is made in. */
struct mutex_call {
	unsigned int calls;
	struct k_mutex *mutex;
	k_timeout_t timeout;
	/* The interrupt lock is held. */
	bool irq_locked;
	/* Times the caller pended and dropped the lock before the call. */
	unsigned int pends;
	unsigned int releases;
};

static struct mutex_call unlock_call;
static struct mutex_call lock_call;

/* Calls of the mutex API made before the caller pended. */
static struct {
	unsigned int unlocks;
	unsigned int locks;
} at_pend;

static void record(struct mutex_call *call, struct k_mutex *m, k_timeout_t timeout)
{
	call->calls++;
	call->mutex = m;
	call->timeout = timeout;
	call->irq_locked = cbmc_km.irq_locked;
	call->pends = cbmc_km.pends;
	call->releases = cbmc_km.releases;
}

int z_impl_k_mutex_unlock(struct k_mutex *m)
{
	record(&unlock_call, m, K_NO_WAIT);

	return nondet_int();
}

int z_impl_k_mutex_lock(struct k_mutex *m, k_timeout_t timeout)
{
	record(&lock_call, m, timeout);

	return nondet_int();
}

static void caller_pended(void)
{
	at_pend.unlocks = unlock_call.calls;
	at_pend.locks = lock_call.calls;
}

/* Set up an arbitrary condition variable. */
static void condvar_setup(void)
{
	n_waiters = nondet_size();

	cbmc_kernel_model_init(NULL);
	cbmc_km.on_pend = caller_pended;
	unlock_call.calls = 0U;
	lock_call.calls = 0U;
	at_pend.unlocks = 0U;
	at_pend.locks = 0U;

	__CPROVER_havoc_object(&current);
	_kernel.cpus[0].current = &current;

	__CPROVER_havoc_object(&condvar);
	z_waitq_init(&condvar.wait_q);
	__CPROVER_assume(n_waiters <= CBMC_MAX_WAITERS);
	cbmc_waitq_fill(&condvar.wait_q, waiters, n_waiters);
}

/* The first threads were woken with 0, in queue order, and the others keep waiting. */
static bool first_woken(size_t count)
{
	if (cbmc_km.readied != count) {
		return false;
	}

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < count) &&
		    ((cbmc_km.ready[i] != waiters[i]) || !cbmc_thread_woken_with(waiters[i], 0))) {
			return false;
		}
	}

	return cbmc_waitq_is(&condvar.wait_q, &waiters[count], n_waiters - count);
}

/*
 * k_condvar_init() produces a condition variable with no waiters.
 */
void proof_k_condvar_init(void)
{
	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&condvar);

	__CPROVER_assert(k_condvar_init(&condvar) == 0, "the initialization succeeds");
	__CPROVER_assert(cbmc_waitq_is(&condvar.wait_q, waiters, 0), "no thread waits");
}

/*
 * k_condvar_signal() wakes the first waiter, if there is one.
 */
void proof_k_condvar_signal(void)
{
	bool irq_locked;
	size_t woken;

	condvar_setup();
	irq_locked = cbmc_km.irq_locked;
	woken = (n_waiters != 0U) ? 1U : 0U;

	__CPROVER_assert(k_condvar_signal(&condvar) == 0, "the signal succeeds");

	__CPROVER_assert(first_woken(woken),
			 "exactly the first waiter is woken and the others keep waiting");
	__CPROVER_assert(cbmc_km.reschedules == woken,
			 "the scheduler is invoked if a thread was woken");
	__CPROVER_assert((cbmc_km.irq_locked == irq_locked) &&
			 (cbmc_km.releases == (irq_locked ? 0U : 1U)),
			 "the lock is dropped once unless the caller holds it");
	__CPROVER_assert((cbmc_km.pends == 0U) && (unlock_call.calls == 0U) &&
			 (lock_call.calls == 0U),
			 "the caller does not pend and no mutex is used");
}

/*
 * k_condvar_broadcast() wakes every waiter and returns their number.
 */
void proof_k_condvar_broadcast(void)
{
	bool irq_locked;

	condvar_setup();
	irq_locked = cbmc_km.irq_locked;

	__CPROVER_assert(k_condvar_broadcast(&condvar) == (int)n_waiters,
			 "the number of woken threads is returned");

	__CPROVER_assert(first_woken(n_waiters), "every waiter is woken, in queue order");
	__CPROVER_assert(cbmc_km.reschedules == ((n_waiters != 0U) ? 1U : 0U),
			 "the scheduler is invoked if a thread was woken");
	__CPROVER_assert((cbmc_km.irq_locked == irq_locked) &&
			 (cbmc_km.releases == (irq_locked ? 0U : 1U)),
			 "the lock is dropped once unless the caller holds it");
	__CPROVER_assert((cbmc_km.pends == 0U) && (unlock_call.calls == 0U) &&
			 (lock_call.calls == 0U),
			 "the caller does not pend and no mutex is used");
}

/*
 * k_condvar_wait() returns -EAGAIN at once if the timeout is K_NO_WAIT and
 * leaves the mutex alone. Otherwise it unlocks the mutex and pends the caller
 * on the condition variable without dropping the lock in between, locks the
 * mutex again without a time limit once the wait is over, and returns the
 * result of the wait.
 */
void proof_k_condvar_wait(void)
{
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	bool irq_locked;
	int ret;

	condvar_setup();
	irq_locked = cbmc_km.irq_locked;

	/* API precondition: a thread waits, not an ISR. */
	__CPROVER_assume(!arch_is_in_isr());

	ret = k_condvar_wait(&condvar, &mutex, timeout);

	__CPROVER_assert(first_woken(0U), "the waiters are unchanged");
	__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");

	if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == -EAGAIN, "a wait that may not wait fails");
		__CPROVER_assert((unlock_call.calls == 0U) && (lock_call.calls == 0U),
				 "the mutex is neither unlocked nor locked");
		__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.releases == 0U),
				 "the caller does not pend and the lock is not used");
		return;
	}

	__CPROVER_assert((cbmc_km.pends == 1U) && (cbmc_km.pend_wait_q == &condvar.wait_q) &&
			 K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout),
			 "the caller pends on the condition variable with the given timeout");
	__CPROVER_assert((unlock_call.calls == 1U) && (unlock_call.mutex == &mutex),
			 "the mutex is unlocked once");
	__CPROVER_assert((at_pend.unlocks == 1U) && unlock_call.irq_locked &&
			 (unlock_call.releases == 0U),
			 "the mutex is unlocked before the caller pends, with the lock held since");
	__CPROVER_assert((lock_call.calls == 1U) && (lock_call.mutex == &mutex) &&
			 K_TIMEOUT_EQ(lock_call.timeout, K_FOREVER),
			 "the mutex is locked once, without a time limit");
	__CPROVER_assert((at_pend.locks == 0U) && (lock_call.pends == 1U) &&
			 (lock_call.irq_locked == irq_locked),
			 "the mutex is locked after the wait, with the lock dropped");
	__CPROVER_assert(cbmc_km.releases == (irq_locked ? 0U : 1U),
			 "the lock is dropped once, when the caller pends");
	__CPROVER_assert(ret == cbmc_km.pend_ret, "the result of the wait is returned");
}
