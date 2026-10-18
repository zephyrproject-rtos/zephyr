/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/call_offloader/call_offloader.h>

#define PRIO_HIGH K_PRIO_COOP(2)
#define PRIO_MID  K_PRIO_PREEMPT(5)
#define PRIO_LOW  K_PRIO_PREEMPT(10)

#define NUM_THREADS 4
#define STACK_SZ    1024

CALL_OFFLOADER_ENGINE_DEFINE(mutex_eng, 1, 2048);

static K_THREAD_STACK_ARRAY_DEFINE(stacks, NUM_THREADS, STACK_SZ);
static struct k_thread threads[NUM_THREADS];

static struct k_mutex mutex;
static struct k_sem started;
static struct k_sem release;

static int prio_in_call;
static int prio_in_call_after_unlock;
static int prio_after_call;
static int prio_after_unlock;

static void spawn(size_t i, k_thread_entry_t entry, int prio)
{
	k_thread_create(&threads[i], stacks[i], STACK_SZ, entry, NULL, NULL, NULL, prio, 0,
			K_NO_WAIT);
}

static void wait_pended(size_t i, _wait_q_t *wait_q)
{
	zassert_true(WAIT_FOR(threads[i].base.pended_on == wait_q, USEC_PER_SEC, k_msleep(1)),
		     "thread %zu did not block", i);
}

static void join(size_t i)
{
	zassert_ok(k_thread_join(&threads[i], K_SECONDS(1)), "thread %zu did not finish", i);
}

static int worker_prio(void)
{
	return k_thread_priority_get(&mutex_eng.workers[0].thread);
}

static void nop_fn(void *args)
{
	ARG_UNUSED(args);
}

static void block_fn(void *args)
{
	ARG_UNUSED(args);

	k_sem_give(&started);
	k_sem_take(&release, K_FOREVER);
}

static void relock_fn(void *args)
{
	int *ret = args;

	*ret = k_mutex_lock(&mutex, K_NO_WAIT);
	if (*ret == 0) {
		*ret = k_mutex_unlock(&mutex);
	}
}

static void lock_fn(void *args)
{
	*(int *)args = k_mutex_lock(&mutex, K_NO_WAIT);
}

static void unlock_fn(void *args)
{
	*(int *)args = k_mutex_unlock(&mutex);
}

static void locked_block_fn(void *args)
{
	k_mutex_lock(&mutex, K_FOREVER);
	block_fn(NULL);
	k_mutex_unlock(&mutex);
	*(int *)args = k_thread_priority_get(k_current_get());
}

static void record_unlock_fn(void *args)
{
	ARG_UNUSED(args);

	prio_in_call = k_thread_priority_get(k_current_get());
	k_mutex_unlock(&mutex);
	prio_in_call_after_unlock = k_thread_priority_get(k_current_get());
}

static void occupant_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	call_offloader_dispatch(&mutex_eng, block_fn, NULL);
}

static void holder_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	k_mutex_lock(&mutex, K_FOREVER);
	call_offloader_dispatch(&mutex_eng, block_fn, NULL);
	prio_after_call = k_thread_priority_get(k_current_get());
	k_mutex_unlock(&mutex);
	prio_after_unlock = k_thread_priority_get(k_current_get());
}

static void unlock_in_call_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	k_mutex_lock(&mutex, K_FOREVER);
	call_offloader_dispatch(&mutex_eng, record_unlock_fn, NULL);
	prio_after_unlock = k_thread_priority_get(k_current_get());
}

static void contender_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	k_mutex_lock(&mutex, K_FOREVER);
	k_mutex_unlock(&mutex);
}

static void internal_lock_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	call_offloader_dispatch(&mutex_eng, locked_block_fn, &prio_after_unlock);
}

static void nop_entry(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	call_offloader_dispatch(&mutex_eng, nop_fn, NULL);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_mutex_init(&mutex);
	k_sem_init(&started, 0, NUM_THREADS);
	k_sem_init(&release, 0, NUM_THREADS);
	prio_in_call = K_LOWEST_THREAD_PRIO;
	prio_in_call_after_unlock = K_LOWEST_THREAD_PRIO;
	prio_after_call = K_LOWEST_THREAD_PRIO;
	prio_after_unlock = K_LOWEST_THREAD_PRIO;
	k_thread_priority_set(k_current_get(), PRIO_LOW + 1);
}

ZTEST(call_offloader_mutex, test_offloaded_call_relocks_caller_mutex)
{
	int ret = -1;

	zassert_ok(k_mutex_lock(&mutex, K_NO_WAIT));
	zassert_ok(k_mutex_lock(&mutex, K_NO_WAIT));
	call_offloader_dispatch(&mutex_eng, relock_fn, &ret);

	zassert_ok(ret, "the worker could not relock the mutex held by the caller");
	zassert_equal(mutex.owner, k_current_get(), "the mutex was not returned to the caller");
	zassert_equal(mutex.lock_count, 2, "the lock count changed across the call");
	zassert_ok(k_mutex_unlock(&mutex));
	zassert_ok(k_mutex_unlock(&mutex));
	zassert_is_null(mutex.owner);
}

ZTEST(call_offloader_mutex, test_offloaded_lock_and_unlock)
{
	int ret = -1;

	call_offloader_dispatch(&mutex_eng, lock_fn, &ret);
	zassert_ok(ret);
	zassert_equal(mutex.owner, k_current_get(), "the caller does not own the mutex");

	ret = -1;
	call_offloader_dispatch(&mutex_eng, unlock_fn, &ret);
	zassert_ok(ret);
	zassert_is_null(mutex.owner, "the mutex is still owned");
}

ZTEST(call_offloader_mutex, test_waiter_boosts_worker)
{
	spawn(0, holder_entry, PRIO_LOW);
	zassert_ok(k_sem_take(&started, K_SECONDS(1)));
	zassert_equal(worker_prio(), PRIO_LOW);

	spawn(1, contender_entry, PRIO_HIGH);
	wait_pended(1, &mutex.wait_q);
	zassert_equal(worker_prio(), PRIO_HIGH, "the waiter did not boost the worker");

	k_sem_give(&release);
	join(0);
	join(1);
	zassert_equal(prio_after_call, PRIO_HIGH, "the caller did not inherit the boost");
	zassert_equal(prio_after_unlock, PRIO_LOW, "the caller kept the boost after unlocking");
}

ZTEST(call_offloader_mutex, test_unlock_in_call_drops_caller_boost)
{
	spawn(0, occupant_entry, PRIO_LOW);
	zassert_ok(k_sem_take(&started, K_SECONDS(1)));

	spawn(1, unlock_in_call_entry, PRIO_LOW);
	wait_pended(1, &mutex_eng.pending);

	spawn(2, contender_entry, PRIO_HIGH);
	wait_pended(2, &mutex.wait_q);
	zassert_equal(k_thread_priority_get(&threads[1]), PRIO_HIGH,
		      "the waiter did not boost the queued caller");

	k_sem_give(&release);
	join(0);
	join(1);
	join(2);
	zassert_equal(prio_in_call, PRIO_HIGH, "the worker did not take over the boost");
	zassert_equal(prio_after_unlock, PRIO_LOW, "the caller kept the boost after the unlock");
}

ZTEST(call_offloader_mutex, test_unlock_in_call_keeps_worker_priority)
{
	spawn(0, occupant_entry, PRIO_LOW);
	zassert_ok(k_sem_take(&started, K_SECONDS(1)));

	spawn(1, unlock_in_call_entry, PRIO_LOW);
	wait_pended(1, &mutex_eng.pending);

	spawn(2, nop_entry, PRIO_MID);
	wait_pended(2, &mutex_eng.pending);

	spawn(3, contender_entry, PRIO_HIGH);
	wait_pended(3, &mutex.wait_q);

	k_sem_give(&release);
	for (size_t i = 0; i < NUM_THREADS; i++) {
		join(i);
	}
	zassert_equal(prio_in_call, PRIO_HIGH, "the worker did not take over the boost");
	zassert_equal(prio_in_call_after_unlock, PRIO_HIGH,
		      "the worker dropped its priority during the call");
}

ZTEST(call_offloader_mutex, test_unlock_keeps_engine_boost)
{
	spawn(0, internal_lock_entry, PRIO_LOW);
	zassert_ok(k_sem_take(&started, K_SECONDS(1)));

	spawn(1, nop_entry, PRIO_HIGH);
	wait_pended(1, &mutex_eng.pending);
	zassert_equal(worker_prio(), PRIO_HIGH, "the queued request did not boost the worker");

	k_sem_give(&release);
	join(0);
	join(1);
	zassert_equal(prio_after_unlock, PRIO_HIGH, "unlocking a mutex dropped the engine boost");
}

ZTEST_SUITE(call_offloader_mutex, NULL, NULL, before, NULL, NULL);
