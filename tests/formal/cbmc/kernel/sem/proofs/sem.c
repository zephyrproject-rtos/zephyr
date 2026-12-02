/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel semaphore, kernel/sem.c.
 *
 * Each proof_*() function starts from an arbitrary semaphore that satisfies
 * the semaphore invariant, calls one API function with arbitrary arguments and
 * asserts the resulting state, return value and scheduler requests.
 *
 * Semaphore invariant: the limit is not zero, the count does not exceed the
 * limit, and threads wait only while the count is zero.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

/* Operations per run of the sequence proof. */
#define SEQUENCE_STEPS 4

static struct k_sem sem;
CBMC_WAITERS_DEFINE(waiters);

/* Count the operation left behind when it dropped the lock. */
static struct {
	bool valid;
	unsigned int count;
	unsigned int count_after;
} released;

/*
 * Other contexts run once the lock is dropped. Record the count the operation
 * produced and replace it with an arbitrary one, so that a proof fails if the
 * operation depends on the count after dropping the lock.
 */
static void sem_released(void)
{
	released.valid = true;
	released.count = sem.count;
	sem.count = nondet_uint();
	released.count_after = sem.count;
}

/* Set up an arbitrary semaphore meeting the invariant. Returns the number of waiters. */
static size_t sem_setup(void)
{
	size_t n = nondet_size();

	cbmc_kernel_model_init(sem_released);
	released.valid = false;

	__CPROVER_havoc_object(&sem);
	z_waitq_init(&sem.wait_q);
	__CPROVER_assume(sem.limit != 0U);
	__CPROVER_assume(sem.count <= sem.limit);
	__CPROVER_assume(n <= CBMC_MAX_WAITERS);
	__CPROVER_assume((sem.count == 0U) || (n == 0U));
	cbmc_waitq_fill(&sem.wait_q, waiters, n);

	return n;
}

/*
 * Return the count the operation produced and check how it handled the lock:
 * dropped exactly once if the caller did not hold it, never otherwise, and
 * with no write to the count afterwards.
 */
static unsigned int sem_result(bool irq_locked)
{
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(cbmc_km.releases == (irq_locked ? 0U : 1U),
			 "the lock is dropped once unless the caller holds it");

	if (!released.valid) {
		return sem.count;
	}

	__CPROVER_assert(sem.count == released.count_after,
			 "the count is not written after the lock is dropped");

	return released.count;
}

/*
 * k_sem_init() rejects a zero limit and an initial count above the limit
 * without touching the semaphore, and otherwise produces a semaphore with the
 * requested count and limit and no waiters.
 */
void proof_k_sem_init(void)
{
	unsigned int initial_count = nondet_uint();
	unsigned int limit = nondet_uint();
	struct k_sem before;
	int ret;

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&sem);
	before = sem;

	ret = k_sem_init(&sem, initial_count, limit);

	if ((limit == 0U) || (initial_count > limit)) {
		__CPROVER_assert(ret == -EINVAL, "invalid arguments are rejected");
		__CPROVER_assert((sem.count == before.count) && (sem.limit == before.limit) &&
				 (sem.wait_q.waitq.head == before.wait_q.waitq.head) &&
				 (sem.wait_q.waitq.tail == before.wait_q.waitq.tail),
				 "a rejected call leaves the semaphore unchanged");
	} else {
		__CPROVER_assert(ret == 0, "valid arguments are accepted");
		__CPROVER_assert(sem.count == initial_count, "the count is the initial count");
		__CPROVER_assert(sem.limit == limit, "the limit is set");
		__CPROVER_assert(cbmc_waitq_is(&sem.wait_q, waiters, 0), "no thread waits");
#ifdef CONFIG_POLL
		__CPROVER_assert(sys_dlist_is_empty(&sem.poll_events),
				 "no poll event is registered");
#endif
	}
}

/*
 * k_sem_give() hands the semaphore to the first waiter if there is one,
 * leaving the count at zero, and otherwise increments the count unless it is
 * at the limit.
 */
void proof_k_sem_give(void)
{
	size_t n = sem_setup();
	bool irq_locked = cbmc_km.irq_locked;
	unsigned int count = sem.count;
	unsigned int limit = sem.limit;
	unsigned int result;

	k_sem_give(&sem);

	result = sem_result(irq_locked);

	__CPROVER_assert(sem.limit == limit, "the limit is unchanged");
	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");

	if (n > 0U) {
		__CPROVER_assert(result == 0U, "the count stays zero when a thread waits");
		__CPROVER_assert((cbmc_km.readied == 1U) && (cbmc_km.ready[0] == waiters[0]),
				 "exactly the first waiter is readied");
		__CPROVER_assert(cbmc_thread_woken_with(waiters[0], 0),
				 "the first waiter obtains the semaphore");
		__CPROVER_assert(cbmc_waitq_is(&sem.wait_q, &waiters[1], n - 1U),
				 "the other waiters keep waiting in order");
		__CPROVER_assert(cbmc_km.reschedules == 1U, "the scheduler is invoked");
		__CPROVER_assert(cbmc_km.polls == 0U, "no poll event is signaled");
	} else {
		__CPROVER_assert(result == ((count < limit) ? (count + 1U) : limit),
				 "the count is incremented up to the limit");
		__CPROVER_assert(cbmc_km.readied == 0U, "no thread is readied");
		__CPROVER_assert(cbmc_waitq_is(&sem.wait_q, waiters, 0), "no thread waits");
#ifdef CONFIG_POLL
		__CPROVER_assert((cbmc_km.polls == 1U) &&
				 (cbmc_km.poll_state == K_POLL_STATE_SEM_AVAILABLE),
				 "the semaphore is signaled as available to pollers");
		__CPROVER_assert(cbmc_km.reschedules == (cbmc_km.poll_ret ? 1U : 0U),
				 "the scheduler is invoked if a poller was woken");
#else
		__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");
#endif
	}
}

/*
 * k_sem_take() decrements a non-zero count and returns 0. With a zero count it
 * returns -EBUSY without waiting if the timeout is K_NO_WAIT, and otherwise
 * pends the caller on the semaphore with the given timeout and returns the
 * result of the wait.
 */
void proof_k_sem_take(void)
{
	size_t n = sem_setup();
	bool irq_locked = cbmc_km.irq_locked;
	unsigned int count = sem.count;
	unsigned int limit = sem.limit;
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	unsigned int result;
	int ret;

	/* API precondition: only K_NO_WAIT is allowed in an ISR. */
	__CPROVER_assume(!arch_is_in_isr() || K_TIMEOUT_EQ(timeout, K_NO_WAIT));

	ret = k_sem_take(&sem, timeout);

	result = sem_result(irq_locked);

	__CPROVER_assert(sem.limit == limit, "the limit is unchanged");
	__CPROVER_assert(cbmc_km.readied == 0U, "no thread is readied");
	__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");
	__CPROVER_assert(cbmc_waitq_is(&sem.wait_q, waiters, n), "the waiters are unchanged");

	if (count > 0U) {
		__CPROVER_assert(ret == 0, "an available semaphore is taken");
		__CPROVER_assert(result == (count - 1U), "the count is decremented");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == -EBUSY, "an unavailable semaphore is not waited for");
		__CPROVER_assert(result == 0U, "the count stays zero");
		__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	} else {
		__CPROVER_assert((cbmc_km.pends == 1U) && (cbmc_km.pend_wait_q == &sem.wait_q) &&
				 K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout),
				 "the caller pends on the semaphore with the given timeout");
		__CPROVER_assert(ret == cbmc_km.pend_ret, "the result of the wait is returned");
		__CPROVER_assert(result == 0U, "the count stays zero");
	}
}

/*
 * k_sem_reset() sets the count to zero and makes every waiter return -EAGAIN.
 */
void proof_k_sem_reset(void)
{
	size_t n = sem_setup();
	bool irq_locked = cbmc_km.irq_locked;
	unsigned int limit = sem.limit;
	unsigned int result;

	k_sem_reset(&sem);

	result = sem_result(irq_locked);

	__CPROVER_assert(result == 0U, "the count is zero");
	__CPROVER_assert(sem.limit == limit, "the limit is unchanged");
	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");
	__CPROVER_assert(cbmc_waitq_is(&sem.wait_q, waiters, 0), "no thread waits");
	__CPROVER_assert(cbmc_km.readied == n, "every waiter is readied");
	__CPROVER_assert(cbmc_km.reschedules == ((n > 0U) ? 1U : 0U),
			 "the scheduler is invoked if a thread was readied");

	for (size_t i = 0; i < n; i++) {
		__CPROVER_assert(cbmc_km.ready[i] == waiters[i],
				 "the waiters are readied in queue order");
		__CPROVER_assert(cbmc_thread_woken_with(waiters[i], -EAGAIN),
				 "each waiter returns -EAGAIN");
	}
}

/*
 * k_sem_count_get() returns the count and has no other effect.
 */
void proof_k_sem_count_get(void)
{
	size_t n = sem_setup();
	bool irq_locked = cbmc_km.irq_locked;
	unsigned int count = sem.count;
	unsigned int limit = sem.limit;

	__CPROVER_assert(k_sem_count_get(&sem) == count, "the count is returned");

	__CPROVER_assert((sem.count == count) && (sem.limit == limit),
			 "the semaphore is unchanged");
	__CPROVER_assert(cbmc_waitq_is(&sem.wait_q, waiters, n), "the waiters are unchanged");
	__CPROVER_assert((cbmc_km.irq_locked == irq_locked) && (cbmc_km.releases == 0U),
			 "the lock is not used");
}

/*
 * From initialization on, any sequence of non-blocking operations by a single
 * context keeps the count equal to that of a saturating counter.
 */
void proof_k_sem_sequence(void)
{
	unsigned int count = nondet_uint();
	unsigned int limit = nondet_uint();

	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&sem);
	__CPROVER_assume(k_sem_init(&sem, count, limit) == 0);

	for (size_t i = 0; i < SEQUENCE_STEPS; i++) {
		switch (nondet_uint() % 3U) {
		case 0:
			k_sem_give(&sem);
			count += (count < limit) ? 1U : 0U;
			break;
		case 1:
			if (count > 0U) {
				__CPROVER_assert(k_sem_take(&sem, K_NO_WAIT) == 0,
						 "an available semaphore is taken");
				count--;
			} else {
				__CPROVER_assert(k_sem_take(&sem, K_NO_WAIT) == -EBUSY,
						 "an unavailable semaphore is not waited for");
			}
			break;
		default:
			k_sem_reset(&sem);
			count = 0U;
			break;
		}

		__CPROVER_assert(k_sem_count_get(&sem) == count,
				 "the count matches the saturating counter");
		__CPROVER_assert((sem.limit == limit) && (count <= limit),
				 "the limit is respected");
	}

	__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.readied == 0U),
			 "no thread pends or is readied");
}
