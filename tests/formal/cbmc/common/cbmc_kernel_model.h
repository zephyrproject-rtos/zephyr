/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Model of the kernel services a verified kernel object relies on.
 *
 * A proof analyzes one kernel source file as built, including every inline
 * helper it pulls in. The functions that file calls but does not define (the
 * interrupt lock, the scheduler entry points, the timeout queue, the clock,
 * memcpy()) are replaced by the model declared here. The model checks how
 * they are called and records the calls so that a proof can state what the
 * object asked the scheduler to do.
 *
 * The model includes the signaling of the threads that poll an object. A proof
 * of kernel/poll.c, which defines it, builds the model with
 * CBMC_KERNEL_MODEL_WITHOUT_POLL defined.
 */

#ifndef ZEPHYR_TESTS_FORMAL_CBMC_COMMON_CBMC_KERNEL_MODEL_H_
#define ZEPHYR_TESTS_FORMAL_CBMC_COMMON_CBMC_KERNEL_MODEL_H_

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/kernel.h>

/** Largest number of waiting threads a proof considers. */
#define CBMC_MAX_WAITERS 3

/**
 * @brief Define the threads a proof pends on a wait queue.
 *
 * Defines CBMC_MAX_WAITERS thread objects and @p name, the array of their
 * addresses in queue order. The threads are separate objects, and the threads
 * of two wait queues of one kernel object must be too: CBMC does not track
 * where in an object a pointer points once it may address two places of it, an
 * array element or a wait queue, and every access through such a pointer then
 * involves the whole object.
 *
 * @param name Name of the array.
 */
#define CBMC_WAITERS_DEFINE(name)                                                                  \
	static struct k_thread name##_0;                                                           \
	static struct k_thread name##_1;                                                           \
	static struct k_thread name##_2;                                                           \
	static struct k_thread *const name[] = {&name##_0, &name##_1, &name##_2};                  \
	BUILD_ASSERT(ARRAY_SIZE(name) == CBMC_MAX_WAITERS)

/** Largest allocation the modeled thread heap can serve, in bytes. */
#define CBMC_MAX_ALLOC 4096

/** Calls recorded by the model since cbmc_kernel_model_init(). */
struct cbmc_kernel_model {
	/** Interrupts are locked. */
	bool irq_locked;
	/** Times the interrupt lock was dropped back to unlocked. */
	unsigned int releases;
	/** z_reschedule() calls. */
	unsigned int reschedules;
	/** z_pend_curr() calls. */
	unsigned int pends;
	/** Wait queue passed to the last z_pend_curr() call. */
	_wait_q_t *pend_wait_q;
	/** Timeout passed to the last z_pend_curr() call. */
	k_timeout_t pend_timeout;
	/** Value returned by the last z_pend_curr() call. */
	int pend_ret;
	/** z_sched_ready_locked() calls. */
	unsigned int readied;
	/** Threads passed to z_sched_ready_locked(), in call order. */
	struct k_thread *ready[CBMC_MAX_WAITERS];
	/** z_thread_prio_set() calls. */
	unsigned int prio_sets;
	/** A z_thread_prio_set() call asked for the scheduler to be invoked. */
	bool prio_resched;
	/** z_handle_obj_poll_events() and z_handle_obj_poll_events_all() calls. */
	unsigned int polls;
	/** State passed to the last of these calls. */
	uint32_t poll_state;
	/** Value returned by the last of these calls. */
	bool poll_ret;
	/** Value returned by the last sys_timepoint_timeout() call. */
	k_timeout_t timepoint_timeout;
	/** z_add_timeout() calls. */
	unsigned int timeout_adds;
	/** Timeout, handler and duration passed to the last z_add_timeout() call. */
	struct _timeout *timeout;
	_timeout_func_t timeout_fn;
	k_timeout_t timeout_duration;
	/** z_try_abort_timeout() calls. */
	unsigned int timeout_aborts;
	/** Timeout passed to the last z_try_abort_timeout() call. */
	struct _timeout *timeout_aborted;
	/** z_thread_malloc() calls. */
	unsigned int mallocs;
	/** Size passed to the last z_thread_malloc() call. */
	size_t malloc_size;
	/** Value returned by the last z_thread_malloc() call. */
	void *malloc_ret;
	/** k_free() calls. */
	unsigned int frees;
	/** Pointer passed to the last k_free() call. */
	void *freed;
	/**
	 * Called when other contexts can run: when the interrupt lock is
	 * dropped back to unlocked and when the current thread pends. May be
	 * NULL.
	 */
	void (*on_release)(void);
	/**
	 * Called in place of on_release when the current thread pends, for a
	 * proof that tells a wait from the end of the call. May be NULL.
	 */
	void (*on_pend)(void);
};

extern struct cbmc_kernel_model cbmc_km;

/* Functions named nondet_*() return an arbitrary value of their type. */
bool nondet_bool(void);
int nondet_int(void);
unsigned int nondet_uint(void);
size_t nondet_size(void);
uint64_t nondet_uint64(void);
k_ticks_t nondet_ticks(void);

/**
 * @brief Reset the model.
 *
 * The interrupt lock state and the interrupt nesting level are arbitrary
 * afterwards, so a proof covers thread and interrupt context, with interrupts
 * locked or not, unless it assumes otherwise. The current thread is unset.
 *
 * @param on_release Value for cbmc_kernel_model.on_release.
 */
void cbmc_kernel_model_init(void (*on_release)(void));

/**
 * @brief Make a timeout active or inactive.
 *
 * The model keeps track of whether a timeout is queued from this call on:
 * z_add_timeout() makes it active and z_try_abort_timeout() inactive.
 *
 * @param timeout Timeout to track.
 * @param active Whether the timeout is queued.
 */
void cbmc_timeout_set(struct _timeout *timeout, bool active);

/**
 * @brief Pend arbitrary threads on a wait queue.
 *
 * The threads are neither dead nor aborting, as no such thread is left on a
 * wait queue.
 *
 * @param wait_q Initialized, empty wait queue.
 * @param threads Array defined with CBMC_WAITERS_DEFINE(). Every thread of it
 *                is made arbitrary and the first @p n are pended, in order.
 * @param n Number of threads, at most CBMC_MAX_WAITERS.
 */
void cbmc_waitq_fill(_wait_q_t *wait_q, struct k_thread *const threads[], size_t n);

/**
 * @brief Check that a wait queue holds exactly the given threads, in order.
 *
 * @param wait_q Wait queue to check.
 * @param threads Addresses of the expected threads, in queue order.
 * @param n Number of threads, at most CBMC_MAX_WAITERS.
 *
 * @retval true The queue is well formed and holds exactly these threads.
 * @retval false Otherwise.
 */
bool cbmc_waitq_is(const _wait_q_t *wait_q, struct k_thread *const threads[], size_t n);

/**
 * @brief Check that a thread was woken.
 *
 * @param thread Thread to check.
 * @param retval Value the thread must see as the result of its wait.
 *
 * @retval true The thread is not pending and its wait returns @p retval.
 * @retval false Otherwise.
 */
bool cbmc_thread_woken_with(const struct k_thread *thread, int retval);

#endif /* ZEPHYR_TESTS_FORMAL_CBMC_COMMON_CBMC_KERNEL_MODEL_H_ */
