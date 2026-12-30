/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/irq_offload.h>
#include <zephyr/tc_util.h>
#include <zephyr/ztest.h>

#define WAIT_TIMEOUT K_MSEC(100)

static volatile bool wait_started;

#ifdef CONFIG_TEST_ISR_WAIT_MUTEX
#define OWNER_STACK_SIZE (512 + CONFIG_TEST_EXTRA_STACK_SIZE)

static K_THREAD_STACK_DEFINE(owner_stack, OWNER_STACK_SIZE);
static struct k_thread owner_thread;
static K_MUTEX_DEFINE(mutex);
static K_SEM_DEFINE(owner_ready, 0, 1);

static void owner_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)k_mutex_lock(&mutex, K_FOREVER);
	k_sem_give(&owner_ready);
	k_sleep(K_FOREVER);
}
#else
static K_SEM_DEFINE(sem, 0, 1);
#endif /* CONFIG_TEST_ISR_WAIT_MUTEX */

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	int rv = TC_PASS;

	ARG_UNUSED(esf);

	TC_PRINT("Caught system error -- reason %u\n", reason);
	if (!wait_started) {
		TC_PRINT("Fatal error before the interrupt service routine waited\n");
		rv = TC_FAIL;
	}
	if (reason != K_ERR_KERNEL_PANIC) {
		TC_PRINT("Unexpected reason (exp: %d)\n", K_ERR_KERNEL_PANIC);
		rv = TC_FAIL;
	}
	TC_END_RESULT_CUSTOM(rv, "test_isr_wait_fatal");
	TC_END_REPORT(rv);

	/* There is no return from a fatal error in an interrupt service
	 * routine. Stay here until the test runner ends the run: halting the
	 * system makes some emulators exit with an error status.
	 */
	(void)arch_irq_lock();
	while (true) {
	}
}

static void isr_wait(const void *arg)
{
	ARG_UNUSED(arg);

	wait_started = true;
#ifdef CONFIG_TEST_ISR_WAIT_MUTEX
	(void)k_mutex_lock(&mutex, WAIT_TIMEOUT);
#else
	(void)k_sem_take(&sem, WAIT_TIMEOUT);
#endif /* CONFIG_TEST_ISR_WAIT_MUTEX */
}

/**
 * @brief Verify that a kernel service that has to wait in an interrupt
 *        service routine ends in a fatal error.
 *
 * @details
 * An interrupt service routine has no thread of its own that could wait. A
 * kernel service that has to wait there would put the interrupted thread to
 * sleep, so the kernel refuses the wait with a kernel panic. Assertions are
 * disabled, so the refusal is the one that every build has. Each build waits
 * in one kernel service, one twister scenario per service: a semaphore that is
 * not available, or a mutex that another thread owns.
 *
 * Test steps:
 * - Make the kernel object unavailable.
 * - From an interrupt service routine, call the kernel service with a timeout.
 * - In the fatal handler, compare the reported reason against a kernel panic.
 *
 * Expected result:
 * - The fatal handler is invoked with the reason K_ERR_KERNEL_PANIC and the
 *   system halts (the interrupt service routine never returns).
 *
 * @see k_sem_take()
 * @see k_mutex_lock()
 * @see k_sys_fatal_error_handler()
 * @ingroup kernel_fatal_tests
 */
ZTEST(fatal_isr_wait, test_isr_wait_fatal)
{
#ifdef CONFIG_TEST_ISR_WAIT_MUTEX
	(void)k_thread_create(&owner_thread, owner_stack, OWNER_STACK_SIZE, owner_entry, NULL, NULL,
			      NULL, K_PRIO_PREEMPT(0), 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&owner_ready, K_FOREVER));
#endif /* CONFIG_TEST_ISR_WAIT_MUTEX */

	irq_offload(isr_wait, NULL);

	ztest_test_fail();
	TC_END_REPORT(TC_FAIL);
}

ZTEST_SUITE(fatal_isr_wait, NULL, NULL, NULL, NULL, NULL);
