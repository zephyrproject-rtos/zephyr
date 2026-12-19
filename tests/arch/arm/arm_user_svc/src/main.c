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
 * With FP sharing, a user thread returning from a blocking system call
 * must get its own FP registers back, and no thread may see those of
 * another.
 */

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

void ztest_post_fatal_error_hook(unsigned int reason, const struct arch_esf *esf)
{
	oops_reason = reason;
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
#endif

ZTEST_SUITE(arm_user_svc, NULL, NULL, NULL, NULL, NULL);
