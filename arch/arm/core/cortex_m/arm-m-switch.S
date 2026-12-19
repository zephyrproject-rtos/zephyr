/*
 * Copyright (c) 2026 BayLibre SAS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <offsets_short.h>
#include <zephyr/arch/cpu.h>
#include "arm-m-switch.inc"

_ASM_FILE_PROLOGUE

GTEXT(z_arm_pendsv)

/*
 * Interrupt exit context switch.  z_arm_int_exit() pends PendSV when
 * another thread is ready.  PendSV has the lowest priority, so it runs
 * when returning to thread mode, with the outgoing thread's exception
 * frame on PSP.
 */
#if defined(CONFIG_ARMV6_M_ARMV8_M_BASELINE)
/*
 * Baseline: same frame format as Mainline, stored with the low register
 * forms of LDM/STM.  Bit 0 of the outgoing switch handle tells
 * arch_switch() that the frame needs an exception return.
 */
SECTION_FUNC(TEXT, z_arm_pendsv)
    cpsid i
    mrs r0, PSP
    /* Interrupted right before the SVC of arm_m_resume_by_svc(): the
     * stacked r0 is the switch handle being resumed, with bit 0 cleared.
     * Save that handle instead of this point: resuming this point would
     * issue the SVC with the privilege level of that thread, which may
     * be unprivileged.
     */
#if defined(CONFIG_USERSPACE)
    /* A user thread can branch there too: only trust kernel code */
    mrs r1, CONTROL
    movs r2, #1
    tst r1, r2
    bne .L_save
#endif
#if defined(CONFIG_ARM_NONSECURE_FIRMWARE)
    /* EXC_RETURN.S set: the frame is on the Secure stack, not at PSP */
    mov r1, lr
    movs r2, #0x40
    tst r1, r2
    bne .L_save
#endif
    ldr r1, [r0, #24]
    ldr r2, =.L_resume_svc
    cmp r1, r2
    beq .L_in_resume
.L_save:
#if defined(CONFIG_ARM_STORE_EXC_RETURN)
    ldr r1, =_kernel
    ldr r1, [r1, #_kernel_offset_to_current]
    ldr r2, =_thread_offset_to_mode_exc_return
    mov r3, lr
    strb r3, [r1, r2]
#endif
    subs r0, #32
    stmia r0!, {r4-r7}
    mov r4, r8
    mov r5, r9
    mov r6, r10
    mov r7, r11
    stmia r0!, {r4-r7}
    subs r0, #31 /* switch handle, bit 0 set */
    mov r7, r0 /* same handle back: no arm_m_switch_hook() */
    b .L_saved
.L_in_resume:
    ldr r0, [r0]
    adds r0, #1
    /* The resumed thread didn't get arm_m_switch_hook() yet */
    movs r7, #0
.L_saved:
    bl z_get_next_switch_handle
    mov r6, r0
    movs r1, #1
    bics r0, r1
    adds r0, #32
#if defined(CONFIG_BUILTIN_STACK_GUARD)
    /* arm_m_switch_hook() sets the limit of a new _current, and the
     * same thread keeps its own
     */
    cmp r6, r7
    beq 5f
    movs r1, #0
    msr PSPLIM, r1
5:
#endif
    msr PSP, r0
#if defined(ARM_M_SWITCH_HOOK)
    cmp r6, r7
    beq 2f
    bl arm_m_switch_hook
2:
#endif
    mov r0, r6
    movs r2, #1
    ands r2, r0
    bics r0, r2
    adds r0, #16
    ldmia r0!, {r4-r7}
    mov r8, r4
    mov r9, r5
    mov r10, r6
    mov r11, r7
    subs r0, #32
    ldmia r0!, {r4-r7}
    /* A frame saved by arm_m_switch() resumes in it with interrupts
     * locked, like any return from arch_switch()
     */
    cmp r2, #0
    beq 1f
    cpsie i
1:
#if defined(CONFIG_ARM_STORE_EXC_RETURN)
    ldr r0, =_kernel
    ldr r0, [r0, #_kernel_offset_to_current]
    ldr r1, =_thread_offset_to_mode_exc_return
    ldrsb r0, [r0, r1]
#else
    movs r0, #ARM_M_EXC_RETURN_THREAD_INV
    mvns r0, r0
#endif
    bx r0

/*
 * arm_m_switch() on Baseline, to resume a frame whose switch handle in
 * r0 has bit 0 set.  Interrupts are unlocked before the SVC, as an SVC
 * taken with PRIMASK set escalates to HardFault.  The SVC handler does
 * the exception return, so this doesn't return.
 */
GTEXT(arm_m_resume_by_svc)
SECTION_FUNC(TEXT, arm_m_resume_by_svc)
    subs r0, #1
#if defined(CONFIG_BUILTIN_STACK_GUARD)
    /* The incoming stack may be below the current limit */
    movs r1, #0
    msr PSPLIM, r1
#endif
    mov sp, r0
    cpsie i
.L_resume_svc:
    svc #_SVC_CALL_CONTEXT_SWITCH
#else
SECTION_FUNC(TEXT, z_arm_pendsv)
    movs r3, #_EXC_IRQ_DEFAULT_PRIO
    msr BASEPRI, r3
#if defined(CONFIG_CORTEX_M_ERRATUM_440977_WORKAROUND)
    /* Arm erratum 440977: the next instruction can still be preempted */
    isb
#endif
    mrs r0, PSP
#if defined(CONFIG_ARM_STORE_EXC_RETURN)
    ldr r2, =_kernel
    ldr r2, [r2, #_kernel_offset_to_current]
#endif
#if defined(ARM_M_SWITCH_HOOK)
    mov r3, #0
#endif
    switch_out r0
    orr r0, r0, #1 /* resumed by exception return */
#if defined(ARM_M_SWITCH_HOOK)
    mov r4, r0 /* r4-r11 are saved */
    push {r3, lr}
    bl z_get_next_switch_handle
    pop {r3, lr}
    /* Same thread: no arm_m_switch_hook() */
    cmp r0, r4
    it eq
    moveq r3, #1
#else
    bl z_get_next_switch_handle
#endif
    switch_in 0
#endif
