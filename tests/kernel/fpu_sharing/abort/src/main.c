/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>
#include <timeout_q.h>

#define STACK_SIZE     (2048 + CONFIG_TEST_EXTRA_STACK_SIZE)
#define ABORTER_CPU    0
#define VICTIM_CPU     1
#define VICTIM_PRIO    1
#define BLOCKER_PRIO   2
/* Long enough for a slow first k_thread_abort() on QEMU */
#define IRQ_LOCKED_US  200000
#define SAVE_US        200000
#define TIMER_CPU      2
#define TIMER_DELAY_MS 20
#define CLEANUP_US     20000
#define WAIT_MAX_MS    500

#define PATTERN        0xA5

/* Time slice timeouts could move the timer interrupt to another CPU */
#define TIMER_TEST (CONFIG_MP_MAX_NUM_CPUS > TIMER_CPU && !IS_ENABLED(CONFIG_TIMESLICING))

static struct k_thread victim, blocker, aborter;
static K_THREAD_STACK_DEFINE(victim_stack, STACK_SIZE);
static K_THREAD_STACK_DEFINE(blocker_stack, STACK_SIZE);
static K_THREAD_STACK_DEFINE(aborter_stack, STACK_SIZE);
static K_SEM_DEFINE(never, 0, 1);
static atomic_t irqs_locked, abort_started;
static atomic_t slow_save, save_started, save_done;
static bool still_owned, abort_waited;
static volatile double fp_result;

static void victim_entry(void *p1, void *p2, void *p3)
{
	/* Use the FPU to become its owner, then block */
	fp_result = fp_result + 1.5;
	k_sem_take(&never, K_FOREVER);
}

/* Delay the FPU flush IPI on the victim's CPU */
static void blocker_entry(void *p1, void *p2, void *p3)
{
	unsigned int key = arch_irq_lock();
	uint32_t start = k_cycle_get_32();

	atomic_set(&irqs_locked, 1);

	while (atomic_get(&abort_started) == 0) {
		if (k_cycle_get_32() - start > k_ms_to_cyc_ceil32(WAIT_MAX_MS)) {
			break;
		}
	}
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
	/* Needed with CONFIG_ZTEST_REPEAT */
	atomic_clear(&irqs_locked);
	atomic_clear(&abort_started);

	/* The blocker has a lower priority and runs once the victim blocks */
	start_on_cpu(&victim, victim_stack, victim_entry, VICTIM_PRIO, VICTIM_CPU);
	start_on_cpu(&blocker, blocker_stack, blocker_entry, BLOCKER_PRIO, VICTIM_CPU);

	while (atomic_get(&irqs_locked) == 0) {
	}

	zassert_equal(atomic_ptr_get(&_kernel.cpus[VICTIM_CPU].arch.fpu_owner),
		      &victim, "victim's FPU context is not live");

	atomic_set(&abort_started, 1);
	k_thread_abort(&victim);
	/* Bit 0 is set during a save */
	still_owned = ((uintptr_t)atomic_ptr_get(&_kernel.cpus[VICTIM_CPU].arch.fpu_owner) &
		       ~1UL) == (uintptr_t)&victim;

	/* Reuse the struct k_thread */
	memset(&victim, PATTERN, sizeof(victim));
}

/**
 * @brief Abort a thread whose FPU context is live on another CPU
 *
 * @details Check that the other CPU does not write to the struct k_thread after
 * k_thread_abort() has returned.
 */
ZTEST(fpu_sharing_abort, test_abort_live_fpu_context)
{
	const uint8_t *bytes = (const uint8_t *)&victim;

	still_owned = true;
	start_on_cpu(&aborter, aborter_stack, aborter_entry, VICTIM_PRIO, ABORTER_CPU);
	zassert_ok(k_thread_join(&aborter, K_SECONDS(1)));
	zassert_ok(k_thread_join(&blocker, K_SECONDS(1)));

	zassert_false(still_owned, "the other CPU still owns the dead thread's FPU context");

	/* Wait for a late FPU flush */
	k_msleep(10);

	for (size_t i = 0; i < sizeof(victim); i++) {
		zassert_equal(bytes[i], PATTERN, "struct k_thread written at byte %zu", i);
	}
}

void __real_z_arm64_fpu_save(struct z_arm64_fp_context *context);

/* Keep the save of the victim's FPU context going until the abort has started */
void __wrap_z_arm64_fpu_save(struct z_arm64_fp_context *context)
{
	uint32_t start;

	/* Save first as the code below may use FP registers */
	__real_z_arm64_fpu_save(context);

	if (context != &victim.arch.saved_fp_context || !atomic_cas(&slow_save, 1, 0)) {
		return;
	}

	atomic_set(&save_started, 1);

	start = k_cycle_get_32();
	while (atomic_get(&abort_started) == 0) {
		if (k_cycle_get_32() - start > k_ms_to_cyc_ceil32(WAIT_MAX_MS)) {
			break;
		}
	}

	k_busy_wait(SAVE_US);

	/* Write again, this is what the abort has to wait for */
	__real_z_arm64_fpu_save(context);
	atomic_set(&save_done, 1);
}

/* Use the FPU on the victim's CPU so that the victim's context is saved */
static void saver_entry(void *p1, void *p2, void *p3)
{
	fp_result = fp_result + 2.5;
}

static void save_aborter_entry(void *p1, void *p2, void *p3)
{
	/* The saver has a lower priority and runs once the victim blocks */
	start_on_cpu(&victim, victim_stack, victim_entry, VICTIM_PRIO, VICTIM_CPU);
	start_on_cpu(&blocker, blocker_stack, saver_entry, BLOCKER_PRIO, VICTIM_CPU);

	while (atomic_get(&save_started) == 0) {
	}

	atomic_set(&abort_started, 1);
	k_thread_abort(&victim);
	abort_waited = atomic_get(&save_done) != 0;

	/* Reuse the struct k_thread */
	memset(&victim, PATTERN, sizeof(victim));
}

/**
 * @brief Abort a thread while another CPU is saving its FPU context
 *
 * @details Check that k_thread_abort() does not return before the save is done.
 */
ZTEST(fpu_sharing_abort, test_abort_during_fpu_save)
{
	const uint8_t *bytes = (const uint8_t *)&victim;

	atomic_clear(&abort_started);
	atomic_clear(&save_started);
	atomic_clear(&save_done);
	abort_waited = false;
	atomic_set(&slow_save, 1);

	start_on_cpu(&aborter, aborter_stack, save_aborter_entry, VICTIM_PRIO, ABORTER_CPU);
	zassert_ok(k_thread_join(&aborter, K_SECONDS(2)));
	zassert_ok(k_thread_join(&blocker, K_SECONDS(2)));

	zassert_true(abort_waited, "k_thread_abort() returned during the save");

	for (size_t i = 0; i < sizeof(victim); i++) {
		zassert_equal(bytes[i], PATTERN, "struct k_thread written at byte %zu", i);
	}
}

#if TIMER_TEST
static struct k_timer timer;
static struct k_thread starter;
static K_THREAD_STACK_DEFINE(starter_stack, STACK_SIZE);
static atomic_t aborter_locked, in_expiry, cleaning_up, release_seen;
static int cleanup_ret;

/*
 * Run until the victim no longer owns the FPU. The scheduler lock, held by the
 * aborting CPU, is needed after this returns.
 */
static void expiry(struct k_timer *t)
{
	uint32_t start = k_cycle_get_32();
	uint32_t max = k_ms_to_cyc_ceil32(WAIT_MAX_MS);

	atomic_set(&in_expiry, 1);
	while (atomic_get(&cleaning_up) == 0) {
		if (k_cycle_get_32() - start > max) {
			return;
		}
	}
	while (atomic_ptr_get(&_kernel.cpus[VICTIM_CPU].arch.fpu_owner) == &victim) {
		if (k_cycle_get_32() - start > max) {
			return;
		}
	}
	atomic_set(&release_seen, 1);
}

/* Start the timer with IRQs locked on the other CPUs, so it expires on this one */
static void starter_entry(void *p1, void *p2, void *p3)
{
	while ((atomic_get(&irqs_locked) == 0) || (atomic_get(&aborter_locked) == 0)) {
	}
	k_timer_start(&timer, K_MSEC(TIMER_DELAY_MS), K_NO_WAIT);
}

/* Wait for the running expiry handler with IRQs locked */
static void cleaner_entry(void *p1, void *p2, void *p3)
{
	unsigned int key = arch_irq_lock();

	atomic_set(&irqs_locked, 1);
	while (atomic_get(&in_expiry) == 0) {
	}
	atomic_set(&cleaning_up, 1);
	cleanup_ret = k_timer_cleanup(&timer);
	arch_irq_unlock(key);
}

static void cleanup_aborter_entry(void *p1, void *p2, void *p3)
{
	unsigned int key;

	/* The cleaner has a lower priority and runs once the victim blocks */
	start_on_cpu(&victim, victim_stack, victim_entry, VICTIM_PRIO, VICTIM_CPU);
	start_on_cpu(&blocker, blocker_stack, cleaner_entry, BLOCKER_PRIO, VICTIM_CPU);

	start_on_cpu(&starter, starter_stack, starter_entry, VICTIM_PRIO, TIMER_CPU);

	key = arch_irq_lock();
	atomic_set(&aborter_locked, 1);
	while (atomic_get(&cleaning_up) == 0) {
	}
	/* The handler is marked as superseded just before the cleaner waits for it */
	while (!z_timeout_inflight_superseded(&timer.timeout)) {
	}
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
 * @details The waiting CPU has IRQs locked and the handler needs the scheduler
 * lock held by the aborting CPU. The test hangs if k_thread_abort() waits for
 * the FPU flush IPI.
 */
ZTEST(fpu_sharing_abort, test_abort_while_waiting_for_timeout)
{
#if TIMER_TEST
	atomic_clear(&irqs_locked);
	atomic_clear(&aborter_locked);
	atomic_clear(&in_expiry);
	atomic_clear(&cleaning_up);
	atomic_clear(&release_seen);
	cleanup_ret = -1;
	k_timer_init(&timer, expiry, NULL);

	start_on_cpu(&aborter, aborter_stack, cleanup_aborter_entry, VICTIM_PRIO,
		     ABORTER_CPU);
	zassert_ok(k_thread_join(&aborter, K_SECONDS(2)));
	zassert_ok(k_thread_join(&blocker, K_SECONDS(2)));
	zassert_ok(k_thread_join(&starter, K_SECONDS(2)));

	zassert_ok(cleanup_ret, "k_timer_cleanup() failed");
	zassert_equal(atomic_get(&release_seen), 1, "the victim still owned the FPU");
#else
	ztest_test_skip();
#endif
}

ZTEST_SUITE(fpu_sharing_abort, NULL, NULL, NULL, NULL, NULL);
