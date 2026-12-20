/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#if defined(CONFIG_FPU) && defined(CONFIG_FPU_SHARING)

#define FP_STACKSZ (1024 + CONFIG_TEST_EXTRA_STACK_SIZE)

static K_THREAD_STACK_DEFINE(fp_stack, FP_STACKSZ);
static K_THREAD_STACK_DEFINE(no_fp_stack, FP_STACKSZ);
static struct k_thread fp_thread;
static struct k_thread no_fp_thread;
static K_SEM_DEFINE(fp_sem, 0, 1);
static volatile uint32_t no_fp_s0;
static volatile uint32_t no_fp_s16;

static void fp_entry(void *p1, void *p2, void *p3)
{
	/* s0 is stacked by the exception entry, s16 by PendSV */
	__asm__ volatile("vmov s0, %0\n\t"
			 "vmov s16, %0" ::"r"(0x5a5a5a5a)
			 : "s0", "s16");
	k_sem_take(&fp_sem, K_FOREVER);
}

static void no_fp_entry(void *p1, void *p2, void *p3)
{
	uint32_t s0, s16;

	__asm__ volatile("vmov %0, s0\n\t"
			 "vmov %1, s16"
			 : "=r"(s0), "=r"(s16));
	no_fp_s0 = s0;
	no_fp_s16 = s16;
	k_sem_give(&fp_sem);
}

/* A thread without an FP context, switched in after a thread with one,
 * must not get the FP register values of that thread.
 */
ZTEST(arm_thread_swap, test_arm_fp_regs_not_leaked)
{
	int prio = k_thread_priority_get(k_current_get());

	k_thread_create(&fp_thread, fp_stack, FP_STACKSZ, fp_entry, NULL, NULL, NULL, prio - 2,
			K_FP_REGS, K_NO_WAIT);
	k_thread_create(&no_fp_thread, no_fp_stack, FP_STACKSZ, no_fp_entry, NULL, NULL, NULL,
			prio - 1, 0, K_NO_WAIT);
	k_thread_join(&no_fp_thread, K_FOREVER);
	k_thread_join(&fp_thread, K_FOREVER);

	zassert_equal(no_fp_s0, 0, "s0 = %#x", no_fp_s0);
	zassert_equal(no_fp_s16, 0, "s16 = %#x", no_fp_s16);
}

#endif
