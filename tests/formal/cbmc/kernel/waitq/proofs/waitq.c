/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the priority queue behind a wait queue.
 *
 * The proofs of the kernel objects state which waiter is served as "the first
 * thread of the wait queue". The proofs here establish what that thread is: a
 * wait queue filled through z_priq_simple_add() keeps its threads ordered by
 * priority, and by the time they were added among threads of one priority, so
 * its first thread is the highest-priority, longest-waiting one.
 *
 * Queue invariant: the priority values of the threads do not decrease from the
 * head on.
 *
 * Wait queues kept as lists (CONFIG_WAITQ_SIMPLE) are covered, without
 * deadline scheduling.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <ksched.h>
#include <priority_q.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

BUILD_ASSERT(!IS_ENABLED(CONFIG_SCHED_DEADLINE), "threads are ordered by priority alone");

/* Threads added per run of the sequence proof. */
#define SEQUENCE_THREADS 4U

static _wait_q_t wait_q;
static struct k_thread thread;
CBMC_WAITERS_DEFINE(waiters);

/* Number of threads in the queue before the call. */
static size_t n_waiters;

/* Set up an arbitrary wait queue whose threads are in priority order. */
static void waitq_setup(void)
{
	n_waiters = nondet_size();

	cbmc_kernel_model_init(NULL);

	z_waitq_init(&wait_q);
	__CPROVER_assume(n_waiters <= CBMC_MAX_WAITERS);
	cbmc_waitq_fill(&wait_q, waiters, n_waiters);

	for (size_t i = 0; (i + 1U) < CBMC_MAX_WAITERS; i++) {
		__CPROVER_assume(((i + 1U) >= n_waiters) ||
				 (waiters[i]->base.prio <= waiters[i + 1U]->base.prio));
	}
}

/*
 * z_priq_simple_add() puts a thread behind every thread of a higher or of the
 * same priority and ahead of every thread of a lower priority, and leaves the
 * other threads in their order.
 */
void proof_z_priq_simple_add(void)
{
	struct k_thread *expected[CBMC_MAX_WAITERS + 1U];
	size_t ahead = 0U;

	waitq_setup();

	/* What the scheduler does to a thread it pends. */
	__CPROVER_havoc_object(&thread);
	thread.base.thread_state |= _THREAD_PENDING;
	thread.base.pended_on = &wait_q;

	z_priq_simple_add(&wait_q.waitq, &thread);

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < n_waiters) && (waiters[i]->base.prio <= thread.base.prio)) {
			ahead++;
		}
	}
	for (size_t i = 0; i <= CBMC_MAX_WAITERS; i++) {
		if (i < ahead) {
			expected[i] = waiters[i];
		} else if (i == ahead) {
			expected[i] = &thread;
		} else {
			expected[i] = waiters[i - 1U];
		}
	}

	__CPROVER_assert(cbmc_waitq_is(&wait_q, expected, n_waiters + 1U),
			 "the thread is queued behind those of a higher or the same priority");

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		__CPROVER_assert((i >= n_waiters) || (expected[i]->base.prio <=
						      expected[i + 1U]->base.prio),
				 "the queue stays in priority order");
	}
}

/*
 * z_priq_simple_best() returns the first thread of the queue, which has the
 * highest priority of all, and no thread from an empty queue.
 */
void proof_z_priq_simple_best(void)
{
	struct k_thread *best;

	waitq_setup();

	best = z_priq_simple_best(&wait_q.waitq);

	if (n_waiters == 0U) {
		__CPROVER_assert(best == NULL, "an empty queue has no best thread");
	} else {
		__CPROVER_assert(best == waiters[0], "the first thread is the best one");
		for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
			__CPROVER_assert((i >= n_waiters) ||
					 (best->base.prio <= waiters[i]->base.prio),
					 "no thread of the queue has a higher priority");
		}
	}
	__CPROVER_assert(cbmc_waitq_is(&wait_q, waiters, n_waiters), "the queue is unchanged");
}

/*
 * z_priq_simple_remove() takes a thread out of the queue and leaves the
 * others in their order.
 */
void proof_z_priq_simple_remove(void)
{
	struct k_thread *expected[CBMC_MAX_WAITERS];
	size_t which = nondet_size();
	size_t n = 0U;

	waitq_setup();
	__CPROVER_assume(which < n_waiters);

	z_priq_simple_remove(&wait_q.waitq, waiters[which]);

	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		if ((i < n_waiters) && (i != which)) {
			expected[n] = waiters[i];
			n++;
		}
	}

	__CPROVER_assert(cbmc_waitq_is(&wait_q, expected, n),
			 "the thread is removed and the others keep their order");
}

/*
 * Threads added to an empty queue in any order of priorities leave it by
 * priority, and in the order they were added among threads of one priority.
 */
void proof_z_priq_simple_sequence(void)
{
	struct k_thread *const threads[] = {waiters[0], waiters[1], waiters[2], &thread};
	size_t n = nondet_size();
	const struct k_thread *previous = NULL;
	size_t previous_added = 0U;

	BUILD_ASSERT(ARRAY_SIZE(threads) == SEQUENCE_THREADS);

	z_waitq_init(&wait_q);
	__CPROVER_assume(n <= SEQUENCE_THREADS);

	for (size_t i = 0; i < SEQUENCE_THREADS; i++) {
		if (i < n) {
			__CPROVER_havoc_object(threads[i]);
			z_priq_simple_add(&wait_q.waitq, threads[i]);
		}
	}

	for (size_t i = 0; i < SEQUENCE_THREADS; i++) {
		struct k_thread *best = z_priq_simple_best(&wait_q.waitq);
		size_t added = SEQUENCE_THREADS;

		if (i >= n) {
			__CPROVER_assert(best == NULL,
					 "the queue is empty once every thread left");
			continue;
		}

		for (size_t j = 0; j < SEQUENCE_THREADS; j++) {
			if (best == threads[j]) {
				added = j;
			}
		}
		__CPROVER_assert(added < n, "a thread that was added leaves");
		__CPROVER_assert((previous == NULL) || (previous->base.prio < best->base.prio) ||
				 ((previous->base.prio == best->base.prio) &&
				  (previous_added < added)),
				 "threads leave by priority, then in the order they were added");

		z_priq_simple_remove(&wait_q.waitq, best);
		previous = best;
		previous_added = added;
	}
}
