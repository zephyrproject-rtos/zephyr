/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the kernel mutex, kernel/mutex.c.
 *
 * Each proof_*() function starts from an arbitrary mutex that is free, owned
 * by the current thread or owned by another thread, calls one API function
 * from thread context and asserts the resulting state, return value and
 * scheduler requests.
 *
 * The owner of the mutex, or the current thread if the mutex is free, may hold
 * a second mutex with a waiter of its own. Another thread that owns the mutex
 * may itself wait for a third mutex, whose owner waits for none, so priority
 * inheritance is covered for two levels of ownership. No thread waits for a
 * mutex the current thread owns: the proofs assume there is no deadlock.
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/slist.h>
#include <ksched.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

BUILD_ASSERT(Z_MUTEX_PI_ENABLED, "the proofs cover mutexes with priority inheritance");

/* The mutex under verification and its waiters. */
static struct k_mutex mutex;
CBMC_WAITERS_DEFINE(waiters);
static size_t n_waiters;

/* The second mutex and its waiter. */
static struct k_mutex other_mutex;
CBMC_WAITERS_DEFINE(other_waiters);
static bool other_held;

/* The calling thread and a second thread that may own the mutexes. */
static struct k_thread current;
static struct k_thread other;

/* The third mutex, which the second thread may wait for, and its owner. */
static struct k_mutex chain_mutex;
static struct k_thread chain_owner;
static bool chained;

/* State when the current thread pended. */
static struct {
	bool valid;
	struct k_mutex *pended_on;
	int owner_prio;
	int chain_owner_prio;
} pended;

/*
 * Other contexts run once the lock is dropped. When the current thread pends,
 * record what it left behind. The wait then ends in one of three ways: the
 * owner hands the mutex over, the wait times out with the mutex still owned,
 * or it times out and the mutex is released before the thread runs again.
 */
static void mutex_released(void)
{
	if ((cbmc_km.pends == 0U) || pended.valid) {
		return;
	}

	pended.valid = true;
	pended.pended_on = current.mutex_pended_on;
	pended.owner_prio = mutex.owner->base.prio;
	pended.chain_owner_prio = chain_owner.base.prio;

	if (cbmc_km.pend_ret == 0) {
		mutex.owner = &current;
	} else if ((n_waiters == 0U) && nondet_bool()) {
		mutex.owner = NULL;
		mutex.lock_count = 0U;
	}
}

static void thread_setup(struct k_thread *thread)
{
	thread->base.thread_state &= (uint8_t)~_THREAD_PENDING;
	thread->base.pended_on = NULL;
	thread->mutex_pended_on = NULL;
	sys_slist_init(&thread->held_mutexes);
}

/* Set up arbitrary mutexes and threads as described above. Returns the owner of the mutex. */
static struct k_thread *mutex_setup(void)
{
	unsigned int ownership = nondet_uint() % 3U;
	struct k_thread *owner = NULL;
	struct k_thread *holder = &current;

	cbmc_kernel_model_init(mutex_released);
	__CPROVER_assume(!arch_is_in_isr());
	pended.valid = false;

	__CPROVER_havoc_object(&current);
	__CPROVER_havoc_object(&other);
	__CPROVER_havoc_object(&mutex);
	__CPROVER_havoc_object(&other_mutex);
	_kernel.cpus[0].current = &current;
	thread_setup(&current);
	thread_setup(&other);

	if (ownership != 0U) {
		owner = (ownership == 1U) ? &current : &other;
		holder = owner;
	}

	z_waitq_init(&other_mutex.wait_q);
	other_mutex.held_node.next = NULL;
	other_mutex.owner = NULL;
	other_mutex.lock_count = 0U;
	other_held = nondet_bool();
	if (other_held) {
		other_mutex.owner = holder;
		other_mutex.lock_count = 1U;
		sys_slist_append(&holder->held_mutexes, &other_mutex.held_node);
		cbmc_waitq_fill(&other_mutex.wait_q, other_waiters, nondet_bool() ? 1U : 0U);
	}

	z_waitq_init(&mutex.wait_q);
	mutex.held_node.next = NULL;
	mutex.owner = owner;
	n_waiters = 0U;
	if (owner == NULL) {
		mutex.lock_count = 0U;
	} else {
		__CPROVER_assume(mutex.lock_count != 0U);
		sys_slist_append(&owner->held_mutexes, &mutex.held_node);

		n_waiters = nondet_size();
		__CPROVER_assume(n_waiters <= CBMC_MAX_WAITERS);
		cbmc_waitq_fill(&mutex.wait_q, waiters, n_waiters);
		for (size_t i = 0; i < n_waiters; i++) {
			waiters[i]->mutex_pended_on = &mutex;
			sys_slist_init(&waiters[i]->held_mutexes);
		}
	}

	chained = (owner == &other) && nondet_bool();
	if (chained) {
		__CPROVER_havoc_object(&chain_mutex);
		__CPROVER_havoc_object(&chain_owner);
		thread_setup(&chain_owner);
		chain_mutex.owner = &chain_owner;
		other.base.thread_state |= _THREAD_PENDING;
		other.mutex_pended_on = &chain_mutex;
	}

	return owner;
}

static int prio_higher_of(int prio1, int prio2)
{
	return z_is_prio_higher(prio1, prio2) ? prio1 : prio2;
}

/* Raise a priority to that of the first waiter of a mutex, up to the ceiling. */
static int prio_raised_by(int prio, struct k_mutex *held)
{
	const struct k_thread *waiter = z_waitq_head_locked(&held->wait_q);

	if (waiter != NULL) {
		return prio_higher_of(z_get_new_prio_with_ceiling(waiter->base.prio), prio);
	}

	return prio;
}

/*
 * Priority a thread runs at: its own, raised by the waiters of the mutexes it
 * holds.
 */
static int prio_inherited(const struct k_thread *thread, bool holds_mutex)
{
	int prio = thread->orig_prio;

	if (other_held) {
		prio = prio_raised_by(prio, &other_mutex);
	}
	if (holds_mutex) {
		prio = prio_raised_by(prio, &mutex);
	}

	return prio;
}

/* Check that a thread holds exactly the given mutexes, the second mutex first. */
static bool holds_exactly(const struct k_thread *thread, bool holds_other, bool holds_mutex)
{
	const sys_snode_t *node = sys_slist_peek_head(&thread->held_mutexes);
	const sys_snode_t *tail = NULL;

	if (holds_other) {
		if (node != &other_mutex.held_node) {
			return false;
		}
		tail = node;
		node = node->next;
	}
	if (holds_mutex) {
		if (node != &mutex.held_node) {
			return false;
		}
		tail = node;
		node = node->next;
	}

	return (node == NULL) && (sys_slist_peek_tail(&thread->held_mutexes) == tail);
}

/*
 * k_mutex_init() produces a free mutex with no waiters.
 */
void proof_k_mutex_init(void)
{
	bool irq_locked;
	int ret;

	cbmc_kernel_model_init(NULL);
	irq_locked = cbmc_km.irq_locked;
	__CPROVER_havoc_object(&mutex);

	ret = k_mutex_init(&mutex);

	__CPROVER_assert(ret == 0, "initialization succeeds");
	__CPROVER_assert((mutex.owner == NULL) && (mutex.lock_count == 0U), "the mutex is free");
	__CPROVER_assert(cbmc_waitq_is(&mutex.wait_q, waiters, 0), "no thread waits");
	__CPROVER_assert(mutex.held_node.next == NULL, "the mutex is in no list of held mutexes");
	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
}

/*
 * k_mutex_lock() gives a free mutex to the caller and counts a lock by the
 * owner. If another thread owns the mutex, it returns -EBUSY for K_NO_WAIT
 * and otherwise raises the priority of the owner, and of the owner of a mutex
 * the owner waits for, to the caller's and pends the caller. It then returns 0
 * if the mutex is handed over and -EAGAIN if not, in which case the owner's
 * priority is recomputed from the remaining waiters.
 */
void proof_k_mutex_lock(void)
{
	struct k_thread *owner = mutex_setup();
	bool irq_locked = cbmc_km.irq_locked;
	uint32_t lock_count = mutex.lock_count;
	int prio = current.base.prio;
	int owner_prio = (owner != NULL) ? owner->base.prio : 0;
	int chain_owner_prio = chain_owner.base.prio;
	/* Priority inherited from the caller: no owner is raised above the ceiling. */
	int boost_prio = z_get_new_prio_with_ceiling(prio_higher_of(prio, owner_prio));
	bool holds_none = sys_slist_is_empty(&current.held_mutexes);
	k_timeout_t timeout = {.ticks = nondet_ticks()};
	int ret;

	/* A thread cannot lock a mutex more often than the lock count can hold. */
	__CPROVER_assume((owner != &current) || (lock_count < UINT32_MAX));

	ret = k_mutex_lock(&mutex, timeout);

	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(cbmc_km.readied == 0U, "no thread is readied");
	__CPROVER_assert(current.mutex_pended_on == NULL,
			 "the caller waits for no mutex when it returns");

	if ((owner == NULL) || (owner == &current)) {
		__CPROVER_assert(ret == 0, "the mutex is locked");
		__CPROVER_assert(mutex.owner == &current, "the caller owns the mutex");
		__CPROVER_assert(mutex.lock_count == (lock_count + 1U), "the lock is counted");
		__CPROVER_assert(holds_exactly(&current, other_held, true),
				 "the caller holds the mutex, once, after those it held");
		__CPROVER_assert((owner != NULL) || !holds_none || (current.orig_prio == prio),
				 "the priority is saved with the first mutex held");
		__CPROVER_assert(current.base.prio == prio, "the caller's priority is unchanged");
		__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.prio_sets == 0U) &&
				 (cbmc_km.reschedules == 0U),
				 "the scheduler is not involved");
	} else if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		__CPROVER_assert(ret == -EBUSY,
				 "a mutex owned by another thread is not waited for");
		__CPROVER_assert((mutex.owner == owner) && (mutex.lock_count == lock_count),
				 "the mutex is unchanged");
		__CPROVER_assert((cbmc_km.pends == 0U) && (cbmc_km.prio_sets == 0U) &&
				 (cbmc_km.reschedules == 0U),
				 "the scheduler is not involved");
	} else {
		__CPROVER_assert((cbmc_km.pends == 1U) && (cbmc_km.pend_wait_q == &mutex.wait_q) &&
				 K_TIMEOUT_EQ(cbmc_km.pend_timeout, timeout),
				 "the caller pends on the mutex with the given timeout");
		__CPROVER_assert(pended.pended_on == &mutex,
				 "the caller is recorded as waiting for the mutex");
		__CPROVER_assert(pended.owner_prio == prio_higher_of(boost_prio, owner_prio),
				 "the owner runs at the caller's priority if higher, up to the ceiling");
		__CPROVER_assert(!chained ||
				 (pended.chain_owner_prio ==
				  prio_higher_of(boost_prio, chain_owner_prio)),
				 "so does the owner of the mutex the owner waits for");
		__CPROVER_assert(mutex.lock_count == ((mutex.owner != NULL) ? lock_count : 0U),
				 "the lock count is unchanged by the caller");

		if (cbmc_km.pend_ret == 0) {
			__CPROVER_assert(ret == 0, "a handed over mutex is locked");
			__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");
		} else {
			__CPROVER_assert(ret == -EAGAIN,
					 "a wait that ends without the mutex fails");
			__CPROVER_assert((mutex.owner == NULL) ||
					 (owner->base.prio == prio_inherited(owner, true)),
					 "the owner's priority follows the remaining waiters");
			__CPROVER_assert(cbmc_km.reschedules == (cbmc_km.prio_resched ? 1U : 0U),
					 "the scheduler is invoked if a priority change asks for it");
		}
	}
}

/*
 * k_mutex_unlock() fails with -EINVAL for a free mutex and with -EPERM for a
 * mutex owned by another thread. For the owner it undoes one lock; undoing the
 * last one recomputes the caller's priority from the mutexes it still holds
 * and hands the mutex to the first waiter, or frees it if there is none.
 */
void proof_k_mutex_unlock(void)
{
	struct k_thread *owner = mutex_setup();
	bool irq_locked = cbmc_km.irq_locked;
	uint32_t lock_count = mutex.lock_count;
	int prio = current.base.prio;
	bool boosted = (current.base.prio != current.orig_prio);
	int waiter_prio = waiters[0]->base.prio;
	int ret;

	ret = k_mutex_unlock(&mutex);

	__CPROVER_assert(cbmc_km.irq_locked == irq_locked, "the interrupt lock state is restored");
	__CPROVER_assert(cbmc_km.pends == 0U, "the caller does not pend");

	if ((owner != &current) || (lock_count > 1U)) {
		if (owner == NULL) {
			__CPROVER_assert(ret == -EINVAL, "a free mutex cannot be unlocked");
		} else if (owner == &other) {
			__CPROVER_assert(ret == -EPERM, "only the owner can unlock a mutex");
		} else {
			__CPROVER_assert(ret == 0, "the owner undoes one lock");
		}

		__CPROVER_assert(mutex.owner == owner, "the owner is unchanged");
		__CPROVER_assert(mutex.lock_count == ((owner == &current) ? (lock_count - 1U)
									  : lock_count),
				 "only a lock undone by the owner is counted");
		__CPROVER_assert(cbmc_waitq_is(&mutex.wait_q, waiters, n_waiters),
				 "the waiters are unchanged");
		__CPROVER_assert(current.base.prio == prio, "the caller's priority is unchanged");
		__CPROVER_assert((cbmc_km.readied == 0U) && (cbmc_km.prio_sets == 0U) &&
				 (cbmc_km.reschedules == 0U),
				 "the scheduler is not involved");
		return;
	}

	__CPROVER_assert(ret == 0, "the owner unlocks the mutex");
	__CPROVER_assert(holds_exactly(&current, other_held, false),
			 "the caller holds only the other mutex it held");
	__CPROVER_assert(current.base.prio == (boosted ? prio_inherited(&current, false) : prio),
			 "a raised priority follows the waiters of the mutexes still held");

	if (n_waiters > 0U) {
		__CPROVER_assert((mutex.owner == waiters[0]) && (mutex.lock_count == 1U),
				 "the first waiter owns the mutex, locked once");
		__CPROVER_assert((cbmc_km.readied == 1U) && (cbmc_km.ready[0] == waiters[0]),
				 "exactly the first waiter is readied");
		__CPROVER_assert(cbmc_thread_woken_with(waiters[0], 0),
				 "the first waiter obtains the mutex");
		__CPROVER_assert(holds_exactly(waiters[0], false, true) &&
				 (waiters[0]->mutex_pended_on == NULL),
				 "the new owner holds the mutex and waits for none");
		__CPROVER_assert((waiters[0]->orig_prio == waiter_prio) &&
				 (waiters[0]->base.prio == waiter_prio),
				 "the new owner's priority is saved and unchanged");
		__CPROVER_assert(cbmc_waitq_is(&mutex.wait_q, &waiters[1], n_waiters - 1U),
				 "the other waiters keep waiting in order");
		__CPROVER_assert(cbmc_km.reschedules == 1U, "the scheduler is invoked");
	} else {
		__CPROVER_assert((mutex.owner == NULL) && (mutex.lock_count == 0U),
				 "the mutex is free");
		__CPROVER_assert(cbmc_km.readied == 0U, "no thread is readied");
		/* Also when lowering the caller's priority asked for the scheduler. */
		__CPROVER_assert(cbmc_km.reschedules == 0U, "the scheduler is not invoked");
	}
}
