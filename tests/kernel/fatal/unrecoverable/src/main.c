/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/fatal.h>
#include <zephyr/kernel.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/sys/printk.h>

#ifdef CONFIG_APP_FATAL_STACK_CHK_IN_ISR
extern FUNC_NORETURN void __stack_chk_fail(void);
#endif

/* Returns for every error, which leaves the decision to the kernel. */
void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

	printk("Handler returns for reason %u\n", reason);
}

/* Not the main thread: aborting an essential thread is a kernel panic of its own. */
static void fatal_in_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (IS_ENABLED(CONFIG_APP_FATAL_SPURIOUS_IRQ)) {
		z_irq_spurious(NULL);
	} else {
		k_panic();
	}
}

K_THREAD_DEFINE(fatal_thread, 1024, fatal_in_thread, NULL, NULL, NULL, K_PRIO_PREEMPT(0), 0,
		SYS_FOREVER_MS);

static void fatal_in_isr(struct k_timer *timer)
{
	ARG_UNUSED(timer);

#ifdef CONFIG_APP_FATAL_STACK_CHK_IN_ISR
	__stack_chk_fail();
#else
	k_oops();
#endif
}

/**
 * @brief The kernel halts when the handler returns from an unrecoverable error
 *
 * @details Raise a kernel panic in a thread, a kernel oops in an interrupt
 * handler, or a spurious interrupt, with a fatal error handler that returns.
 * The kernel must halt the system: the console harness waits for its report,
 * and the main thread must not run again.
 *
 * The spurious interrupt handler is called directly, as pending an interrupt
 * that has no handler is specific to the interrupt controller.
 *
 * @ingroup kernel_fatal_tests
 */
int main(void)
{
	if (IS_ENABLED(CONFIG_APP_FATAL_IN_ISR) ||
		IS_ENABLED(CONFIG_APP_FATAL_STACK_CHK_IN_ISR)) {
		static struct k_timer timer;

		k_timer_init(&timer, fatal_in_isr, NULL);
		k_timer_start(&timer, K_MSEC(1), K_NO_WAIT);
	} else {
		k_thread_start(fatal_thread);
	}

	k_sleep(K_MSEC(100));
	printk("System resumed\n");

	return 0;
}
