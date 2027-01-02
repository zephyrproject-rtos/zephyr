/*
 * Copyright (c) 2026 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/irq_offload.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#define STACK_SIZE 4096
#define FILL       0x5a

static struct k_thread thread, helper, next_thread;
static K_THREAD_STACK_DEFINE(thread_stack, STACK_SIZE);
static K_THREAD_STACK_DEFINE(helper_stack, STACK_SIZE);
static K_THREAD_STACK_DEFINE(next_stack, STACK_SIZE);
static K_SEM_DEFINE(done, 0, 1);

static atomic_t aborted = ATOMIC_INIT(0);
static atomic_t filled = ATOMIC_INIT(0);
static atomic_t reused_in_isr = ATOMIC_INIT(0);
static atomic_t switched = ATOMIC_INIT(0);
static int changed;

static void create_on(int cpu, struct k_thread *t, k_thread_stack_t *stack,
		      k_thread_entry_t entry)
{
	k_thread_create(t, stack, STACK_SIZE, entry, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0,
			K_FOREVER);
	zassert_ok(k_thread_cpu_pin(t, cpu));
}

static void isr(const void *arg)
{
	k_thread_abort(&thread);
	atomic_set(&aborted, 1);

	/* Stay in the ISR until the thread is reused. */
	for (int i = 0; i < 1000000 && atomic_get(&filled) == 0; i++) {
		k_busy_wait(1);
	}
	atomic_set(&reused_in_isr, atomic_get(&filled));

	/* Runs on this CPU, so not before the ISR has returned. */
	k_thread_start(&next_thread);
}

/* Runs on CPU 0. */
static void first_entry(void *p1, void *p2, void *p3)
{
	irq_offload(isr, NULL);
}

/* Runs on CPU 0. */
static void next_entry(void *p1, void *p2, void *p3)
{
	atomic_set(&switched, 1);
}

/* Runs on CPU 1. */
static void second_entry(void *p1, void *p2, void *p3)
{
	volatile uint8_t buf[STACK_SIZE / 2];

	for (size_t i = 0; i < sizeof(buf); i++) {
		buf[i] = FILL;
	}
	atomic_set(&filled, 1);

	while (atomic_get(&switched) == 0) {
		arch_nop();
	}

	for (size_t i = 0; i < sizeof(buf); i++) {
		changed += (buf[i] != FILL) ? 1 : 0;
	}
	k_sem_give(&done);
}

/* Runs on CPU 1. */
static void helper_entry(void *p1, void *p2, void *p3)
{
	while (atomic_get(&aborted) == 0) {
		arch_nop();
	}
	zassert_ok(k_thread_join(&thread, K_FOREVER));
	create_on(1, &thread, thread_stack, second_entry);
	k_thread_start(&thread);
}

/**
 * @brief Reuse a thread aborted by an ISR before that ISR returns
 *
 * A thread is aborted by the ISR that interrupted it, then joined and reused
 * on another CPU while the ISR is still running. The stack of the new thread
 * must not change when the ISR returns.
 */
ZTEST(isr_abort, test_reuse_before_isr_return)
{
	create_on(0, &next_thread, next_stack, next_entry);
	create_on(1, &helper, helper_stack, helper_entry);
	create_on(0, &thread, thread_stack, first_entry);
	k_thread_start(&helper);
	k_thread_start(&thread);

	int ret = k_sem_take(&done, K_SECONDS(5));

	/* They may still be spinning if something went wrong. */
	k_thread_abort(&helper);
	k_thread_abort(&thread);

	zassert_ok(ret, "test timed out");
	zassert_equal(atomic_get(&reused_in_isr), 1, "thread was not reused during the ISR");
	zassert_equal(changed, 0, "%d stack bytes changed", changed);
}

ZTEST_SUITE(isr_abort, NULL, NULL, NULL, NULL, NULL);
