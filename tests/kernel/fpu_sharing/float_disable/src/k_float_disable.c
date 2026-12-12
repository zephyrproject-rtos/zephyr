/*
 * Copyright (c) 2019 Nordic Semiconductor ASA.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/sys/barrier.h>

#define STACKSIZE 1024

/* Priority level of the threads used in this test.
 * The priority level, itself, is arbitrary; we only
 * want to ensure they are cooperative threads.
 */
#define PRIORITY  K_PRIO_COOP(0)

#if defined(CONFIG_X86) && defined(CONFIG_X86_SSE)
#define K_FP_OPTS (K_FP_REGS | K_SSE_REGS)
#elif defined(CONFIG_X86) || defined(CONFIG_ARM64) || defined(CONFIG_ARM) || \
	defined(CONFIG_SPARC) || defined(CONFIG_RISCV) || defined(CONFIG_TRICORE)
#define K_FP_OPTS K_FP_REGS
#else
#error "Architecture not supported for this test"
#endif

struct k_thread usr_fp_thread;
K_THREAD_STACK_DEFINE(usr_fp_thread_stack, STACKSIZE);

ZTEST_BMEM static volatile int test_ret = TC_PASS;

static void usr_fp_thread_entry_1(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_yield();
}

#if defined(CONFIG_ARM64) || defined(CONFIG_ARM) || defined(CONFIG_RISCV) || \
	(defined(CONFIG_X86) && defined(CONFIG_LAZY_FPU_SHARING))
#define K_FLOAT_DISABLE_SYSCALL_RETVAL 0
#else
#define K_FLOAT_DISABLE_SYSCALL_RETVAL -ENOTSUP
#endif

static void usr_fp_thread_entry_2(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_yield();

	/* System call to disable FP mode */
	if (k_float_disable(k_current_get()) != K_FLOAT_DISABLE_SYSCALL_RETVAL) {

		TC_ERROR("k_float_disable() fail - should never see this\n");

		test_ret = TC_FAIL;
	}
}

/**
 * @brief Test enabling and disabling floating point context preservation
 *
 * @details Create an FP-capable thread with the K_FP_OPTS thread options and
 * verify the options are set, then exercise k_float_disable() on it. On
 * architectures that support disabling another thread's FP context the options
 * are cleared; on ARM (Cortex-M/R) disabling a thread other than the current
 * one is rejected with -EINVAL; on architectures without support the call
 * returns -ENOTSUP.
 *
 * @ingroup kernel_fpsharing_tests
 * @verifies ZEP-SRS-29-1
 * @verifies ZEP-SRS-29-2
 * @verifies ZEP-SRS-29-3
 * @verifies ZEP-SRS-29-5
 * @verifies ZEP-SRS-29-6
 */
ZTEST(k_float_disable, test_k_float_disable_common)
{
	test_ret = TC_PASS;

	/* Set thread priority level to the one used
	 * in this test suite for cooperative threads.
	 */
	k_thread_priority_set(k_current_get(), PRIORITY);

	/* Create an FP-capable User thread with the same cooperative
	 * priority as the current thread.
	 */
	k_thread_create(&usr_fp_thread, usr_fp_thread_stack, STACKSIZE,
		usr_fp_thread_entry_1, NULL, NULL, NULL,
		PRIORITY, K_USER | K_FP_OPTS,
		K_NO_WAIT);

	/* Yield will swap-in usr_fp_thread */
	k_yield();

	/* Verify K_FP_OPTS are set properly */
	zassert_true(
		(usr_fp_thread.base.user_options & K_FP_OPTS) != 0,
		"usr_fp_thread FP options not set (0x%0x)",
		usr_fp_thread.base.user_options);

/*
 * ARM (Cortex-M/R) restricts k_float_disable() to the current thread only.
 * ARM64 allows disabling FPU for any thread because SMP configurations
 * require flush_owned_fpu() to manage FPU state across multiple CPUs.
 */
#if defined(CONFIG_ARM) && !defined(CONFIG_ARM64)
	/* Verify FP mode can only be disabled for current thread */
	zassert_true((k_float_disable(&usr_fp_thread) == -EINVAL),
		"k_float_disable() successful on thread other than current!");

	/* Verify K_FP_OPTS are still set */
	zassert_true(
		(usr_fp_thread.base.user_options & K_FP_OPTS) != 0,
		"usr_fp_thread FP options cleared");
#elif defined(CONFIG_ARM64) || defined(CONFIG_RISCV) || \
	(defined(CONFIG_X86) && defined(CONFIG_LAZY_FPU_SHARING))
	zassert_true((k_float_disable(&usr_fp_thread) == 0),
		"k_float_disable() failure");

	/* Verify K_FP_OPTS are now cleared */
	zassert_true(
		(usr_fp_thread.base.user_options & K_FP_OPTS) == 0,
		"usr_fp_thread FP options not clear (0x%0x)",
		usr_fp_thread.base.user_options);
#else
	/* Verify k_float_disable() is not supported */
	zassert_true((k_float_disable(&usr_fp_thread) == -ENOTSUP),
		"k_float_disable() successful when not supported");
#endif
}

/**
 * @brief Test disabling floating point context preservation from user mode
 *
 * @details Create an FP-capable user thread that disables its own floating
 * point context preservation through the k_float_disable() system call, and
 * verify the call reports the architecture-defined result (success where
 * supported, -ENOTSUP otherwise).
 *
 * @ingroup kernel_fpsharing_tests
 * @verifies ZEP-SRS-29-3
 * @verifies ZEP-SRS-29-5
 */
ZTEST(k_float_disable, test_k_float_disable_syscall)
{
	test_ret = TC_PASS;

	k_thread_priority_set(k_current_get(), PRIORITY);

	/* Create an FP-capable User thread with the same cooperative
	 * priority as the current thread. The thread will disable its
	 * FP mode.
	 */
	k_thread_create(&usr_fp_thread, usr_fp_thread_stack, STACKSIZE,
		usr_fp_thread_entry_2, NULL, NULL, NULL,
		PRIORITY, K_INHERIT_PERMS | K_USER | K_FP_OPTS,
		K_NO_WAIT);

	/* Yield will swap-in usr_fp_thread */
	k_yield();

	/* Verify K_FP_OPTS are set properly */
	zassert_true(
		(usr_fp_thread.base.user_options & K_FP_OPTS) != 0,
		"usr_fp_thread FP options not set (0x%0x)",
		usr_fp_thread.base.user_options);

	/* Yield will swap-in usr_fp_thread */
	k_yield();

#if defined(CONFIG_ARM64) || defined(CONFIG_ARM) || defined(CONFIG_RISCV) || \
	(defined(CONFIG_X86) && defined(CONFIG_LAZY_FPU_SHARING))

	/* Verify K_FP_OPTS are now cleared by the user thread itself */
	zassert_true(
		(usr_fp_thread.base.user_options & K_FP_OPTS) == 0,
		"usr_fp_thread FP options not clear (0x%0x)",
		usr_fp_thread.base.user_options);

	/* test_ret is volatile, static analysis says we can't use in assert */
	bool ok = test_ret == TC_PASS;

	zassert_true(ok, "");
#else
	/* Check skipped for x86 without support for Lazy FP Sharing */
#endif
}

#if defined(CONFIG_ARM) && defined(CONFIG_DYNAMIC_INTERRUPTS)

#include <zephyr/arch/cpu.h>
#if defined(CONFIG_CPU_CORTEX_M)
#include <cmsis_core.h>
#else
#include <zephyr/interrupt_util.h>
#endif

struct k_thread sup_fp_thread;
K_THREAD_STACK_DEFINE(sup_fp_thread_stack, STACKSIZE);

void arm_test_isr_handler(const void *args)
{
	ARG_UNUSED(args);

	if (k_float_disable(&sup_fp_thread) != -EINVAL) {

		TC_ERROR("k_float_disable() successful in ISR\n");

		test_ret = TC_FAIL;
	}
}

static void sup_fp_thread_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Verify K_FP_REGS flag is set */
	if ((sup_fp_thread.base.user_options & K_FP_REGS) == 0) {

		TC_ERROR("sup_fp_thread FP options cleared\n");
		test_ret = TC_FAIL;
	}

	/* Determine an NVIC IRQ line that is not currently in use. */
	int i;

#if defined(CONFIG_CPU_CORTEX_M)
	for (i = CONFIG_NUM_IRQS - 1; i >= 0; i--) {
		if (NVIC_GetEnableIRQ(i) == 0) {
			/*
			 * Interrupts configured statically with IRQ_CONNECT(.)
			 * are automatically enabled. NVIC_GetEnableIRQ()
			 * returning false, here, implies that the IRQ line is
			 * not enabled, thus, currently not in use by Zephyr.
			 */
			break;
		}
	}
#elif defined(CONFIG_ARM_CUSTOM_INTERRUPT_CONTROLLER)
	for (i = CONFIG_NUM_IRQS - 1; i >= 0; i--) {
		if (z_soc_irq_is_enabled(i) == 0) {
			/*
			 * Similar to NVIC, get an IRQ line that is not enabled
			 * with the custom ARM controller
			 */
			break;
		}
	}
#else
	/*
	 * SGIs are always enabled by default, so choose the last one
	 * for testing.
	 */
	i = GIC_PPI_INT_BASE - 1;
#endif

	zassert_true(i >= 0,
		"No available IRQ line to use in the test\n");

	TC_PRINT("Available IRQ line: %u\n", i);

	arch_irq_connect_dynamic(i,
		0,
		arm_test_isr_handler,
		NULL,
		0);

#if defined(CONFIG_CPU_CORTEX_M)
	NVIC_ClearPendingIRQ(i);
	NVIC_EnableIRQ(i);
	NVIC_SetPendingIRQ(i);
#else
	arch_irq_enable(i);
	trigger_irq(i);
#endif

	/*
	 * Instruction barriers to make sure the NVIC IRQ is
	 * set to pending state before program proceeds.
	 */
	barrier_dsync_fence_full();
	barrier_isync_fence_full();

	/* Verify K_FP_REGS flag is still set */
	if ((sup_fp_thread.base.user_options & K_FP_REGS) == 0) {

		TC_ERROR("sup_fp_thread FP options cleared\n");
		test_ret = TC_FAIL;
	}
}

#endif /* CONFIG_ARM && CONFIG_DYNAMIC_INTERRUPTS */

/**
 * @brief Verify k_float_disable() is rejected when called from an ISR
 *
 * @details Create an FP-capable supervisor thread with the K_FP_REGS thread
 * option, then call k_float_disable() on that thread from interrupt context.
 * The call targets a thread other than the current one, so it must fail with
 * -EINVAL, and the target thread's K_FP_REGS option must be left untouched.
 *
 * The test is skipped on platforms other than ARM with dynamic interrupts,
 * since it needs a dynamically connected interrupt to run code in ISR context.
 *
 * @ingroup kernel_fpsharing_tests
 *
 * @see k_float_disable()
 * @verifies ZEP-SRS-29-1
 * @verifies ZEP-SRS-29-4
 * @verifies ZEP-SRS-29-1
 * @verifies ZEP-SRS-29-4
 */
ZTEST(k_float_disable, test_k_float_disable_irq)
{
#if defined(CONFIG_ARM) && defined(CONFIG_DYNAMIC_INTERRUPTS)
	test_ret = TC_PASS;

	k_thread_priority_set(k_current_get(), PRIORITY);


	/* Create an FP-capable Supervisor thread with the same cooperative
	 * priority as the current thread.
	 */
	k_thread_create(&sup_fp_thread, sup_fp_thread_stack, STACKSIZE,
		sup_fp_thread_entry, NULL, NULL, NULL,
		PRIORITY, K_FP_REGS,
		K_NO_WAIT);

	/* Yield will swap-in sup_fp_thread */
	k_yield();

	/* test_ret is volatile, static analysis says we can't use in assert */
	bool ok = test_ret == TC_PASS;

	zassert_true(ok, "");
#else
	TC_PRINT("This is not an ARM system with DYNAMIC_INTERRUPTS.\n");
	ztest_test_skip();
#endif /* CONFIG_ARM && CONFIG_DYNAMIC_INTERRUPTS */
}

static void no_fp_thread_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Wait long enough for the test to enable FP mode on us. */
	k_msleep(100);
}

/**
 * @brief Test enabling floating point context preservation at run time
 *
 * @details Create a supervisor thread and enable floating point context
 * preservation for it with k_float_enable(), selecting the register sets
 * to preserve. On architectures that support the runtime enable the call
 * succeeds; on architectures where preservation cannot be enabled at run
 * time it returns -ENOTSUP and the test is skipped. Only lazy FPU
 * sharing on x86 records the requested register sets in the thread's
 * options, so the recorded options are checked only there. Some
 * architectures tag every new thread with K_FP_REGS at creation, so no
 * assumption is made about the thread's initial options.
 *
 * @ingroup kernel_fpsharing_tests
 * @see k_float_enable()
 * @verifies ZEP-SRS-29-1
 * @verifies ZEP-SRS-29-2
 */
ZTEST(k_float_disable, test_k_float_enable_common)
{
	int ret;

	k_thread_priority_set(k_current_get(), PRIORITY);

	k_thread_create(&usr_fp_thread, usr_fp_thread_stack, STACKSIZE, no_fp_thread_entry, NULL,
			NULL, NULL, PRIORITY, 0, K_NO_WAIT);

	ret = k_float_enable(&usr_fp_thread, K_FP_OPTS);

	if (ret == -ENOTSUP) {
		/* Runtime enabling is not provided on this configuration. */
		k_thread_abort(&usr_fp_thread);
		ztest_test_skip();
	}

	/** TESTPOINT: enabling preservation for the thread succeeds */
	zassert_equal(ret, 0, "k_float_enable() failed (%d)", ret);

	if (IS_ENABLED(CONFIG_LAZY_FPU_SHARING)) {
		/* Only lazy FPU sharing on x86 records the requested register
		 * sets in the thread's options; other architectures report
		 * success without updating them.
		 */
		/** TESTPOINT: the selected register sets are recorded */
		zassert_equal(usr_fp_thread.base.user_options & K_FP_OPTS, K_FP_OPTS,
			      "FP options not set after k_float_enable()");
	}

	zassert_equal(k_thread_join(&usr_fp_thread, K_MSEC(1000)), 0);
}

ZTEST_SUITE(k_float_disable, NULL, NULL, NULL, NULL, NULL);
