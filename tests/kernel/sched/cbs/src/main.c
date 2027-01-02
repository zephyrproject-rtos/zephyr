/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <cbs_accounting.h>
#include <run_q.h>

static struct k_thread first;
static struct k_thread second;
static K_THREAD_STACK_DEFINE(first_stack, 4096);
static K_THREAD_STACK_DEFINE(second_stack, 4096);
static atomic_t stage;

static void busy_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	int64_t start = k_uptime_get();

	atomic_set(&stage, 1);
	/* No blocking, yielding or time slicing. Bound the failure path. */
	while (atomic_get(&stage) == 1 && k_uptime_get() - start < 1000) {
	}

	(void)atomic_cas(&stage, 2, 3);
}

static void peer(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)atomic_cas(&stage, 1, 2);
}

ZTEST(cbs, test_expiry_dispatches_peer)
{
	uint32_t budget = k_ticks_to_cyc_ceil32(3);
	uint32_t period = k_ticks_to_cyc_ceil32(12);

	atomic_clear(&stage);
	k_thread_create(&first, first_stack, K_THREAD_STACK_SIZEOF(first_stack),
			busy_worker, NULL, NULL, NULL, K_PRIO_PREEMPT(1),
			0, K_FOREVER);
	k_thread_create(&second, second_stack,
			K_THREAD_STACK_SIZEOF(second_stack), peer,
			NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_FOREVER);

	zassert_equal(z_cbs_configure(&first, 0, period), -EINVAL);
	zassert_ok(z_cbs_configure(&first, budget, period));
	zassert_equal(z_cbs_configure(&first, budget, period), -EBUSY);
	zassert_ok(z_cbs_configure(&second, budget, period));

	k_sched_lock();
	k_thread_start(&first);
	k_thread_start(&second);
	k_sched_unlock();

	zassert_ok(k_thread_join(&first, K_SECONDS(2)));
	zassert_ok(k_thread_join(&second, K_SECONDS(2)));
	zassert_equal(atomic_get(&stage), 3);
	zassert_false(first.base.cbs.active);
	zassert_false(second.base.cbs.active);
}

static K_SEM_DEFINE(resume_worker, 0, 1);
static K_SEM_DEFINE(preempt_worker, 0, 1);

static void blocking_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (k_sem_take(&resume_worker, K_SECONDS(1)) == 0 &&
	    k_current_get()->base.cbs.running) {
		atomic_set(&stage, 1);
	}
}

ZTEST(cbs, test_block_and_wakeup)
{
	uint32_t cycles = k_ticks_to_cyc_ceil32(4);

	atomic_clear(&stage);
	k_sem_reset(&resume_worker);
	k_thread_create(&first, first_stack, K_THREAD_STACK_SIZEOF(first_stack),
			blocking_worker, NULL, NULL, NULL, K_PRIO_PREEMPT(1),
			0, K_FOREVER);
	zassert_ok(z_cbs_configure(&first, cycles, cycles));
	k_thread_start(&first);
	/* Let the worker pend before waking it. */
	int64_t start = k_uptime_get();

	while (first.base.pended_on == NULL && k_uptime_get() - start < 500) {
		k_sleep(K_TICKS(1));
	}
	zassert_true(first.base.pended_on != NULL);
	zassert_false(first.base.cbs.active);
	k_sem_give(&resume_worker);
	zassert_ok(k_thread_join(&first, K_SECONDS(2)));
	zassert_equal(atomic_get(&stage), 1);
	zassert_false(first.base.cbs.active);
}

static void reserved_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&preempt_worker);
	if (atomic_get(&stage) == 1 && k_current_get()->base.cbs.running) {
		atomic_set(&stage, 2);
	}
}

static void higher_priority_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (k_sem_take(&preempt_worker, K_SECONDS(1)) != 0) {
		return;
	}

	struct z_cbs_account before = first.base.cbs;

	k_busy_wait(50000);

	if (before.active && !before.running && before.remaining > 0U &&
	    before.remaining == first.base.cbs.remaining &&
	    before.deadline == first.base.cbs.deadline &&
	    !first.base.cbs.running) {
		atomic_set(&stage, 1);
	}
}

ZTEST(cbs, test_preemption_preserves_budget)
{
	uint32_t cycles = k_ticks_to_cyc_ceil32(3);

	atomic_clear(&stage);
	k_sem_reset(&preempt_worker);
	k_thread_create(&first, first_stack, K_THREAD_STACK_SIZEOF(first_stack),
			reserved_worker, NULL, NULL, NULL, K_PRIO_PREEMPT(1),
			0, K_FOREVER);
	k_thread_create(&second, second_stack,
			K_THREAD_STACK_SIZEOF(second_stack),
			higher_priority_worker, NULL, NULL, NULL,
			K_PRIO_PREEMPT(0), 0, K_FOREVER);
	zassert_ok(z_cbs_configure(&first, cycles, cycles));

	k_sched_lock();
	k_thread_start(&second);
	k_thread_start(&first);
	k_sched_unlock();

	zassert_ok(k_thread_join(&first, K_SECONDS(2)));
	zassert_ok(k_thread_join(&second, K_SECONDS(2)));
	zassert_equal(atomic_get(&stage), 2);
	zassert_false(first.base.cbs.active);
}

ZTEST(cbs, test_deadline_order)
{
	/* A span greater than 2^31 cannot be ordered by a modular 32-bit
	 * difference. Keep the reservation deadlines in their own domain.
	 */
	static struct k_thread earlier, later, ordinary;

	earlier.base.prio = K_PRIO_PREEMPT(1);
	later.base.prio = K_PRIO_PREEMPT(1);
	ordinary.base.prio = K_PRIO_PREEMPT(1);
	earlier.base.cbs.active = true;
	later.base.cbs.active = true;
	earlier.base.cbs.deadline = 1U;
	later.base.cbs.deadline = 1ULL << 33;

	zassert_true(z_sched_prio_cmp(&earlier, &later) > 0);
	zassert_true(z_sched_prio_cmp(&later, &earlier) < 0);
	zassert_true(z_sched_prio_cmp(&ordinary, &earlier) > 0);
	zassert_true(z_sched_prio_cmp(&ordinary, &later) > 0);
	zassert_true(z_sched_prio_cmp(&earlier, &ordinary) < 0);

	/* Static priority still dominates either deadline domain. */
	later.base.prio = K_PRIO_PREEMPT(0);
	zassert_true(z_sched_prio_cmp(&later, &ordinary) > 0);
	zassert_true(z_sched_prio_cmp(&later, &earlier) > 0);
}

static void locked_yield_peer(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	atomic_set(&stage, 1);
}

static void locked_yield_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sched_lock();
	k_thread_start(&second);

	/* Let actual service exhaust a sub-tick budget. The rounded expiry
	 * may still be pending when the explicit yield selects the peer.
	 */
	uint64_t deadline = first.base.cbs.deadline;
	uint64_t start = k_cycle_get_64();

	while (k_cycle_get_64() - start < first.base.cbs.budget) {
	}

	k_yield();
	if (atomic_get(&stage) == 1 && first.base.cbs.deadline > deadline) {
		atomic_set(&stage, 2);
	}
	k_sched_unlock();
}

ZTEST(cbs, test_explicit_yield_while_locked)
{
	uint32_t period = k_ticks_to_cyc_ceil32(4);
	uint32_t budget = k_ticks_to_cyc_ceil32(1) / 2U;

	zassert_true(budget > 0U);
	atomic_clear(&stage);
	k_thread_create(&first, first_stack, K_THREAD_STACK_SIZEOF(first_stack),
			locked_yield_worker, NULL, NULL, NULL,
			K_PRIO_PREEMPT(1), 0, K_FOREVER);
	k_thread_create(&second, second_stack,
			K_THREAD_STACK_SIZEOF(second_stack), locked_yield_peer,
			NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_FOREVER);
	zassert_ok(z_cbs_configure(&first, budget, period));

	k_thread_start(&first);
	zassert_ok(k_thread_join(&first, K_SECONDS(2)));
	zassert_ok(k_thread_join(&second, K_SECONDS(2)));
	zassert_equal(atomic_get(&stage), 2);
}

ZTEST_SUITE(cbs, NULL, NULL, NULL, NULL, NULL);
