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
