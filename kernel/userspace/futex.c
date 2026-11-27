/*
 * Copyright (c) 2019 Intel corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <kernel_internal.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/init.h>
#include <ksched.h>
#include <scheduler.h>

/*
 * Kernel futex implementation
 *
 * We use a single queue for all futex waiters. This is lightweight and
 * efficient for a small number of threads but does not scale well to larger
 * numbers waiting on different futexes, because each wake needs to walk the
 * full queue while holding _sched_spinlock.
 *
 * Potential alternatives for scaling:
 * - Use dedicated queues per futex, which requires a dynamic data structure to
 *   map futex addresses to wait queues.
 * - Create a new data structure to sort by both futex address and priority to
 *   efficiently find the highest priority thread waiting on a given futex.
 * - Keep a small rbtree of active futexes keyed by address, but put the rbnode
 *   in the waiting thread's own TCB instead of a slab pool — the lead waiter
 *   for each futex contributes the node, handed to the next waiter when it
 *   leaves. Per-futex queues, no heap, no fixed table, at the cost of a little
 *   bookkeeping on wait/wake.
 *   https://github.com/zephyrproject-rtos/zephyr/pull/110059#issuecomment-4625886727
 *
 * Further improvements:
 * - Add a futex wait call with priority inheritance, where the futex value is
 *   expected to be the TID of the holder, so that a higher priority thread
 *   waiting for a futex can boost the holders priority.
 */
static _wait_q_t futex_wait_q = Z_WAIT_Q_INIT(&futex_wait_q);
static struct k_spinlock futex_lock;

/**
 * Context structure for walking the futex wait queue
 */
struct futex_walk_data {
	/**
	 * List head of threads to wake up during post op (NULL if empty)
	 * This is an intermediate value filled by the walk op
	 * Must be initialized to NULL before the walk
	 */
	struct k_thread *head;
	/**
	 * Futex address
	 * This is an input to the walk
	 */
	struct k_futex *futex;
	/**
	 * Number of threads that have been woken up
	 * This is an output of the walk and must be initialized to zero
	 */
	int woken;
};

static void futex_post_walk_op(int status, void *data)
{
	/*
	 * Note: z_sched_wake_thread_locked() is safe
	 * to call here because this walk_op callback
	 * is invoked with _sched_spinlock held.
	 */
	ARG_UNUSED(status);
	struct futex_walk_data *walk_data = data;
	struct k_thread *thread, *next;

	thread = walk_data->head;

	/* Wake up threads if any */
	while (thread != NULL) {
#ifndef CONFIG_WAITQ_SCALABLE
		/*
		 * walk_data->head will only ever be non-NULL for wake-one,
		 * which has no "next" thread to wake by definition.
		 */
		next = NULL;
#else  /* !CONFIG_WAITQ_SCALABLE */
		next = thread->next_wake_link;
#endif /* !CONFIG_WAITQ_SCALABLE */

		(void)z_try_abort_thread_timeout(thread);
		arch_thread_return_value_set(thread, 0);
		z_sched_wake_thread_locked(thread);
		(void)atomic_dec(&walk_data->futex->waiters);
		walk_data->woken++;

		thread = next;
	}
}

static int futex_wake_one_walk_op(struct k_thread *thread, void *data)
{
	struct futex_walk_data *walk_data = data;

	/* Ignore threads waiting on different futexes */
	if (thread->base.swap_data == (void *)walk_data->futex) {
		/* Find the highest priority thread */
		if (walk_data->head == NULL ||
		    z_is_prio_higher(thread->base.prio, walk_data->head->base.prio)) {
			/*
			 * next_wake_link is initialized to NULL in z_impl_k_futex_wait so
			 * this is always a single thread
			 */
			walk_data->head = thread;
		}
	}

	return 0;
}

static int futex_wake_all_walk_op(struct k_thread *thread, void *data)
{
	struct futex_walk_data *walk_data = data;

	/* Ignore threads waiting on different futexes */
	if (thread->base.swap_data == (void *)walk_data->futex) {
#ifndef CONFIG_WAITQ_SCALABLE
		/*
		 * Note: z_sched_wake_thread_locked() is safe
		 * to call here because this walk_op callback
		 * is invoked with _sched_spinlock held.
		 */
		(void)z_try_abort_thread_timeout(thread);
		arch_thread_return_value_set(thread, 0);
		z_sched_wake_thread_locked(thread);
		(void)atomic_dec(&walk_data->futex->waiters);
		walk_data->woken++;
#else  /* !CONFIG_WAITQ_SCALABLE */
		thread->next_wake_link = walk_data->head;
		walk_data->head = thread;
#endif /* !CONFIG_WAITQ_SCALABLE */
	}

	return 0;
}

int z_impl_k_futex_wake(struct k_futex *futex, bool wake_all)
{
	k_spinlock_key_t key;
	struct futex_walk_data walk_data = {.head = NULL, .futex = futex, .woken = 0};

	key = k_spin_lock(&futex_lock);

	/*
	 * Walk through the wait queue to find threads waiting on this futex.
	 *
	 * Wake-all mode operates similarly to events.c: threads are awakened
	 * by futex_wake_all_walk_op when possible, and otherwise added to a
	 * linked list for wake-up by futex_post_walk_op later on.
	 * (NOTE: in the former case, the post-walk op has no effect)
	 *
	 * Wake-one mode operates differently: futex_wake_one_walk_op searches
	 * for the highest-priority thread among those waiting on this futex and
	 * lets futex_post_walk_op perform the wake-up. Note that we cannot use
	 * z_unpend_first_thread because the overall highest priority thread
	 * could be waiting on a different futex.
	 */
	z_sched_waitq_walk(&futex_wait_q,
			   (wake_all) ? futex_wake_all_walk_op : futex_wake_one_walk_op,
			   futex_post_walk_op, &walk_data);

	if (walk_data.woken == 0) {
		k_spin_unlock(&futex_lock, key);
	} else {
		z_reschedule(&futex_lock, key);
	}

	return walk_data.woken;
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_k_futex_wake(struct k_futex *futex, bool wake_all)
{
	if (K_SYSCALL_MEMORY_WRITE(futex, sizeof(struct k_futex)) != 0) {
		return -EACCES;
	}

	return z_impl_k_futex_wake(futex, wake_all);
}
#include <zephyr/syscalls/k_futex_wake_mrsh.c>
#endif

int z_impl_k_futex_wait(struct k_futex *futex, atomic_val_t expected, k_timeout_t timeout)
{
	int ret;
	k_spinlock_key_t key;

	key = k_spin_lock(&futex_lock);

	/* counted before the compare, so a waker that sees zero knows the value check follows */
	(void)atomic_inc(&futex->waiters);

	if (atomic_get(&futex->val) != expected) {
		(void)atomic_dec(&futex->waiters);
		k_spin_unlock(&futex_lock, key);
		return -EAGAIN;
	}

	/*
	 * Record the futex we are waiting on in swap_data, so that it can be used
	 * to filter futexes when walking the wait queue
	 */
	_current->base.swap_data = futex;
#ifdef CONFIG_WAITQ_SCALABLE
	_current->next_wake_link = NULL;
#endif /* CONFIG_WAITQ_SCALABLE */
	ret = z_pend_curr(&futex_lock, key, &futex_wait_q, timeout);
	if ((ret == -EAGAIN) || (ret == -EINTR)) {
		/* timed out or interrupted: nobody unpended us, so nobody decremented for us */
		(void)atomic_dec(&futex->waiters);
		if (ret == -EAGAIN) {
			ret = -ETIMEDOUT;
		}
	}

	return ret;
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_k_futex_wait(struct k_futex *futex, atomic_val_t expected,
				      k_timeout_t timeout)
{
	if (K_SYSCALL_MEMORY_WRITE(futex, sizeof(struct k_futex)) != 0) {
		return -EACCES;
	}

	return z_impl_k_futex_wait(futex, expected, timeout);
}
#include <zephyr/syscalls/k_futex_wait_mrsh.c>
#endif

int z_impl_k_futex_wait_interruptible(struct k_futex *futex, atomic_val_t expected,
				      k_timeout_t timeout, bool restart)
{
	const k_timepoint_t end = z_sig_deadline(timeout);
	int ret;

	while (true) {
		unsigned long token;

		if (!z_sig_pend_begin(&token)) {
			ret = -EINTR;
		} else {
			ret = z_impl_k_futex_wait(futex, expected, sys_timepoint_timeout(end));
			(void)z_sig_pend_end(token);
		}
		if ((ret == -EINTR) && z_sig_interrupted(token, restart, end)) {
			/* a kernel thread's handler ran: wait again */
			continue;
		}
		break;
	}

	return ret;
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_k_futex_wait_interruptible(struct k_futex *futex, atomic_val_t expected,
						    k_timeout_t timeout, bool restart)
{
	if (K_SYSCALL_MEMORY_WRITE(futex, sizeof(struct k_futex)) != 0) {
		return -EACCES;
	}

	return z_impl_k_futex_wait_interruptible(futex, expected, timeout, restart);
}
#include <zephyr/syscalls/k_futex_wait_interruptible_mrsh.c>
#endif
