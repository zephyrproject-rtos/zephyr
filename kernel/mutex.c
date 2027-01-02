/*
 * Copyright (c) 2016 Wind River Systems, Inc.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief mutex kernel services
 *
 * This module contains routines for handling mutex locking and unlocking.
 *
 * Mutexes implement a priority inheritance algorithm that boosts the priority
 * level of the owning thread to match the priority level of the highest
 * priority thread waiting on any mutex it holds.
 *
 * When a thread pends on a contended mutex, the priority boost propagates
 * through the ownership chain: if the mutex owner is itself blocked on
 * another mutex, that owner is also boosted, and so on until the end of
 * the chain, a deadlock cycle is detected, or the walk's hop limit is
 * reached (see Known limitations below).
 *
 * Each thread maintains a list of all mutexes it currently holds
 * (held_mutexes). On unlock, the thread's priority is recalculated by
 * scanning the wait queues of all remaining held mutexes, ensuring the
 * correct priority is maintained when multiple mutexes are involved.
 *
 * When a waiter times out, the timeout handler (mutex_pend_timeout) wakes it
 * and recalculates the owner's priority from the timer ISR, under mutex_lock.
 *
 * Known limitations:
 * - Bounded chain walk: the ownership-chain walk stops after
 *   MUTEX_CHAIN_WALK_MAX_HOPS hops. Owners beyond that hop count keep their
 *   pre-boost priority. This is a deliberate bound on the work done under
 *   mutex_lock, not a claim that chains longer than the limit cannot
 *   legally form.
 * - Chain priority-down not propagated on timeout: when a timeout occurs in a
 *   multi-hop ownership chain, only the immediate owner's priority is adjusted;
 *   deeper owners remain over-boosted until they release their mutexes. They
 *   may run at a slightly higher priority than they should for a while, but
 *   all threads will eventually run correctly.
 *   Propagating the drop through the full chain would require a chain walk of
 *   unbounded length in the timer handler under the scheduler lock, adding
 *   unbounded ISR latency.
 */

#include <zephyr/kernel.h>
#include <zephyr/toolchain.h>
#include <kspinlock.h>
#include <ksched.h>
#include <scheduler.h>
#include <kthread.h>
#include <wait_q.h>
#include <errno.h>
#include <zephyr/init.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/tracing/tracing.h>
#include <zephyr/sys/check.h>
#include <zephyr/logging/log.h>
#include <zephyr/llext/symbol.h>
LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

#ifdef CONFIG_MUTEX_PRIORITY_INHERITANCE
/*
 * A ceiling at or below the priority of the idle thread leaves no priority
 * an owner could be raised to. CONFIG_MUTEX_PRIORITY_INHERITANCE defaults to
 * n in that case; fail the build of a configuration that asks for both.
 */
BUILD_ASSERT(CONFIG_PRIORITY_CEILING < CONFIG_NUM_PREEMPT_PRIORITIES,
	     "CONFIG_MUTEX_PRIORITY_INHERITANCE needs a CONFIG_PRIORITY_CEILING "
	     "below CONFIG_NUM_PREEMPT_PRIORITIES");
#endif /* CONFIG_MUTEX_PRIORITY_INHERITANCE */

/*
 * We use a global spinlock rather than a per-object lock because the
 * priority-inheritance chain walk, the held-mutexes recalculation, the
 * K_FOREVER deadlock check, and the unlock handoff all read or write
 * fields (owner, mutex_pended_on, held_mutexes) belonging to mutexes
 * other than the one passed to the API entry point.
 */
static struct k_spinlock mutex_lock;

#ifdef CONFIG_OBJ_CORE_MUTEX
K_OBJ_TYPE_DEFINE(obj_type_mutex, k_mutex, K_OBJ_TYPE_MUTEX_ID, NULL);
#endif /* CONFIG_OBJ_CORE_MUTEX */

/*
 * Reset the mutex under mutex_lock so a concurrent k_mutex_lock() cannot
 * observe a half-initialized object. With refuse_if_owned set, a mutex that
 * has an owner is left untouched: resetting it would leave its held_node
 * linked in the owner's held_mutexes list and reset the wait queue under
 * pending waiters (threads only pend while the mutex has an owner).
 */
static int mutex_init(struct k_mutex *mutex, bool refuse_if_owned)
{
	k_spinlock_key_t key = k_spin_lock(&mutex_lock);

	if (refuse_if_owned && (mutex->owner != NULL)) {
		k_spin_unlock(&mutex_lock, key);
		return -EBUSY;
	}

	mutex->owner = NULL;
	mutex->lock_count = 0U;

	z_waitq_init(&mutex->wait_q);
#ifdef CONFIG_MUTEX_VALIDATE
	mutex->magic = K_MUTEX_MAGIC;
#endif

#ifdef CONFIG_MUTEX_PRIORITY_INHERITANCE
	mutex->held_node.next = NULL;
#endif

	k_spin_unlock(&mutex_lock, key);

	k_object_init(mutex);

#ifdef CONFIG_OBJ_CORE_MUTEX
	k_obj_core_init_and_link(K_OBJ_CORE(mutex), &obj_type_mutex);
#endif /* CONFIG_OBJ_CORE_MUTEX */

	SYS_PORT_TRACING_OBJ_INIT(k_mutex, mutex, 0);

	return 0;
}

int z_impl_k_mutex_init(struct k_mutex *mutex)
{
#ifdef CONFIG_MUTEX_VALIDATE
	/*
	 * Assert re-init is safe: magic match means previously initialized,
	 * and owner == NULL means not currently held.
	 */
	__ASSERT(mutex->magic != K_MUTEX_MAGIC || mutex->owner == NULL,
		 "re-init of held mutex %p (owner=%p), called from thread: %p (%s)",
		 mutex, mutex->owner,
		 k_current_get(),
		 (k_thread_name_get(k_current_get()) != NULL ?
		  k_thread_name_get(k_current_get()) : "<unnamed>"));
#endif

	return mutex_init(mutex, false);
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_k_mutex_init(struct k_mutex *mutex)
{
	bool initialized;

	K_OOPS(K_SYSCALL_OBJ_INIT(mutex, K_OBJ_MUTEX));

	/* The owner field is only meaningful once the mutex was initialized */
	initialized = (k_object_find(mutex)->flags & K_OBJ_FLAG_INITIALIZED) != 0U;

	K_OOPS(K_SYSCALL_VERIFY_MSG(mutex_init(mutex, initialized) == 0,
				    "mutex %p is locked", mutex));

	return 0;
}
#include <zephyr/syscalls/k_mutex_init_mrsh.c>
#endif /* CONFIG_USERSPACE */

#ifdef CONFIG_MUTEX_PRIORITY_INHERITANCE
/*
 * Upper bound on ownership-chain walk hops. This is a bound on walk cost
 * under mutex_lock, not a real limit on chain length -- equal-priority
 * threads can legally form longer chains.
 */
#define MUTEX_CHAIN_WALK_MAX_HOPS 16

static int32_t new_prio_for_inheritance(int32_t target, int32_t limit)
{
	int new_prio = z_is_prio_higher(target, limit) ? target : limit;

	new_prio = z_get_new_prio_with_ceiling(new_prio);

	return new_prio;
}

static void adjust_owner_prio(struct k_mutex *mutex, int32_t new_prio)
{
	if (mutex->owner->base.prio != new_prio) {

		LOG_DBG("%p (ready (y/n): %c) prio changed to %d (was %d)",
			mutex->owner, z_is_thread_ready(mutex->owner) ?
			'y' : 'n',
			new_prio, mutex->owner->base.prio);

		(void)z_thread_prio_set(mutex->owner, new_prio);
	}
}

/*
 * Scan all mutexes held by a thread and return the highest priority
 * among all their waiters, floored at floor_prio.
 */
static int32_t held_mutexes_highest_waiter_prio(struct k_thread *thread,
						 int32_t floor_prio)
{
	sys_snode_t *node;
	int32_t prio = floor_prio;

	LOCK_SCHED_SPINLOCK {
		SYS_SLIST_FOR_EACH_NODE(&thread->held_mutexes, node) {
			struct k_mutex *m =
				CONTAINER_OF(node, struct k_mutex, held_node);
			struct k_thread *waiter = z_waitq_head_locked(&m->wait_q);

			if (waiter != NULL) {
				int32_t wprio = z_get_new_prio_with_ceiling(waiter->base.prio);

				if (z_is_prio_higher(wprio, prio)) {
					prio = wprio;
				}
			}
		}
	}
	return prio;
}

/*
 * Set a thread's base priority while preserving any priority boost required
 * by mutexes it currently holds. mutex_lock protects orig_prio and the
 * held_mutexes list; the scheduler lock is acquired inside the priority
 * recalculation, following the same lock order as mutex lock/unlock.
 */
int z_mutex_thread_priority_set(struct k_thread *thread, int prio, bool deny_raise,
				bool *need_sched)
{
	k_spinlock_key_t key = k_spin_lock(&mutex_lock);
	/* The saved priority is authoritative only while the thread owns a mutex. */
	int8_t base_prio = sys_slist_is_empty(&thread->held_mutexes) ?
			   thread->base.prio : thread->orig_prio;

	if (deny_raise && (int8_t)prio < base_prio) {
		k_spin_unlock(&mutex_lock, key);
		return -EPERM;
	}

	thread->orig_prio = (int8_t)prio;
	prio = held_mutexes_highest_waiter_prio(thread, prio);

	*need_sched = z_thread_prio_set(thread, prio);

	k_spin_unlock(&mutex_lock, key);

	return 0;
}

#endif

#if defined(CONFIG_MUTEX_PRIORITY_INHERITANCE) && defined(CONFIG_SYS_CLOCK_EXISTS)
/* Timeout handler for a thread pended on a mutex */
static void mutex_pend_timeout(struct _timeout *timeout)
{
	k_spinlock_key_t key = k_spin_lock(&mutex_lock);

	if (z_sched_timeout_wake(timeout)) {
		struct k_thread *thread = CONTAINER_OF(timeout, struct k_thread, base.timeout);

		struct k_mutex *mutex = thread->mutex_pended_on;

		LOG_DBG("%p timeout on mutex %p", thread, mutex);

		/*
		 * Clear mutex_pended_on under mutex_lock so no concurrent chain walk
		 * can observe the stale pointer and detect a false deadlock cycle.
		 */
		thread->mutex_pended_on = NULL;

		/*
		 * Recalculate the owner's priority across all mutexes it still
		 * holds; another held mutex may still justify a partial boost.
		 */
		int32_t new_prio =
			held_mutexes_highest_waiter_prio(mutex->owner, mutex->owner->orig_prio);

		LOG_DBG("adjusting prio down on mutex %p", mutex);

		adjust_owner_prio(mutex, new_prio);
	}
	k_spin_unlock(&mutex_lock, key);
}
#endif /* CONFIG_MUTEX_PRIORITY_INHERITANCE && CONFIG_SYS_CLOCK_EXISTS */

int z_impl_k_mutex_lock(struct k_mutex *mutex, k_timeout_t timeout)
{
	k_spinlock_key_t key;
	int got_mutex;

	__ASSERT(!arch_is_in_isr(), "mutexes cannot be used inside ISRs");

	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_mutex, lock, mutex, timeout);

#ifdef CONFIG_MUTEX_VALIDATE
	__ASSERT(mutex->magic == K_MUTEX_MAGIC,
		 "k_mutex %p locked before initialized, current thread: %p (%s)",
		 mutex, k_current_get(),
		 (k_thread_name_get(k_current_get()) != NULL ?
		  k_thread_name_get(k_current_get()) : "<unnamed>"));
#endif

	key = k_spin_lock(&mutex_lock);

	if (likely((mutex->lock_count == 0U) || (mutex->owner == _current))) {

		mutex->lock_count++;
		mutex->owner = _current;

#ifdef CONFIG_MUTEX_PRIORITY_INHERITANCE
		LOG_DBG("%p took mutex %p, count: %d, orig prio: %d",
			_current, mutex, mutex->lock_count,
			_current->orig_prio);

		/* Add to held list on first acquisition; recursive locks skip this. */
		if (mutex->lock_count == 1U) {
			/* Capture the thread's true pre-inheritance priority
			 * the first time it acquires any mutex.
			 */
			if (sys_slist_is_empty(&_current->held_mutexes)) {
				_current->orig_prio = _current->base.prio;
			}
			sys_slist_append(&_current->held_mutexes, &mutex->held_node);
		}
#else
		LOG_DBG("%p took mutex %p, count: %d",
			_current, mutex, mutex->lock_count);
#endif /* CONFIG_MUTEX_PRIORITY_INHERITANCE */

		k_spin_unlock(&mutex_lock, key);

		SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_mutex, lock, mutex, timeout, 0);

		return 0;
	}

	if (unlikely(K_TIMEOUT_EQ(timeout, K_NO_WAIT))) {
		k_spin_unlock(&mutex_lock, key);

		SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_mutex, lock, mutex, timeout, -EBUSY);

		return -EBUSY;
	}

	SYS_PORT_TRACING_OBJ_FUNC_BLOCKING(k_mutex, lock, mutex, timeout);

#ifdef CONFIG_MUTEX_PRIORITY_INHERITANCE
	/* Record the mutex this thread is blocking on for priority inheritance. */
	_current->mutex_pended_on = mutex;

	/*
	 * Walk the ownership chain, boosting each owner's priority to match
	 * the highest-priority waiter. Detects deadlock cycles along the way.
	 */
	{
		int32_t boost_prio = new_prio_for_inheritance(
					_current->base.prio,
					mutex->owner->base.prio);
		struct k_mutex  *chain_mutex = mutex;
		struct k_thread *chain_owner = mutex->owner;
		int hops = 0;
#if defined(CONFIG_MUTEX_DEADLOCK_DETECT)
		bool all_forever = K_TIMEOUT_EQ(timeout, K_FOREVER);
#endif /* CONFIG_MUTEX_DEADLOCK_DETECT */

		LOG_DBG("chain boosting prio on mutex %p", mutex);

		while (chain_owner != NULL) {
#if defined(CONFIG_MUTEX_DEADLOCK_DETECT)
			/*
			 * Deadlock detection: only when _current and every
			 * chain member visited so far wait forever. all_forever
			 * is updated on every hop, so a finite timeout anywhere
			 * in the chain -- not just at the hop that closes the
			 * cycle -- correctly rules out a false positive.
			 * z_is_thread_pending() guards against a stale
			 * mutex_pended_on in a thread that is no longer pending.
			 */
			all_forever = all_forever &&
				      z_is_inactive_timeout(&chain_owner->base.timeout);

			if (all_forever &&
			    chain_owner->mutex_pended_on != NULL &&
			    z_is_thread_pending(chain_owner) &&
			    chain_owner->mutex_pended_on->owner == _current) {
				__ASSERT(false,
					"mutex deadlock: thread %p waiting on "
					"mutex %p (owner %p)",
					_current, mutex, mutex->owner);
				break;
			}
#endif /* CONFIG_MUTEX_DEADLOCK_DETECT */

			if (z_is_prio_higher(boost_prio, chain_owner->base.prio)) {
				adjust_owner_prio(chain_mutex, boost_prio);
			}

			/*
			 * Stop the chain walk if the owner is not actually
			 * pending — its mutex_pended_on may be stale.
			 * Always boost the current owner first, then decide
			 * whether to continue.
			 */
			if (chain_owner->mutex_pended_on == NULL ||
			    !z_is_thread_pending(chain_owner)) {
				break;
			}

			chain_mutex = chain_owner->mutex_pended_on;
			/*
			 * Cap the walk to prevent spinning on a cycle that
			 * does not pass through the starting mutex.
			 * MUTEX_CHAIN_WALK_MAX_HOPS bounds walk cost under
			 * mutex_lock; it is not a real limit on chain length.
			 * The chain_mutex == mutex check is a fast path for
			 * the common 2-hop cycle through the starting mutex.
			 */
			if (chain_mutex == mutex ||
			    ++hops >= MUTEX_CHAIN_WALK_MAX_HOPS) {
				break;
			}
			chain_owner = chain_mutex->owner;
		}
	}
#endif /* CONFIG_MUTEX_PRIORITY_INHERITANCE */

#if defined(CONFIG_MUTEX_PRIORITY_INHERITANCE) && defined(CONFIG_SYS_CLOCK_EXISTS)
	got_mutex =
		z_pend_curr_handler(&mutex_lock, key, &mutex->wait_q, timeout, mutex_pend_timeout);
#else
	got_mutex =
		z_pend_curr_handler(&mutex_lock, key, &mutex->wait_q, timeout, z_thread_timeout);
#endif /* CONFIG_MUTEX_PRIORITY_INHERITANCE && CONFIG_SYS_CLOCK_EXISTS */

	LOG_DBG("on mutex %p got_mutex value: %d", mutex, got_mutex);

	LOG_DBG("%p got mutex %p (y/n): %c", _current, mutex,
		got_mutex ? 'y' : 'n');

#ifdef CONFIG_MUTEX_PRIORITY_INHERITANCE
	if (got_mutex == 0) {
		SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_mutex, lock, mutex, timeout, 0);
		return 0;
	}

	/* Timed out: on SMP, wait for the timeout handler to finish with the mutex. */
	if (IS_ENABLED(CONFIG_SMP)) {
		key = k_spin_lock(&mutex_lock);
		k_spin_unlock(&mutex_lock, key);
	}

	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_mutex, lock, mutex, timeout, -EAGAIN);

	return -EAGAIN;
#else
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_mutex, lock, mutex, timeout, got_mutex);

	return got_mutex;
#endif /* CONFIG_MUTEX_PRIORITY_INHERITANCE */
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_k_mutex_lock(struct k_mutex *mutex,
				      k_timeout_t timeout)
{
	K_OOPS(K_SYSCALL_OBJ(mutex, K_OBJ_MUTEX));
	return z_impl_k_mutex_lock(mutex, timeout);
}
#include <zephyr/syscalls/k_mutex_lock_mrsh.c>
#endif /* CONFIG_USERSPACE */

int z_impl_k_mutex_unlock(struct k_mutex *mutex)
{
	struct k_thread *new_owner = NULL;

	__ASSERT(!arch_is_in_isr(), "mutexes cannot be used inside ISRs");

	SYS_PORT_TRACING_OBJ_FUNC_ENTER(k_mutex, unlock, mutex);

#ifdef CONFIG_MUTEX_VALIDATE
	__ASSERT(mutex->magic == K_MUTEX_MAGIC,
		 "k_mutex %p unlocked before initialized, current thread: %p (%s)",
		 mutex, k_current_get(),
		 (k_thread_name_get(k_current_get()) != NULL ?
		  k_thread_name_get(k_current_get()) : "<unnamed>"));
#endif

	CHECKIF(mutex->owner == NULL) {
		SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_mutex, unlock, mutex, -EINVAL);

		return -EINVAL;
	}
	/*
	 * The current thread does not own the mutex.
	 */
	CHECKIF(mutex->owner != _current) {
		SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_mutex, unlock, mutex, -EPERM);

		return -EPERM;
	}

	/*
	 * Attempt to unlock a mutex which is unlocked. mutex->lock_count
	 * cannot be zero if the current thread is equal to mutex->owner,
	 * therefore no underflow check is required. Use assert to catch
	 * undefined behavior.
	 */
	__ASSERT_NO_MSG(mutex->lock_count > 0U);

	LOG_DBG("mutex %p lock_count: %d", mutex, mutex->lock_count);

	/*
	 * If we are the owner and count is greater than 1, then decrement
	 * the count and return and keep current thread as the owner.
	 */
	if (mutex->lock_count > 1U) {
		mutex->lock_count--;
		goto k_mutex_unlock_return;
	}

	k_spinlock_key_t key = k_spin_lock(&mutex_lock);

#ifdef CONFIG_MUTEX_PRIORITY_INHERITANCE
	/* Remove this mutex from the owner's list of held mutexes */
	(void)sys_slist_find_and_remove(&_current->held_mutexes, &mutex->held_node);

	/*
	 * If the thread's priority was boosted, recalculate it by scanning
	 * the remaining held mutexes. The released mutex has already been
	 * removed from held_mutexes, so it is not included in the scan.
	 */
	if (_current->base.prio != _current->orig_prio) {
		int32_t new_prio = held_mutexes_highest_waiter_prio(
					_current, _current->orig_prio);

		(void)adjust_owner_prio(mutex, new_prio);
	}
#endif

	/* Pick the new owner (if any) and complete the wake atomically
	 * under the scheduler's spinlock, so a racing in-flight timeout
	 * handler cannot observe a half-initialized wake-up.
	 */
	LOCK_SCHED_SPINLOCK {
		new_owner = z_unpend_first_thread_locked(&mutex->wait_q);
		mutex->owner = new_owner;

		if (unlikely(new_owner != NULL)) {
			/*
			 * new owner is already of higher or equal prio than first
			 * waiter since the wait queue is priority-based: no need to
			 * adjust its priority
			 */
#ifdef CONFIG_MUTEX_PRIORITY_INHERITANCE
			if (sys_slist_is_empty(&new_owner->held_mutexes)) {
				new_owner->orig_prio = new_owner->base.prio;
			}
			sys_slist_append(&new_owner->held_mutexes, &mutex->held_node);
			new_owner->mutex_pended_on = NULL;
#endif
			arch_thread_return_value_set(new_owner, 0);
			z_sched_ready_locked(new_owner);
		} else {
			mutex->lock_count = 0U;
		}
	}

	if (unlikely(new_owner != NULL)) {
		z_reschedule(&mutex_lock, key);
	} else {
		k_spin_unlock(&mutex_lock, key);
	}


k_mutex_unlock_return:
	SYS_PORT_TRACING_OBJ_FUNC_EXIT(k_mutex, unlock, mutex, 0);

	return 0;
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_k_mutex_unlock(struct k_mutex *mutex)
{
	K_OOPS(K_SYSCALL_OBJ(mutex, K_OBJ_MUTEX));
	return z_impl_k_mutex_unlock(mutex);
}
#include <zephyr/syscalls/k_mutex_unlock_mrsh.c>
#endif /* CONFIG_USERSPACE */
