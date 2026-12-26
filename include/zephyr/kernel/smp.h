/*
 * Copyright (c) 2023 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_KERNEL_SMP_H_
#define ZEPHYR_INCLUDE_KERNEL_SMP_H_

#include <stdbool.h>
#include <zephyr/sys/iterable_sections.h>

typedef void (*smp_init_fn)(void *arg);

/** @brief Registration entry for a secondary CPU initialization function. */
struct k_smp_cpu_init_entry {
	/** Function invoked during secondary CPU initialization. */
	void (*init_fn)(void);
};

#ifdef CONFIG_SMP
/**
 * @brief Register a secondary CPU initialization function.
 *
 * Invoked on each secondary CPU during bring-up and resume, before entering
 * the scheduler. Registered functions must be idempotent.
 */
#define K_SMP_CPU_INIT(_fn)                                                    \
	static const STRUCT_SECTION_ITERABLE(k_smp_cpu_init_entry,             \
					     _smp_cpu_init_##_fn) = {          \
		.init_fn = (_fn),                                              \
	}
#endif /* CONFIG_SMP */

/**
 * @brief Start a CPU.
 *
 * This routine is used to manually start the CPU specified
 * by @a id. It may be called to restart a CPU that had been
 * stopped or powered down, as well as some other scenario.
 * After the CPU has finished initialization, the CPU will be
 * ready to participate in thread scheduling and execution.
 *
 * @note This function must not be used on currently running
 *       CPU. The target CPU must be in off state, or in
 *       certain architectural state(s) where the CPU is
 *       permitted to go through the power up process.
 *       Detection of such state(s) must be provided by
 *       the platform layers.
 *
 * @note This initializes per-CPU kernel structs and also
 *       initializes timers needed for MP operations.
 *       Use @ref k_smp_cpu_resume if these are not
 *       desired.
 *
 * @param id ID of target CPU.
 * @param fn Function to be called before letting scheduler
 *           run.
 * @param arg Argument to @a fn.
 */
void k_smp_cpu_start(int id, smp_init_fn fn, void *arg);

/**
 * @brief Resume a previously suspended CPU.
 *
 * This function works like @ref k_smp_cpu_start, but does not
 * re-initialize the kernel's internal tracking data for
 * the target CPU. Therefore, @ref k_smp_cpu_start must have
 * previously been called for the target CPU, and it must have
 * verifiably reached an idle/off state (detection of which
 * must be provided by the platform layers). It may be used
 * in cases where platform layers require, for example, that
 * data on the interrupt or idle stack be preserved.
 *
 * @note This function must not be used on currently running
 *       CPU. The target CPU must be in suspended state, or
 *       in certain architectural state(s) where the CPU is
 *       permitted to go through the resume process.
 *       Detection of such state(s) must be provided by
 *       the platform layers.
 *
 * @param id ID of target CPU.
 * @param fn Function to be called before resuming context.
 * @param arg Argument to @a fn.
 * @param reinit_timer True if timer needs to be re-initialized.
 * @param invoke_sched True if scheduler is invoked after the CPU
 *                     has started.
 */
void k_smp_cpu_resume(int id, smp_init_fn fn, void *arg,
		      bool reinit_timer, bool invoke_sched);

#endif /* ZEPHYR_INCLUDE_KERNEL_SMP_H_ */
