/*
 * Copyright (c) 2026 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#define STACK_SIZE 2048

static struct k_thread fpu_thread, busy_thread;
static K_THREAD_STACK_DEFINE(fpu_stack, STACK_SIZE);
static K_THREAD_STACK_DEFINE(busy_stack, STACK_SIZE);
static K_SEM_DEFINE(fpu_used, 0, 1);
static K_SEM_DEFINE(resume, 0, 1);

static atomic_t irqs_locked = ATOMIC_INIT(0);
static volatile double value = 1.5;

static void start_on(int cpu, struct k_thread *t, k_thread_stack_t *stack,
		     k_thread_entry_t entry, int prio, uint32_t options)
{
	k_thread_create(t, stack, STACK_SIZE, entry, NULL, NULL, NULL, prio, options, K_FOREVER);
	zassert_ok(k_thread_cpu_pin(t, cpu));
	k_thread_start(t);
}

static void fpu_entry(void *p1, void *p2, void *p3)
{
	/* On CPU 1 */
	value = value * 1.25;
	k_sem_give(&fpu_used);
	k_sem_take(&resume, K_FOREVER);

	/* On CPU 0, exits without using the FPU again */
	while (atomic_get(&irqs_locked) == 0) {
		arch_nop();
	}
	/* Let the time slice on CPU 1 expire, the timer runs on CPU 0. */
	k_busy_wait(20000);
}

static void busy_entry(void *p1, void *p2, void *p3)
{
	unsigned int key = arch_irq_lock();

	atomic_set(&irqs_locked, 1);
	k_busy_wait(50000);
	arch_irq_unlock(key);
}

/**
 * @brief Exit a thread on a different CPU than the one it used the FPU on
 *
 * The other CPU has interrupts locked and its time slice expired when the
 * thread exits. Both CPUs must keep running.
 */
ZTEST(riscv_fpu_exit, test_exit_on_other_cpu)
{
	start_on(1, &fpu_thread, fpu_stack, fpu_entry, K_PRIO_PREEMPT(3), K_FP_REGS);
	zassert_ok(k_sem_take(&fpu_used, K_SECONDS(1)));
	k_msleep(5);

	k_thread_suspend(&fpu_thread);
	zassert_ok(k_thread_cpu_pin(&fpu_thread, 0));
	k_thread_resume(&fpu_thread);

	start_on(1, &busy_thread, busy_stack, busy_entry, K_PRIO_PREEMPT(2), K_FP_REGS);
	k_sem_give(&resume);

	zassert_ok(k_thread_join(&fpu_thread, K_SECONDS(1)));
	zassert_ok(k_thread_join(&busy_thread, K_SECONDS(1)));
}

ZTEST_SUITE(riscv_fpu_exit, NULL, NULL, NULL, NULL, NULL);
