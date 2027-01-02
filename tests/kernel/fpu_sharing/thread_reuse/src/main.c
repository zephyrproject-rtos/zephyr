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

#if defined(CONFIG_TRACING_USER) && !defined(CONFIG_SMP)
static atomic_t retake_armed;
static atomic_t retake_hits;

/*
 * Runs on every context switch, still in the outgoing thread. On the last
 * switch of a dying thread this is after arch_coprocessors_disable() released
 * its FPU ownership, so a single FP access here, such as float math in a
 * tracing backend, traps and makes the dead thread the FPU owner again. The
 * pattern is loaded only to make a leak to the next thread observable.
 */
void sys_trace_thread_switched_out_user(void)
{
	if (atomic_get(&retake_armed) == 0 || k_current_get() != &reused_thread ||
	    (reused_thread.base.thread_state & _THREAD_DEAD) == 0U) {
		return;
	}

	load_all_fp_regs(&pattern);
	ctrl_write(CTRL_DIRTY);
	atomic_inc(&retake_hits);
}

/* Let reused_thread dirty the FPU and exit, touching the FPU once more while dying. */
static void run_dying_fp_user(void)
{
	atomic_clear(&retake_hits);
	atomic_set(&retake_armed, 1);

	k_thread_create(&reused_thread, reused_stack, K_THREAD_STACK_SIZEOF(reused_stack),
			dirty_entry, NULL, NULL, NULL, PRIORITY, K_FP_REGS, K_NO_WAIT);
	zassert_ok(k_thread_join(&reused_thread, K_SECONDS(5)));

	atomic_clear(&retake_armed);
	zassert_equal(atomic_get(&retake_hits), 1,
		      "switched_out hook did not run in the dying thread");
}

/** A dead thread that touches the FPU after the drop must not leak it to its successor. */
ZTEST(fpu_thread_reuse, test_dead_thread_fp_access_new_thread)
{
	run_dying_fp_user();
	run_observer();
}

/** A dead thread that touches the FPU after the drop must not be saved into later. */
ZTEST(fpu_thread_reuse, test_dead_thread_fp_access_other_data)
{
	uint8_t *storage = (uint8_t *)&reused_thread;
	size_t changed_bytes = 0;
	int ret;

	/*
	 * Don't use zassert or memset until the thread object is overwritten.
	 * They may use FP registers on arm64, which flushes the FPU too early.
	 */
	atomic_clear(&retake_hits);
	atomic_set(&retake_armed, 1);
	k_thread_create(&reused_thread, reused_stack, K_THREAD_STACK_SIZEOF(reused_stack),
			dirty_entry, NULL, NULL, NULL, PRIORITY, K_FP_REGS, K_NO_WAIT);
	ret = k_thread_join(&reused_thread, K_SECONDS(5));
	atomic_clear(&retake_armed);

	for (size_t i = 0; i < sizeof(reused_thread); i++) {
		((volatile uint8_t *)storage)[i] = 0x5a;
	}

	/* FP access from this thread flushes whatever owner the FPU still has */
	(void)ctrl_read();

	for (size_t i = 0; i < sizeof(reused_thread); i++) {
		changed_bytes += (storage[i] != 0x5a) ? 1 : 0;
	}
	memset(storage, 0, sizeof(reused_thread));

	zassert_ok(ret);
	zassert_equal(atomic_get(&retake_hits), 1,
		      "switched_out hook did not run in the dying thread");
	zassert_equal(changed_bytes, 0, "%zu bytes of the dead thread object changed",
		      changed_bytes);
}
#endif /* CONFIG_TRACING_USER && !CONFIG_SMP */

ZTEST_SUITE(fpu_thread_reuse, NULL, suite_setup, NULL, NULL, NULL);
