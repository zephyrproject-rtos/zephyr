/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/workqs/engine.h>
#include <ksched.h>
#include <wait_q.h>
#include "internal.h"

enum work_state {
	WORK_STATE_IDLE,
	WORK_STATE_PENDING,
	WORK_STATE_DELAYED,
};

BUILD_ASSERT(WORK_STATE_DELAYED <= SYS_SFLIST_FLAGS_MASK,
	     "work state does not fit in the node flags");

/* should only be called with lock held */
static inline bool workq_closed(struct workq_engine *wq)
{
	return (wq->flags & WORKQ_FLAG_OPEN) == 0;
}

/* should only be called with lock held */
static inline bool workq_frozen(struct workq_engine *wq)
{
	return (wq->flags & WORKQ_FLAG_FROZEN) != 0;
}

/* should only be called with lock held */
static inline bool workq_idle(struct workq_engine *wq)
{
	return sys_sflist_is_empty(&wq->pending) && sys_sflist_is_empty(&wq->delayed) &&
		wq->running == 0;
}

static void wake_all(_wait_q_t *waitq)
{
	while (z_sched_wake(waitq, 0, NULL)) {
	}
}

static void wake_drain_if_idle(struct workq_engine *wq)
{
	if (workq_idle(wq)) {
		wake_all(&wq->drain);
	}
}

static inline enum work_state get_state(const struct work_base *item)
{
	return (enum work_state)sys_sfnode_flags_get(&item->node);
}

static inline void mark_idle(struct work_base *item)
{
	sys_sfnode_init(&item->node, WORK_STATE_IDLE);
}

/* should only be called with lock held */
static inline struct work_base *take_first(sys_sflist_t *list)
{
	struct work_base *item;
	sys_sfnode_t *node = sys_sflist_get(list);

	if (node == NULL) {
		return NULL;
	}

	item = CONTAINER_OF(node, struct work_base, node);
	mark_idle(item);

	return item;
}

static void enqueue_pending(struct workq_engine *wq, struct work_base *item)
{
	sys_sfnode_flags_set(&item->node, WORK_STATE_PENDING);
	wq->enqueue(wq, item);
	z_sched_wake(&wq->idle, 0, NULL);
}

static void schedule_cb(struct _timeout *t);
/* should only be called with lock held */
static void schedule_next_timeout(struct workq_engine *wq)
{
	struct work_base *item;

	(void)z_try_abort_timeout(&wq->timeout);
	if (workq_frozen(wq)) {
		return;
	}

	if (sys_sflist_is_empty(&wq->delayed)) {
		return;
	}

	item = CONTAINER_OF(sys_sflist_peek_head(&wq->delayed), struct work_base, node);
	z_add_timeout(&wq->timeout, schedule_cb, sys_timepoint_timeout(item->exec_time));
}

/* should only be called with lock held */
static int cancel_locked(struct workq_engine *wq, struct work_base *item)
{
	enum work_state state = get_state(item);
	sys_sflist_t *list = state == WORK_STATE_PENDING ? &wq->pending : &wq->delayed;
	bool head = sys_sflist_peek_head(&wq->delayed) == &item->node;

	if (state == WORK_STATE_IDLE || !sys_sflist_find_and_remove(list, &item->node)) {
		return -ENOENT;
	}

	mark_idle(item);
	if (head) {
		schedule_next_timeout(wq);
	}

	return 0;
}

/* should only be called with lock held */
int z_workq_submit_guard(struct workq_engine *wq, struct work_base *item)
{
	if (workq_closed(wq)) {
		return -EAGAIN;
	}

	if (get_state(item) != WORK_STATE_IDLE) {
		return -EALREADY;
	}

	return 0;
}

/* should only be called with lock held */
int z_workq_reschedule_guard(struct workq_engine *wq, struct work_base *item)
{
	if (workq_closed(wq)) {
		return -EAGAIN;
	}

	if (get_state(item) != WORK_STATE_IDLE) {
		return cancel_locked(wq, item);
	}

	return 0;
}

/* should only be called with lock held */
static void delayed_insert(struct workq_engine *wq, struct work_base *item,
			   k_timepoint_t exec_time)
{
	struct work_base *next;
	sys_sfnode_t *node, *prev = NULL;

	item->exec_time = exec_time;
	sys_sfnode_flags_set(&item->node, WORK_STATE_DELAYED);
	SYS_SFLIST_FOR_EACH_NODE(&wq->delayed, node) {
		next = CONTAINER_OF(node, struct work_base, node);
		if (sys_timepoint_cmp(item->exec_time, next->exec_time) < 0) {
			sys_sflist_insert(&wq->delayed, prev, &item->node);
			break;
		}
		prev = node;
	}

	if (node == NULL) {
		sys_sflist_append(&wq->delayed, &item->node);
	}

	if (sys_sflist_peek_head(&wq->delayed) == &item->node) {
		schedule_next_timeout(wq);
	}
}

/* should only be called with lock held */
void z_workq_schedule(struct workq_engine *wq, struct work_base *item, k_timeout_t delay)
{
	if (K_TIMEOUT_EQ(delay, K_NO_WAIT)) {
		enqueue_pending(wq, item);
		return;
	}

	delayed_insert(wq, item, sys_timepoint_calc(delay));
}

static void schedule_cb(struct _timeout *t)
{
	struct workq_engine *wq = CONTAINER_OF(t, struct workq_engine, timeout);
	struct work_base *item;

	K_SPINLOCK(&wq->lock) {
		if (workq_frozen(wq)) {
			K_SPINLOCK_BREAK;
		}

		while (!sys_sflist_is_empty(&wq->delayed)) {
			item = CONTAINER_OF(sys_sflist_peek_head(&wq->delayed),
					struct work_base, node);
			if (!sys_timepoint_expired(item->exec_time)) {
				break;
			}
			(void)sys_sflist_get(&wq->delayed);
			enqueue_pending(wq, item);
		}
		schedule_next_timeout(wq);
	}
}

int z_workq_run(struct workq_engine *wq, k_timeout_t timeout, const bool *stop)
{
	int rc;
	work_fn_t fn;
	struct work_base *work;
	k_timepoint_t end = sys_timepoint_calc(timeout);
	k_spinlock_key_t key = k_spin_lock(&wq->lock);

	while (true) {
		if (stop != NULL && *stop) {
			k_spin_unlock(&wq->lock, key);
			return -ESHUTDOWN;
		}

		work = take_first(&wq->pending);
		if (work != NULL) {
			break;
		}

		rc = -EAGAIN;
		timeout = sys_timepoint_timeout(end);
		if (!K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
			rc = z_pend_curr(&wq->lock, key, &wq->idle, timeout);
			key = k_spin_lock(&wq->lock);
		}
		if (rc != 0) {
			k_spin_unlock(&wq->lock, key);
			return rc;
		}
	}

	fn = work->fn;
	wq->running++;
	k_spin_unlock(&wq->lock, key);

	__ASSERT(fn != NULL, "Work item has not been initialized properly");
	fn(work); /* "work" should be freeable during this function call */

	key = k_spin_lock(&wq->lock);
	wq->running--;
	wake_drain_if_idle(wq);
	z_reschedule(&wq->lock, key);

	return 0;
}

void z_workq_engine_init(struct workq_engine *wq,
			 void (*enqueue)(struct workq_engine *wq, struct work_base *work))
{
	wq->flags = WORKQ_FLAG_OPEN;
	wq->lock = (struct k_spinlock){};
	wq->enqueue = enqueue;
	wq->running = 0;
	sys_sflist_init(&wq->pending);
	sys_sflist_init(&wq->delayed);
	z_init_timeout(&wq->timeout);
	z_waitq_init(&wq->idle);
	z_waitq_init(&wq->drain);
}

void z_workq_open(struct workq_engine *wq)
{
	K_SPINLOCK(&wq->lock) {
		wq->flags |= WORKQ_FLAG_OPEN;
	}
}

void z_workq_close(struct workq_engine *wq)
{
	K_SPINLOCK(&wq->lock) {
		wq->flags &= ~WORKQ_FLAG_OPEN;
	}
}

void z_workq_freeze(struct workq_engine *wq)
{
	K_SPINLOCK(&wq->lock) {
		wq->flags |= WORKQ_FLAG_FROZEN;
		schedule_next_timeout(wq);
	}
}

void z_workq_thaw(struct workq_engine *wq)
{
	K_SPINLOCK(&wq->lock) {
		wq->flags &= ~WORKQ_FLAG_FROZEN;
		schedule_next_timeout(wq);
	}
}

void z_work_init(struct work_base *item, work_fn_t fn)
{
	item->fn = fn;
	mark_idle(item);
}

int z_workq_cancel(struct workq_engine *wq, struct work_base *item)
{
	k_spinlock_key_t key = k_spin_lock(&wq->lock);
	int rc = cancel_locked(wq, item);

	wake_drain_if_idle(wq);
	z_reschedule(&wq->lock, key);

	return rc;
}

struct work_base *z_workq_pop(struct workq_engine *wq)
{
	k_spinlock_key_t key = k_spin_lock(&wq->lock);
	struct work_base *item = take_first(&wq->pending);

	if (item == NULL) {
		item = take_first(&wq->delayed);
		schedule_next_timeout(wq);
	}
	wake_drain_if_idle(wq);
	z_reschedule(&wq->lock, key);

	return item;
}

int z_workq_drain(struct workq_engine *wq, k_timeout_t timeout)
{
	k_spinlock_key_t key = k_spin_lock(&wq->lock);
	int rc = workq_idle(wq) ? 0 : -EAGAIN;

	if (rc == 0 || K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		k_spin_unlock(&wq->lock, key);
		return rc;
	}

	return z_pend_curr(&wq->lock, key, &wq->drain, timeout);
}

void z_workq_stop_runner(struct workq_engine *wq, bool *stop)
{
	K_SPINLOCK(&wq->lock) {
		*stop = true;
		wake_all(&wq->idle);
	}
}
