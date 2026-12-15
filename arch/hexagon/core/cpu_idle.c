/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/arch/hexagon/arch.h>
#include <zephyr/tracing/tracing.h>
#include <hexagon_vm.h>

/*
 * vmwait terminates on a pending interrupt even while the guest has IE=0,
 * so both routines wait with interrupts still disabled.  The event stays
 * latched and vmsetie dispatches it on the 0 -> 1 transition, so no wakeup
 * can fall into the gap and the idle exit hook runs before any ISR.
 */

#ifndef CONFIG_ARCH_HAS_CUSTOM_CPU_IDLE
/* Called with IE=0, returns with IE=1. */
void arch_cpu_idle(void)
{
#if defined(CONFIG_SYS_IDLE_HOOKS)
	sys_trace_idle();
#endif

	hexagon_vm_wait();

#if defined(CONFIG_SYS_IDLE_HOOKS)
	sys_trace_idle_exit();
#endif

	hexagon_vm_setie(VM_INT_ENABLE);
}
#endif

#ifndef CONFIG_ARCH_HAS_CUSTOM_CPU_ATOMIC_IDLE
/* Called with interrupts locked, returns with key restored. */
void arch_cpu_atomic_idle(unsigned int key)
{
#if defined(CONFIG_SYS_IDLE_HOOKS)
	sys_trace_idle();
#endif

	hexagon_vm_wait();

#if defined(CONFIG_SYS_IDLE_HOOKS)
	sys_trace_idle_exit();
#endif

	hexagon_vm_setie(key);
}
#endif
