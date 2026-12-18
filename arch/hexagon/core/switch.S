/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Hexagon context switching
 *
 * The switch handle is the thread pointer. Callee-saved registers, SP and
 * the TLS/GOSP state go to thread->callee_saved, so the switch itself
 * pushes nothing on the thread stack. arch_new_thread() sets r31 to
 * z_hexagon_thread_start, so the first switch to a thread lands there.
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <hexagon_vm.h>
#include <offsets_short.h>

GTEXT(z_hexagon_arch_switch)
GTEXT(z_hexagon_thread_start)

/*
 * z_hexagon_arch_switch(void *switch_to, void **switched_from)
 *
 * switch_to (r0): new thread
 * switched_from (r1): &old_thread->switch_handle
 */
SECTION_FUNC(TEXT, z_hexagon_arch_switch)
	r3 = add(r1, #-___thread_t_switch_handle_OFFSET)
	r2 = add(r3, #_thread_offset_to_callee_saved)
	{
		memd(r2+#_callee_saved_offset_to_r16) = r17:16
		memd(r2+#_callee_saved_offset_to_r18) = r19:18
	}
	{
		memd(r2+#_callee_saved_offset_to_r20) = r21:20
		memd(r2+#_callee_saved_offset_to_r22) = r23:22
	}
	{
		memd(r2+#_callee_saved_offset_to_r24) = r25:24
		memd(r2+#_callee_saved_offset_to_r26) = r27:26
	}
	{
		memd(r2+#_callee_saved_offset_to_r30) = r31:30
		memw(r2+#_callee_saved_offset_to_sp) = r29
	}

#ifdef CONFIG_THREAD_LOCAL_STORAGE
	r4 = ugp
	memw(r2+#_callee_saved_offset_to_ugp) = r4
#endif

#ifdef CONFIG_USERSPACE
	/*
	 * HVM swaps GOSP with r29 on every user/guest transition, so a switch
	 * from a nested mid-syscall interrupt would otherwise lose the user SP
	 * sitting in G2.
	 */
	r4 = g2
	memw(r2+#_callee_saved_offset_to_gosp) = r4
#endif

#ifdef CONFIG_HEXAGON_HVX
	{
		r16 = r0
		r17 = r1
		r18 = r3
		call ##z_hexagon_hvx_switch
	}
	{
		r0 = r16
		r1 = r17
		r3 = r18
	}
#endif

#ifdef CONFIG_SMP
	/*
	 * Another CPU may resume the old thread as soon as its handle is
	 * set, so the context stores must be visible first.
	 */
	barrier
#endif

	memw(r1) = r3

#ifdef CONFIG_HW_STACK_PROTECTION
	{
		r3 = memub(r0+#_thread_offset_to_arch_flags)
		r4 = memw(r0+#_thread_offset_to_framelimit)
	}
	p0 = tstbit(r3, #2)
	if (!p0) r4 = #0
	c16 = r4
#endif

	r2 = add(r0, #_thread_offset_to_callee_saved)
	{
		r17:16 = memd(r2+#_callee_saved_offset_to_r16)
		r19:18 = memd(r2+#_callee_saved_offset_to_r18)
	}
	{
		r21:20 = memd(r2+#_callee_saved_offset_to_r20)
		r23:22 = memd(r2+#_callee_saved_offset_to_r22)
	}
	{
		r25:24 = memd(r2+#_callee_saved_offset_to_r24)
		r27:26 = memd(r2+#_callee_saved_offset_to_r26)
	}
	{
		r31:30 = memd(r2+#_callee_saved_offset_to_r30)
		r29 = memw(r2+#_callee_saved_offset_to_sp)
	}

#ifdef CONFIG_THREAD_LOCAL_STORAGE
	r4 = memw(r2+#_callee_saved_offset_to_ugp)
	ugp = r4
#endif

#ifdef CONFIG_USERSPACE
	r4 = memw(r2+#_callee_saved_offset_to_gosp)
	g2 = r4
#endif

	jumpr r31

/*
 * z_hexagon_thread_start
 *
 * Trampoline for new threads. arch_new_thread() sets up:
 *   r16 = entry, r17 = p1, r18 = p2, r19 = p3
 * Move them into the argument registers and tail-call z_thread_entry.
 *
 * New threads arrive here via arch_switch with interrupts disabled
 * (the do_swap path that would normally call arch_irq_unlock is
 * bypassed for new threads).  Enable interrupts before entering
 * the thread entry function, following the same pattern as RISC-V
 * and ARM thread start trampolines.
 */
SECTION_FUNC(TEXT, z_hexagon_thread_start)
#ifdef CONFIG_USERSPACE
	/* Install this thread's hardware memory-domain map, if needed. */
	{
		call ##z_hexagon_mem_domain_switch
	}
#endif
	/* Enable interrupts for the new thread (vmsetie(1)) */
	{
		r0 = #1
	}
	trap1(#HEXAGON_VM_vmsetie)
	{
		r0 = r16
		r1 = r17
	}
	{
		r2 = r18
		r3 = r19
	}
	{
		jump ##z_thread_entry
	}
