/*
 * Copyright (c) 2019 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>

#include <kernel_internal.h>
#include <ksmp.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/arch/exception.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log.h>
#include <zephyr/fatal.h>
#include <zephyr/debug/coredump.h>
#include <zephyr/sys/reboot.h>

LOG_MODULE_DECLARE(os, CONFIG_KERNEL_LOG_LEVEL);

/* LCOV_EXCL_START */
FUNC_NORETURN __weak void arch_system_halt(unsigned int reason)
{
	ARG_UNUSED(reason);

	/* TODO: What's the best way to totally halt the system if SMP
	 * is enabled?
	 */

	(void)arch_irq_lock();
	for (;;) {
		/* Spin endlessly */
	}
}
/* LCOV_EXCL_STOP */

/* LCOV_EXCL_START */
__weak void k_sys_fatal_error_handler(unsigned int reason,
				      const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

	/*
	 * The logs are flushed with the other CPUs parked, so that no thread
	 * resumes there and mixes its output with the flush. A log message
	 * being printed on another CPU is finished first, as parking that CPU
	 * would cut the message short.
	 */
	LOG_PANIC_PREPARE();
	z_fatal_pause_cpus();
	LOG_PANIC();

#ifdef CONFIG_RESET_ON_FATAL_ERROR
	EXCEPTION_DUMP("Resetting system");
	sys_reboot(SYS_REBOOT_WARM);
#else
	EXCEPTION_DUMP("Halting system");
	arch_system_halt(reason);
#endif /* CONFIG_RESET_ON_FATAL_ERROR */

	CODE_UNREACHABLE;
}
/* LCOV_EXCL_STOP */

#if defined(CONFIG_STACK_SENTINEL) && defined(CONFIG_ARCH_HAS_NESTED_EXCEPTION_DETECTION)
static bool stack_sentinel_fault[CONFIG_MP_MAX_NUM_CPUS];

void z_fatal_stack_sentinel_set(void)
{
	stack_sentinel_fault[arch_curr_cpu()->id] = true;
}

static bool stack_sentinel_fault_consume(void)
{
	unsigned int cpu_id = arch_curr_cpu()->id;
	bool from_sentinel = stack_sentinel_fault[cpu_id];

	stack_sentinel_fault[cpu_id] = false;

	return from_sentinel;
}
#elif defined(CONFIG_ARCH_HAS_NESTED_EXCEPTION_DETECTION)
static inline bool stack_sentinel_fault_consume(void)
{
	return false;
}
#endif

static const char *thread_name_get(struct k_thread *thread)
{
	const char *thread_name = (thread != NULL) ? k_thread_name_get(thread) : NULL;

	if ((thread_name == NULL) || (thread_name[0] == '\0')) {
		thread_name = "unknown";
	}

	return thread_name;
}

static const char *reason_to_str(unsigned int reason)
{
	switch (reason) {
	case K_ERR_CPU_EXCEPTION:
		return "CPU exception";
	case K_ERR_SPURIOUS_IRQ:
		return "Unhandled interrupt";
	case K_ERR_STACK_CHK_FAIL:
		return "Stack overflow";
	case K_ERR_KERNEL_OOPS:
		return "Kernel oops";
	case K_ERR_KERNEL_PANIC:
		return "Kernel panic";
	default:
		return "Unknown error";
	}
}

/* LCOV_EXCL_START */
FUNC_NORETURN void k_fatal_halt(unsigned int reason)
{
	z_fatal_pause_cpus();
	arch_system_halt(reason);
}
/* LCOV_EXCL_STOP */

void z_fatal_error(unsigned int reason, const struct arch_esf *esf)
{
	/* We can't allow this code to be preempted, but don't need to
	 * synchronize between CPUs, so an arch-layer lock is
	 * appropriate.
	 */
	unsigned int key = arch_irq_lock();
#if defined(CONFIG_ARCH_HAS_NESTED_EXCEPTION_DETECTION)
	bool from_stack_sentinel = stack_sentinel_fault_consume() &&
								(reason == K_ERR_STACK_CHK_FAIL);
#endif
	struct k_thread *thread = IS_ENABLED(CONFIG_MULTITHREADING) ?
			_current : NULL;

	/* The printk lock is not trustworthy from here on: this context may
	 * have failed while holding it, or a CPU that is never coming back
	 * may own it. Give up on serialized output rather than on output.
	 */
	printk_panic();

	/* twister looks for the "ZEPHYR FATAL ERROR" string, don't
	 * change it without also updating twister
	 */
	EXCEPTION_DUMP(">>> ZEPHYR FATAL ERROR %d: %s on CPU %d", reason, reason_to_str(reason),
		       _current_cpu->id);

	/* FIXME: This doesn't seem to work as expected on all arches.
	 * Need a reliable way to determine whether the fault happened when
	 * an IRQ or exception was being handled, or thread context.
	 *
	 * See #17656
	 */
#if defined(CONFIG_ARCH_HAS_NESTED_EXCEPTION_DETECTION)
	if ((esf != NULL) && arch_is_in_nested_exception(esf)) {
		EXCEPTION_DUMP("Fault during interrupt handling");
	}
#endif /* CONFIG_ARCH_HAS_NESTED_EXCEPTION_DETECTION */

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		EXCEPTION_DUMP("Current thread: %p (%s)", thread, thread_name_get(thread));
	}

	/*
	 * Must use preprocessor guard, not if (IS_ENABLED(...)): the arch hook
	 * prototypes exist only when CONFIG_DEBUG_COREDUMP_FATAL_UNLOCK_IRQS is
	 * set (kernel_arch_interface.h). IS_ENABLED still parses both branches,
	 * which breaks builds when the option is off (implicit declaration).
	 */
#ifdef CONFIG_DEBUG_COREDUMP_FATAL_UNLOCK_IRQS
	unsigned int coredump_irq_cookie;

	arch_coredump_fatal_irq_unlock(key, &coredump_irq_cookie);
	coredump(reason, esf, thread);
	key = arch_coredump_fatal_irq_lock(&coredump_irq_cookie);
#else
	coredump(reason, esf, thread);
#endif

	k_sys_fatal_error_handler(reason, esf);

	/* If the system fatal error handler returns, then kill the faulting
	 * thread; a policy decision was made not to hang the system.
	 *
	 * A kernel panic and a fatal error in an ISR are not recoverable:
	 * the state of the kernel cannot be trusted after a panic, and
	 * the thread that an ISR interrupted is not the cause of the error.
	 * The system is halted if the handler returns for either of them.
	 * A spurious interrupt is an error in an ISR on every architecture,
	 * also where it is reported without an exception frame.
	 *
	 * There is one exception to this policy: a stack sentinel
	 * check may be performed (on behalf of the current thread)
	 * during ISR exit, but in this case the thread should be
	 * aborted.
	 *
	 * Note that k_thread_abort() returns on some architectures but
	 * not others; e.g. on ARC, x86_64, Xtensa with ASM2, ARM
	 */
	if (!IS_ENABLED(CONFIG_TEST)) {
		bool unrecoverable =
			(reason == K_ERR_KERNEL_PANIC) || (reason == K_ERR_SPURIOUS_IRQ);

		/* FIXME: #17656 */
#if defined(CONFIG_ARCH_HAS_NESTED_EXCEPTION_DETECTION)
		if ((esf != NULL) && arch_is_in_nested_exception(esf) && !(from_stack_sentinel)) {
			unrecoverable = true;
		}
#endif /* CONFIG_ARCH_HAS_NESTED_EXCEPTION_DETECTION */

		if (unrecoverable) {
			LOG_PANIC_PREPARE();
			z_fatal_pause_cpus();
			LOG_PANIC();
			EXCEPTION_DUMP("Unrecoverable error, halting system");
			arch_system_halt(reason);
		}
	} else {
		/* Test mode */
#if defined(CONFIG_ARCH_HAS_NESTED_EXCEPTION_DETECTION)
		if ((esf != NULL) && arch_is_in_nested_exception(esf)) {
			/* Abort the thread only on STACK Sentinel check fail. */
			if (!from_stack_sentinel) {
				arch_irq_unlock(key);
				return;
			}
		} else {
			/* Abort the thread only if the fault is not due to
			* a spurious ISR handler triggered.
			*/
			if (reason == K_ERR_SPURIOUS_IRQ) {
				arch_irq_unlock(key);
				return;
			}
		}
#endif /*CONFIG_ARCH_HAS_NESTED_EXCEPTION_DETECTION */
	}

	arch_irq_unlock(key);

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_thread_abort(thread);
	}
}
