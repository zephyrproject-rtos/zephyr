/*
 * Copyright (c) 2026 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A user thread issues the SVC numbers that only kernel code may use,
 * with r0 pointing to user memory and r1 to a kernel variable, as
 * arguments of the context switch SVC would be.  Each SVC must oops the
 * thread without touching the kernel variable.
 *
 * A user thread also gets preempted with its SP right above the bottom
 * of its stack, and aborted by an interrupt there.  A kernel thread gets
 * preempted there too.  PendSV must not store registers below the stack
 * of either.  With FP sharing, a user thread
 * returning from a blocking system call must get its own FP registers
 * back, and no thread may see those of another.
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/ztest_error_hook.h>

#define STACKSZ (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)

static K_THREAD_STACK_DEFINE(user_stack, STACKSZ);
static struct k_thread user_thread;

/* Kernel memory, not accessible to the user thread */
static volatile uint32_t kernel_word;

/* A fake switch frame in user memory */
static ZTEST_BMEM uint32_t fake_frame[64];

static volatile unsigned int oops_reason;
static struct k_thread *volatile oops_thread;

void ztest_post_fatal_error_hook(unsigned int reason, const struct arch_esf *esf)
{
	oops_reason = reason;
	oops_thread = k_current_get();
}

#define USER_SVC_FN(n)                                                                             \
	static void user_svc_##n(void *p1, void *p2, void *p3)                                     \
	{                                                                                          \
		ztest_set_fault_valid(true);                                                       \
                                                                                                   \
		register void *r0 __asm__("r0") = &fake_frame[32];                                 \
		register volatile uint32_t *r1 __asm__("r1") = &kernel_word;                       \
                                                                                                   \
		__asm__ volatile("svc #" #n : "+r"(r0), "+r"(r1) : : "memory");                    \
		ztest_test_fail();                                                                 \
	}

USER_SVC_FN(0)
USER_SVC_FN(1)

static void run_user_svc(k_thread_entry_t fn)
{
	kernel_word = 0;
	oops_reason = UINT32_MAX;
	k_thread_create(&user_thread, user_stack, STACKSZ, fn, NULL, NULL, NULL,
			K_PRIO_PREEMPT(1), K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	k_thread_join(&user_thread, K_FOREVER);

	zassert_equal(oops_reason, K_ERR_KERNEL_OOPS, "reason %u", oops_reason);
	zassert_equal(kernel_word, 0, "kernel memory written");
}

/* A PendSV that resumes the same thread must leave its stack limit set */
ZTEST(arm_user_svc, test_pendsv_same_thread)
{
#if defined(CONFIG_BUILTIN_STACK_GUARD)
	uint32_t psplim = __get_PSPLIM();

	SCB->ICSR = SCB_ICSR_PENDSVSET_Msk;
	__DSB();
	__ISB();
	zassert_equal(__get_PSPLIM(), psplim, "PSPLIM = %#x", __get_PSPLIM());
#else
	ztest_test_skip();
#endif
}

ZTEST(arm_user_svc, test_user_svc_context_switch)
{
	run_user_svc(user_svc_0);
}

ZTEST(arm_user_svc, test_user_svc_irq_offload)
{
	run_user_svc(user_svc_1);
}

static ZTEST_BMEM volatile uintptr_t user_stack_start;

static void user_stack_bottom(void *p1, void *p2, void *p3)
{
	ztest_set_fault_valid(true);

	while (user_stack_start == 0) {
	}

	/* The hardware frame fits above stack_info.start, r4-r11 don't */
	__asm__ volatile("mov sp, %0\n"
			 "1: b 1b\n" ::"r"(user_stack_start + 32 + 16));
}

ZTEST(arm_user_svc, test_user_stack_bottom)
{
	if (!IS_ENABLED(CONFIG_USE_SWITCH)) {
		ztest_test_skip();
	}

	oops_reason = UINT32_MAX;
	user_stack_start = 0;
	k_thread_create(&user_thread, user_stack, STACKSZ, user_stack_bottom, NULL, NULL, NULL,
			K_PRIO_PREEMPT(1), K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* Let the thread enter user mode, then preempt it at the bottom of
	 * its stack when this thread wakes up from k_thread_join()
	 */
	k_msleep(10);
	user_stack_start = user_thread.stack_info.start;
	(void)k_thread_join(&user_thread, K_MSEC(10));
	if (k_thread_join(&user_thread, K_NO_WAIT) != 0) {
		k_thread_abort(&user_thread);
		ztest_test_fail();
	}

	zassert_equal(oops_reason, K_ERR_STACK_CHK_FAIL, "reason %u", oops_reason);
}

/* The user thread runs on sp_stacks[1], and the end of sp_stacks[0]
 * is kernel memory right below it.
 */
static K_THREAD_STACK_ARRAY_DEFINE(sp_stacks, 2, STACKSZ);
static ZTEST_BMEM volatile uintptr_t abort_sp;

static void user_abort_at_bottom(void *p1, void *p2, void *p3)
{
	while (abort_sp == 0) {
	}

	/* The frame of the interrupt that aborts the thread fits above
	 * stack_info.start, r4-r11 don't
	 */
	__asm__ volatile("movs r4, #0x44\n"
			 "movs r5, #0x55\n"
			 "movs r6, #0x66\n"
			 "movs r7, #0x77\n"
			 "mov r8, r4\n"
			 "mov r9, r5\n"
			 "mov r10, r6\n"
			 "mov r11, r7\n"
			 "mov sp, %0\n"
			 "1: b 1b\n" ::"r"(abort_sp)
			 : "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11");
}

static void abort_user_thread(struct k_timer *timer)
{
	k_thread_abort(&user_thread);
}

ZTEST(arm_user_svc, test_user_abort_from_isr)
{
	static struct k_timer timer;
	uint32_t *below;

	abort_sp = 0;
	k_thread_create(&user_thread, sp_stacks[1], STACKSZ, user_abort_at_bottom, NULL, NULL,
			NULL, K_PRIO_PREEMPT(1), K_USER | K_INHERIT_PERMS, K_NO_WAIT);

	/* Let the thread enter user mode, then abort it from the timer
	 * interrupt with its SP right above the bottom of its stack
	 */
	k_msleep(10);
	below = (uint32_t *)user_thread.stack_info.start - 8;
	memset(below, 0, 8 * sizeof(uint32_t));
	k_timer_init(&timer, abort_user_thread, NULL);
	k_timer_start(&timer, K_MSEC(5), K_NO_WAIT);
	abort_sp = user_thread.stack_info.start + 8 + 32;
	zassert_equal(k_thread_join(&user_thread, K_MSEC(100)), 0, "not aborted");

	for (int i = 0; i < 8; i++) {
		zassert_equal(below[i], 0, "word %d below the stack = %#x", i, below[i]);
	}
}

#if defined(CONFIG_BUILTIN_STACK_GUARD) || defined(CONFIG_MPU_STACK_GUARD)
static K_THREAD_STACK_DEFINE(yield_stack, STACKSZ);
static struct k_thread yield_thread;
static volatile bool yield_done;

static void yield_partner(void *p1, void *p2, void *p3)
{
	while (!yield_done) {
		k_yield();
	}
}

static void yield_low(void *p1, void *p2, void *p3)
{
	uintptr_t sp = ROUND_DOWN(k_current_get()->stack_info.start + (uintptr_t)p1, 8);

	ztest_set_fault_valid(true);
#if defined(CONFIG_FPU_SHARING)
	/* An FP context makes arch_switch() save the most */
	__asm__ volatile("vmov s0, %0" ::"r"(0) : "s0");
#endif
	__asm__ volatile("mov r4, sp\n\t"
			 "mov sp, %0\n\t"
			 "bl z_impl_k_yield\n\t"
			 "mov sp, r4" ::"r"(sp)
			 : "r0", "r1", "r2", "r3", "r4", "r12", "lr", "memory", "cc");
	ztest_set_fault_valid(false);
}

/* A thread calls k_yield() with its SP lower and lower above the bottom
 * of its stack.  Once its stack overflows, the stack fault must abort
 * that thread, and not the one it switches to.  The cooperative test
 * thread starts the threads in creation order.  When the partner runs
 * first, arch_switch() saved it and restores it in thread mode.
 * Otherwise the partner is new, and an SVC resumes it.
 */
ZTEST(arm_user_svc, test_switch_stack_overflow)
{
	for (uint32_t i = 0; i < 128; i++) {
		uint32_t off = (i % 64) * 8;
		bool partner_first = i < 64;

		yield_done = false;
		oops_thread = NULL;
		if (partner_first) {
			k_thread_create(&yield_thread, yield_stack, STACKSZ, yield_partner, NULL,
					NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
		}
		k_thread_create(&user_thread, user_stack, STACKSZ, yield_low,
				(void *)(uintptr_t)off, NULL, NULL, K_PRIO_PREEMPT(1), 0,
				K_NO_WAIT);
		if (!partner_first) {
			k_thread_create(&yield_thread, yield_stack, STACKSZ, yield_partner, NULL,
					NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
		}
		k_thread_join(&user_thread, K_FOREVER);
		yield_done = true;
		zassert_equal(k_thread_join(&yield_thread, K_MSEC(100)), 0, "partner gone");
		zassert_true(oops_thread == NULL || oops_thread == &user_thread,
			     "offset %u, partner first %d: fault blamed on %p", off, partner_first,
			     oops_thread);
	}
}
#endif

#if defined(CONFIG_BUILTIN_STACK_GUARD) ||                                                         \
	(defined(CONFIG_MPU_STACK_GUARD) && defined(CONFIG_ARMV7_M_ARMV8_M_MAINLINE))
static volatile uintptr_t kernel_sp;

static void kernel_stack_bottom(void *p1, void *p2, void *p3)
{
	ztest_set_fault_valid(true);

	while (kernel_sp == 0) {
	}

#if defined(CONFIG_FPU_SHARING)
	/* An FP context makes PendSV store s16-s31 too */
	__asm__ volatile("vmov s0, %0" ::"r"(0) : "s0");
#endif
	__asm__ volatile("mov sp, %0\n"
			 "1: b 1b\n" ::"r"(kernel_sp));
}

/* A kernel thread gets preempted with its SP right above the bottom of
 * its stack, where the exception frame fits and the registers PendSV
 * stores below it don't.  The thread must be aborted for a stack
 * overflow, with nothing stored below its stack.
 */
ZTEST(arm_user_svc, test_kernel_stack_bottom)
{
	uint32_t *below;
	uint32_t frame = IS_ENABLED(CONFIG_FPU_SHARING) ? 104 : 32;

	if (!IS_ENABLED(CONFIG_USE_SWITCH)) {
		ztest_test_skip();
	}

	oops_reason = UINT32_MAX;
	oops_thread = NULL;
	kernel_sp = 0;
	/* K_FP_REGS gets the MPU stack guard sized for an FP context */
	k_thread_create(&user_thread, sp_stacks[1], STACKSZ, kernel_stack_bottom, NULL, NULL,
			NULL, K_PRIO_PREEMPT(1), K_FP_REGS, K_NO_WAIT);

	k_msleep(10);
	below = (uint32_t *)user_thread.stack_info.start - 24;
	memset(below, 0, 24 * sizeof(uint32_t));
	kernel_sp = user_thread.stack_info.start + frame + 8;
	(void)k_thread_join(&user_thread, K_MSEC(10));
	if (k_thread_join(&user_thread, K_NO_WAIT) != 0) {
		k_thread_abort(&user_thread);
		ztest_test_fail();
	}

	zassert_equal(oops_reason, K_ERR_STACK_CHK_FAIL, "reason %u", oops_reason);
	zassert_equal(oops_thread, &user_thread, "fault blamed on %p", oops_thread);
	for (int i = 0; i < 24; i++) {
		zassert_equal(below[i], 0, "word %d below the stack = %#x", i, below[i]);
	}
}
#endif

#if defined(CONFIG_FPU_SHARING)
static K_THREAD_STACK_DEFINE(fp_stack, STACKSZ);
static struct k_thread fp_thread;
static K_SEM_DEFINE(sem_a, 0, 1);
static K_SEM_DEFINE(sem_b, 0, 1);
static ZTEST_BMEM volatile uint32_t fp_s0_after;
static volatile uint32_t fp_s0_waker;

static void user_fp_a(void *p1, void *p2, void *p3)
{
	uint32_t s0;

	__asm__ volatile("vmov s0, %0" ::"r"(0x11111111) : "s0");
	k_sem_take(&sem_a, K_FOREVER);
	__asm__ volatile("vmov %0, s0" : "=r"(s0));
	fp_s0_after = s0;
}

static void user_fp_b(void *p1, void *p2, void *p3)
{
	/* Blocks with s0 holding its own value, resuming user_fp_a() */
	__asm__ volatile("vmov s0, %0" ::"r"(0xbbbbbbbbU) : "s0");
	k_sem_give(&sem_a);
	k_sem_take(&sem_b, K_FOREVER);
}

static void fp_wake_by_thread(void *p1, void *p2, void *p3)
{
	uint32_t s0;

	/* This thread has no FP context: s0 must not be user_fp_a()'s */
	__asm__ volatile("vmov %0, s0" : "=r"(s0));
	fp_s0_waker = s0;
	k_sem_give(&sem_a);
}

static void fp_wake_by_isr(struct k_timer *timer)
{
	k_sem_give(&sem_a);
}

/* user_fp_a() blocks in a system call and must get its s0 back when
 * resumed by a thread with an FP context, by a thread without one, or
 * by PendSV.
 */
ZTEST(arm_user_svc, test_user_fp_regs)
{
	static struct k_timer timer;

	k_thread_access_grant(k_current_get(), &sem_a, &sem_b);
	k_timer_init(&timer, fp_wake_by_isr, NULL);

	for (int i = 0; i < 3; i++) {
		fp_s0_after = 0;
		k_thread_create(&user_thread, user_stack, STACKSZ, user_fp_a, NULL, NULL, NULL,
				K_PRIO_PREEMPT(1), K_USER | K_INHERIT_PERMS | K_FP_REGS,
				K_NO_WAIT);
		k_msleep(10);
		if (i == 0) {
			k_thread_create(&fp_thread, fp_stack, STACKSZ, user_fp_b, NULL, NULL,
					NULL, K_PRIO_PREEMPT(1),
					K_USER | K_INHERIT_PERMS | K_FP_REGS, K_NO_WAIT);
		} else if (i == 1) {
			k_thread_create(&fp_thread, fp_stack, STACKSZ, fp_wake_by_thread, NULL,
					NULL, NULL, K_PRIO_PREEMPT(0), 0, K_NO_WAIT);
		} else {
			k_timer_start(&timer, K_MSEC(5), K_NO_WAIT);
		}
		k_thread_join(&user_thread, K_FOREVER);
		if (i == 0) {
			k_sem_give(&sem_b);
		}
		if (i < 2) {
			k_thread_join(&fp_thread, K_FOREVER);
		}
		zassert_equal(fp_s0_after, 0x11111111, "case %d: s0 = %#x", i, fp_s0_after);
		if (i == 1) {
			zassert_not_equal(fp_s0_waker, 0x11111111, "s0 of another thread");
		}
	}
}

static K_SEM_DEFINE(sem_c, 0, 1);
static volatile uint32_t spin_done;
static volatile uint32_t reader_s0;

static void fp_spinner(void *p1, void *p2, void *p3)
{
	__asm__ volatile("vmov s0, %0" ::"r"(0xccccccccU) : "s0");
	while (spin_done == 0U) {
	}
}

static void fp_reader(void *p1, void *p2, void *p3)
{
	uint32_t s0;

	k_sem_take(&sem_c, K_FOREVER);
	__asm__ volatile("vmov %0, s0" : "=r"(s0));
	reader_s0 = s0;
	spin_done = 1U;
}

static void fp_wake_reader(struct k_timer *timer)
{
	k_sem_give(&sem_c);
}

/* A thread without FP context, switched in by PendSV in place of a
 * thread with one, must not see its FP registers
 */
ZTEST(arm_user_svc, test_fp_regs_preempted)
{
	static struct k_timer timer;

	if (!IS_ENABLED(CONFIG_USE_SWITCH)) {
		ztest_test_skip();
	}

	spin_done = 0U;
	reader_s0 = 0U;
	k_timer_init(&timer, fp_wake_reader, NULL);
	k_thread_create(&fp_thread, fp_stack, STACKSZ, fp_reader, NULL, NULL, NULL,
			K_PRIO_PREEMPT(0), 0, K_NO_WAIT);
	k_thread_create(&user_thread, user_stack, STACKSZ, fp_spinner, NULL, NULL, NULL,
			K_PRIO_PREEMPT(1), K_FP_REGS, K_NO_WAIT);
	k_timer_start(&timer, K_MSEC(5), K_NO_WAIT);
	k_thread_join(&user_thread, K_FOREVER);
	k_thread_join(&fp_thread, K_FOREVER);

	zassert_not_equal(reader_s0, 0xccccccccU, "s0 of another thread");
}
#endif

ZTEST_SUITE(arm_user_svc, NULL, NULL, NULL, NULL, NULL);
