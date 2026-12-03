/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdlib.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/dlist.h>
#include <ksched.h>
#include <scheduler.h>
#include <timeout_q.h>
#include <wait_q.h>

#include "cbmc_kernel_model.h"

BUILD_ASSERT(IS_ENABLED(CONFIG_ARCH_POSIX), "the interrupt lock is modeled for the POSIX arch");
BUILD_ASSERT(IS_ENABLED(CONFIG_WAITQ_SIMPLE), "wait queues are modeled as lists");

struct cbmc_kernel_model cbmc_km;

/* Holds the interrupt nesting level and the current thread. */
struct z_kernel _kernel;

void cbmc_kernel_model_init(void (*on_release)(void))
{
	cbmc_km = (struct cbmc_kernel_model){
		.irq_locked = nondet_bool(),
		.on_release = on_release,
	};
	_kernel.cpus[0].nested = nondet_uint();
	_kernel.cpus[0].current = NULL;
}

static void irq_restore(unsigned int key, bool notify)
{
	__CPROVER_assert(cbmc_km.irq_locked, "the interrupt lock is held when it is released");

	if (key == 0U) {
		cbmc_km.irq_locked = false;
		cbmc_km.releases++;
		if (notify && (cbmc_km.on_release != NULL)) {
			cbmc_km.on_release();
		}
	}
}

unsigned int posix_irq_lock(void)
{
	unsigned int key = cbmc_km.irq_locked ? 1U : 0U;

	cbmc_km.irq_locked = true;

	return key;
}

void posix_irq_unlock(unsigned int key)
{
	irq_restore(key, true);
}

void z_reschedule(struct k_spinlock *lock, k_spinlock_key_t key)
{
	ARG_UNUSED(lock);

	cbmc_km.reschedules++;
	irq_restore(key.key, true);
}

int z_pend_curr(struct k_spinlock *lock, k_spinlock_key_t key, _wait_q_t *wait_q,
		k_timeout_t timeout)
{
	ARG_UNUSED(lock);

	__CPROVER_assert(!K_TIMEOUT_EQ(timeout, K_NO_WAIT), "a thread pends only if it may wait");

	cbmc_km.pends++;
	cbmc_km.pend_wait_q = wait_q;
	cbmc_km.pend_timeout = timeout;
	cbmc_km.pend_ret = nondet_int();

	/* Other contexts run while the thread pends, whatever the lock state it restores. */
	if (cbmc_km.on_pend != NULL) {
		cbmc_km.on_pend();
		irq_restore(key.key, false);
	} else {
		if ((key.key != 0U) && (cbmc_km.on_release != NULL)) {
			cbmc_km.on_release();
		}
		irq_restore(key.key, true);
	}

	return cbmc_km.pend_ret;
}

void z_sched_ready_locked(struct k_thread *thread)
{
	__CPROVER_assert(cbmc_km.irq_locked, "a thread is readied with the lock held");
	__CPROVER_assert((thread->base.thread_state & _THREAD_PENDING) == 0U,
			 "a readied thread is not pending");
	__CPROVER_assert(cbmc_km.readied < CBMC_MAX_WAITERS, "no more threads readied than pended");

	cbmc_km.ready[cbmc_km.readied] = thread;
	cbmc_km.readied++;
}

void z_sched_wake_thread_locked(struct k_thread *thread)
{
	__CPROVER_assert(cbmc_km.irq_locked, "a thread is woken with the lock held");
	__CPROVER_assert((thread->base.thread_state & (_THREAD_DEAD | _THREAD_ABORTING)) == 0U,
			 "a woken thread is neither dead nor aborting");

	if (thread->base.pended_on != NULL) {
		unpend_thread_no_timeout(thread);
	}
	z_sched_ready_locked(thread);
}

struct k_thread *z_unpend1_no_timeout(_wait_q_t *wait_q)
{
	struct k_thread *thread = _priq_wait_best(&wait_q->waitq);

	__CPROVER_assert(cbmc_km.irq_locked, "a thread is unpended with the lock held");

	if (thread != NULL) {
		unpend_thread_no_timeout(thread);
	}

	return thread;
}

void z_unpend_thread(struct k_thread *thread)
{
	__CPROVER_assert(cbmc_km.irq_locked, "a thread is unpended with the lock held");

	if (thread->base.pended_on != NULL) {
		unpend_thread_no_timeout(thread);
	}
	(void)z_try_abort_thread_timeout(thread);
}

void z_ready_thread(struct k_thread *thread)
{
	z_sched_ready_locked(thread);
}

/* Every thread of the queue is unpended and readied; the values their waits return are kept. */
int z_unpend_all(_wait_q_t *wait_q)
{
	struct k_thread *thread;
	int need_sched = 0;

	__CPROVER_assert(cbmc_km.irq_locked, "threads are unpended with the lock held");

	for (thread = z_waitq_head_locked(wait_q); thread != NULL;
	     thread = z_waitq_head_locked(wait_q)) {
		unpend_thread_no_timeout(thread);
		(void)z_try_abort_thread_timeout(thread);
		z_sched_ready_locked(thread);
		need_sched = 1;
	}

	return need_sched;
}

/* The walk visits the threads in queue order and lets the callback unpend the one it visits. */
int z_sched_waitq_walk(_wait_q_t *wait_q, _waitq_walk_cb_t walk_func,
		       _waitq_post_walk_cb_t post_func, void *data)
{
	struct k_thread *thread;
	struct k_thread *next;
	int status = 0;

	__CPROVER_assert(cbmc_km.irq_locked, "a wait queue is walked with the lock held");

	_WAIT_Q_FOR_EACH_SAFE(wait_q, thread, next) {
		status = walk_func(thread, data);
		if (status != 0) {
			break;
		}
	}

	if (post_func != NULL) {
		post_func(status, data);
	}

	return status;
}

k_tid_t z_impl_k_sched_current_thread_query(void)
{
	return _kernel.cpus[0].current;
}

bool z_thread_prio_set(struct k_thread *thread, int prio)
{
	__CPROVER_assert(cbmc_km.irq_locked, "a priority is changed with the lock held");
	__CPROVER_assert((prio >= INT8_MIN) && (prio <= INT8_MAX), "a priority fits its type");

	thread->base.prio = (int8_t)prio;
	cbmc_km.prio_sets++;
	if (nondet_bool()) {
		cbmc_km.prio_resched = true;
		return true;
	}

	return false;
}

BUILD_ASSERT(IS_ENABLED(CONFIG_TIMEOUT_BACKEND_DLIST), "timeouts are modeled as list nodes");
BUILD_ASSERT(!IS_ENABLED(CONFIG_SMP), "no timeout handler runs on another CPU");

/* A timeout is active exactly if its node is linked; the model links it to itself. */
void cbmc_timeout_set(struct _timeout *timeout, bool active)
{
	sys_dnode_init(&timeout->node);
	if (active) {
		timeout->node.next = &timeout->node;
		timeout->node.prev = &timeout->node;
	}
	cbmc_km.timeout = timeout;
}

k_ticks_t z_add_timeout(struct _timeout *to, _timeout_func_t fn, k_timeout_t timeout)
{
	__CPROVER_assert(!K_TIMEOUT_EQ(timeout, K_FOREVER),
			 "a timeout that never expires is not queued");

	cbmc_timeout_set(to, true);
	to->fn = fn;
	cbmc_km.timeout_adds++;
	cbmc_km.timeout_fn = fn;
	cbmc_km.timeout_duration = timeout;

	return nondet_ticks();
}

/*
 * A timeout the model tracks is removed if it is active, and reported as
 * inactive otherwise. The outcome for any other timeout is arbitrary.
 */
int z_try_abort_timeout(struct _timeout *to)
{
	cbmc_km.timeout_aborts++;
	cbmc_km.timeout_aborted = to;

	if (to != cbmc_km.timeout) {
		return nondet_int();
	}
	if (z_is_inactive_timeout(to)) {
		return -EINVAL;
	}
	sys_dnode_init(&to->node);

	return 0;
}

/* The uptime is an arbitrary tick count that a timeout can be added to. */
int64_t z_impl_k_uptime_ticks(void)
{
	int64_t ticks = nondet_ticks();

	__CPROVER_assume((ticks >= 0) && (ticks <= (INT64_MAX / 4)));

	return ticks;
}

#ifndef CBMC_KERNEL_MODEL_WITHOUT_POLL
bool z_handle_obj_poll_events(sys_dlist_t *events, uint32_t state)
{
	ARG_UNUSED(events);

	__CPROVER_assert(cbmc_km.irq_locked, "poll events are signaled with the lock held");

	cbmc_km.polls++;
	cbmc_km.poll_state = state;
	/* No more than CBMC_MAX_WAITERS pollers wait on an object. */
	cbmc_km.poll_ret = (cbmc_km.polls <= CBMC_MAX_WAITERS) && nondet_bool();

	return cbmc_km.poll_ret;
}

bool z_handle_obj_poll_events_all(sys_dlist_t *events, uint32_t state)
{
	ARG_UNUSED(events);

	__CPROVER_assert(cbmc_km.irq_locked, "poll events are signaled with the lock held");

	cbmc_km.polls++;
	cbmc_km.poll_state = state;
	cbmc_km.poll_ret = nondet_bool();

	return cbmc_km.poll_ret;
}
#endif /* CBMC_KERNEL_MODEL_WITHOUT_POLL */

/* A time point other than "now" and "never" is an arbitrary tick. */
k_timepoint_t sys_timepoint_calc(k_timeout_t timeout)
{
	k_timepoint_t timepoint;

	if (K_TIMEOUT_EQ(timeout, K_FOREVER)) {
		timepoint.tick = UINT64_MAX;
	} else if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		timepoint.tick = 0U;
	} else {
		timepoint.tick = nondet_uint64();
		__CPROVER_assume(timepoint.tick != UINT64_MAX);
	}

	return timepoint;
}

/* An arbitrary time has passed since the time point was computed: it may have expired. */
k_timeout_t sys_timepoint_timeout(k_timepoint_t timepoint)
{
	if (timepoint.tick == UINT64_MAX) {
		cbmc_km.timepoint_timeout = K_FOREVER;
	} else if (timepoint.tick == 0U) {
		cbmc_km.timepoint_timeout = K_NO_WAIT;
	} else {
		k_ticks_t remaining = nondet_ticks();

		__CPROVER_assume(remaining >= 0);
		cbmc_km.timepoint_timeout = K_TICKS(remaining);
	}

	return cbmc_km.timepoint_timeout;
}

/* The heap may fail any request and never serves more than CBMC_MAX_ALLOC bytes. */
void *z_thread_malloc(size_t size)
{
	cbmc_km.mallocs++;
	cbmc_km.malloc_size = size;
	cbmc_km.malloc_ret = NULL;
	if ((size <= CBMC_MAX_ALLOC) && nondet_bool()) {
		cbmc_km.malloc_ret = malloc(size);
	}

	return cbmc_km.malloc_ret;
}

void k_free(void *ptr)
{
	cbmc_km.frees++;
	cbmc_km.freed = ptr;
}

/*
 * Copies are byte loops, which CBMC handles far better than its own memcpy()
 * when the length is not a constant. A copy longer than the unwinding bound of
 * a proof fails its unwinding assertion.
 */
static void *copy_bytes(void *dst, const void *src, size_t n)
{
	__CPROVER_assert(!__CPROVER_same_object(dst, src) ||
			 ((const char *)dst >= ((const char *)src + n)) ||
			 ((const char *)src >= ((const char *)dst + n)),
			 "the source and the destination of a copy do not overlap");

	for (size_t i = 0; i < n; i++) {
		((char *)dst)[i] = ((const char *)src)[i];
	}

	return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
	return copy_bytes(dst, src, n);
}

/* What memcpy() is compiled to in a build with fortified string functions. */
void *__builtin___memcpy_chk(void *dst, const void *src, size_t n, size_t size)
{
	ARG_UNUSED(size);

	return copy_bytes(dst, src, n);
}

/* A failing kernel __ASSERT() is a proof failure. */
void zassert_fail(const char *cond, const char *file, unsigned int line, const char *fmt, ...)
{
	ARG_UNUSED(cond);
	ARG_UNUSED(file);
	ARG_UNUSED(line);
	ARG_UNUSED(fmt);

	__CPROVER_assert(false, "no kernel __ASSERT() fails");
	__CPROVER_assume(false);
}

void cbmc_waitq_fill(_wait_q_t *wait_q, struct k_thread *const threads[], size_t n)
{
	for (size_t i = 0; i < CBMC_MAX_WAITERS; i++) {
		__CPROVER_havoc_object(threads[i]);
	}

	for (size_t i = 0; i < n; i++) {
		threads[i]->base.thread_state &= ~(_THREAD_DEAD | _THREAD_ABORTING);
		threads[i]->base.thread_state |= _THREAD_PENDING;
		threads[i]->base.pended_on = wait_q;
		sys_dlist_append(&wait_q->waitq, &threads[i]->base.qnode_dlist);
	}
}

bool cbmc_waitq_is(const _wait_q_t *wait_q, struct k_thread *const threads[], size_t n)
{
	const sys_dnode_t *prev = &wait_q->waitq;

	for (size_t i = 0; i < n; i++) {
		const sys_dnode_t *node = &threads[i]->base.qnode_dlist;

		if ((prev->next != node) || (node->prev != prev) ||
		    (threads[i]->base.pended_on != wait_q) ||
		    ((threads[i]->base.thread_state & _THREAD_PENDING) == 0U)) {
			return false;
		}
		prev = node;
	}

	return (prev->next == &wait_q->waitq) && (wait_q->waitq.tail == prev);
}

bool cbmc_thread_woken_with(const struct k_thread *thread, int retval)
{
	return ((thread->base.thread_state & _THREAD_PENDING) == 0U) &&
	       (thread->base.pended_on == NULL) &&
	       (thread->callee_saved.retval == (unsigned int)retval);
}
