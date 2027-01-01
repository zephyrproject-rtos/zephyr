/*
 * SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/tc_util.h>
#include <zephyr/ztest.h>
#include <owned_runq.h>

#define LIMIT K_SECONDS(4)
#define PEER  (CONFIG_MP_MAX_NUM_CPUS - 1)

enum worker_id {
	GATE,
	MOBILE,
	LOCAL,
	COUNT
};

static struct k_thread workers[COUNT];
static K_KERNEL_STACK_ARRAY_DEFINE(stacks, COUNT, 2048 + CONFIG_TEST_EXTRA_STACK_SIZE);
static K_SEM_DEFINE(started, 0, 1);
static K_SEM_DEFINE(wake, 0, 1);
static atomic_t release;
static atomic_t masked;
static atomic_t done;
static atomic_t ran;
static bool created[COUNT];
static int location;
static bool deferred;
static atomic_val_t start_src;
static atomic_val_t start_dst;
static atomic_val_t rounds;

static unsigned int cpu_id(void)
{
	unsigned int key = arch_irq_lock();
	unsigned int id = arch_curr_cpu()->id;

	arch_irq_unlock(key);
	return id;
}

static void gate(void *a, void *b, void *c)
{
	k_sem_give(&started);
	while (!atomic_get(&release)) {
		arch_nop();
	}
	if (atomic_get(&release) == 2) {
		k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(10));
		unsigned int key = arch_irq_lock();

		atomic_set(&masked, 1);
		while (atomic_get(&release) == 2) {
			arch_spin_relax();
		}
		arch_irq_unlock(key);
	}
}

static void mark(void *a, void *b, void *c)
{
	atomic_val_t src = atomic_get(&z_owned_stats[0].dispatches);
	atomic_val_t dst = atomic_get(&z_owned_stats[PEER].dispatches);

	/* Each complete round needs a dispatch by both endpoints. */
	rounds = MIN(src - start_src, dst - start_dst);
	location = cpu_id();
	atomic_inc(&ran);
}

static void replacement(void *a, void *b, void *c)
{
	mark(a, b, c);
	/* Keep the replacement runnable until the transfer completes. */
	(void)WAIT_FOR(atomic_get(&done), 2000000, arch_nop());
}

static void create(enum worker_id id, k_thread_entry_t entry, int prio)
{
	k_tid_t tid = k_thread_create(&workers[id], stacks[id], K_KERNEL_STACK_SIZEOF(stacks[id]),
				      entry, NULL, NULL, NULL, prio, 0, K_FOREVER);

	created[id] = true;
	zassert_ok(k_thread_cpu_pin(tid, id == GATE ? PEER : 0));
	if (id == MOBILE) {
		zassert_ok(k_thread_cpu_mask_enable(tid, PEER));
	}
}

static void occupy_peer(void)
{
	create(GATE, gate, K_PRIO_COOP(1));
	k_thread_start(&workers[GATE]);
	zassert_ok(k_sem_take(&started, LIMIT));
}

static void queue_mobile(void)
{
	occupy_peer();
	create(MOBILE, mark, K_PRIO_PREEMPT(2));
	k_thread_start(&workers[MOBILE]);
	zassert_equal(atomic_get(&ran), 0);
}

static void begin_transfer(void)
{
	start_src = atomic_get(&z_owned_stats[0].dispatches);
	start_dst = atomic_get(&z_owned_stats[PEER].dispatches);
}

static void expect_peer(void)
{
	/* Keep CPU 0 busy so success cannot come from blocking the caller. */
	zassert_true(WAIT_FOR(atomic_get(&ran), 2000000, arch_nop()));
	zassert_equal(location, PEER);
	zassert_ok(k_thread_join(&workers[MOBILE], LIMIT));
	zassert_equal(atomic_get(&ran), 1);
}

static void yield_local(void *a, void *b, void *c)
{
	while (!atomic_get(&release)) {
		atomic_inc(&ran);
		k_yield();
	}
}

ZTEST(owned_balance, test_pinned_yield_skips_balance)
{
	struct z_owned_counters *local = &z_owned_stats[0];

	create(LOCAL, yield_local, K_PRIO_COOP(0));
	k_thread_start(&workers[LOCAL]);
	atomic_val_t balances = atomic_get(&local->balances);
	atomic_val_t dispatches = atomic_get(&local->dispatches);

	for (int i = 0; i < 32; i++) {
		k_yield();
	}
	zassert_true(atomic_get(&ran) >= 32);
	zassert_true(atomic_get(&local->dispatches) >= dispatches + 64);
	zassert_equal(atomic_get(&local->balances), balances);
	atomic_set(&release, 1);
	zassert_ok(k_thread_join(&workers[LOCAL], LIMIT));
}

static void wait_local(void *a, void *b, void *c)
{
	if (k_sem_take(&started, K_FOREVER) == 0) {
		location = cpu_id();
	}
}

ZTEST(owned_balance, test_pinned_wait)
{
	struct z_owned_counters *local = &z_owned_stats[0];
	atomic_val_t waits = atomic_get(&local->local_waits);
	atomic_val_t wakes = atomic_get(&local->pinned_wakes);

	create(LOCAL, wait_local, K_PRIO_COOP(0));
	k_thread_start(&workers[LOCAL]);
	k_yield();
	k_sem_give(&started);
	zassert_equal(k_sem_count_get(&started), 0U);
	zassert_true(atomic_get(&local->local_waits) > waits);
	zassert_true(atomic_get(&local->pinned_wakes) > wakes);
	zassert_ok(k_thread_join(&workers[LOCAL], LIMIT));
	zassert_equal(location, 0);
}

ZTEST(owned_balance, test_repin_waiter)
{
	create(LOCAL, wait_local, K_PRIO_COOP(0));
	k_thread_start(&workers[LOCAL]);
	k_yield();
	/* The wake must target the new CPU, not the last one to dispatch. */
	zassert_ok(k_thread_cpu_pin(&workers[LOCAL], PEER));
	k_sem_give(&started);
	zassert_ok(k_thread_join(&workers[LOCAL], LIMIT));
	zassert_equal(location, PEER);
}

static void wait_remote(void *a, void *b, void *c)
{
	/* The lower priority witness can exit only after we block. */
	k_thread_start(&workers[GATE]);
	wait_local(a, b, c);
}

ZTEST(owned_balance, test_idle_home_wake)
{
	struct z_owned_counters *peer = &z_owned_stats[PEER];

	create(GATE, mark, K_PRIO_PREEMPT(2));
	create(MOBILE, wait_remote, K_PRIO_COOP(1));
	zassert_ok(k_thread_cpu_pin(&workers[MOBILE], PEER));
	k_thread_start(&workers[MOBILE]);
	zassert_ok(k_thread_join(&workers[GATE], LIMIT));
	zassert_ok(k_thread_cpu_mask_enable(&workers[MOBILE], 0));
	location = -1;
	atomic_val_t wakes = atomic_get(&peer->idle_wakes);

	k_sem_give(&started);
	zassert_ok(k_thread_join(&workers[MOBILE], LIMIT));
	zassert_equal(location, PEER);
	zassert_equal(atomic_get(&peer->idle_wakes), wakes + 1);
}

static void wait_alternate(void *a, void *b, void *c)
{
	atomic_set(&ran, 1);
	if (k_sem_take(&wake, K_FOREVER) == 0) {
		location = cpu_id();
	}
}

ZTEST(owned_balance, test_idle_alternate_wake)
{
	const unsigned int spare = 1U;
	struct z_owned_counters *stats;

	if (CONFIG_MP_MAX_NUM_CPUS < 4) {
		ztest_test_skip();
	}

	create(MOBILE, wait_alternate, K_PRIO_COOP(2));
	zassert_ok(k_thread_cpu_pin(&workers[MOBILE], PEER));
	k_thread_start(&workers[MOBILE]);
	zassert_true(WAIT_FOR(atomic_get(&ran) == 1, 1000000, arch_nop()));
	occupy_peer();
	zassert_ok(k_thread_cpu_mask_enable(&workers[MOBILE], spare));
	stats = &z_owned_stats[spare];
	atomic_val_t alternates = atomic_get(&stats->alternate_wakes);

	k_sem_give(&wake);
	zassert_ok(k_thread_join(&workers[MOBILE], LIMIT));
	zassert_equal(location, (int)spare);
	zassert_equal(atomic_get(&stats->alternate_wakes), alternates + 1);
}

ZTEST(owned_balance, test_idle_pull)
{
	atomic_val_t accepted = atomic_get(&z_owned_stats[PEER].accepted);

	queue_mobile();
	begin_transfer();
	atomic_set(&release, 1);
	expect_peer();
	zassert_equal(atomic_get(&z_owned_stats[PEER].accepted), accepted + 1);
	zassert_true(rounds <= 2 * CONFIG_MP_MAX_NUM_CPUS + 2);
}

ZTEST(owned_balance, test_stable_offer)
{
	struct z_owned_counters *local = &z_owned_stats[0];

	queue_mobile();
	k_reschedule();
	atomic_val_t ipis = atomic_get(&local->ipis);
	atomic_val_t balances = atomic_get(&local->balances);

	/* The peer is still cooperative. Neither queue changes and only
	 * an incoming scheduling IPI should cause another offer scan.
	 */
	for (int i = 0; i < 32; i++) {
		k_reschedule();
	}
	atomic_val_t scans = atomic_get(&local->balances) - balances;

	zassert_true(scans <= atomic_get(&local->ipis) - ipis);
	zassert_equal(atomic_get(&ran), 0);
	atomic_set(&release, 1);
	expect_peer();
}

ZTEST(owned_balance, test_preemptible_burst)
{
	occupy_peer();
	k_thread_priority_set(&workers[GATE], K_PRIO_PREEMPT(1));
	create(LOCAL, mark, K_PRIO_PREEMPT(4));
	create(MOBILE, mark, K_PRIO_PREEMPT(5));
	k_thread_start(&workers[LOCAL]);
	k_thread_start(&workers[MOBILE]);

	/* Both CPUs were busy at wakeup. The peer must be able to run
	 * the second worker without another dispatch on the first CPU.
	 */
	unsigned int key = arch_irq_lock();

	atomic_set(&release, 1);
	bool ran_on_peer = WAIT_FOR(atomic_get(&ran), 1000000, arch_spin_relax());

	arch_irq_unlock(key);
	zassert_true(ran_on_peer);
	zassert_equal(location, PEER);
}

ZTEST(owned_balance, test_priority_push)
{
	atomic_val_t accepted = atomic_get(&z_owned_stats[PEER].accepted);

	queue_mobile();
	k_thread_priority_set(&workers[GATE], K_PRIO_PREEMPT(2));
	k_busy_wait(1000);
	zassert_equal(atomic_get(&ran), 0, "Busy equals must not exchange work");
	zassert_equal(atomic_get(&z_owned_stats[PEER].accepted), accepted);
	begin_transfer();
	k_thread_priority_set(&workers[GATE], K_PRIO_PREEMPT(10));
	expect_peer();
	zassert_equal(atomic_get(&z_owned_stats[PEER].accepted), accepted + 1);
	zassert_true(rounds <= 2 * CONFIG_MP_MAX_NUM_CPUS + 2);
}

ZTEST(owned_balance, test_suspend_vs_transfer)
{
	for (size_t i = 0; i < 32; i++) {
		atomic_clear(&ran);
		atomic_clear(&release);
		queue_mobile();
		atomic_set(&release, 1);
		k_thread_suspend(&workers[MOBILE]);
		k_thread_resume(&workers[MOBILE]);
		expect_peer();
		zassert_ok(k_thread_join(&workers[GATE], LIMIT));
	}
}

static void open_masked_peer(void)
{
	/* Keep the donor out of dispatch until the destination advertises
	 * capacity and masks its delivery interrupt.
	 */
	unsigned int key = arch_irq_lock();

	atomic_set(&release, 2);
	bool ready = WAIT_FOR(atomic_get(&masked), 1000000, arch_spin_relax());

	arch_irq_unlock(key);
	zassert_true(ready);
}

ZTEST(owned_balance, test_cooperative_reservation)
{
	occupy_peer();
	open_masked_peer();
	create(MOBILE, mark, K_PRIO_COOP(4));
	create(LOCAL, mark, K_PRIO_COOP(3));
	zassert_ok(k_thread_cpu_mask_enable(&workers[LOCAL], PEER));
	k_thread_start(&workers[MOBILE]);
	k_thread_start(&workers[LOCAL]);
	/* The peer has an unconsumed cooperative wakeup. The second worker
	 * must remain available to run when the controller blocks.
	 */
	k_reschedule();
	zassert_ok(k_thread_join(&workers[LOCAL], K_MSEC(500)));
	zassert_equal(location, 0);
	zassert_equal(atomic_get(&ran), 1);
	atomic_set(&release, 1);
	zassert_ok(k_thread_join(&workers[MOBILE], LIMIT));
	zassert_equal(location, PEER);
	zassert_equal(atomic_get(&ran), 2);
}

ZTEST(owned_balance, test_cancel_in_transit)
{
	struct z_owned_counters *peer = &z_owned_stats[PEER];
	atomic_val_t canceled = atomic_get(&peer->canceled);
	atomic_val_t accepted = atomic_get(&peer->accepted);

	queue_mobile();
	open_masked_peer();
	k_reschedule();
	k_thread_suspend(&workers[MOBILE]);
	zassert_equal(atomic_get(&peer->canceled), canceled + 1);
	zassert_ok(k_thread_cpu_pin(&workers[MOBILE], 0));
	atomic_set(&release, 1);
	k_thread_resume(&workers[MOBILE]);
	zassert_ok(k_thread_join(&workers[MOBILE], LIMIT));
	zassert_equal(location, 0);
	zassert_equal(atomic_get(&ran), 1);
	zassert_equal(atomic_get(&peer->accepted), accepted);
}

static void displaced(void *a, void *b, void *c)
{
	bool cooperative = k_thread_priority_get(k_current_get()) < 0;

	if (!cooperative) {
		k_sched_lock();
	}
	/* Free the peer and introduce a waiter that can only run here. */
	atomic_set(&release, 1);
	/* Wait for the peer's switch-out, not a host-dependent QEMU delay.
	 * The current thread must not block or yield in this interval.
	 */
	if (!WAIT_FOR(k_thread_join(&workers[GATE], K_NO_WAIT) == 0, 1000000, arch_nop())) {
		return;
	}
	k_thread_start(&workers[LOCAL]);
	k_busy_wait(1000);
	deferred = !atomic_get(&ran) && cpu_id() == 0U;
	if (cooperative) {
		k_yield();
	} else {
		k_sched_unlock();
	}
	if (WAIT_FOR(cpu_id() == PEER, 2000000, arch_nop())) {
		atomic_set(&done, 1);
	}
}

static void check_displacement(int prio)
{
	atomic_val_t accepted = atomic_get(&z_owned_stats[PEER].accepted);

	occupy_peer();
	create(LOCAL, replacement, K_PRIO_PREEMPT(3));
	create(MOBILE, displaced, prio);
	k_thread_start(&workers[MOBILE]);
	zassert_ok(k_thread_join(&workers[MOBILE], LIMIT));
	zassert_true(deferred);
	zassert_true(atomic_get(&done), "Running thread did not migrate after release");
	zassert_equal(atomic_get(&z_owned_stats[PEER].accepted), accepted + 1);
	zassert_ok(k_thread_join(&workers[LOCAL], LIMIT));
	zassert_equal(atomic_get(&ran), 1);
	zassert_equal(location, 0);
}

ZTEST(owned_balance, test_scheduler_locked)
{
	check_displacement(K_PRIO_PREEMPT(1));
}

ZTEST(owned_balance, test_cooperative)
{
	check_displacement(K_PRIO_COOP(3));
}

static void before(void *fixture)
{
	/* The controller must block in join before MOBILE is dispatched. */
	k_thread_priority_set(k_current_get(), K_PRIO_COOP(0));
	atomic_clear(&ran);
	atomic_clear(&done);
	atomic_clear(&release);
	atomic_clear(&masked);
	deferred = false;
	location = -1;
	zassert_equal(cpu_id(), 0U);
}

static void after(void *fixture)
{
	struct z_owned_counters *peer = &z_owned_stats[PEER];

	atomic_set(&release, 1);
	for (size_t i = 0; i < COUNT; i++) {
		if (created[i]) {
			size_t unused;

			k_thread_abort(&workers[i]);
			if (i == MOBILE && k_thread_stack_space_get(&workers[i], &unused) == 0) {
				TC_PRINT("Mobile stack unused: %zu bytes\n", unused);
			}
			created[i] = false;
		}
	}
	TC_PRINT("CPU %u: ipis %ld messages %ld accepted %ld canceled %ld contention %ld\n", PEER,
		 (long)atomic_get(&peer->ipis), (long)atomic_get(&peer->messages),
		 (long)atomic_get(&peer->accepted), (long)atomic_get(&peer->canceled),
		 (long)atomic_get(&peer->contended));
	k_sem_reset(&started);
	k_sem_reset(&wake);
}

ZTEST_SUITE(owned_balance, NULL, NULL, before, after, NULL);
