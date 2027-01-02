/*
 * Copyright (c) 2016 Cadence Design Systems, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/barrier.h>
#include <zephyr/toolchain.h>
#include <zephyr/tracing/tracing.h>

#ifndef CONFIG_ARCH_HAS_CUSTOM_CPU_IDLE
void arch_cpu_idle(void)
{
#if defined(CONFIG_SYS_IDLE_HOOKS)
	sys_trace_idle();
#endif
	/* Complete prior stores and external effects before the core halts */
	barrier_dsync_fence_full();
	__asm__ volatile ("waiti 0");

#if defined(CONFIG_SYS_IDLE_HOOKS)
	sys_trace_idle_exit();
#endif
}
#endif

#ifndef CONFIG_ARCH_HAS_CUSTOM_CPU_ATOMIC_IDLE
void arch_cpu_atomic_idle(unsigned int key)
{
#if defined(CONFIG_SYS_IDLE_HOOKS)
	sys_trace_idle();
#endif
	barrier_dsync_fence_full();
	__asm__ volatile ("waiti 0\n\t"
			  "wsr.ps %0\n\t"
			  "rsync" :: "a"(key));

#if defined(CONFIG_SYS_IDLE_HOOKS)
	sys_trace_idle_exit();
#endif
}
#endif
