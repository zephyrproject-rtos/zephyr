/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Check that a re-used struct k_thread does not leak FP state
 *
 * k_thread_create() may be given the k_thread object of a thread that has
 * terminated. The FP register contents and FP control/status register (fcsr
 * on RISC-V) of the old thread must not be visible to the
 * new thread: it has to start with all FP registers cleared and the default
 * FP control/status state, which also guarantees that the default rounding
 * mode is used.
 */

#include <string.h>

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>

#if defined(CONFIG_RISCV)
#include "float_regs_riscv_gcc.h"
#elif defined(CONFIG_ARM64)
#include "float_regs_arm64_gcc.h"
#else
#error "Architecture not supported for this test"
#endif
#include "float_context.h"
#include "fpu_ctrl.h"

#define STACK_SIZE	2048
/* cooperative: no unexpected preemption between thread start and checks */
#define PRIORITY	K_PRIO_COOP(1)

/* the one and only k_thread object that gets recycled */
static struct k_thread reused_thread;
static K_THREAD_STACK_DEFINE(reused_stack, STACK_SIZE);

static struct fp_register_set pattern;
static struct fp_register_set observed;
static volatile uint64_t ctrl_observed;
static volatile float div_result;
static struct k_sem dirty_sem;

#define PATTERN_BYTE	0xa5

/* Keep the register accessors out of line so the compiler cannot touch FP state around them. */
static __noinline void load_all_fp_regs(struct fp_register_set *regs)
{
	_load_all_float_registers(regs);
}

static __noinline void store_all_fp_regs(struct fp_register_set *regs)
{
	_store_all_float_registers(regs);
}

/* Entry of the "previous" thread: dirty every FP register and FP control. */
static void dirty_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	load_all_fp_regs(&pattern);
	ctrl_write(CTRL_DIRTY);

	if (p1 != NULL) {
		/* stay alive with dirty FP state until aborted */
		k_sem_give(&dirty_sem);
		for (;;) {
			k_sleep(K_FOREVER);
		}
	}
	/* otherwise terminate by returning */
}

/*
 * Done in a function of its own so that the compiler cannot load the operands
 * into FP registers before the observer entry has dumped the FP state.
 */
static __noinline void compute_one_third(void)
{
	volatile float one = 1.0f;
	volatile float three = 3.0f;

	div_result = one / three;
}

/* Entry of the "new" thread: it did not set anything, so look at what it has */
static void observe_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* control state first, before any FP instruction can alter flags */
	ctrl_observed = ctrl_read();
	store_all_fp_regs(&observed);

	compute_one_third();
}

static void check_new_thread_is_clean(void)
{
	uint32_t bits;
	const uint8_t *b = (const uint8_t *)&observed;
	size_t nonzero = 0;

	for (size_t i = 0; i < sizeof(observed); i++) {
		if (b[i] != 0) {
			nonzero++;
		}
	}

	zassert_equal(nonzero, 0, "new thread inherited %zu non-zero FP register bytes", nonzero);
	zassert_equal(ctrl_observed, CTRL_DEFAULT,
		      "new thread inherited FP control/status 0x%llx",
		      (unsigned long long)ctrl_observed);

	memcpy(&bits, (const void *)&div_result, sizeof(bits));
	zassert_equal(bits, ONE_THIRD_RNE, "1/3 computed with inherited rounding mode: 0x%x", bits);
}

static void run_observer(void)
{
	memset(&observed, 0xff, sizeof(observed));
	ctrl_observed = UINT64_MAX;
	div_result = 0.0f;

	k_thread_create(&reused_thread, reused_stack, K_THREAD_STACK_SIZEOF(reused_stack),
			observe_entry, NULL, NULL, NULL, PRIORITY, K_FP_REGS, K_NO_WAIT);
	zassert_ok(k_thread_join(&reused_thread, K_SECONDS(5)));

	check_new_thread_is_clean();
}

static void *suite_setup(void)
{
	memset(&pattern, PATTERN_BYTE, sizeof(pattern));
	k_sem_init(&dirty_sem, 0, 1);
	return NULL;
}

/** The previous thread terminated on its own by returning from its entry. */
ZTEST(fpu_thread_reuse, test_reuse_after_thread_exit)
{
	k_thread_create(&reused_thread, reused_stack, K_THREAD_STACK_SIZEOF(reused_stack),
			dirty_entry, NULL, NULL, NULL, PRIORITY, K_FP_REGS, K_NO_WAIT);
	zassert_ok(k_thread_join(&reused_thread, K_SECONDS(5)));

	run_observer();
}

/** The previous thread was killed while it still had dirty FP state. */
ZTEST(fpu_thread_reuse, test_reuse_after_thread_abort)
{
	k_thread_create(&reused_thread, reused_stack, K_THREAD_STACK_SIZEOF(reused_stack),
			dirty_entry, (void *)1, NULL, NULL, PRIORITY, K_FP_REGS, K_NO_WAIT);
	zassert_ok(k_sem_take(&dirty_sem, K_SECONDS(5)));

	k_thread_abort(&reused_thread);
	zassert_ok(k_thread_join(&reused_thread, K_SECONDS(5)));

	run_observer();
}

/** Recycle the same object many times to also catch FPU ownership issues. */
ZTEST(fpu_thread_reuse, test_reuse_repeatedly)
{
	for (int i = 0; i < 8; i++) {
		k_thread_create(&reused_thread, reused_stack, K_THREAD_STACK_SIZEOF(reused_stack),
				dirty_entry, NULL, NULL, NULL, PRIORITY, K_FP_REGS, K_NO_WAIT);
		zassert_ok(k_thread_join(&reused_thread, K_SECONDS(5)));

		run_observer();
	}
}

ZTEST_SUITE(fpu_thread_reuse, NULL, suite_setup, NULL, NULL, NULL);
