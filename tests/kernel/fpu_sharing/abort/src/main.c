/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#define STACK_SIZE     (2048 + CONFIG_TEST_EXTRA_STACK_SIZE)
#define ABORTER_CPU    0
#define VICTIM_CPU     1
#define VICTIM_PRIO    1
#define BLOCKER_PRIO   2
#define IRQ_LOCKED_US  10000
#define TIMER_CPU      2
#define TIMER_DELAY_MS 20
#define CLEANUP_US     1000
#define EXPIRY_US      5000

/*
 * Time slicing adds timeouts of its own. An earlier one would decide which CPU
 * takes the timer interrupt.
 */
#define TIMER_TEST (CONFIG_MP_MAX_NUM_CPUS > TIMER_CPU && !IS_ENABLED(CONFIG_TIMESLICING))
#define PATTERN        0xA5

static struct k_thread victim, blocker, aborter;
static K_THREAD_STACK_DEFINE(victim_stack, STACK_SIZE);
static K_THREAD_STACK_DEFINE(blocker_stack, STACK_SIZE);
static K_THREAD_STACK_DEFINE(aborter_stack, STACK_SIZE);
static K_SEM_DEFINE(never, 0, 1);
static atomic_t irqs_locked;
static volatile double fp_result;

static void victim_entry(void *p1, void *p2, void *p3)
{
	/* Make this CPU own the FPU context of this thread, then block */
	fp_result = fp_result + 1.5;
	k_sem_take(&never, K_FOREVER);
}

/* Keep the victim's CPU from handling the FPU flush IPI for a while */
static void blocker_entry(void *p1, void *p2, void *p3)
{
	unsigned int key = arch_irq_lock();

	atomic_set(&irqs_locked, 1);
	k_busy_wait(IRQ_LOCKED_US);
	arch_irq_unlock(key);
}

static void start_on_cpu(struct k_thread *thread, k_thread_stack_t *stack,
			 k_thread_entry_t entry, int prio, int cpu)
{
	k_thread_create(thread, stack, STACK_SIZE, entry, NULL, NULL, NULL,
			prio, K_FP_REGS, K_FOREVER);
	zassert_ok(k_thread_cpu_pin(thread, cpu));
	k_thread_start(thread);
}

static void aborter_entry(void *p1, void *p2, void *p3)
{
	/* A previous run of this test leaves the flag set */
	atomic_clear(&irqs_locked);

	/* The blocker has a lower priority: it runs once the victim blocks */
	start_on_cpu(&victim, victim_stack, victim_entry, VICTIM_PRIO, VICTIM_CPU);
	start_on_cpu(&blocker, blocker_stack, blocker_entry, BLOCKER_PRIO, VICTIM_CPU);

	while (atomic_get(&irqs_locked) == 0) {
	}

	zassert_equal(atomic_ptr_get(&_kernel.cpus[VICTIM_CPU].arch.fpu_owner),
		      &victim, "victim's FPU context is not live");

	k_thread_abort(&victim);

	/* The victim has terminated: its struct k_thread may be reused */
	memset(&victim, PATTERN, sizeof(victim));
}

/**
 * @brief Abort a thread whose FPU context is live on another CPU
 *
 * @details k_thread_abort() must not return before the other CPU has saved
 * the FPU context, or that CPU writes to the struct k_thread after the
 * caller has reused it.
 */
ZTEST(fpu_sharing_abort, test_abort_live_fpu_context)
{
	const uint8_t *bytes = (const uint8_t *)&victim;

	start_on_cpu(&aborter, aborter_stack, aborter_entry, VICTIM_PRIO, ABORTER_CPU);
	zassert_ok(k_thread_join(&aborter, K_SECONDS(1)));
	zassert_ok(k_thread_join(&blocker, K_SECONDS(1)));

	/* Give a late FPU flush time to happen */
	k_msleep(10);

	for (size_t i = 0; i < sizeof(victim); i++) {
		zassert_equal(bytes[i], PATTERN, "struct k_thread written at byte %zu", i);
	}
}

#if TIMER_TEST
static struct k_timer timer;
static struct k_thread starter;
static K_THREAD_STACK_DEFINE(starter_stack, STACK_SIZE);
static atomic_t aborter_locked, in_expiry, cleaning_up;

/*
 * Keep the handler running until the other CPUs are in position. On return,
 * it takes the scheduler lock, which the aborting CPU holds by then.
 */
static void expiry(struct k_timer *t)
{
	atomic_set(&in_expiry, 1);
	while (atomic_get(&cleaning_up) == 0) {
	}
	k_busy_wait(EXPIRY_US);
}

/*
 * Start the timer once the other CPUs have their interrupts masked, so that
 * only the timer interrupt of this CPU can be taken.
 */
static void starter_entry(void *p1, void *p2, void *p3)
{
	while ((atomic_get(&irqs_locked) == 0) || (atomic_get(&aborter_locked) == 0)) {
	}
	k_timer_start(&timer, K_MSEC(TIMER_DELAY_MS), K_NO_WAIT);
}

/* Wait for the in-flight expiry handler with interrupts masked */
static void cleaner_entry(void *p1, void *p2, void *p3)
{
	unsigned int key = arch_irq_lock();

	atomic_set(&irqs_locked, 1);
	while (atomic_get(&in_expiry) == 0) {
	}
	atomic_set(&cleaning_up, 1);
	(void)k_timer_cleanup(&timer);
	arch_irq_unlock(key);
}

static void cleanup_aborter_entry(void *p1, void *p2, void *p3)
{
	unsigned int key;

	/* The cleaner has a lower priority: it runs once the victim blocks */
	start_on_cpu(&victim, victim_stack, victim_entry, VICTIM_PRIO, VICTIM_CPU);
	start_on_cpu(&blocker, blocker_stack, cleaner_entry, BLOCKER_PRIO, VICTIM_CPU);

	start_on_cpu(&starter, starter_stack, starter_entry, VICTIM_PRIO, TIMER_CPU);

	key = arch_irq_lock();
	atomic_set(&aborter_locked, 1);
	while (atomic_get(&cleaning_up) == 0) {
	}
	/* Let the cleaner reach its wait loop */
	k_busy_wait(CLEANUP_US);

	zassert_equal(atomic_ptr_get(&_kernel.cpus[VICTIM_CPU].arch.fpu_owner),
		      &victim, "victim's FPU context is not live");

	k_thread_abort(&victim);
	arch_irq_unlock(key);
}
#endif

/**
 * @brief Abort a thread while the CPU holding its FPU context waits for a
 * timeout handler
 *
 * @details The CPU waiting for the handler has its interrupts masked. It must
 * still save the FPU context when asked to, or it, the aborting CPU and the
 * handler's CPU wait for each other and the test hangs.
 */
ZTEST(fpu_sharing_abort, test_abort_while_waiting_for_timeout)
{
#if TIMER_TEST
	atomic_clear(&irqs_locked);
	atomic_clear(&aborter_locked);
	atomic_clear(&in_expiry);
	atomic_clear(&cleaning_up);
	k_timer_init(&timer, expiry, NULL);

	start_on_cpu(&aborter, aborter_stack, cleanup_aborter_entry, VICTIM_PRIO,
		     ABORTER_CPU);
	zassert_ok(k_thread_join(&aborter, K_SECONDS(2)));
	zassert_ok(k_thread_join(&blocker, K_SECONDS(2)));
	zassert_ok(k_thread_join(&starter, K_SECONDS(2)));
#else
	ztest_test_skip();
#endif
}

ZTEST_SUITE(fpu_sharing_abort, NULL, NULL, NULL, NULL, NULL);
