/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/zassert.h>
#include <zephyr/call_offloader/call_offloader.h>

#include <wait_q.h>
#include <ksched.h>
#include <kmutex.h>
#include <kspinlock.h>
#include <scheduler.h>
#include <kernel_internal.h>

ZASSERT_MODULE(DEFAULT);

#define CALL_OFFLOADER_PARK_PRIO K_PRIO_COOP(CONFIG_NUM_METAIRQ_PRIORITIES)

#define CALL_OFFLOADER_WORKER_DIED 0
#define CALL_OFFLOADER_WORK_DONE 1

static void engine_thread(void *p1, void *p2, void *p3);

static void create_worker(struct call_offloader_engine *engine,
			  struct call_offloader_worker *worker)
{
	worker->client = NULL;
	k_thread_create(&worker->thread, worker->stack, engine->stack_size, engine_thread,
			engine, worker, NULL, CALL_OFFLOADER_PARK_PRIO, 0, K_FOREVER);
	k_thread_name_set(&worker->thread, engine->name);
}

static void park_worker(struct call_offloader_engine *engine,
			struct call_offloader_worker *worker)
{
	Z_SCHED_SPINLOCK {
		z_mark_thread_as_not_sleeping(&worker->thread);
		z_sched_add_to_waitq_locked(&worker->thread, &engine->idle);
	}
}

static void call_offloader_init(void)
{
	STRUCT_SECTION_FOREACH(call_offloader_engine, engine) {
		for (size_t i = 0; i < engine->num_workers; i++) {
			create_worker(engine, &engine->workers[i]);
			park_worker(engine, &engine->workers[i]);
		}
	}
}

K_KERNEL_INIT_POST(call_offloader_init);

struct call_offloader_req {
	call_offloader_work_fn_t fn;
	void *args;
};

struct pending_count {
	int prio;
	size_t count;
};

static int count_pending_walk_op(struct k_thread *thread, void *data)
{
	struct pending_count *ctx = (struct pending_count *)data;

	if (z_is_prio_higher_or_equal(thread->base.prio, ctx->prio)) {
		ctx->count++;
	}

	return 0;
}

static ALWAYS_INLINE bool is_engine_worker(struct call_offloader_engine *engine,
					   struct k_thread *thread)
{
	for (size_t i = 0; i < engine->num_workers; i++) {
		if (thread == &engine->workers[i].thread) {
			return true;
		}
	}

	return false;
}

static ALWAYS_INLINE struct k_thread *unpend_first_untimed(_wait_q_t *wait_q)
{
	struct k_thread *thread = _priq_wait_best(&wait_q->waitq);

	if (thread != NULL) {
		unpend_thread_no_timeout(thread);
	}

	return thread;
}

static ALWAYS_INLINE int own_prio(struct k_thread *thread)
{
#if Z_MUTEX_PI_ENABLED
	if (!sys_slist_is_empty(&thread->held_mutexes)) {
		return thread->orig_prio;
	}
#endif
	return thread->base.prio;
}

static ALWAYS_INLINE void raise_own_prio(struct k_thread *thread, int prio)
{
#if Z_MUTEX_PI_ENABLED
	thread->orig_prio = prio;
#endif
	if (z_is_prio_higher(prio, thread->base.prio)) {
		(void)z_thread_prio_set(thread, prio);
	}
}

static ALWAYS_INLINE void move_held_mutexes(struct k_thread *from, struct k_thread *to)
{
#if Z_MUTEX_PI_ENABLED
	struct k_mutex *mutex;

	SYS_SLIST_FOR_EACH_CONTAINER(&from->held_mutexes, mutex, held_node) {
		mutex->owner = to;
	}
	sys_slist_merge_slist(&to->held_mutexes, &from->held_mutexes);
#endif
}

static ALWAYS_INLINE void lend_mutexes(struct k_thread *client, struct k_thread *worker)
{
#if Z_MUTEX_PI_ENABLED
	int prio = own_prio(client);

	worker->orig_prio = client->base.prio;
	move_held_mutexes(client, worker);
	if (client->base.prio != prio) {
		(void)z_thread_prio_set(client, prio);
	}
#endif
}

static ALWAYS_INLINE void return_mutexes(struct k_thread *worker, struct k_thread *client)
{
#if Z_MUTEX_PI_ENABLED
	if (sys_slist_is_empty(&worker->held_mutexes)) {
		return;
	}

	client->orig_prio = client->base.prio;
	move_held_mutexes(worker, client);
	if (z_is_prio_higher(worker->base.prio, client->base.prio)) {
		(void)z_thread_prio_set(client, worker->base.prio);
	}
#endif
}

static ALWAYS_INLINE void boost_lowest_priority_worker(struct call_offloader_engine *engine,
						       int prio)
{
	struct pending_count pending = { .prio = prio, .count = 1 };
	struct call_offloader_worker *lowest = NULL;
	struct call_offloader_worker *worker;
	int lowest_prio = prio;
	int worker_prio;
	size_t have = 0;

	z_sched_waitq_walk(&engine->pending, count_pending_walk_op, NULL, &pending);
	for (size_t i = 0; i < engine->num_workers; i++) {
		worker = &engine->workers[i];
		if (worker->client == NULL && !z_is_thread_ready(&worker->thread)) {
			continue;
		}

		worker_prio = own_prio(&worker->thread);
		if (z_is_prio_higher_or_equal(worker_prio, prio)) {
			have++;
		} else if (z_is_prio_higher(lowest_prio, worker_prio)) {
			lowest_prio = worker_prio;
			lowest = worker;
		}
	}

	if (lowest != NULL && have < pending.count) {
		raise_own_prio(&lowest->thread, prio);
	}
}

static ALWAYS_INLINE bool wake_idle_worker(struct call_offloader_engine *engine, int prio)
{
	struct k_thread *worker;
	bool woke = false;

	LOCK_SCHED_SPINLOCK {
		worker = unpend_first_untimed(&engine->idle);
		if (worker != NULL) {
			worker->base.prio = prio;
			z_sched_ready_locked(worker);
			woke = true;
		}
	}

	return woke;
}

static void respawn_dead_worker(struct call_offloader_engine *engine)
{
	struct k_thread *head = NULL;
	struct call_offloader_worker *dead = NULL;

	K_SPINLOCK(&engine->lock) {
		for (size_t i = 0; i < engine->num_workers; i++) {
			if (engine->workers[i].client == _current) {
				dead = &engine->workers[i];
				dead->client = NULL;
				K_SPINLOCK(&z_mutex_spinlock) {
					return_mutexes(&dead->thread, _current);
				}
				int dead_prio = dead->thread.base.prio;

				if (z_is_prio_higher(dead_prio, _current->base.prio)) {
					z_thread_prio_set(_current, dead_prio);
				}
				break;
			}
		}
	}

	if (dead != NULL) {
		k_thread_join(&dead->thread, K_FOREVER);
		create_worker(engine, dead);

		K_SPINLOCK(&engine->lock) {
			park_worker(engine, dead);
			head = z_waitq_head(&engine->pending);
			if (head != NULL) {
				wake_idle_worker(engine, head->base.prio);
			}
		}
	}
}

static ALWAYS_INLINE bool run_inline(struct call_offloader_engine *engine)
{
	return k_is_user_context() || k_is_pre_kernel() || k_is_in_isr() ||
		is_engine_worker(engine, _current);
}

void call_offloader_dispatch(struct call_offloader_engine *engine, call_offloader_work_fn_t fn,
			     void *args)
{
	ZASSERT(engine != NULL && fn != NULL);

	if (run_inline(engine)) {
		fn(args);
		return;
	}

	k_spinlock_key_t key;
	int prio = _current->base.prio;
	struct call_offloader_req req = {
		.fn = fn,
		.args = args
	};
	_current->base.swap_data = &req;
	key = k_spin_lock(&engine->lock);

	if (!wake_idle_worker(engine, prio)) {
		K_SPINLOCK(&z_mutex_spinlock) {
			boost_lowest_priority_worker(engine, prio);
		}
	}

	if (z_pend_curr(&engine->lock, key, &engine->pending, K_FOREVER) ==
	    CALL_OFFLOADER_WORKER_DIED) {
		respawn_dead_worker(engine);
		k_thread_abort(_current);
		CODE_UNREACHABLE;
	}
}

static ALWAYS_INLINE bool adopt_client_context(struct k_thread *worker, struct k_thread *client)
{
	bool prio_changed = false;

	K_SPINLOCK(&z_mutex_spinlock) {
		prio_changed = worker->base.prio != client->base.prio;
		if (prio_changed) {
			z_thread_prio_set(worker, client->base.prio);
		}
		lend_mutexes(client, worker);
	}
	worker->resource_pool = client->resource_pool;
#ifdef CONFIG_THREAD_CUSTOM_DATA
	worker->custom_data = client->custom_data;
#endif
#ifdef CONFIG_SCHED_DEADLINE
	if (worker->base.prio_deadline != client->base.prio_deadline) {
		k_thread_absolute_deadline_set(worker, client->base.prio_deadline);
	}
#endif

	return prio_changed;
}

static void engine_thread(void *p1, void *p2, void *p3)
{
	struct call_offloader_engine *engine = (struct call_offloader_engine *)p1;
	struct call_offloader_worker *self = (struct call_offloader_worker *)p2;
	struct call_offloader_req *req;
	k_spinlock_key_t key;

	ARG_UNUSED(p3);

	key = k_spin_lock(&engine->lock);
	while (true) {
		LOCK_SCHED_SPINLOCK {
			self->client = unpend_first_untimed(&engine->pending);
			if (self->client != NULL) {
				z_sched_add_to_waitq_locked(self->client, &self->thread.join_queue);
			}
		}

		if (self->client == NULL) {
			z_pend_curr(&engine->lock, key, &engine->idle, K_FOREVER);
			key = k_spin_lock(&engine->lock);
			continue;
		}

		req = (struct call_offloader_req *)self->client->base.swap_data;
		if (adopt_client_context(_current, self->client)) {
			z_reschedule(&engine->lock, key);
		} else {
			k_spin_unlock(&engine->lock, key);
		}

		req->fn(req->args);

		key = k_spin_lock(&engine->lock);
		K_SPINLOCK(&z_mutex_spinlock) {
			return_mutexes(_current, self->client);
		}
		LOCK_SCHED_SPINLOCK {
#ifdef CONFIG_THREAD_CUSTOM_DATA
			self->client->custom_data = _current->custom_data;
#endif
			z_thread_return_value_set_with_data(self->client,
				CALL_OFFLOADER_WORK_DONE, NULL);
			z_sched_wake_thread_locked(self->client);
			self->client = NULL;
		}

		if (z_waitq_head(&engine->pending) != NULL) {
			z_reschedule(&engine->lock, key);
			key = k_spin_lock(&engine->lock);
		}
	}
}
