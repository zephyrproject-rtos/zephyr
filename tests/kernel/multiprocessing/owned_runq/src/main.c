/*
 * SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#define BURST_SIZE 20U
#define GATE       BURST_SIZE
#define LIMIT      K_SECONDS(5)

static struct k_thread threads[BURST_SIZE + 1U];
static K_KERNEL_STACK_ARRAY_DEFINE(stacks, BURST_SIZE + 1U, 2048 + CONFIG_TEST_EXTRA_STACK_SIZE);
static K_SEM_DEFINE(ready, 0, 1);
static K_SEM_DEFINE(token, 0, BURST_SIZE);
static atomic_t release;
static atomic_t completions;
static atomic_t masked;
static bool hold_ipis;
static uint32_t remote_cpu;
static k_timeout_t wait_time;
static bool created[ARRAY_SIZE(threads)];

struct result {
	int status;
	uint32_t cpu;
	atomic_val_t order;
};

static struct result results[BURST_SIZE];

static void waiter(void *arg, void *unused1, void *unused2)
{
	struct result *out = arg;

	out->status = k_sem_take(&token, wait_time);
	out->cpu = arch_proc_id();
	out->order = atomic_inc(&completions);
}

static void gate(void *arg, void *unused1, void *unused2)
{
	/* Yield to all higher-priority waiters on this CPU. Once they block,
	 * stay cooperative so that remote operations can target ready threads
	 * without racing their dispatch. Interrupts remain enabled.
	 */
	for (size_t i = 0; i < POINTER_TO_UINT(arg); i++) {
		k_thread_start(&threads[i]);
	}
	k_yield();
	remote_cpu = arch_proc_id();
	k_sem_give(&ready);
	if (hold_ipis) {
		unsigned int key = arch_irq_lock();

		atomic_set(&masked, 1);
		while (!atomic_get(&release)) {
			arch_spin_relax();
		}
		arch_irq_unlock(key);
		return;
	}
	while (atomic_get(&release) == 0) {
		arch_nop();
	}
}

static void prepare(size_t id, k_thread_entry_t entry, void *arg, int prio)
{
	k_tid_t tid = k_thread_create(&threads[id], stacks[id], K_KERNEL_STACK_SIZEOF(stacks[id]),
				      entry, arg, NULL, NULL, prio, 0, K_FOREVER);

	created[id] = true;
	zassert_ok(k_thread_cpu_pin(tid, 1));
}

static void close_gate(size_t count)
{
	atomic_clear(&release);
	prepare(GATE, gate, UINT_TO_POINTER(count), K_PRIO_COOP(3));
	k_thread_start(&threads[GATE]);
	zassert_ok(k_sem_take(&ready, LIMIT));
	zassert_not_equal(arch_proc_id(), remote_cpu);
}

static void open_gate(void)
{
	atomic_set(&release, 1);
	zassert_ok(k_thread_join(&threads[GATE], LIMIT));
}

static void start_waiters(size_t count, k_timeout_t timeout)
{
	wait_time = timeout;
	atomic_clear(&completions);
	for (size_t i = 0; i < count; i++) {
		results[i].status = -EINPROGRESS;
		prepare(i, waiter, &results[i], i == 0U ? K_PRIO_COOP(1) : K_PRIO_COOP(2));
	}
	close_gate(count);
}

static void wake_waiters(size_t count)
{
	for (size_t i = 0; i < count; i++) {
		k_sem_give(&token);
	}
	zassert_equal(k_sem_count_get(&token), 0U);
}

static void check_waiters(size_t count, int expected)
{
	for (size_t i = 0; i < count; i++) {
		zassert_ok(k_thread_join(&threads[i], LIMIT));
		zassert_equal(results[i].status, expected);
		zassert_equal(results[i].cpu, remote_cpu);
	}
	zassert_equal(atomic_get(&completions), count);
}

ZTEST(owned_runq, test_remote_wakeup)
{
	start_waiters(1U, K_FOREVER);
	/* The waiter must preempt the gate without an explicit yield. */
	k_thread_priority_set(&threads[GATE], K_PRIO_PREEMPT(0));
	wake_waiters(1U);
	check_waiters(1U, 0);
	open_gate();
}

ZTEST(owned_runq, test_timeout_vs_give)
{
	for (uint32_t i = 0; i < 18U; i++) {
		start_waiters(1U, K_TICKS(4));

		/* Aim just before, at and after expiry. Either side can win, but
		 * exactly one token must be accounted for in every round.
		 */
		k_ticks_t expiry = k_thread_timeout_expires_ticks(&threads[0]);

		k_sleep(K_TIMEOUT_ABS_TICKS(expiry - 1 + (i % 3U)));
		k_sem_give(&token);
		open_gate();
		int left = k_sem_take(&token, K_NO_WAIT);

		zassert_true(left == 0 || left == -EBUSY);
		check_waiters(1U, left == 0 ? -EAGAIN : 0);
		zassert_equal(k_sem_count_get(&token), 0U);
	}
}

ZTEST(owned_runq, test_abort_ready_reuse)
{
	start_waiters(1U, K_FOREVER);
	wake_waiters(1U);
	k_thread_abort(&threads[0]);

	/* Reuse the thread and stack before allowing dispatch. A stale wakeup
	 * would make the replacement take an empty semaphore without waiting.
	 */
	wait_time = K_NO_WAIT;
	prepare(0U, waiter, &results[0], K_PRIO_COOP(1));
	open_gate();
	close_gate(0U);
	zassert_equal(atomic_get(&completions), 0);
	k_sem_give(&token);
	k_thread_start(&threads[0]);
	open_gate();
	check_waiters(1U, 0);
	zassert_equal(k_sem_count_get(&token), 0U);
}

ZTEST(owned_runq, test_suspend_through_timeout)
{
	k_ticks_t expiry;

	start_waiters(1U, K_MSEC(250));
	expiry = k_thread_timeout_expires_ticks(&threads[0]);
	k_thread_suspend(&threads[0]);
	zassert_true(k_thread_timeout_remaining_ticks(&threads[0]) > 0);
	open_gate();

	/* Allow dispatch past the deadline. The thread must still be suspended
	 * but must no longer consume a token.
	 */
	zassert_equal(k_thread_join(&threads[0], K_TIMEOUT_ABS_TICKS(expiry + 1)), -EAGAIN);
	close_gate(0U);
	k_sem_give(&token);
	zassert_ok(k_sem_take(&token, K_NO_WAIT));
	k_thread_resume(&threads[0]);
	open_gate();
	check_waiters(1U, -EAGAIN);
}

ZTEST(owned_runq, test_reprioritize_ready)
{
	start_waiters(2U, K_FOREVER);
	wake_waiters(2U);
	k_thread_priority_set(&threads[1], K_PRIO_COOP(0));
	open_gate();
	check_waiters(2U, 0);
	zassert_equal(results[1].order, 0);
	zassert_equal(results[0].order, 1);
}

ZTEST(owned_runq, test_remote_wakeup_burst)
{
	for (uint32_t i = 0; i < 16U; i++) {
		start_waiters(BURST_SIZE, K_FOREVER);
		wake_waiters(BURST_SIZE);
		open_gate();
		check_waiters(BURST_SIZE, 0);
	}
}

ZTEST(owned_runq, test_control_during_saturation)
{
	hold_ipis = true;
	atomic_clear(&masked);
	start_waiters(BURST_SIZE, K_FOREVER);
	zassert_true(WAIT_FOR(atomic_get(&masked), 1000000, arch_nop()));
	/* No consumer can run. Cancel one ring entry and suspend an overflow
	 * entry before allowing the peer to drain more than one batch.
	 */
	wake_waiters(BURST_SIZE);
	k_thread_abort(&threads[0]);
	k_thread_suspend(&threads[BURST_SIZE - 1U]);
	k_thread_resume(&threads[BURST_SIZE - 1U]);
	open_gate();
	for (size_t i = 1; i < BURST_SIZE; i++) {
		zassert_ok(k_thread_join(&threads[i], LIMIT));
		zassert_ok(results[i].status);
		zassert_equal(results[i].cpu, remote_cpu);
	}
	zassert_equal(atomic_get(&completions), BURST_SIZE - 1U);
}

ZTEST(owned_runq, test_join_reuse)
{
	/* Reinitialize the same stack immediately after each remote exit. */
	for (size_t i = 0; i < 128U; i++) {
		close_gate(0U);
		open_gate();
	}
}

static void cleanup(void *fixture)
{
	atomic_set(&release, 1);
	for (size_t i = 0; i < ARRAY_SIZE(threads); i++) {
		if (created[i]) {
			k_thread_abort(&threads[i]);
			created[i] = false;
		}
	}
	k_sem_reset(&ready);
	k_sem_reset(&token);
	hold_ipis = false;
}

ZTEST_SUITE(owned_runq, NULL, NULL, NULL, cleanup, NULL);
