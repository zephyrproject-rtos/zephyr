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

ZTEST_SUITE(arm_user_svc, NULL, NULL, NULL, NULL, NULL);
